// (ps5) PS5 implementation of platform.h, time, locks and condition variables: linux_sync.c with the futex as FreeBSD's
// _umtx_op and no timer slack setting.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/types.h>
#include <sys/umtx.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform.h"
#include "ps5_int.h"

// ---- time
// (Port World) P3: PW_PS5_TSC (default 0 while A/B testing; 1: anchored TSC; "ab": TSC in B blocks).
// On the PS5 console, clock_gettime(CLOCK_MONOTONIC) costs ~20.3 us per call while sceKernelReadTsc() costs ~11.8 ns
// (PS5_Vulkan/docs/HARDWARE_FINDINGS.md:3262). Anchored to CLOCK_MONOTONIC at boot so plat_sleep_ns's
// clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, ...) stays in the exact same epoch.
static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

#ifdef __PROSPERO__
uint64_t sceKernelReadTsc(void);
uint64_t sceKernelGetTscFrequency(void);
int sceKernelUsleep(unsigned microseconds);
int rt_knob(const char *name, const char *def);
int rt_ab(void);

static int g_tsc_mode;          // 0: clock_gettime, 1: TSC, 2: A/B (B = TSC)
static uint64_t g_tsc_base;
static uint64_t g_ns_base;
static PlatScale g_tsc_scale;

void ps5_tsc_configure(void) {
    int mode = rt_knob("PS5_TSC", "0");
    if (!mode) {
        rt_logf("ps5: clock clock_gettime (PW_PS5_TSC=0)\n");
        return;
    }
    uint64_t hz = sceKernelGetTscFrequency();
    if (!hz) {
        rt_logf("ps5: PW_PS5_TSC requested but sceKernelGetTscFrequency returned 0; keeping clock_gettime\n");
        return;
    }
    uint64_t best_span = UINT64_MAX, bt0 = 0, bns = 0;
    for (int i = 0; i < 3; i++) {
        uint64_t t0 = sceKernelReadTsc();
        uint64_t ns = mono_ns();
        uint64_t t1 = sceKernelReadTsc();
        if (t1 >= t0 && t1 - t0 < best_span) {
            best_span = t1 - t0;
            bt0 = t0 + best_span / 2;
            bns = ns;
        }
    }
    PlatScale sc = plat_scale(1000000000ull, hz);
    // 5 ms sanity check against CLOCK_MONOTONIC before enabling
    sceKernelUsleep(5000);
    uint64_t m1 = mono_ns();
    uint64_t tc1 = sceKernelReadTsc();
    uint64_t dm = m1 > bns ? m1 - bns : 0;
    uint64_t dt = tc1 > bt0 ? plat_scaled(sc, tc1 - bt0) : 0;
    uint64_t diff = dm > dt ? dm - dt : dt - dm;
    if (!dm || diff * 10 > dm) {
        rt_logf("ps5: PW_PS5_TSC sanity check failed (mono %.3f ms vs tsc %.3f ms at %.3f MHz); keeping clock_gettime\n",
                dm / 1e6, dt / 1e6, hz / 1e6);
        return;
    }
    g_tsc_base = bt0;
    g_ns_base = bns;
    g_tsc_scale = sc;
    __atomic_store_n(&g_tsc_mode, mode, __ATOMIC_RELEASE);
    rt_logf("ps5: clock %s (PW_PS5_TSC, TSC %.3f MHz, sanity mono %.3f ms vs tsc %.3f ms)\n",
            mode == 2 ? "A/B (B=TSC)" : "TSC", hz / 1e6, dm / 1e6, dt / 1e6);
}
#endif

uint64_t plat_now_ns(void) {
#ifdef __PROSPERO__
    int m = __atomic_load_n(&g_tsc_mode, __ATOMIC_ACQUIRE);
    if (m == 1) {
        uint64_t t = sceKernelReadTsc();
        uint64_t d = t > g_tsc_base ? t - g_tsc_base : 0;
        return g_ns_base + plat_scaled(g_tsc_scale, d);
    }
    if (m == 2) {
        static _Thread_local int in_ab;
        if (!in_ab) {
            in_ab = 1;
            int b = rt_ab();
            in_ab = 0;
            if (b) {
                uint64_t t = sceKernelReadTsc();
                uint64_t d = t > g_tsc_base ? t - g_tsc_base : 0;
                return g_ns_base + plat_scaled(g_tsc_scale, d);
            }
        }
    }
#endif
    return mono_ns();
}

uint64_t plat_counter(void) { return plat_now_ns(); }
uint64_t plat_counter_hz(void) { return 1000000000u; }

// The timer slack (50 us by default) is how late the kernel may wake a sleeping thread to batch wakeups. New threads
// inherit it from the thread that creates them.
void plat_timer_1ms(void) {}   // (ps5) no timer slack to set on the console

