/*
 * Per-thread cache in front of newlib's malloc (Switch).
 *
 * Why
 *   newlib's malloc (Doug Lea 2.6.5) has one global lock. In the city the title's render thread spent
 *   ~45 % of its samples inside the allocator (rmutexLock under _malloc_r/_memalign_r), and the render
 *   worker and the presenter another 15-25 %: they allocate and free small blocks per draw (command
 *   copies, constant snapshots, shared_ptr control blocks), each time taking the same lock.
 *
 * What
 *   Freed blocks (chunks up to 64 KB; exact sizes to 2 KB, then 8 size classes per doubling) are kept in the freeing thread's own lists, one per newlib
 *   chunk size, and handed back by a later malloc of that chunk size: a hit is a few instructions,
 *   no lock. The render path allocates on one thread and frees on another, so a thread whose list is
 *   full passes half of it, as one batch, to a shared per-size depot, and a thread whose list is empty
 *   takes a whole batch from there: one short lock per batch instead of one per block.
 *
 *   Cached blocks stay "in use" as far as newlib knows, so its heap is never inconsistent: a cached
 *   block is a real chunk with a real header, which is why realloc, malloc_usable_size and calloc
 *   keep working on blocks handed out from the cache. The list of a freed block is its own chunk size
 *   read from its header, and malloc looks in the list of the chunk size newlib itself would give for
 *   the request (request2size), so a hit returns exactly what newlib would.
 *
 *   Bounds: per thread, up to 64 KB per size (at least 4 blocks) and 2 MB in total; the depot,
 *   32 MB in total. Past
 *   those, blocks go back to newlib. When a thread exits its lists go back to newlib.
 *
 * Linked with --wrap=_malloc_r,--wrap=_free_r,--wrap=_memalign_r. devkitA64's malloc() (and so
 * operator new) asks _memalign_r for 32-byte alignment for every request of 32 bytes or more, which
 * takes the lock and splits a padded chunk each time. So every list exists twice: blocks whose
 * address is 32-byte aligned, and the rest. memalign(<=32) takes only from the first kind; plain
 * _malloc_r (requests under 32 bytes) prefers the second and falls back to the first.
 */

#include <switch.h>

#include <pthread.h>
#include <reent.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include <string.h>

void* __real__malloc_r(struct _reent* r, size_t n);
void __real__free_r(struct _reent* r, void* p);
void* __real__memalign_r(struct _reent* r, size_t align, size_t n);
void* __real__realloc_r(struct _reent* r, void* p, size_t n);
void __malloc_lock(struct _reent* r);
void __malloc_unlock(struct _reent* r);

/* Set while a newlib function that reads chunk headers runs (memalign, realloc): the blocks it
 * gets from our _malloc_r must be real newlib chunks, never arena blocks. */
static __thread int t_in_real;

typedef Mutex ArenaMutex;
#define ArenaLock(m) mutexLock(m)
#define ArenaUnlock(m) mutexUnlock(m)
static void* ArenaBacking(size_t n) {
  t_in_real = 1;
  /* 64 KB alignment (not 1 MB): late segments must fit holes left in a fragmented heap. */
  void* p = __real__memalign_r(_REENT, (size_t)64 << 10, n);
  t_in_real = 0;
  return p;
}
/* First arena segment, reserved on the first big allocation (early in startup, heap untouched).
 * sd_logs19 peaked at 1.81 GB of big blocks in use and ~0.75 GB of small ones out of 3.08 GB. */
#define kArenaFirstSegBytes ((uintptr_t)1792 * 1024 * 1024)
#include "switch_big_arena.inc"

/* GTA IV: 64 KB+ blocks go to the big arena. The game's 65 KB deferred draw
 * buffers otherwise fail in a fragmented small heap while the arena is free. */
enum { kArenaMinPlain = 64 * 1024, kArenaMinAligned = 64 * 1024 };

