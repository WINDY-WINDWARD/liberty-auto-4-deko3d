/*
 * Arena for big blocks (Switch), included by switch_malloc_cache.c.
 *
 * Why
 *   After ten minutes in the city the game died with std::bad_alloc while newlib reported 850 MB
 *   free: the heap was exhausted (sbrk at its end) and the free space was in pieces. GPU memory
 *   (NVK buffers and images, page-aligned and from 64 KB to many MB), thread stacks and big
 *   payload vectors were interleaved with millions of small blocks, so a few MB in one piece could
 *   not be found. Big blocks now live apart, in 64 MB segments taken from newlib once and kept:
 *   free extents there coalesce exactly, and small-block churn never sits between them.
 *
 * Routed here: memalign with alignment >= 4 KB of 64 KB or more, and any request of 256 KB or more.
 * Pages are 4 KB. First fit over a sorted extent list; sizes in a small hash keyed by address.
 */

enum {
  kArenaPage = 4096,
  kArenaSegBytes = 64 * 1024 * 1024,
  kArenaMinSegBytes = 4 * 1024 * 1024,
  kArenaMaxSegs = 160,
  kArenaMaxExt = 8192,
  kArenaHash = 1 << 16,
};

typedef struct {
  uintptr_t start, len;
} ArenaExt;

typedef struct {
  uintptr_t p;   /* 0 = empty, 1 = deleted */
  uintptr_t len;
} ArenaSlot;

static ArenaMutex g_arena_lock;
static uintptr_t g_seg_lo[kArenaMaxSegs], g_seg_hi[kArenaMaxSegs];
static int g_nseg;
static uintptr_t g_arena_lo = UINTPTR_MAX, g_arena_hi = 0;
static ArenaExt g_ext[kArenaMaxExt];
static int g_next;
static ArenaSlot g_tab[kArenaHash];
static atomic_ullong g_arena_used, g_arena_reserved;

/* GTA IV has a 2.6 GB process heap, not the 3.08 GB sd_logs19 heap. Reserve
 * 1.25 GB for big blocks so the small-block heap keeps enough contiguous
 * room, and route 64 KB+ blocks to the arena so an exhausted small heap
 * cannot fail them while hundreds of MB stay free in the arena. */
#define GTA4_ARENA_FIRST_SEG_BYTES ((uintptr_t)1280 * 1024 * 1024)

static inline uintptr_t RoundUp(uintptr_t v, uintptr_t a) { return (v + a - 1) & ~(a - 1); }

static inline unsigned HashOf(uintptr_t p) {
  return (unsigned)(((p >> 12) * 0x9E3779B97F4A7C15ull) >> 48) & (kArenaHash - 1);
}

static int TabInsert(uintptr_t p, uintptr_t len) {
  unsigned h = HashOf(p);
  for (unsigned i = 0; i < kArenaHash; ++i, h = (h + 1) & (kArenaHash - 1)) {
    if (g_tab[h].p <= 1) {
      g_tab[h].p = p;
      g_tab[h].len = len;
      return 1;
    }
  }
  return 0;
}

static uintptr_t TabFind(uintptr_t p, int remove) {
  unsigned h = HashOf(p);
  for (unsigned i = 0; i < kArenaHash; ++i, h = (h + 1) & (kArenaHash - 1)) {
    if (g_tab[h].p == 0) return 0;
    if (g_tab[h].p == p) {
      const uintptr_t len = g_tab[h].len;
      if (remove) g_tab[h].p = 1;
      return len;
    }
  }
  return 0;
}

static inline int ArenaOwns(const void* q) {
  const uintptr_t p = (uintptr_t)q;
  if (p < g_arena_lo || p >= g_arena_hi) return 0;
  for (int i = 0; i < g_nseg; ++i) {
    if (p >= g_seg_lo[i] && p < g_seg_hi[i]) return 1;
  }
  return 0;
}

static void ExtRemoveAt(int i) {
  for (int j = i; j + 1 < g_next; ++j) g_ext[j] = g_ext[j + 1];
  --g_next;
}

static int ExtInsertAt(int i, uintptr_t start, uintptr_t len) {
  if (g_next >= kArenaMaxExt) return 0;
  for (int j = g_next; j > i; --j) g_ext[j] = g_ext[j - 1];
  g_ext[i].start = start;
  g_ext[i].len = len;
  ++g_next;
  return 1;
}

