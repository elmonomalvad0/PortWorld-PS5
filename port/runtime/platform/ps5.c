// (ps5) PS5 implementation of platform.h, threads, fibers, processors and thread interruption: linux.c on the console
// (the parts: ps5_int.h). Changed from linux.c, each marked: thread ids and names (FreeBSD's pthread_np), the CPUs
// (scePthread*affinity and CPUID; no sysfs), the interruption signal (SIGUSR1) and machine context (mc_rip), stacks in direct memory (ps5_lazy_alloc: a title's anonymous
// mappings come from a small budget), a join with a timeout of our own, and no priorities yet.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/types.h>
#include <sys/resource.h>
#include <unistd.h>
#include <cpuid.h>
#include <errno.h>
#include <pthread.h>
#include <pthread_np.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <ps5platform/context.h>
#include <ps5platform/kernel.h>
#include <ps5platform/shm.h>

#include "platform.h"
#include "ps5_int.h"

// ---- threads

struct PlatThread {
    pthread_t t;
    PlatThreadFn fn;
    void *arg;
    volatile int32_t tid;   // the kernel's id once the thread runs, for plat_thread_set_priority
    volatile int32_t done;  // (ps5) fn returned: plat_thread_join_ns waits on it
    int detached;           // (ps5) plat_thread_detach: the reaper joins it and frees its stack (under reap_lock)
    void *stack;            // (ps5) its stack (ps5_lazy_alloc), freed once it is joined; NULL: the platform's
    char name[16];          // the kernel keeps 15 characters
};

// (ps5) Thread stacks: the title gives each thread a stack
// of its own (pthread_attr_setstack), and a reaper joins the detached ones and frees their stacks, which a thread
// cannot do for itself. Not backed whole nor capped at 16 MiB, the stack is reserved whole
// and backed as touched (ps5_lazy_alloc): the runtime asks 256 MiB per guest thread (kernel_int.h HOST_STACK), and the
// platform's own stacks, backed whole, made the first console run end at the first guest thread (2026-11-18:
// "kernel: cannot start a guest thread").
#define STACK_TOP_BACKED (256u << 10)   // backed before the thread starts: libc's thread start touches it before alt_stack
static pthread_mutex_t reap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reap_wake = PTHREAD_COND_INITIALIZER;
static PlatThread *reap_list[64];
static int reap_n;

static void *reaper_main(void *unused) {
    (void)unused;
    pthread_mutex_lock(&reap_lock);
    for (;;) {
        while (!reap_n) pthread_cond_wait(&reap_wake, &reap_lock);
        PlatThread *t = reap_list[--reap_n];
        pthread_mutex_unlock(&reap_lock);
        pthread_join(t->t, NULL);
        ps5_lazy_free(t->stack);
        free(t);
        pthread_mutex_lock(&reap_lock);
    }
    return NULL;
}

static int reap_queue(PlatThread *t) {   // under reap_lock; 0 when the list is full (the stack then stays: a leak, no harm)
    static int started;   // 1 running, -1 could not start
    if (!started) {
        pthread_t r;
        started = pthread_create(&r, NULL, reaper_main, NULL) == 0 ? 1 : -1;
        if (started == 1) pthread_detach(r);
    }
    if (started != 1 || reap_n == (int)(sizeof reap_list / sizeof *reap_list)) return 0;
    reap_list[reap_n++] = t;
    pthread_cond_signal(&reap_wake);
    return 1;
}

// A signal stack for the calling thread, so the fault and crash handlers still run when its own stack is exhausted.
// Never freed: threads that end are few, and a stack freed while a handler might run on it would be worse.
void alt_stack(void) {
    stack_t cur;
    if (!sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE)) return;
    size_t size = 64 << 10;   // a signal frame with the AVX-512 state takes several KiB
    void *p = NULL;           // (ps5) one direct-memory unit, backed now: the handler may run with no other memory
    if (ps5_vrange_reserve(size, NULL, size, &p) != 0) return;
    if (ps5_vrange_commit(p, size, PS5_SHM_READ | PS5_SHM_WRITE) != 0) {
        ps5_vrange_release(p, size);
        return;
    }
    stack_t ss = {.ss_sp = p, .ss_size = size};
    sigaltstack(&ss, NULL);
}