enum {
  kGranule = 16,    /* MALLOC_ALIGNMENT on AArch64 */
  kMinChunk = 32,   /* sizeof(struct malloc_chunk) */
  kMaxChunk = 2048,          /* exact chunk sizes up to here, one list per 16 bytes */
  kSmallClasses = kMaxChunk / kGranule + 1,
  kOctaves = 5,              /* then 8 classes per doubling: 2 KB..64 KB */
  kLargeClasses = kOctaves * 8,
  kMaxLarge = kMaxChunk << kOctaves,
  kSizes = kSmallClasses + kLargeClasses,
  kBuckets = kSizes * 2, /* index = size class * 2 + (address 32-byte aligned) */
  kListBytes = 64 * 1024,
  kThreadBytes = 1024 * 1024, /* 48 threads: was 2 MB, up to ~100 MB held idle near OOM */
  kFlushEvery = 256,
};
#define kDepotBytes (24ll * 1024 * 1024)

typedef struct {
  void* head[kBuckets];
  uint16_t count[kBuckets];
  uint32_t bytes;
  int state; /* 0 = not registered yet, 1 = active, -1 = thread exiting: bypass */
  uint32_t hits, misses;
  int32_t bytes_delta;
} TCache;

/* A batch is a list linked through word 0; its head block also holds, in word 1, the next batch
 * and, in word 2, the number of blocks (a chunk of 32 bytes has 24 usable). */
typedef struct {
  Mutex lock;
  void* batches;
} Depot;

static __thread TCache t_cache;
static atomic_int g_ready;
static pthread_key_t g_key;
static int g_key_ok;
static Depot g_depot[kBuckets];
static atomic_llong g_depot_bytes;
static atomic_ullong g_hits, g_misses, g_depot_moves;
static atomic_llong g_bytes;

/* newlib request2size for SIZE_SZ 8, alignment 16, MINSIZE 32. */
static inline size_t ChunkFor(size_t n) {
  const size_t c = (n + 8 + 15) & ~(size_t)15;
  return c < kMinChunk ? kMinChunk : c;
}

static inline unsigned ListMax(size_t c) {
  unsigned m = (unsigned)(kListBytes / c);
  return m < 4 ? 4 : (m > 256 ? 256 : m);
}

/*
 * Size classes. Up to 2 KB every newlib chunk size is its own class. From 2 KB to 64 KB (the
 * render thread allocates two 4 KB constant snapshots per lit draw, and newlib's malloc spent whole
 * seconds per second searching its bins for them) there are 8 classes per doubling: a request is
 * rounded up to its class, so the chunk newlib gives back is exactly the class size and returns to
 * the same list when freed. Returns 0 when the size is not cached.
 */
static inline size_t LargeClassSize(unsigned k) { /* k = 0..kLargeClasses-1 */
  const unsigned o = k / 8, j = k % 8 + 1;
  return ((size_t)kMaxChunk << o) + (size_t)j * ((size_t)256 << o);
}

/* Smallest class >= chunk c (for malloc). */
static inline int CeilClass(size_t c, unsigned* cls, size_t* size) {
  if (c <= kMaxChunk) {
    *cls = (unsigned)(c / kGranule);
    *size = c;
    return 1;
  }
  if (c > kMaxLarge) return 0;
  for (unsigned o = 0; o < kOctaves; ++o) {
    const size_t top = (size_t)kMaxChunk << (o + 1);
    if (c <= top) {
      const size_t base = (size_t)kMaxChunk << o, step = (size_t)256 << o;
      const unsigned j = (unsigned)((c - base + step - 1) / step); /* 1..8 */
      *cls = kSmallClasses + o * 8 + (j - 1);
      *size = base + j * step;
      return 1;
    }
  }
  return 0;
}

/* Largest class <= chunk c (for free): every request of that class fits. */
static inline int FloorClass(size_t c, unsigned* cls, size_t* size) {
  if (c <= kMaxChunk) {
    if (c < kMinChunk || (c % kGranule) != 0) return 0;
    *cls = (unsigned)(c / kGranule);
    *size = c;
    return 1;
  }
  if (c < LargeClassSize(0)) return 0;
  /* Only chunks within one class step of a class. A bigger block (a 1 MB buffer, say) filed as
   * "64 KB" would hand out 64 KB and pin the rest: that leaked ~550 MB in one session. */
  if (c > (size_t)kMaxLarge + ((size_t)kMaxLarge >> 3)) return 0;
  unsigned k = kLargeClasses - 1;
  while (LargeClassSize(k) > c) --k;
  {
    const size_t step = (size_t)256 << (k / 8);
    if (c - LargeClassSize(k) >= step) return 0;
  }
  *cls = kSmallClasses + k;
  *size = LargeClassSize(k);
  return 1;
}