/* Adds a free extent, merging with its neighbours. Returns 0 only if the list is full. */
static int ExtFree(uintptr_t start, uintptr_t len) {
  int lo = 0, hi = g_next;
  while (lo < hi) {
    const int mid = (lo + hi) / 2;
    if (g_ext[mid].start < start) lo = mid + 1; else hi = mid;
  }
  const int pos = lo; /* first extent after start */
  const int merge_prev = pos > 0 && g_ext[pos - 1].start + g_ext[pos - 1].len == start;
  const int merge_next = pos < g_next && start + len == g_ext[pos].start;
  if (merge_prev && merge_next) {
    g_ext[pos - 1].len += len + g_ext[pos].len;
    ExtRemoveAt(pos);
    return 1;
  }
  if (merge_prev) {
    g_ext[pos - 1].len += len;
    return 1;
  }
  if (merge_next) {
    g_ext[pos].start = start;
    g_ext[pos].len += len;
    return 1;
  }
  return ExtInsertAt(pos, start, len);
}

static uintptr_t ExtFit(uintptr_t n, uintptr_t align) {
  for (int i = 0; i < g_next; ++i) {
    const uintptr_t s = g_ext[i].start, e = s + g_ext[i].len;
    const uintptr_t a = RoundUp(s, align);
    if (a + n > e) continue;
    const uintptr_t prefix = a - s, suffix = e - (a + n);
    if (prefix && suffix) {
      if (g_next >= kArenaMaxExt) continue;
      g_ext[i].len = prefix;
      ExtInsertAt(i + 1, a + n, suffix);
    } else if (prefix) {
      g_ext[i].len = prefix;
    } else if (suffix) {
      g_ext[i].start = a + n;
      g_ext[i].len = suffix;
    } else {
      ExtRemoveAt(i);
    }
    return a;
  }
  return 0;
}

static void* ArenaAlloc(size_t want, size_t align) {
  if (want == 0 || want > ((size_t)1 << 31)) return 0;
  const uintptr_t n = RoundUp(want, kArenaPage);
  if (align < kArenaPage) align = kArenaPage;
  if (align & (align - 1)) return 0;
  ArenaLock(&g_arena_lock);
  uintptr_t a = ExtFit(n, align);
  if (!a && g_nseg < kArenaMaxSegs) {
    /* The first segment is one big piece taken while the heap is still untouched: in sd_logs19
     * the game died after 24 minutes with 500-700 MB free inside newlib, all of it in holes left
     * between 64 MB segments and small blocks, so the arena could not grow. Later segments are
     * 64 MB, or whatever smaller hole still fits the request (down to 4 MB). */
    const uintptr_t need = RoundUp(n + align, 64 << 10);
    uintptr_t seg = need > kArenaSegBytes ? need : kArenaSegBytes;
    if (g_nseg == 0 && seg < GTA4_ARENA_FIRST_SEG_BYTES) seg = GTA4_ARENA_FIRST_SEG_BYTES;
    void* base = ArenaBacking(seg);
    while (!base && seg > need && seg > kArenaMinSegBytes) {
      seg /= 2;
      if (seg < need) seg = need;
      base = ArenaBacking(seg);
    }
    if (base) {
      const uintptr_t b = (uintptr_t)base;
      g_seg_lo[g_nseg] = b;
      g_seg_hi[g_nseg] = b + seg;
      ++g_nseg;
      if (b < g_arena_lo) g_arena_lo = b;
      if (b + seg > g_arena_hi) g_arena_hi = b + seg;
      atomic_fetch_add_explicit(&g_arena_reserved, seg, memory_order_relaxed);
      if (ExtFree(b, seg)) a = ExtFit(n, align);
    }
  }
  if (a && !TabInsert(a, n)) {
    ExtFree(a, n);
    a = 0;
  }
  ArenaUnlock(&g_arena_lock);
  if (a) atomic_fetch_add_explicit(&g_arena_used, n, memory_order_relaxed);
  return (void*)a;
}

static size_t ArenaSize(const void* p) {
  ArenaLock(&g_arena_lock);
  const uintptr_t n = TabFind((uintptr_t)p, 0);
  ArenaUnlock(&g_arena_lock);
  return n;
}

static int ArenaFree(void* p) {
  ArenaLock(&g_arena_lock);
  const uintptr_t n = TabFind((uintptr_t)p, 1);
  if (n) ExtFree((uintptr_t)p, n); /* a full list leaks this extent; never seen in practice */
  ArenaUnlock(&g_arena_lock);
  if (n) atomic_fetch_sub_explicit(&g_arena_used, n, memory_order_relaxed);
  return n != 0;
}