// clock_nanosleep wakes within the timer slack (50 us by default) of its deadline; the last PLAT_SPIN_NS are spent
// yielding so the deadline is met closely, as on Windows.
#define PLAT_SPIN_NS 100000u

void ps5_thr_note(void);   // ps5.c
void plat_sleep_ns(uint64_t ns) {
    ps5_thr_note();
    uint64_t end = plat_now_ns() + ns;
    if (ns > PLAT_SPIN_NS) {
        uint64_t at = end - PLAT_SPIN_NS;
        struct timespec ts = {(time_t)(at / 1000000000u), (long)(at % 1000000000u)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    }
    while (plat_now_ns() < end) sched_yield();
}

void plat_wait_ns(uint64_t ns) {
    ps5_thr_note();
    struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

void plat_sleep_ms(uint32_t ms) {
    ps5_thr_note();
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

// ---- locks: a reader-writer lock in one 32-bit word, zero when free.
// bit 31: a writer holds it; bit 30: some thread sleeps on the word; bits 0-29: readers holding it.
// A thread that cannot take the lock sets the sleeper bit and waits on the futex; every release that finds the bit
// clears it and wakes all sleepers, which retry (and set it again if they still cannot get in). Readers do not enter
// while the sleeper bit is set, so a waiting writer is not starved by a stream of readers.

#define LK_W 0x80000000u
#define LK_S 0x40000000u
#define LK_R 0x3fffffffu
#define LK_SPINS 64

// (ps5) Linux's futex calls on FreeBSD's _umtx_op: a wait on a 32-bit word (a relative timeout goes in uaddr2 with its
// size in uaddr; ETIMEDOUT as on Linux) and a wake of up to val sleepers.
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
static long futex(volatile uint32_t *w, int op, uint32_t val, const struct timespec *ts) {
    if (op == FUTEX_WAKE) return _umtx_op((void *)w, UMTX_OP_WAKE_PRIVATE, val, NULL, NULL);
    ps5_thr_note();
    struct timespec t = ts ? *ts : (struct timespec){0};
    return _umtx_op((void *)w, UMTX_OP_WAIT_UINT_PRIVATE, val, ts ? (void *)(uintptr_t)sizeof t : NULL, ts ? &t : NULL);
}

static inline volatile uint32_t *lk(PlatMutex *m) { return (volatile uint32_t *)&m->p; }

// Sets the sleeper bit on s and sleeps while the word still equals the result.
static void lk_sleep(volatile uint32_t *w, uint32_t s) {
    if (!(s & LK_S) && !__atomic_compare_exchange_n(w, &s, s | LK_S, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    futex(w, FUTEX_WAIT, s | LK_S, NULL);
}

static void lk_wake(volatile uint32_t *w) {
    __atomic_fetch_and(w, ~LK_S, __ATOMIC_RELAXED);
    futex(w, FUTEX_WAKE, INT_MAX, NULL);
}

void plat_mutex_init(PlatMutex *m) { m->p = 0; }

int plat_mutex_trylock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_R)))
        if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

// PW_LOCK_PROF=1: time from finding a lock taken to getting it, per lock, for plat_lock_report (which locks the
// replay waits on: its recording spent 25-30 % of its wall time off the CPU, rt-k0/rt-k1). Off: one load per contention.
// Also how long a holder kept a lock that some thread slept waiting for, per the holder's caller: the waits name who
// waited, not which section to shorten (shadow_lock's ~1 ms waits at the fence, aq-on2, 06/11/2026).
#define LP_N 512
typedef struct { volatile uintptr_t a, ra, lk; volatile int64_t ns, n; } LpEnt;   // a: key of (lock, caller)
static LpEnt lp[LP_N], lp_hold[LP_N];
static int lp_on = -1;

// The locks this thread holds exclusively since PW_LOCK_PROF found its first contention, with when and by whom.
#define LH_DEPTH 16
static __thread struct { const void *m; uintptr_t ra; uint64_t t; } lh[LH_DEPTH];
static __thread int nlh;

static uint64_t lp_begin(void) {
    if (lp_on < 0) {
        const char *e = getenv("PW_LOCK_PROF");
        lp_on = e && *e && *e != '0';
    }
    return lp_on ? plat_now_ns() : 0;
}

static void lp_add(LpEnt *lp, const void *m, uint64_t t0, uintptr_t ra) {
    uintptr_t a = (uintptr_t)m, key = a ^ ra * 0x9E3779B97F4A7C15ull;
    uint64_t d = plat_now_ns() - t0;
    for (uint32_t i = (uint32_t)((key >> 3) * 0x9E3779B1u) % LP_N, k = 0; k < LP_N; k++, i = (i + 1) % LP_N) {
        uintptr_t cur = __atomic_load_n(&lp[i].a, __ATOMIC_RELAXED);
        if (!cur && __atomic_compare_exchange_n(&lp[i].a, &cur, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            cur = key, lp[i].ra = ra, lp[i].lk = a;
        if (cur == key && lp[i].ra == ra) {
            __atomic_fetch_add(&lp[i].ns, (int64_t)d, __ATOMIC_RELAXED), __atomic_fetch_add(&lp[i].n, 1, __ATOMIC_RELAXED);
            return;
        }
    }
}

static void lh_push(const void *m, uintptr_t ra) {
    if (nlh == LH_DEPTH) memmove(lh, lh + 1, sizeof lh - sizeof *lh), nlh--;   // one released by another thread
    lh[nlh].m = m, lh[nlh].ra = ra, lh[nlh++].t = plat_now_ns();
}

static void lh_pop(const void *m, int slept) {
    for (int i = nlh - 1; i >= 0; i--)
        if (lh[i].m == m) {
            if (slept) lp_add(lp_hold, m, lh[i].t, lh[i].ra);
            lh[i] = lh[--nlh];
            return;
        }
}

int plat_lock_report(int holds, char *buf, int size) {
    LpEnt *t = holds ? lp_hold : lp;
    int k = 0;
    for (int top = 0; top < 10; top++) {   // the ten longest waits since the last report, then reset
        int best = -1;
        for (int i = 0; i < LP_N; i++)
            if (t[i].a && t[i].ns > 0 && (best < 0 || t[i].ns > t[best].ns)) best = i;
        if (best < 0) break;
        if (k < size)
            k += snprintf(buf + k, (size_t)(size - k), "%s exe+%#lx from exe+%#lx %.1f ms (%lld)", top ? ";" : "",
                          (unsigned long)(t[best].lk - plat_exe_base()), (unsigned long)(t[best].ra - plat_exe_base()),
                          t[best].ns / 1e6, (long long)t[best].n);
        t[best].ns = -t[best].ns;   // taken; restored to zero below
    }
    for (int i = 0; i < LP_N; i++) t[i].ns = 0, t[i].n = 0;
    return k;
}

static inline __attribute__((always_inline)) void lock_at(PlatMutex *m, uintptr_t ra) {
    volatile uint32_t *w = lk(m);
    uint64_t t0 = 0;
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_R))) {
            if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                if (t0) lp_add(lp, m, t0, ra);
                if (lp_on > 0) lh_push(m, ra);
                return;
            }
            continue;
        }
        if (!spin) t0 = lp_begin();
        if (spin < LK_SPINS) plat_pause();
        else lk_sleep(w, s);
    }
}