static inline void FlushStats(TCache* t) {
  if (t->hits) atomic_fetch_add_explicit(&g_hits, t->hits, memory_order_relaxed);
  if (t->misses) atomic_fetch_add_explicit(&g_misses, t->misses, memory_order_relaxed);
  if (t->bytes_delta) atomic_fetch_add_explicit(&g_bytes, t->bytes_delta, memory_order_relaxed);
  t->hits = t->misses = 0;
  t->bytes_delta = 0;
}

/* Back to newlib, under one acquisition of its lock (it is recursive): one handoff per batch, not
 * one per block. */
static void FreeList(void* p) {
  if (!p) return;
  struct _reent* r = _REENT;
  __malloc_lock(r);
  while (p) {
    void* next = *(void**)p;
    __real__free_r(r, p);
    p = next;
  }
  __malloc_unlock(r);
}

static inline size_t ClassSizeOfBucket(unsigned b) {
  const unsigned cls = b / 2;
  return cls < kSmallClasses ? (size_t)cls * kGranule : LargeClassSize(cls - kSmallClasses);
}

/*
 * The depot is full: free whole batches of other sizes, round robin, until `need` fits. Without
 * this the depot filled up with sizes nobody asked for again, and from then on every spill went
 * block by block to newlib's lock while the allocating thread missed (the city profile: the
 * render worker 38 of 71 snapshots in that lock, the title thread 55 of 71).
 */
static atomic_uint g_evict_cursor;
static void DepotEvict(long long need, unsigned keep) {
  for (unsigned tries = 0; tries < kBuckets &&
       atomic_load_explicit(&g_depot_bytes, memory_order_relaxed) + need > kDepotBytes; ++tries) {
    const unsigned b = atomic_fetch_add_explicit(&g_evict_cursor, 1, memory_order_relaxed) % kBuckets;
    if (b == keep) continue;
    Depot* d = &g_depot[b];
    if (!__atomic_load_n(&d->batches, __ATOMIC_RELAXED)) continue;
    mutexLock(&d->lock);
    void* batch = d->batches;
    if (batch) d->batches = ((void**)batch)[1];
    mutexUnlock(&d->lock);
    if (!batch) continue;
    const unsigned n = (unsigned)((uintptr_t*)batch)[2];
    atomic_fetch_sub_explicit(&g_depot_bytes, (long long)(n * ClassSizeOfBucket(b)),
                              memory_order_relaxed);
    FreeList(batch);
  }
}

/* Moves `take` blocks from the head of the thread's list b to the depot (or back to newlib). */
static void SpillHalf(TCache* t, unsigned b, size_t c, unsigned take) {
  void* first = t->head[b];
  void* last = first;
  for (unsigned i = 1; i < take; ++i) last = *(void**)last;
  t->head[b] = *(void**)last;
  *(void**)last = 0;
  t->count[b] = (uint16_t)(t->count[b] - take);
  t->bytes -= (uint32_t)(take * c);
  t->bytes_delta -= (int32_t)(take * c);

  const long long add = (long long)(take * c);
  if (atomic_load_explicit(&g_depot_bytes, memory_order_relaxed) + add > kDepotBytes) {
    DepotEvict(add, b);
  }
  if (atomic_fetch_add_explicit(&g_depot_bytes, add, memory_order_relaxed) + add <= kDepotBytes) {
    ((void**)first)[1] = 0;
    ((uintptr_t*)first)[2] = take;
    Depot* d = &g_depot[b];
    mutexLock(&d->lock);
    ((void**)first)[1] = d->batches;
    d->batches = first;
    mutexUnlock(&d->lock);
    atomic_fetch_add_explicit(&g_depot_moves, 1, memory_order_relaxed);
  } else {
    atomic_fetch_sub_explicit(&g_depot_bytes, add, memory_order_relaxed);
    FreeList(first);
  }
}