static uint64_t process_mask;   // (ps5) plat_process_affinity's mask, for the threads started after it

// (ps5) The runtime's threads by id, for their CPU clocks (plat_thread_cpu_ns, plat_threads_cpu_ns_named: the kernel's
// thread report and the performance sampler): the console has pthread_getcpuclockid but no /proc. Each thread stores
// its own clock id when it starts; a clock whose thread is gone fails clock_gettime harmlessly, so a slot needs no exit
// hook (a pthread key's destructor did: runs 69 and 73 faulted in new 'pipe lib' threads, the console's setspecific
// allocating at thread start). A slot is taken back when its thread returns from thread_main or its clock fails.
#define THR_MAX 1024
static struct { int32_t tid; volatile int live; clockid_t clk; char name[32]; volatile int64_t cpu_ns; } g_thr[THR_MAX];
static _Thread_local int g_my_thr = -1;   // this thread's slot (thread_main), for ps5_thr_note
static pthread_mutex_t g_thr_lock = PTHREAD_MUTEX_INITIALIZER;

static int thr_add(int32_t tid, const char *name) {
    clockid_t clk;
    if (pthread_getcpuclockid(pthread_self(), &clk) != 0) return -1;
    pthread_mutex_lock(&g_thr_lock);
    int at = -1;
    for (int i = 0; i < THR_MAX && at < 0; i++)
        if (!g_thr[i].live) at = i;
    if (at >= 0) {
        g_thr[at].tid = tid, g_thr[at].clk = clk, g_thr[at].cpu_ns = 0;
        snprintf(g_thr[at].name, sizeof g_thr[at].name, "%s", name ? name : "");
        __atomic_store_n(&g_thr[at].live, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_thr_lock);
    return at;
}

static void thr_drop(int at) {
    if (at < 0) return;
    pthread_mutex_lock(&g_thr_lock);
    __atomic_store_n(&g_thr[at].live, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_thr_lock);
}

static int64_t thr_cpu(int at) {   // under g_thr_lock; a clock that fails (its thread gone) frees the slot
    struct timespec ts;
    if (clock_gettime(g_thr[at].clk, &ts) != 0) {
        __atomic_store_n(&g_thr[at].live, 0, __ATOMIC_RELEASE);
        return -1;
    }
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

// The thread CPU probe. On the console a thread's CPU clock reads only for the thread itself: pthread_getcpuclockid's
// clock read from another thread gave the reader's own time (p86a: the whole title at 4 % of a core at 47 fps), and
// sysctl kern.proc is absent (p86b: ENOENT). So each thread started by plat_thread_new notes its own CPU time before it
// sleeps (ps5_sync.c: every futex wait and sleep), and the report reads the notes: up to date to the thread's last
// sleep, which for the threads that matter is many times a frame.
void ps5_thr_note(void) {
    int at = g_my_thr;
    if (at < 0) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        __atomic_store_n(&g_thr[at].cpu_ns, (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec, __ATOMIC_RELAXED);
}

// Every 30 s (from the log thread, ps5_log.c): the threads that used the most CPU since the last report, summed by name,
// in % of one core; getrusage's process total alongside as a check (it also counts threads not started here). A general
// probe (CLAUDE.md rule 8) for where the frame's CPU goes once the replay is no longer the whole of it (p84g: replay
// ~12 ms of a 22 ms frame).
void ps5_threads_report(double at_s) {
    enum { NAMES = 96 };
    static int64_t prev_ns[THR_MAX];
    static int32_t prev_tid[THR_MAX];
    static uint64_t prev_at, prev_ru;
    struct rusage ru;
    uint64_t ru_us = getrusage(RUSAGE_SELF, &ru) == 0
                         ? (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000u + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec
                         : 0;
    uint64_t now = plat_now_ns(), span = prev_at ? now - prev_at : 0;
    struct { char name[32]; int64_t ns; int n; } agg[NAMES];
    int na = 0;
    int64_t all = 0;
    pthread_mutex_lock(&g_thr_lock);
    for (int i = 0; i < THR_MAX; i++) {
        if (!g_thr[i].live) continue;
        int64_t c = __atomic_load_n(&g_thr[i].cpu_ns, __ATOMIC_RELAXED);
        int64_t d = prev_tid[i] == g_thr[i].tid && prev_at ? c - prev_ns[i] : 0;
        prev_ns[i] = c, prev_tid[i] = g_thr[i].tid;
        if (d <= 0) continue;
        all += d;
        int k = 0;
        while (k < na && strcmp(agg[k].name, g_thr[i].name)) k++;
        if (k == na) {
            if (na == NAMES) continue;
            snprintf(agg[na].name, sizeof agg[na].name, "%s", g_thr[i].name[0] ? g_thr[i].name : "(unnamed)");
            agg[na].ns = 0, agg[na].n = 0, na++;
        }
        agg[k].ns += d, agg[k].n++;
    }
    pthread_mutex_unlock(&g_thr_lock);
    uint64_t ru_d = prev_ru && ru_us > prev_ru ? ru_us - prev_ru : 0;
    prev_at = now, prev_ru = ru_us;
    if (!span || !na) return;
    char line[1400];
    int o = snprintf(line, sizeof line, "ps5: thread CPU at %.0f s, %% of one core over %.0f s (to each thread's last "
                     "sleep): threads %.0f, process %.0f;", at_s, span / 1e9, 100.0 * (double)all / (double)span,
                     100.0 * (double)ru_d * 1000.0 / (double)span);
    for (int shown = 0; shown < 16 && o < (int)sizeof line - 80; shown++) {
        int best = -1;
        for (int k = 0; k < na; k++)
            if (agg[k].n && (best < 0 || agg[k].ns > agg[best].ns)) best = k;
        if (best < 0) break;
        if (agg[best].n > 1)
            o += snprintf(line + o, sizeof line - o, " %s x%d %.0f", agg[best].name, agg[best].n,
                          100.0 * (double)agg[best].ns / (double)span);
        else
            o += snprintf(line + o, sizeof line - o, " %s %.0f", agg[best].name, 100.0 * (double)agg[best].ns / (double)span);
        agg[best].n = 0;
    }
    rt_logf("%s\n", line);
}

// (fase 2, congelamientos) The name of a runtime thread by its id, for the hang report (ps5_log.c); "?" if not ours.
const char *ps5_thread_name(uint32_t tid, char *out, size_t n) {
    snprintf(out, n, "?");
    for (int i = 0; i < THR_MAX; i++)   // without g_thr_lock: the report must not hang on it (racy read, a name only)
        if (g_thr[i].live && (uint32_t)g_thr[i].tid == tid) { snprintf(out, n, "%s", g_thr[i].name); break; }
    return out;
}

uint64_t plat_thread_cpu_ns(uint32_t tid) {
    int64_t ns = 0;
    pthread_mutex_lock(&g_thr_lock);
    for (int i = 0; i < THR_MAX; i++)
        if (g_thr[i].live && (uint32_t)g_thr[i].tid == tid) {
            int64_t c = thr_cpu(i);
            ns = c > 0 ? c : 0;
            break;
        }
    pthread_mutex_unlock(&g_thr_lock);
    return (uint64_t)ns;
}

// Summed over the live threads of that name; -1 when none. From each thread's own clock noted before it sleeps
// (ps5_thr_note): another thread's clock does not read on the console (p86a), which made the menu overlay's main and
// render CPU lines wrong there.
int64_t plat_threads_cpu_ns_named(const char *name) {
    int64_t total = -1;
    pthread_mutex_lock(&g_thr_lock);
    for (int i = 0; i < THR_MAX; i++)
        if (g_thr[i].live && !strcmp(g_thr[i].name, name)) {
            int64_t c = __atomic_load_n(&g_thr[i].cpu_ns, __ATOMIC_RELAXED);
            if (c >= 0) total = (total < 0 ? 0 : total) + c;
        }
    pthread_mutex_unlock(&g_thr_lock);
    return total;
}

static void *thread_main(void *p) {
    PlatThread *t = p;
    alt_stack();
    __atomic_store_n(&t->tid, (int32_t)pthread_getthreadid_np(), __ATOMIC_RELEASE);   // (ps5)
    if (t->name[0]) pthread_set_name_np(pthread_self(), t->name);
    int thr_at = thr_add((int32_t)pthread_getthreadid_np(), t->name);
    g_my_thr = thr_at;
    uint64_t mask = __atomic_load_n(&process_mask, __ATOMIC_ACQUIRE);   // (ps5) plat_process_affinity's
    if (mask) scePthreadSetaffinity(pthread_self(), mask);
    t->fn(t->arg);
    thr_drop(thr_at);
    if (!t->stack) {
        __atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    pthread_mutex_lock(&reap_lock);   // (ps5) a detached thread with its own stack goes to the reaper (t is freed there)
    __atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
    if (t->detached) reap_queue(t);
    pthread_mutex_unlock(&reap_lock);
    return NULL;
}

PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    return plat_thread_new_ex(fn, arg, name, 0);
}

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    if (name) snprintf(t->name, sizeof t->name, "%s", name);
    pthread_attr_t a;
    pthread_attr_init(&a);
    // (ps5) Its own stack, reserved whole and backed as touched above an inaccessible guard unit (see reaper_main);
    // the top backed now. Without a lazy slot left, the platform's stack (direct memory, backed whole) as before.
    // If the whole size cannot be had, smaller ones down to 16 MiB, each step in the log (fifth console run,
    // 2026-11-18: a guest thread's 256 MiB lazy stack failed, then the platform's 256 MiB failed with EAGAIN).
    // At most PW_PS5_STACK_MB (32 MiB): the sixth console run (2026-11-18) had 80 guest threads asking 256 MiB each,
    // 113 reserved ranges of 92519 MiB in all, and from the 53rd thread on a fresh reservation could not be backed
    // (ps5_vrange_commit EINVAL 0x80020016) while other commits still worked: reservations past where the console maps
    // memory. These are backed as touched, so 32 MiB costs nothing more than 16.
    static size_t cap;
    if (!cap) {
        const char *e = getenv("PW_PS5_STACK_MB");
        cap = (size_t)(e && atoi(e) > 0 ? atoi(e) : 32) << 20;
    }
    size_t want = ((stack ? stack : PLAT_STACK_DEFAULT) + (size_t)0xffff) & ~(size_t)0xffff;
    if (want > cap) want = cap;
    size_t size = want;
    if (size < STACK_TOP_BACKED) size = STACK_TOP_BACKED;
    static int threads;
    int nth = __atomic_add_fetch(&threads, 1, __ATOMIC_RELAXED);
    for (;;) {
        ps5_lazy_why[0] = 0;
        t->stack = ps5_lazy_alloc(size, 1);
        if (t->stack) ps5_lazy_name(t->stack, t->name[0] ? t->name : "thread stack");
        if (t->stack && !ps5_lazy_back(t->stack, size - STACK_TOP_BACKED, STACK_TOP_BACKED)) {
            ps5_lazy_free(t->stack);
            t->stack = NULL;
        }
        if (t->stack || size <= (16u << 20)) break;
        struct ps5_shm_stats st;
        ps5_shm_live(&st);
        rt_logf("ps5: thread %d %s: lazy stack of %zu MiB failed (%s); %d lazy slots in use; ranges %llu (%llu MiB), "
                "committed %llu MiB; trying %zu MiB\n", nth, t->name, size >> 20, ps5_lazy_why, ps5_lazy_slots(),
                (unsigned long long)st.ranges, (unsigned long long)(st.range_bytes >> 20),
                (unsigned long long)(st.committed_bytes >> 20), size > (64u << 20) ? (size_t)64 : (size >> 21));
        size = size > (64u << 20) ? (64u << 20) : size / 2;
    }
    if (t->stack && size != want) rt_logf("ps5: thread %d %s: stack %zu MiB instead of %zu\n", nth, t->name, size >> 20, want >> 20);
    if (t->stack) pthread_attr_setstack(&a, t->stack, size);
    else pthread_attr_setstacksize(&a, size);   // the platform's, backed whole: at most the 16 MiB the loop ended on
    int e = pthread_create(&t->t, &a, thread_main, t);
    pthread_attr_destroy(&a);
    if (e) {
        rt_logf("ps5: thread %d %s: pthread_create failed (%d), stack %zu MiB %s (%s)\n", nth, t->name, e, size >> 20,
                t->stack ? "lazy" : "platform", ps5_lazy_why);
        if (t->stack) ps5_lazy_free(t->stack);
        free(t);
        return NULL;
    }
    return t;
}


// (ps5) The title's processors are its threads' affinity mask; each one's core is CPUID 0x8000001e (EBX bits 0-7)
// read on it. Read once: the calling thread is moved across the processors.
static uint64_t cpu_allowed, cpu_core_mask[64];

static void cpu_topology(void) {
    static PlatMutex once = PLAT_MUTEX_INIT;
    if (__atomic_load_n(&cpu_allowed, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&once);
    uint64_t was = 0, allowed = 0;
    if (!cpu_allowed && scePthreadGetaffinity(pthread_self(), &was) == 0 && was) {
        int core[64];
        for (int i = 0; i < 64; i++) {
            core[i] = -1;
            if (!(was >> i & 1) || scePthreadSetaffinity(pthread_self(), 1ull << i) != 0) continue;
            sched_yield();
            unsigned eax, ebx, ecx, edx;
            __cpuid_count(0x8000001e, 0, eax, ebx, ecx, edx);
            core[i] = (int)(ebx & 0xff), allowed |= 1ull << i;
        }
        scePthreadSetaffinity(pthread_self(), was);
        for (int i = 0; i < 64; i++)
            for (int j = 0; j < 64 && core[i] >= 0; j++)
                if (core[j] == core[i]) cpu_core_mask[i] |= 1ull << j;
        // what CPUID says, once (auditar.md §9.1 said the cores collapse; §11.3.B: not shown): processor -> core
        char ids[256];
        int o = 0;
        for (int i = 0; i < 64 && o < (int)sizeof ids - 8; i++)
            if (core[i] >= 0) o += snprintf(ids + o, sizeof ids - o, " %d:%d", i, core[i]);
        rt_logf("ps5: processors %#llx (affinity %#llx), processor:core%s\n", (unsigned long long)allowed,
                (unsigned long long)was, ids);
        __atomic_store_n(&cpu_allowed, allowed, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&once);
}

int plat_cpu_cores(uint64_t *all, uint64_t *first) {
    cpu_topology();
    *all = cpu_allowed, *first = 0;
    int cores = 0;
    for (int i = 0; i < 64; i++)
        if (cpu_allowed >> i & 1 && !(cpu_core_mask[i] & ((1ull << i) - 1))) *first |= 1ull << i, cores++;
    return cores;
}

uint64_t plat_cpu_core_of(int cpu) {
    if (cpu < 0 || cpu > 63) return 0;
    cpu_topology();
    return cpu_core_mask[cpu] | 1ull << cpu;
}

uint64_t plat_cpu_fast(void) {   // Zen 2: every core alike
    cpu_topology();
    return cpu_allowed;
}

// No process-wide call: the calling thread gets the mask now, and threads started through plat_thread_new later.
int plat_process_affinity(uint64_t mask) {
    __atomic_store_n(&process_mask, mask, __ATOMIC_RELEASE);
    return scePthreadSetaffinity(pthread_self(), mask) == 0;
}

uint64_t plat_self_cpu_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}


// ---- thread interruption: a signal handshake in place of Windows' SuspendThread / Get/SetThreadContext.
// The caller moves the handle from IDLE to REQ and signals the thread. The thread's handler stores where it was and
// moves REQ to STOPPED, then spins until the caller moves it on to GO (with the redirect in to), changes its own
// return context, and goes back to IDLE. A caller that sees no STOPPED within INTR_WAIT_NS (the thread is blocked in
// the kernel and runs no handler) takes REQ back to IDLE; a handler that then finds IDLE returns at once.
enum { INTR_IDLE, INTR_REQ, INTR_STOPPED, INTR_GO };
#define INTR_WAIT_NS 200000u

struct PlatIntr {
    pthread_t pt;
    volatile int32_t state;
    uint64_t rip, rsp, to;
};

static __thread PlatIntr *intr_me;
static int intr_sig;

static void intr_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    PlatIntr *t = intr_me;
    ucontext_t *u = uc;
    if (!t) return;
    t->rip = (uint64_t)PS5_UC_PC(u);   // (ps5) the console's machine context (ps5_int.h)
    t->rsp = (uint64_t)PS5_UC_SP(u);
    int32_t req = INTR_REQ;
    if (!__atomic_compare_exchange_n(&t->state, &req, INTR_STOPPED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_GO) plat_pause();
    if (t->to) PS5_UC_PC(u) = (__typeof__(PS5_UC_PC(u)))t->to;
    __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
}

PlatIntr *plat_intr_self(void) {
    static PlatMutex install = PLAT_MUTEX_INIT;
    if (!__atomic_load_n(&intr_sig, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(&install);
        if (!intr_sig) {
            int sig = SIGUSR1;   // (ps5) nothing else in the title uses it
            struct sigaction sa = {.sa_sigaction = intr_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
            sigemptyset(&sa.sa_mask);
            if (!sigaction(sig, &sa, NULL)) __atomic_store_n(&intr_sig, sig, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&install);
    }
    if (!intr_sig) return NULL;
    PlatIntr *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->pt = pthread_self();
    intr_me = t;
    return t;
}

// Called by the thread itself as it ends, or by another once the thread no longer runs.
void plat_intr_free(PlatIntr *t) {
    if (!t) return;
    if (intr_me == t) intr_me = NULL;
    free(t);
}

int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp) {
    int32_t idle = INTR_IDLE;
    if (!__atomic_compare_exchange_n(&t->state, &idle, INTR_REQ, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    if (pthread_kill(t->pt, intr_sig)) {
        __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
        return 0;
    }
    uint64_t end = plat_now_ns() + INTR_WAIT_NS;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_STOPPED) {
        if (plat_now_ns() < end) {
            plat_pause();
            continue;
        }
        int32_t req = INTR_REQ;
        if (__atomic_compare_exchange_n(&t->state, &req, INTR_IDLE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    }
    *rip = t->rip;
    *rsp = t->rsp;
    return 1;
}

int plat_intr_resume(PlatIntr *t, uint64_t to) {
    t->to = to;
    __atomic_store_n(&t->state, INTR_GO, __ATOMIC_RELEASE);
    return 1;
}

// ---- fibers: a stack switch of our own. glibc's swapcontext saves and restores the signal mask with a system call
// on every switch, and the game switches fibers often. fiber_swap saves the callee-saved registers, the MXCSR and the
// x87 control word on the current stack, stores the stack pointer in *save and loads the other one. A new fiber's
// stack is laid out as fiber_swap leaves one, returning into fiber_entry, which calls fn(arg) (r12 and r13).
struct PlatFiber {
    void *sp;
    void *stack;   // mapped stack (NULL for a thread's own context)
    size_t size;
};

void plat_fiber_swap(void **save, void *load);
void plat_fiber_entry(void);
__asm__(".text\n"
        ".globl plat_fiber_swap\n"
        ".type plat_fiber_swap, @function\n"
        ".p2align 4\n"
        "plat_fiber_swap:\n"
        "    .cfi_startproc\n"
        "    pushq %rbp\n"
        "    pushq %rbx\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $16, %rsp\n"
        "    stmxcsr 8(%rsp)\n"
        "    fnstcw (%rsp)\n"
        "    movq %rsp, (%rdi)\n"
        "    movq %rsi, %rsp\n"
        "    fldcw (%rsp)\n"
        "    ldmxcsr 8(%rsp)\n"
        "    addq $16, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        "    ret\n"
        "    .cfi_endproc\n"
        ".size plat_fiber_swap, .-plat_fiber_swap\n"
        ".globl plat_fiber_entry\n"
        ".type plat_fiber_entry, @function\n"
        ".p2align 4\n"
        "plat_fiber_entry:\n"
        "    movq %r13, %rdi\n"
        "    andq $-16, %rsp\n"   // the ret here left it 8 off; SysV wants 16 before the call
        "    callq *%r12\n"
        "    ud2\n"
        ".size plat_fiber_entry, .-plat_fiber_entry\n");

static __thread PlatFiber *fiber_cur;
static __thread PlatFiber fiber_own;

PlatFiber *plat_fiber_self(void) {
    fiber_own = (PlatFiber){0};
    fiber_cur = &fiber_own;
    return &fiber_own;
}

void plat_fiber_unself(void) { fiber_cur = NULL; }

PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg) {
    PlatFiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    // (ps5) Backed as touched, above a guard unit that stays inaccessible: an overflow faults instead of corrupting.
    void *m = ps5_lazy_alloc(stack, 1);
    if (!m) {
        free(f);
        return NULL;
    }
    f->stack = m, f->size = stack;
    uint64_t *top = (uint64_t *)(((uintptr_t)m + stack) & ~(uintptr_t)15);
    uint64_t *sp = top - 10;   // fpu state (2 words), r15, r14, r13, r12, rbx, rbp, return address, padding
    sp[0] = 0x037f;            // x87 control word: the default
    sp[1] = 0x1f80;            // MXCSR: the default
    sp[2] = sp[3] = 0;         // r15, r14
    sp[4] = (uint64_t)(uintptr_t)arg;   // r13
    sp[5] = (uint64_t)(uintptr_t)fn;    // r12
    sp[6] = sp[7] = 0;         // rbx, rbp
    sp[8] = (uint64_t)(uintptr_t)plat_fiber_entry;
    sp[9] = 0;
    f->sp = sp;
    return f;
}

void plat_fiber_switch(PlatFiber *to) {
    PlatFiber *from = fiber_cur;
    fiber_cur = to;   // on this thread; the switch back into from sets it on whichever thread that is
    plat_fiber_swap(&from->sp, to->sp);
}

void plat_fiber_free(PlatFiber *f) {
    if (!f) return;
    if (f->stack) ps5_lazy_free(f->stack);   // (ps5)
    free(f);
}

int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = plat_thread_new_ex(fn, arg, name, stack);
    if (t) plat_thread_detach(t);
    return t != NULL;
}

void plat_thread_join(PlatThread *t) {
    pthread_join(t->t, NULL);
    if (t->stack) ps5_lazy_free(t->stack);   // (ps5)
    free(t);
}

// (ps5) No pthread_timedjoin_np for a title: the thread's own flag, polled each millisecond, then the join.
int plat_thread_join_ns(PlatThread *t, uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    while (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
        if (plat_now_ns() >= end) return 0;
        plat_sleep_ms(1);
    }
    pthread_join(t->t, NULL);
    if (t->stack) ps5_lazy_free(t->stack);   // (ps5)
    free(t);
    return 1;
}

// The thread keeps using t->fn and t->arg, so the struct stays allocated (a few bytes per detached thread).
// (ps5) One with its own stack is joined by the reaper once it ends, so its stack can be freed.
void plat_thread_detach(PlatThread *t) {
    if (!t->stack) {
        pthread_detach(t->t);
        return;
    }
    pthread_mutex_lock(&reap_lock);
    if (__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) reap_queue(t);
    else t->detached = 1;
    pthread_mutex_unlock(&reap_lock);
}

uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask) {   // (ps5) scePthread*affinity: a 64-bit mask
    pthread_t th = t ? t->t : pthread_self();
    uint64_t old = 0;
    if (scePthreadGetaffinity(th, &old) != 0 || scePthreadSetaffinity(th, mask) != 0) return 0;
    return old;
}

uint32_t plat_cpu_count(void) {
    cpu_topology();
    int n = __builtin_popcountll(cpu_allowed);
    if (n > 0) return (uint32_t)n;
    long k = sysconf(_SC_NPROCESSORS_ONLN);
    return k > 0 ? (uint32_t)k : 1;
}

// (ps5) No priorities yet: the console's are scePthreadSetprio's, not nice values; to be measured before they are
// mapped (docs/FASE4_DISENO.md).
void plat_thread_priority(int prio) { (void)prio; }

void plat_thread_set_priority(PlatThread *t, int prio) { (void)t, (void)prio; }

int plat_thread_priority_get(void) { return PLAT_PRIO_NORMAL; }

void plat_yield(void) { sched_yield(); }

// (ps5) A background thread (texture workers, the VP9 decoder): on a hybrid CPU it leaves the fast
// cores to the frame's threads. The console's eight cores are alike: it keeps the mask it was started with.
void plat_thread_background(void) {}