void plat_mutex_lock(PlatMutex *m) { lock_at(m, (uintptr_t)__builtin_return_address(0)); }
void plat_mutex_lock_from(PlatMutex *m, uintptr_t ra) { lock_at(m, ra); }

void plat_mutex_unlock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_fetch_and(w, ~LK_W, __ATOMIC_RELEASE);
    if (lp_on > 0) lh_pop(m, (s & LK_S) != 0);
    if (s & LK_S) lk_wake(w);
}

int plat_mutex_trylock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_S)))
        if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

void plat_mutex_lock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint64_t t0 = 0;
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_S))) {
            if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                if (t0) lp_add(lp, m, t0, (uintptr_t)__builtin_return_address(0));
                return;
            }
            continue;
        }
        if (!spin) t0 = lp_begin();
        if (spin < LK_SPINS) plat_pause();
        else lk_sleep(w, s);
    }
}

void plat_mutex_unlock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_sub_fetch(w, 1, __ATOMIC_RELEASE);
    if (!(s & LK_R) && (s & LK_S)) lk_wake(w);
}

// ---- condition variables: a sequence number in the first 32 bits. A waiter reads it before releasing the lock and
// sleeps only while it is unchanged, so a signal between the release and the sleep is not lost.

static inline volatile uint32_t *cv(PlatCond *c) { return (volatile uint32_t *)&c->p; }

void plat_cond_init(PlatCond *c) { c->p = 0; }

void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_RELAXED);
    plat_mutex_unlock(m);
    futex(cv(c), FUTEX_WAIT, seq, NULL);
    plat_mutex_lock(m);
}

int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_RELAXED);
    struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    plat_mutex_unlock(m);
    long r = futex(cv(c), FUTEX_WAIT, seq, &ts);
    int timed_out = r == -1 && errno == ETIMEDOUT;
    plat_mutex_lock(m);
    return !timed_out;
}

void plat_cond_signal(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_RELEASE);
    futex(cv(c), FUTEX_WAKE, 1, NULL);
}

void plat_cond_broadcast(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_RELEASE);
    futex(cv(c), FUTEX_WAKE, INT_MAX, NULL);
}