/* Takes one batch of list b from the depot into the (empty) thread list. */
static int Refill(TCache* t, unsigned b, size_t c) {
  Depot* d = &g_depot[b];
  if (!__atomic_load_n(&d->batches, __ATOMIC_RELAXED)) return 0;
  mutexLock(&d->lock);
  void* batch = d->batches;
  if (batch) d->batches = ((void**)batch)[1];
  mutexUnlock(&d->lock);
  if (!batch) return 0;
  const unsigned n = (unsigned)((uintptr_t*)batch)[2];
  atomic_fetch_sub_explicit(&g_depot_bytes, (long long)(n * c), memory_order_relaxed);
  t->head[b] = batch;
  t->count[b] = (uint16_t)n;
  t->bytes += (uint32_t)(n * c);
  t->bytes_delta += (int32_t)(n * c);
  atomic_fetch_add_explicit(&g_depot_moves, 1, memory_order_relaxed);
  return 1;
}

static void ThreadExit(void* arg) {
  TCache* t = (TCache*)arg;
  if (!t) return;
  t->state = -1;
  for (int b = 0; b < kBuckets; ++b) {
    FreeList(t->head[b]);
    t->head[b] = 0;
    t->count[b] = 0;
  }
  t->bytes_delta -= (int32_t)t->bytes;
  t->bytes = 0;
  FlushStats(t);
}

__attribute__((constructor(101))) static void TCacheInit(void) {
  for (int b = 0; b < kBuckets; ++b) mutexInit(&g_depot[b].lock);
  mutexInit(&g_arena_lock);
  /* Without a key the cache still works; an exiting thread just keeps its (bounded) lists. */
  g_key_ok = pthread_key_create(&g_key, ThreadExit) == 0;
  atomic_store_explicit(&g_ready, 1, memory_order_release);
}

static inline void* Pop(TCache* t, unsigned b, size_t c) {
  void* p = t->head[b];
  if (!p) {
    if (!Refill(t, b, c)) return 0;
    p = t->head[b];
  }
  t->head[b] = *(void**)p;
  t->count[b]--;
  t->bytes -= (uint32_t)c;
  t->bytes_delta -= (int32_t)c;
  return p;
}

/* Never arena blocks from here: newlib's own memalign/realloc/calloc call _malloc_r and treat the
 * result as a chunk. Big requests reach the arena through _memalign_r, which devkitA64's malloc()
 * (and so operator new) uses for everything of 32 bytes or more. */
void* __wrap__malloc_r(struct _reent* r, size_t n) {
  if (n <= (size_t)kMaxLarge - 23 && atomic_load_explicit(&g_ready, memory_order_relaxed)) {
    TCache* t = &t_cache;
    unsigned cls;
    size_t c;
    if (t->state >= 0 && CeilClass(ChunkFor(n), &cls, &c)) {
      const unsigned b = cls * 2;
      void* p = Pop(t, b, c);
      if (!p) p = Pop(t, b + 1, c);
      if (p) {
        if (++t->hits >= kFlushEvery) FlushStats(t);
        return p;
      }
      if (++t->misses >= kFlushEvery) FlushStats(t);
      /* Ask newlib for the whole class, so the block comes back to this list. */
      return __real__malloc_r(r, c - 8);
    }
  }
  return __real__malloc_r(r, n);
}

void* __wrap__memalign_r(struct _reent* r, size_t align, size_t n) {
  if (!t_in_real && atomic_load_explicit(&g_ready, memory_order_relaxed) &&
      (n >= kArenaMinPlain || (align >= kArenaPage && n >= kArenaMinAligned))) {
    void* p = ArenaAlloc(n, align);
    if (p) return p;
  }
  if (align <= 32 && n <= (size_t)kMaxLarge - 23 &&
      atomic_load_explicit(&g_ready, memory_order_relaxed)) {
    TCache* t = &t_cache;
    unsigned cls;
    size_t c;
    if (t->state >= 0 && CeilClass(ChunkFor(n), &cls, &c)) {
      const unsigned b = cls * 2 + 1;
      void* p = Pop(t, b, c);
      if (!p && align <= kGranule) p = Pop(t, b - 1, c);
      if (p) {
        if (++t->hits >= kFlushEvery) FlushStats(t);
        return p;
      }
      if (++t->misses >= kFlushEvery) FlushStats(t);
      n = c - 8;
    }
  }
  if (align <= kGranule) return __real__malloc_r(r, n);
  t_in_real = 1;
  void* q = __real__memalign_r(r, align, n);
  t_in_real = 0;
  return q;
}

