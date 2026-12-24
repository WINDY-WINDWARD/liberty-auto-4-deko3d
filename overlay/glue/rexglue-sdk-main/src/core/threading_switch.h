/*
 * POSIX compatibility layer for threads on Horizon.
 *
 * Why a layer and not a separate version
 *
 * threading_posix.cpp is 1,546 lines and newlib has real pthreads, so most of it
 * works as is. Only four things are missing, and forking the whole file for that
 * would doom the port to diverge from the SDK on every update. This fills the
 * gaps and leaves the original almost untouched.
 *
 * What newlib lacks, and what fills it
 *
 *   cpu_set_t and CPU_*          own bit structure
 *   pthread_[gs]etaffinity_np    svcGetThreadCoreMask / svcSetThreadCoreMask
 *   pthread_[gs]etschedparam     svcGetThreadPriority / svcSetThreadPriority
 *   PTHREAD_MUTEX_ROBUST         Horizon has no robust mutexes: no effect
 *   SA_RESTART                   does not exist; defined as 0
 *
 * What cannot be filled
 *
 * Horizon does not deliver signals. The SDK's thread suspension works through
 * signals (SIGRTMIN+n or SIGUSR1/2), and that cannot work here however much
 * shimming is added. It is replaced by svcSetThreadActivity, the real
 * mechanism. See threading_switch.cpp.
 *
 * The thread registry, and why it is needed
 *
 * libnx exposes no public way to get the Horizon Handle from another thread's
 * pthread_t; only threadGetCurHandle() for the calling thread. Since the SDK
 * changes the priority and affinity of other threads, a registry of our own is
 * kept, which each thread fills in when it starts.
 */
#pragma once

#if defined(__SWITCH__)

/*
 * Careful: <switch.h> is deliberately not included here.
 *
 * libnx pollutes the global namespace with Thread, Timer, Event, Mutex,
 * Handle, Result... and the SDK has rex::thread::Thread, ::Timer, ::Event,
 * ::Mutant. Including switch.h in a header that ends up inside
 * threading_posix.cpp causes an avalanche of incomprehensible errors.
 * This shim's .cpp does include it, but privately.
 */
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The Horizon thread handle, without pulling in switch.h. */
typedef uint32_t RexSwitchHandle;
#define REX_SWITCH_INVALID_HANDLE ((RexSwitchHandle)0)

/* --- conjuntos de CPU -------------------------------------------------- */

/*
 * The Switch has 4 cores; core 3 is reserved by the system except in title
 * takeover. 64 bits are more than enough and keep the shape of the Linux API.
 */
#define CPU_SETSIZE 64

typedef struct {
    uint64_t bits;
} cpu_set_t;

static inline void CPU_ZERO(cpu_set_t* s) { s->bits = 0; }
static inline void CPU_SET(int cpu, cpu_set_t* s) {
    if (cpu >= 0 && cpu < CPU_SETSIZE) s->bits |= (uint64_t)1 << cpu;
}
static inline void CPU_CLR(int cpu, cpu_set_t* s) {
    if (cpu >= 0 && cpu < CPU_SETSIZE) s->bits &= ~((uint64_t)1 << cpu);
}
static inline int CPU_ISSET(int cpu, const cpu_set_t* s) {
    return (cpu >= 0 && cpu < CPU_SETSIZE) && ((s->bits >> cpu) & 1);
}
static inline int CPU_COUNT(const cpu_set_t* s) {
    return __builtin_popcountll(s->bits);
}

/* --- what newlib does not define --------------------------------------- */

#ifndef SA_RESTART
#define SA_RESTART 0
#endif

/*
 * Horizon has no robust mutexes. The calls are accepted and do nothing,
 * because the SDK uses them as a safeguard, not as a requirement.
 */
#ifndef PTHREAD_MUTEX_STALLED
#define PTHREAD_MUTEX_STALLED 0
#endif
#ifndef PTHREAD_MUTEX_ROBUST
#define PTHREAD_MUTEX_ROBUST 1
#endif

int pthread_mutexattr_setrobust(pthread_mutexattr_t* attr, int robustness);
int pthread_mutexattr_getrobust(const pthread_mutexattr_t* attr, int* robustness);
int pthread_attr_setschedpolicy(pthread_attr_t* attr, int policy);
/*
 * Without robust mutexes there is no EOWNERDEAD, so this is never actually
 * called. It exists so that the recovery path compiles.
 */
int pthread_mutex_consistent(pthread_mutex_t* mutex);

/* --- affinity and priority, on top of the system calls ----------------- */

int pthread_getaffinity_np(pthread_t thread, size_t size, cpu_set_t* set);
int pthread_setaffinity_np(pthread_t thread, size_t size, const cpu_set_t* set);
int pthread_getschedparam(pthread_t thread, int* policy, struct sched_param* param);
int pthread_setschedparam(pthread_t thread, int policy, const struct sched_param* param);