void __wrap__free_r(struct _reent* r, void* p) {
  if (p && ArenaOwns(p) && ArenaFree(p)) return;
  if (p && atomic_load_explicit(&g_ready, memory_order_relaxed)) {
    const size_t header = ((const size_t*)p)[-1];
    const size_t chunk = header & ~(size_t)7;
    unsigned cls;
    size_t c;
    /* bit 1 = IS_MMAPPED (never on Switch, but such a chunk must not be cached). */
    if (!(header & 2) && FloorClass(chunk, &cls, &c)) {
      TCache* t = &t_cache;
      if (t->state >= 0) {
        const unsigned b = cls * 2 + (((uintptr_t)p & 31) == 0);
        if (t->state == 0) {
          t->state = 1; /* before setspecific: it may allocate */
          if (g_key_ok) pthread_setspecific(g_key, t);
        }
        const unsigned max = ListMax(c);
        if (t->count[b] >= max) {
          SpillHalf(t, b, c, max / 2);
        } else if (t->bytes + c > kThreadBytes && t->count[b] >= 2) {
          SpillHalf(t, b, c, t->count[b] / 2);
        }
        if (t->bytes + c <= kThreadBytes) {
          *(void**)p = t->head[b];
          t->head[b] = p;
          t->count[b]++;
          t->bytes += (uint32_t)c;
          t->bytes_delta += (int32_t)c;
          return;
        }
      }
    }
  }
  __real__free_r(r, p);
}

/* calloc: newlib's reads the chunk header of what malloc returned to know how much to clear, which
 * an arena block does not have. */
void* __wrap__calloc_r(struct _reent* r, size_t n, size_t m) {
  if (m && n > (size_t)-1 / m) {
    r->_errno = 12; /* ENOMEM */
    return 0;
  }
  const size_t total = n * m;
  void* p = __wrap__malloc_r(r, total);
  if (p) memset(p, 0, total);
  return p;
}

static size_t UsableSize(void* p) {
  if (ArenaOwns(p)) return ArenaSize(p);
  return (((const size_t*)p)[-1] & ~(size_t)7) - 8;
}

/* realloc: arena blocks are moved by hand; the rest is newlib's. */
void* __wrap__realloc_r(struct _reent* r, void* p, size_t n) {
  if (!p) return __wrap__memalign_r(r, 32, n);
  if (ArenaOwns(p)) {
    if (n == 0) {
      __wrap__free_r(r, p);
      return 0;
    }
    const size_t old = UsableSize(p);
    if (n <= old && n >= old / 2) return p;
    void* q = __wrap__memalign_r(r, 32, n);
    if (!q) return 0;
    memcpy(q, p, old < n ? old : n);
    __wrap__free_r(r, p);
    return q;
  }
  t_in_real = 1;
  void* q = __real__realloc_r(r, p, n);
  t_in_real = 0;
  return q;
}

/* Arena: bytes in use and bytes reserved from newlib. */
void RexSwitchArenaStats(uint64_t out[2]) {
  out[0] = atomic_load_explicit(&g_arena_used, memory_order_relaxed);
  out[1] = atomic_load_explicit(&g_arena_reserved, memory_order_relaxed);
}

/* For the profile report: hits, misses and depot moves since the last call, bytes held in caches. */
void RexSwitchTcacheStats(uint64_t out[4]) {
  out[0] = atomic_exchange_explicit(&g_hits, 0, memory_order_relaxed);
  out[1] = atomic_exchange_explicit(&g_misses, 0, memory_order_relaxed);
  const long long bytes = atomic_load_explicit(&g_bytes, memory_order_relaxed) +
                          atomic_load_explicit(&g_depot_bytes, memory_order_relaxed);
  out[2] = bytes > 0 ? (uint64_t)bytes : 0;
  out[3] = atomic_exchange_explicit(&g_depot_moves, 0, memory_order_relaxed);
}