/* --- thread registry -------------------------------------------------- */

/* Registers the current thread. Called right on entry to the thread body. */
void RexSwitchRegisterCurrentThread(void);
/* Removes it. Called on exit. */
void RexSwitchUnregisterCurrentThread(void);
/* Horizon handle of another pthread, or REX_SWITCH_INVALID_HANDLE. */
RexSwitchHandle RexSwitchHandleFor(pthread_t thread);

/* --- suspension, which on Horizon does not use signals ----------------- */

int RexSwitchPauseThread(pthread_t thread);
int RexSwitchResumeThread(pthread_t thread);

/*
 * --- the priority scheme -------------------------------------------------
 *
 * HOS only time-slices threads at the preemption priority (0x3B); the other
 * priorities are cooperative. Recompiled code busy-waits constantly, so guest
 * threads have to run at 0x3B, and host service threads above them (lower
 * number) so they can preempt them.
 *
 * Without this, audio dropouts and stutter are guaranteed. It is the split used
 * by MarathonRecomp-NX, a finished Horizon port.
 */
#define REX_SWITCH_PRIO_AUDIO   0x2B  /* audio and decoder: the most urgent */
#define REX_SWITCH_PRIO_PRESENT 0x2C  /* presentation: must win over the spinners */
#define REX_SWITCH_PRIO_GUEST   0x3B  /* guest threads and heavy compute: the only band
                                       * with time slicing */

/* Unique id of the current thread. Horizon has no gettid(). */
uint32_t RexSwitchCurrentThreadId(void);

/* Changes the priority of the current thread. */
void RexSwitchSetCurrentThreadPriority(int priority);
/* Same, but reports whether the kernel really accepted it. Use it when that must be checked. */
bool RexSwitchSetCurrentThreadPriorityOk(int priority);

/*
 * Preferred core of the current thread, without touching its mask (not an exclusive affinity: the
 * kernel can keep moving it). -1 goes back to the process default core. Returns whether the kernel
 * accepted it. See the long comment in the .cpp.
 */
bool RexSwitchSetCurrentThreadCore(int core);

/*
 * The real pin: besides preferring that core, it forbids the others. More dangerous than
 * RexSwitchSetCurrentThreadCore (if that core saturates, the thread does not run). Returns whether
 * it was accepted.
 */
bool RexSwitchPinCurrentThreadToCore(int core);

/*
 * Pins the calling thread to `core` alone, checking the PROCESS core mask (InfoType_CoreMask), not
 * the thread's own mask, which libnx creates without core 3 even when the process may use it.
 * Core 3 is only in the process mask when hbloader runs with an exheader that allows it (an
 * Atmosphere override, atmosphere/contents/0100B00B51230000/exefs/main.npdm, max_core 3).
 * Returns 1 if pinned, 0 if the kernel refused, -1 if the core is not in the process mask.
 */
int RexSwitchPinCurrentThreadToProcessCore(int core, int strict, int priority);

/*
 * Takes `core` out of the calling thread's core mask, keeping the rest (used to keep the
 * title's render thread off core 3, where the XAudio2 thread runs at the same priority).
 * Returns whether the kernel accepted it; nothing changes if `core` is the only one left.
 */
bool RexSwitchExcludeCurrentThreadFromCore(int core);

/*
 * A guest thread raised above the time-sliced band (gta4_native_producer_thread_priority).
 * Guest code spins, and at a priority other than 0x3B a plain yield only hands the core to
 * threads of the same priority: a lock owner at 0x3B on the same core would never run. Its
 * yields (MaybeYield) become short real sleeps instead.
 */
void RexSwitchMarkRaisedGuestThread(void);
int RexSwitchIsRaisedGuestThread(void);
/* svcSleepThread: a real sleep of `ns` nanoseconds. */
void RexSwitchSleepNs(long long ns);

/* The process core mask (InfoType_CoreMask), or 0 if it cannot be read. */
unsigned long long RexSwitchProcessCoreMask(void);

/* Which core the calling thread is running on right now. It can only be asked about oneself. */
int RexSwitchCurrentCore(void);

/*
 * Kernel address arbitration (a futex): sleep while *word < below, until
 * signalled or timeout_ns passes (negative = no timeout). Returns 1 on
 * timeout, 0 otherwise (woken, or the value already was not below).
 * Waking takes no lock, unlike a condition variable, whose waiter is handed
 * the mutex by the kernel at wake-up and holds it until it next runs.
 */
int RexSwitchWaitOnAddress(int32_t* word, int32_t below, int64_t timeout_ns);
/* Wakes up to count threads waiting on word (count <= 0: all of them). */
void RexSwitchWakeAddress(int32_t* word, int32_t count);

#ifdef __cplusplus
}
#endif

#endif  /* __SWITCH__ */
