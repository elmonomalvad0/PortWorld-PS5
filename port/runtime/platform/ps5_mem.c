// (ps5) PS5 implementation of platform.h, virtual memory and the fault handler (the parts: ps5_int.h). Design:
// docs/FASE4_DISENO.md §2-3. The model is Windows' (win32_mem.c), not Linux's: the console does not back an anonymous
// reservation on first touch, and a title's anonymous mappings come from a small flexible budget. So:
//
// - Reservations, commits and decommits are the SDK platform's ps5_vrange_* (ps5platform/shm.h): direct memory in
//   64 KiB units (UNIT), mapped at the first commit; protection in 16 KiB console pages (CPG). The guest's pages are
//   4 KiB (PG): a commit backs and opens whole console pages around it (more than asked, never less), and memory.c's
//   lazy hook commits the guest's reserved pages on first touch, as on Windows.
// - plat_mem_protect opens (read-write) whole console pages around the range, and closes (read-only, no access) only a
//   range of whole console pages; a smaller one is refused untouched, so a freeze never half-applies (memory.c counts
//   the refusal) and no neighbour page loses an access it had. The loader seals modules to a console page (loader.c).
// - plat_mem_alloc: a reservation backed a unit at a time by our own fault handler, on any access (lazy_alloc_fault).
// - No read traps; the soft write watch (plat_mem_written, below: docs/FASE4_DISENO.md §3 step 2),
//   only with PW_PS5_WRITE_WATCH=1 while it is validated (otherwise every range untracked, UINT64_MAX: version 1, §3).
//   plat_mem_poke reports 0 (memory.c sets no read traps, as on Windows): the runtime writes directly, and faults.
// - pstate keeps, per guest page, what was reserved, committed and how it was protected, as on Linux.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/types.h>
#include <errno.h>
#include <pthread.h>
#include <pthread_np.h>
#include <execinfo.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>
#include <zstd.h>
#include <ps5platform/context.h>   // the console's machine context: uc_mcontext where its kernel puts it
#include <ps5platform/shm.h>
#include <ps5platform/heap.h>   // (fase 0) ps5_heap_stats for the cuadre line

#include "platform.h"
#include "ps5_int.h"

int32_t sceKernelMprotect(const void *address, size_t length, int protection);   // ps5/kernel.h
int32_t sceKernelMunmap(void *address, size_t length);                           // ps5/kernel.h
#define KPROT_READ 0x01    // PS5_KERNEL_PROT_CPU_READ (ps5platform/kernel.h)
#define KPROT_GPU 0x30     // PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE
#define KPROT_WRITE 0x02   // PS5_KERNEL_PROT_CPU_WRITE

#define PG 4096ull
#define CPG 16384ull                 // the console's page: the unit of protection
#define UNIT 65536ull                // direct memory's unit: the unit of backing
#define PIECE (16ull << 30)          // the most one fixed reservation may take (PS5_PayloadSDK docs/PROBE.md)
#define PS_LIMIT (1ull << 39)
enum { PS_FREE, PS_RESERVED, PS_NONE, PS_READ, PS_RW };   // PS_NONE.. are committed: PLAT_PROT_* + PS_NONE
static uint8_t *pstate;
static PlatMutex vm_lock = PLAT_MUTEX_INIT;

static uint64_t down(uint64_t a, uint64_t u) { return a & ~(u - 1); }
static uint64_t up(uint64_t a, uint64_t u) { return (a + u - 1) & ~(u - 1); }

static void ps_set(uint64_t addr, uint64_t n, uint8_t v) {
    if (pstate && addr < PS_LIMIT) memset(pstate + addr / PG, v, (size_t)((n + PG - 1) / PG));
}

// ---- memory backed on first touch (plat_mem_alloc, fiber stacks): reserved ranges whose units our fault handler
// commits read-write at the first access. A unit committed once is never committed again by the handler, so a page
// plat_mem_protect sealed keeps faulting (to the crash handler) instead of being reopened.
#define LAZY_MAX 256
typedef struct {
    uint64_t lo, hi;     // the part backed on touch
    uint64_t base, n;    // the whole reservation (with a guard below lo)
    uint8_t *backed;     // a byte per unit of [lo, hi)
    char name[24];       // what it is (ps5_lazy_name: a thread's stack), for the crash report
} Lazy;
static Lazy lazy_r[LAZY_MAX];
static int lazy_n;
static PlatMutex lazy_lock = PLAT_MUTEX_INIT;
// The last lazy regions given back, for the crash report: a fault in one is a use after free (runs 69-78: 'pipe lib'
// threads read addresses in 0x4f3ee0000.. outside every live region).
#define LAZY_FREED 64
static struct { uint64_t lo, hi, at_ns; char name[24]; } lazy_freed[LAZY_FREED];
static unsigned lazy_freed_n;
void ps5_lazy_name(void *p, const char *name) {   // ps5_int.h
    uint64_t a = (uint64_t)(uintptr_t)p;
    plat_mutex_lock(&lazy_lock);
    for (int i = 0; i < lazy_n; i++)
        if (lazy_r[i].hi && lazy_r[i].lo == a) snprintf(lazy_r[i].name, sizeof lazy_r[i].name, "%s", name ? name : "");
    plat_mutex_unlock(&lazy_lock);
}
static void lazy_whose(uint64_t a) {   // the crash report: which lazy region holds a, live or given back
    for (int i = 0; i < lazy_n; i++)
        if (lazy_r[i].hi && a >= lazy_r[i].base && a < lazy_r[i].lo + (lazy_r[i].hi - lazy_r[i].lo))
            rt_logf("ps5: %#llx is in a live lazy region %#llx-%#llx '%s'%s\n", (unsigned long long)a,
                    (unsigned long long)lazy_r[i].lo, (unsigned long long)lazy_r[i].hi, lazy_r[i].name,
                    a < lazy_r[i].lo ? " (its guard: an overflow)" : "");
    uint64_t now = plat_now_ns();
    for (unsigned k = 0; k < LAZY_FREED && k < lazy_freed_n; k++) {
        unsigned i = (lazy_freed_n - 1 - k) % LAZY_FREED;
        if (a >= lazy_freed[i].lo - UNIT && a < lazy_freed[i].hi)
            rt_logf("ps5: %#llx is in a lazy region given back %.1f ms ago: %#llx-%#llx '%s' (a use after free)\n",
                    (unsigned long long)a, (now - lazy_freed[i].at_ns) / 1e6, (unsigned long long)lazy_freed[i].lo,
                    (unsigned long long)lazy_freed[i].hi, lazy_freed[i].name);
    }
}

static void fault_install(void);

void *ps5_lazy_alloc(size_t n, size_t guard) {   // ps5_int.h
    fault_install();   // before the first touch: mem_init reserves (and writes pstate) before it sets any hook
    n = (size_t)up(n, UNIT), guard = (size_t)up(guard, UNIT);
    void *base = NULL;
    int e = ps5_vrange_reserve(n + guard, NULL, UNIT, &base);
    if (e != 0) {
        snprintf(ps5_lazy_why, sizeof ps5_lazy_why, "ps5_vrange_reserve(%zu MiB) = %#x", (n + guard) >> 20, (unsigned)e);
        return NULL;
    }
    // A range that overlaps a live lazy region is not used and not released (releasing it would unmap part of the other):
    // run 79-3 (2026-11-19) had a 'pipe lib' stack reserved with its guard unit inside the top of a live 'pipe lib' stack;
    // freeing the first unmapped the second's top and its thread faulted reading its own stack (the early crashes of
    // runs 69-78, in malloc, RADV's pipeline cache and spirv_fixup). Up to 8 tries; the bad ranges stay reserved (address
    // space only, nothing backed).
    for (int tries = 0;; tries++) {
        uint64_t b0 = (uint64_t)(uintptr_t)base, b1 = b0 + n + guard;
        int clash = 0;
        plat_mutex_lock(&lazy_lock);
        for (int i = 0; i < lazy_n && !clash; i++)
            if (lazy_r[i].hi && b0 < lazy_r[i].base + lazy_r[i].n && lazy_r[i].base < b1) clash = 1;
        plat_mutex_unlock(&lazy_lock);
        if (!clash) break;
        static volatile int32_t said;
        if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 8)
            rt_logf("ps5: ps5_vrange_reserve gave %#llx-%#llx, overlapping a live lazy region: kept aside, another asked\n",
                    (unsigned long long)b0, (unsigned long long)b1);
        if (tries == 8) {
            snprintf(ps5_lazy_why, sizeof ps5_lazy_why, "8 reservations overlapping live lazy regions");
            return NULL;
        }
        base = NULL;
        if ((e = ps5_vrange_reserve(n + guard, NULL, UNIT, &base)) != 0) {
            snprintf(ps5_lazy_why, sizeof ps5_lazy_why, "ps5_vrange_reserve(%zu MiB) = %#x", (n + guard) >> 20, (unsigned)e);
            return NULL;
        }
    }
    uint8_t *backed = calloc(n / UNIT, 1);
    plat_mutex_lock(&lazy_lock);
    int i = 0;
    while (i < lazy_n && lazy_r[i].hi) i++;
    if (!backed || i == LAZY_MAX) {
        snprintf(ps5_lazy_why, sizeof ps5_lazy_why, "%s", !backed ? "calloc of the backing map" : "all 256 lazy slots in use");
        plat_mutex_unlock(&lazy_lock);
        free(backed);
        ps5_vrange_release(base, n + guard);
        return NULL;
    }
    uint64_t lo = (uint64_t)(uintptr_t)base + guard;
    lazy_r[i].base = (uint64_t)(uintptr_t)base, lazy_r[i].n = n + guard, lazy_r[i].lo = lo, lazy_r[i].backed = backed;
    __atomic_store_n(&lazy_r[i].hi, lo + n, __ATOMIC_RELEASE);
    if (i == lazy_n) __atomic_store_n(&lazy_n, i + 1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&lazy_lock);
    return (void *)(uintptr_t)lo;
}

void ps5_lazy_free(void *p) {   // ps5_int.h
    uint64_t a = (uint64_t)(uintptr_t)p;
    plat_mutex_lock(&lazy_lock);
    for (int i = 0; i < lazy_n; i++)
        if (lazy_r[i].hi && lazy_r[i].lo == a) {
            unsigned f = lazy_freed_n++ % LAZY_FREED;
            lazy_freed[f].lo = lazy_r[i].lo, lazy_freed[f].hi = lazy_r[i].hi, lazy_freed[f].at_ns = plat_now_ns();
            memcpy(lazy_freed[f].name, lazy_r[i].name, sizeof lazy_freed[f].name);
            lazy_r[i].name[0] = 0;
            ps5_vrange_release((void *)(uintptr_t)lazy_r[i].base, lazy_r[i].n);
            free(lazy_r[i].backed);
            __atomic_store_n(&lazy_r[i].hi, 0, __ATOMIC_RELEASE);
            break;
        }
    plat_mutex_unlock(&lazy_lock);
}

// Backs [p+off, p+off+n) of a lazy allocation now (ps5_int.h): a thread's stack top, touched by the thread's start in
// libc before it has a signal stack for the fault handler (ps5.c plat_thread_new_ex). 1 when all of it is backed.
char ps5_lazy_why[96];   // ps5_int.h: why the last ps5_lazy_alloc or ps5_lazy_back failed

int ps5_lazy_slots(void) {   // ps5_int.h: lazy regions in use
    int used = 0, n = __atomic_load_n(&lazy_n, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) used += __atomic_load_n(&lazy_r[i].hi, __ATOMIC_ACQUIRE) != 0;
    return used;
}

static void lazy_zero_unit(uint64_t at);   // below

int ps5_lazy_back(void *p, size_t off, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    int ok = 0;
    plat_mutex_lock(&lazy_lock);
    for (int i = 0; i < lazy_n; i++) {
        Lazy *r = &lazy_r[i];
        if (!r->hi || r->lo != a || off + n > r->hi - r->lo) continue;
        ok = 1;
        for (uint64_t u = off / UNIT; u < (off + n + UNIT - 1) / UNIT && ok; u++) {
            if (r->backed[u]) continue;
            int e = ps5_vrange_commit((void *)(uintptr_t)(r->lo + u * UNIT), UNIT, PS5_SHM_READ | PS5_SHM_WRITE);
            if (e == 0) lazy_zero_unit(r->lo + u * UNIT), r->backed[u] = 1;
            else {
                ok = 0;
                snprintf(ps5_lazy_why, sizeof ps5_lazy_why, "ps5_vrange_commit(64 KiB at %#llx) = %#x",
                         (unsigned long long)(r->lo + u * UNIT), (unsigned)e);
            }
        }
        break;
    }
    plat_mutex_unlock(&lazy_lock);
    return ok;
}

static int last_commit_err;   // ps5_mem_live_log: why the last commit failed
static uint32_t big_n;        // guest memory blocks of 2 MiB (plat_mem_commit)
uint32_t ps5_big_blocks(void) { return __atomic_load_n(&big_n, __ATOMIC_RELAXED); }   // ps5_log.c heartbeat
static uint64_t last_commit_addr;

// For a fatal (cpu/dispatch.c rt_fatal): what the platform layer holds, to tell a full address space or a mapping-count
// limit from a lack of memory (console runs 6 and 15, 2026-11-18: commits failed with memory free).
void ps5_mem_live_log(void) {
    struct ps5_shm_stats st;
    ps5_shm_live(&st);
    rt_logf("ps5: layer: %llu objects (%llu MiB), %llu views (%llu MiB), %llu ranges (%llu MiB), committed %llu MiB "
            "(%llu units of 64 KiB); %d lazy regions\n", (unsigned long long)st.objects,
            (unsigned long long)(st.object_bytes >> 20), (unsigned long long)st.views, (unsigned long long)(st.view_bytes >> 20),
            (unsigned long long)st.ranges, (unsigned long long)(st.range_bytes >> 20),
            (unsigned long long)(st.committed_bytes >> 20), (unsigned long long)(st.committed_bytes >> 16), ps5_lazy_slots());
    if (last_commit_err)
        rt_logf("ps5: last failed commit: %#x at %#llx\n", (unsigned)last_commit_err, (unsigned long long)last_commit_addr);
    rt_logf("ps5: guest memory in 2 MiB blocks: %u (%u MiB)\n", big_n, big_n * 2);
    // The process's mappings, counted (PS4/PS5 SceKernelVirtualQueryInfo: start, end, offset, protection, type, flags,
    // name): a commit failing with ENOMEM with gigabytes free suggests a limit on their number (console run 16).
    int32_t sceKernelVirtualQuery(const void *addr, int flags, void *info, size_t size);
    struct { uint64_t start, end, offset; int32_t prot, type; uint8_t bits; char name[32]; uint8_t pad[64]; } vq;
    uint64_t at = 0, entries = 0, direct = 0, bytes = 0;
    // who holds them: counts by the name the system gives each mapping, and by size (console run 31: with the game's
    // memory in 2 MiB blocks the count stayed at ~17,000, so most are not the game's)
    static struct { char name[32]; uint64_t n, bytes; } by[24];
    int nby = 0;
    uint64_t sz[6] = {0};   // <=16 KiB, <=64 KiB, <=1 MiB, <=2 MiB, <=64 MiB, larger
    while (entries < 1000000 && sceKernelVirtualQuery((const void *)(uintptr_t)at, 1, &vq, 72) == 0 && vq.end > at) {
        uint64_t len = vq.end - vq.start;
        entries++, bytes += len;
        if (vq.bits & 2) direct++;   // isDirectMemory
        sz[len <= (16u << 10) ? 0 : len <= (64u << 10) ? 1 : len <= (1u << 20) ? 2 : len <= (2u << 20) ? 3 : len <= (64u << 20) ? 4 : 5]++;
        vq.name[31] = 0;
        int i = 0;
        while (i < nby && strcmp(by[i].name, vq.name)) i++;
        if (i == nby && nby < 24) snprintf(by[nby].name, sizeof by[nby].name, "%s", vq.name), by[nby].n = by[nby].bytes = 0, nby++;
        if (i < nby) by[i].n++, by[i].bytes += len;
        at = vq.end;
    }
    rt_logf("ps5: process mappings: %llu (%llu of direct memory), %llu MiB mapped; by size <=16K %llu, <=64K %llu, "
            "<=1M %llu, <=2M %llu, <=64M %llu, larger %llu\n", (unsigned long long)entries, (unsigned long long)direct,
            (unsigned long long)(bytes >> 20), (unsigned long long)sz[0], (unsigned long long)sz[1],
            (unsigned long long)sz[2], (unsigned long long)sz[3], (unsigned long long)sz[4], (unsigned long long)sz[5]);
    for (int i = 0; i < nby; i++)
        if (by[i].n >= 50)
            rt_logf("ps5:   mappings named '%s': %llu (%llu MiB)\n", by[i].name[0] ? by[i].name : "(none)",
                    (unsigned long long)by[i].n, (unsigned long long)(by[i].bytes >> 20));
    // Which runs out when a commit gives ENOMEM with memory free (console runs 16-17): the title's direct memory, or
    // mapping it. The largest free block, then 64 KiB taken and mapped anywhere, then given back.
    int64_t sceKernelGetDirectMemorySize(void);   // ps5platform/kernel.h (12: the CPU-only type; 0x3: CPU read-write)
    int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
    int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
    int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
    int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
    int32_t sceKernelMunmap(void *, size_t);
    int64_t total = sceKernelGetDirectMemorySize(), at_phys = 0, phys = 0;
    size_t avail = 0;
    int ra = sceKernelAvailableDirectMemorySize(0, total, 0x10000, &at_phys, &avail);
    int rb = sceKernelAllocateDirectMemory(0, total, 0x10000, 0x10000, 12, &phys), rc = -1;
    if (rb == 0) {
        void *va = NULL;
        rc = sceKernelMapDirectMemory(&va, 0x10000, 0x3, 0, phys, 0x10000);
        if (rc == 0) sceKernelMunmap(va, 0x10000);
        sceKernelReleaseDirectMemory(phys, 0x10000);
    }
    void *big = calloc(262144, 24);   // the unit table's next sizes (3 and 6 MiB): does the heap give them
    int heap_ok = big != NULL;
    free(big);
    rt_logf("ps5: calloc(262144, 24) for the unit table: %s\n", heap_ok ? "ok" : "FAILED");
    // the same 64 KiB at a fixed address inside a fresh reservation (what ps5_vrange_commit does), and a fresh
    // libps5platform range committed: which kind of mapping runs out (console runs 16-19 failed only in the commit)
    int32_t sceKernelReserveVirtualRange(void **, size_t, int, size_t);
    int rf = -1, mf = -1, lr = -1, lc = -1;
    void *res = NULL;
    rf = sceKernelReserveVirtualRange(&res, 0x200000, 0, 0x10000);
    if (rf == 0) {
        int64_t p2 = 0;
        if (sceKernelAllocateDirectMemory(0, total, 0x10000, 0x10000, 12, &p2) == 0) {
            void *at = res;
            mf = sceKernelMapDirectMemory(&at, 0x10000, 0x3, 0x10 /* fixed */, p2, 0x10000);
            sceKernelReleaseDirectMemory(p2, 0x10000);
        }
        sceKernelMunmap(res, 0x200000);
    }
    void *vr = NULL;
    lr = ps5_vrange_reserve(0x200000, NULL, 0x10000, &vr);
    if (lr == 0) {
        lc = ps5_vrange_commit(vr, 0x10000, PS5_SHM_READ | PS5_SHM_WRITE);
        ps5_vrange_release(vr, 0x200000);
    }
    // larger fresh maps (console runs 31-33: ~32 GB of direct memory mapped at every failure, 25.6 GB of it RADV's
    // zero fill of sparse ranges): a cap on the bytes a process may map shows as big maps failing where 64 KiB passed
    for (int k = 0; k < 2; k++) {
        size_t big = k ? (1ull << 30) : (256ull << 20);
        int64_t pb = 0;
        int ra2 = sceKernelAllocateDirectMemory(0, total, big, 0x200000, 12, &pb), rm2 = -1;
        if (ra2 == 0) {
            void *va2 = NULL;
            rm2 = sceKernelMapDirectMemory(&va2, big, 0x3, 0, pb, 0x200000);
            if (rm2 == 0) sceKernelMunmap(va2, big);
            sceKernelReleaseDirectMemory(pb, big);
        }
        rt_logf("ps5: fresh %zu MiB: allocate %#x, map %#x\n", big >> 20, (unsigned)ra2, (unsigned)rm2);
    }
    rt_logf("ps5: fixed map in a fresh reservation: reserve %#x, map %#x; fresh libps5platform range: reserve %#x, "
            "commit %#x\n", (unsigned)rf, (unsigned)mf, (unsigned)lr, (unsigned)lc);
    rt_logf("ps5: direct memory: %lld MiB in all; largest free block %llu MiB (%#x); 64 KiB allocate %#x, map %#x\n",
            (long long)(total >> 20), (unsigned long long)(avail >> 20), (unsigned)ra, (unsigned)rb, (unsigned)rc);
}

int32_t sceKernelQueryMemoryProtection(void *address, void **start, void **end, uint32_t *protection);   // ps5/kernel.h

// The fault handler's: 1 when the access may be retried. A unit another thread backed between this fault and the lock
// counts when its page now allows the access; a page plat_mem_protect closed does not (the fault goes on).
// The last unit a fault could not back (runs 69, 73, 74c: a new 'pipe lib' thread faulted on its own lazy stack, and the
// report only showed the handler's own fault reading that stack): the crash report says it.
static volatile uint64_t lazy_fail_addr, lazy_fail_err;
// A unit lazily backed must read zeros: plat_mem_alloc's tables (pstate, the write watch's marks, memory.c's read-trap
// table) take a zero byte for "nothing". ps5_vrange_commit is not known to zero what it hands back (p103-de,
// 2026-11-19: "filling the trapped page failed" at 20 s, a trap the console never sets: a 1 in a table nobody wrote).
// Checked at each backing; a dirty unit is zeroed and counted. Under lazy_lock, before the unit counts as backed.
static uint64_t lazy_dirty_units;
static void lazy_zero_unit(uint64_t at) {
    const uint64_t *w = (const uint64_t *)(uintptr_t)at;
    size_t i = 0;
    while (i < UNIT / 8 && !w[i]) i++;
    if (i == UNIT / 8) return;
    memset((void *)(uintptr_t)at, 0, UNIT);
    uint64_t n = ++lazy_dirty_units;
    if (n <= 8 || !(n & (n - 1))) rt_logf("ps5: a lazily backed unit at %#llx came with data in it: zeroed (%llu so far)\n",
                                            (unsigned long long)at, (unsigned long long)n);
}

static int lazy_alloc_fault(uint64_t a, int write) {
    int n = __atomic_load_n(&lazy_n, __ATOMIC_ACQUIRE), ok = 0;
    for (int i = 0; i < n; i++) {
        Lazy *r = &lazy_r[i];
        uint64_t hi = __atomic_load_n(&r->hi, __ATOMIC_ACQUIRE);
        if (!hi || a < r->lo || a >= hi) continue;
        plat_mutex_lock(&lazy_lock);
        uint64_t u = (a - r->lo) / UNIT;
        if (r->hi == hi && !r->backed[u]) {
            int e = ps5_vrange_commit((void *)(uintptr_t)(r->lo + u * UNIT), UNIT, PS5_SHM_READ | PS5_SHM_WRITE);
            if (e == 0) lazy_zero_unit(r->lo + u * UNIT), r->backed[u] = 1, ok = 1;
            else lazy_fail_addr = a, lazy_fail_err = (uint64_t)(uint32_t)e;
        } else if (r->hi == hi) {
            void *s0, *e0;
            uint32_t prot = 0;
            ok = sceKernelQueryMemoryProtection((void *)(uintptr_t)a, &s0, &e0, &prot) == 0 &&
                 (prot & KPROT_READ) && (!write || (prot & KPROT_WRITE));
        }
        plat_mutex_unlock(&lazy_lock);
        return ok;
    }
    return 0;
}

// ---- reservations

static void ww_init(void);   // the soft write watch (below)

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    (void)watch;   // the soft write watch covers every guest address (plat_mem_written)
    if (addr % UNIT || !n || addr + n > PS_LIMIT) return 0;
    n = up(n, UNIT);
    // reservations in pieces of PW_PS5_RESERVE_MB (256 MiB), not the 16 GiB a fixed reservation may take: placing
    // 64 KiB units inside a reservation split many thousands of times failed with ENOMEM with memory free, while a
    // fresh reservation took them (console runs 16-20, 2026-11-18). Smaller pieces split fewer times each.
    static uint64_t piece;
    if (!piece) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_RESERVE_MB");
        uint64_t mb = e && atoll(e) > 0 ? (uint64_t)atoll(e) : 256;
        piece = up(mb << 20, UNIT) < PIECE ? up(mb << 20, UNIT) : PIECE;
        rt_logf("ps5: guest reservations in pieces of %llu MiB (PW_PS5_RESERVE_MB)\n", (unsigned long long)(piece >> 20));
    }
    plat_mutex_lock(&vm_lock);
    if (!pstate) pstate = ps5_lazy_alloc(PS_LIMIT / PG, 0);
    ww_init();   // before any game code: its stores mark (cpu.h)
    uint64_t done = 0;
    while (pstate && done < n) {
        uint64_t k = n - done < piece ? n - done : piece;
        if (ps5_vrange_reserve_at((void *)(uintptr_t)(addr + done), (size_t)k) != 0) break;
        done += k;
    }
    int ok = pstate && done == n;
    if (ok) ps_set(addr, n, PS_RESERVED);
    else
        for (uint64_t at = 0; at < done; at += piece)
            ps5_vrange_release((void *)(uintptr_t)(addr + at), (size_t)(done - at < piece ? done - at : piece));
    plat_mutex_unlock(&vm_lock);
    return ok;
}

void *plat_mem_alloc(size_t n) { return ps5_lazy_alloc(n, 0); }

// ---- guest memory in 2 MiB blocks. libps5platform backs a reservation in 64 KiB units, each its own mapping placed
// inside it; in the game, with ~17,200 mappings, placing one more inside the game's old, much split reservations failed
// with ENOMEM while 6 GB were free, a fresh reservation took one and so did a fresh libps5platform range (console runs
// 16-20, 2026-11-18). A 2 MiB block of the game's memory that a commit covers whole and that holds nothing yet is
// backed instead with one direct allocation mapped at once:
// one mapping where there were 32. Everything else (edges, blocks with units already in them) stays with
// libps5platform. PW_PS5_BIGCOMMIT=0 turns it off.
#define BIG (2ull << 20)
#define BIG_CAP (1u << 15)                     // 32768 blocks: 64 GiB of them
static uint64_t big_key[BIG_CAP];              // block address + 1; 0 empty, 1 a deleted slot
#define BIG_UNITS (BIG / UNIT)               // 32 units of 64 KiB a block
// Each unit's direct memory (-1: not backed). A block is ours whole, but only the units a commit reaches are backed:
// backing all 2 MiB at the first commit held 1.2 GB the game never committed after 9 minutes (console run 58: 7,026
// MiB of blocks, 5,791 readable, 1,204 never committed).
static int64_t big_unit[BIG_CAP][BIG_UNITS];
// (Port World) p207: 1:1 bit-exact cold guest-memory reclaimer (PW_PS5_RECLAIM, default 1):
//   U_NONE   = unbacked / decommitted
//   U_LIVE   = backed & mapped at va (big_unit >= 0)
//   U_PARKED = fixed reservation at va, phys kept in big_unit (>= 0) -> ~2 us warm-back on CPU touch
//   U_ZERO   = reclaimed all-zero unit (64 KiB -> 0 B), fixed reservation at va, phys released
//   U_PACKED = zstd-1 compressed blob in big_zblob/big_zlen (in flexible memory zpool), phys released
//   U_SWAPPED = (p271, fase 3) its 64 KiB (or its packed blob) in the swap store on the second internal drive, slot in
//               big_zblob (slot + 1), blob length in big_zlen (0: the raw unit); fixed reservation at va, phys released
enum { U_NONE = 0, U_LIVE = 1, U_PARKED = 2, U_ZERO = 3, U_PACKED = 4, U_RESTORING = 5, U_SWAPPED = 6 };
#define U_NOT_LIVE(st) ((st) == U_PARKED || (st) == U_ZERO || (st) == U_PACKED || (st) == U_RESTORING || (st) == U_SWAPPED)
static uint8_t big_state[BIG_CAP][BIG_UNITS];
static uint16_t big_gpu_pin[BIG_CAP][BIG_UNITS];   // >0 while inside a GPU-imported NVN pool (never touched by reclaimer)
static void *big_zblob[BIG_CAP][BIG_UNITS];
static uint16_t big_zlen[BIG_CAP][BIG_UNITS];
static uint32_t big_stamp[BIG_CAP][BIG_UNITS];     // seconds since boot: park time (U_PARKED) or hot-until (U_LIVE)
static uint32_t big_io[BIG_CAP][BIG_UNITS];        // p291: active syscall I/O window from ps5_mem_ensure_resident only
// (hoja de ruta de memoria, fase 3a) PW_PS5_INCOMP_PARK=1: an incompressible cold unit stays U_PARKED (its memory kept,
// a touch maps it back in ~2 us) instead of going back to U_LIVE with a 15-min cooldown, and is flagged here, so the
// reclaim line can count how many the game touches again, and how long after: the units a swap store would hold.
// Measurement only: no memory is given back.
static uint8_t big_incomp[BIG_CAP][BIG_UNITS];
static uint8_t big_texfree[BIG_CAP][BIG_UNITS];   // p282: parked from a free block of the texture heap
static uint32_t texfree_swap_s;   // p283: PW_PS5_TEXFREE_SWAP_S, 0 = the store's usual age
static uint64_t st_texfree_parked, st_texfree_swapped, st_texfree_discarded;
static uint8_t swap_back[BIG_CAP][BIG_UNITS];   // p274: read back from the swap store once: it is not swapped out again
static uint64_t st_incomp_parked, st_incomp_wake[4];   // woken under 60 s, 5 min, 15 min, later after parking
// (fase 3c) seconds since boot when the GPU side last named the unit as storage of a texture it holds its own copy of
// (vk_texture_census: mirrored, not GPU-written): the incompressible units' wakes are told apart by it.
static uint32_t big_tex[BIG_CAP][BIG_UNITS];
static uint64_t st_incomp_wake_tex[4];
static int incomp_park_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_INCOMP_PARK");
        on = e && *e && atoi(e) != 0;
    }
    return on;
}
static PlatMutex big_lock = PLAT_MUTEX_INIT;
static int big_on = -1;
int sceKernelUsleep(unsigned microseconds);
int32_t sceKernelMapFlexibleMemory(void **addr_in_out, size_t len, int prot, int flags);
static volatile int32_t big_holder;   // tid holding big_lock, for the wait report

// The game's memory carries the GPU bits in every mapping and protection (PW_PS5_GPU_ACCESS=0: CPU only):
// RADV imports host memory by granting the GPU access with a protection change
// (radv_ps5_buffer_from_ptr), and any later protection without the GPU bits would make the GPU fault on it. This lets
// the runtime import the game's pools and alias its textures to them (memory = import) instead of copying them.
static int gpu_bits = -1;
static int kp(int cpu) {   // a protection for the game's memory: cpu (KPROT_READ/WRITE bits), plus the GPU's when on
    if (gpu_bits < 0) {
        const char *cfg_get(const char *name);
        // off unless PW_PS5_GPU_ACCESS=1: with it on and memory = import the game stopped before nnMain and the
        // console dropped off the network (run 43, 2026-11-18); not yet known which of the two did it
        const char *e = cfg_get("PW_PS5_GPU_ACCESS");
        gpu_bits = e && *e == '1' ? KPROT_GPU : 0;
    }
    return cpu ? cpu | (cpu & KPROT_WRITE ? gpu_bits : gpu_bits & 0x10) : 0;
}

// big_lock with a report: a wait of 2 s says who holds it and who waits (console run 21, 2026-11-18: the game stopped
// before its first frame with this lock new, no fatal; a holder preempted while holding it would never let go).
// (Port World) The cost of backing the game's memory, for the heartbeat (ps5_log.c; auditar.md §3, hypothesis that
// it grows with the session): 64 KiB units backed (unit_back: allocate, map, zero, protect) and dropped, the time spent
// backing (and the longest), and the waits for big_lock. Cumulative except the maximum, which the beat takes and clears.
static volatile uint64_t st_unit_n, st_unit_ns, st_unit_max, st_drop_n, st_wait_n, st_wait_ns;
// The largest free block of direct memory, in MiB, for the heartbeat (P20: the fragmentation through a session)
uint64_t ps5_largest_free_mib(void) {
    int64_t sceKernelGetDirectMemorySize(void);
    int32_t sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
    int64_t at = 0;
    size_t avail = 0;
    if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &at, &avail) != 0) return 0;
    return avail >> 20;
}
static uint64_t ub_bytes_seen;   // M1: direct memory in the game's blocks (ub_bytes, read without big_lock)
static int64_t ub_low = -1;   // M1: the lowest direct memory address of a game's block (-1 none yet)
// (Port World) M1 diagnostic: direct memory free in all and in how many pieces, and where the game's blocks lie (the
// lowest address of one, in MiB), walking the allocated ranges as PS5 Longshot Plus does (host/ps5/win32_ps5.c
// direct_room_now; ~250 ranges, for the heartbeat once a minute).
uint64_t ps5_direct_free_mib(uint64_t *pieces, uint64_t *guest_low_mib, uint64_t *guest_mib) {
    struct { int64_t start, end; int type; } q;
    int sceKernelDirectMemoryQuery(int64_t offset, int flags, void *info, size_t size);
    int64_t sceKernelGetDirectMemorySize(void);
    const int64_t total = sceKernelGetDirectMemorySize();
    uint64_t held = 0, n = 0;
    int64_t off = 0, last_end = 0;
    while (off < total && sceKernelDirectMemoryQuery(off, 1, &q, sizeof q) == 0 && q.end > q.start) {
        if (q.start > last_end) n++;
        held += (uint64_t)(q.end - q.start), last_end = q.end, off = q.end;
    }
    if (last_end < total) n++;
    if (pieces) *pieces = n;
    if (guest_low_mib) *guest_low_mib = (uint64_t)__atomic_load_n(&ub_low, __ATOMIC_RELAXED) >> 20;
    if (guest_mib) *guest_mib = __atomic_load_n(&ub_bytes_seen, __ATOMIC_RELAXED) >> 20;
    return ((uint64_t)total - held) >> 20;
}
// P28 (PW_PS5_SPARE_MIB, 0 = off): a run of direct memory taken early, while the memory is still in one piece, and
// never mapped (no protection, no GPU bits: only the run is held). When an image or a staging buffer cannot be made
// (late in a long session no free run is large enough: the 1920x1080 target of the final picture failed with the
// largest free block at 26 MiB and the screen went black 2026-11-21), it is given back so the retry finds one
// large free run; the mem watch takes it again once a free run twice its size is back.
static int64_t spare_phys = -1;
static uint64_t spare_bytes, spare_used, spare_taken;
static int32_t spare_lock;
static uint64_t spare_size(void) {
    static int64_t mib = -1;
    if (mib < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_SPARE_MIB");
        mib = e && *e ? atoll(e) : 0;
        if (mib < 0) mib = 0;
        mib = (mib + 1) & ~1ll;   // whole 2 MiB
    }
    return (uint64_t)mib << 20;
}
// (hoja de ruta de memoria, fase 0g) PW_PS5_BALLAST_MIB=<MiB> (0 = off): direct memory held from the start and never
// mapped, as the spare run is, in runs of 16 MiB: the title plays with that much less, as it does hours into a session.
// A test that is clean with 1024 MiB of ballast has that margin. Taken once, on the mem watch's first tick; never given
// back. Worst case: the title runs out of memory and closes.
static uint64_t g_ballast_bytes;   // (fase 0) what ballast_once holds, for the cuadre line
// (27/11, fable.md P4) PW_PS5_BALLAST_FREE_S=<s>: the ballast goes back to the system that many seconds after boot, so
// the ladder can check that the free memory comes back to >= 1.500 MiB within 60 s and the F4/F5 stop
#define BALLAST_RUNS 256
static int64_t g_ballast_at[BALLAST_RUNS];
static uint32_t g_ballast_n;
static uint32_t ps5_now_s(void);   // below
static void ballast_release_tick(void) {
    static int32_t done;
    static int32_t when = -1;
    if (done) return;
    if (when < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_BALLAST_FREE_S");
        when = e && *e ? atoi(e) : 0;
    }
    if (when <= 0 || ps5_now_s() < (uint32_t)when || !__atomic_load_n(&g_ballast_bytes, __ATOMIC_ACQUIRE)) return;
    done = 1;
    int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
    uint64_t back = 0;
    for (uint32_t i = 0; i < g_ballast_n; i++)
        if (sceKernelReleaseDirectMemory(g_ballast_at[i], 16ull << 20) == 0) back += 16ull << 20;
    __atomic_store_n(&g_ballast_bytes, 0, __ATOMIC_RELEASE);
    rt_logf("ps5: ballast released at %u s: %llu MiB back; free now %llu MiB\n", ps5_now_s(),
            (unsigned long long)(back >> 20), (unsigned long long)ps5_direct_free_mib(NULL, NULL, NULL));
}
static void ballast_once(void) {
    static int32_t done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    const char *cfg_get(const char *name);
    const char *e = cfg_get("PW_PS5_BALLAST_MIB");
    int64_t mib = e && *e ? atoll(e) : 0;
    if (mib <= 0) return;
    int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
    int64_t sceKernelGetDirectMemorySize(void);
    uint64_t held = 0, run = 16ull << 20, want = (uint64_t)mib << 20;
    while (held < want) {
        int64_t at = -1;
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), run, 0x200000, 12, &at) != 0) break;
        if (g_ballast_n < BALLAST_RUNS) g_ballast_at[g_ballast_n++] = at;   // (P4) kept to give it back
        held += run;
    }
    __atomic_store_n(&g_ballast_bytes, held, __ATOMIC_RELAXED);
    rt_logf("ps5: ballast %llu of %lld MiB of direct memory held (PW_PS5_BALLAST_MIB); free now %llu MiB\n",
            (unsigned long long)(held >> 20), (long long)mib, (unsigned long long)ps5_direct_free_mib(NULL, NULL, NULL));
}

void ps5_spare_tick(void) {   // gfx/vk/mem/vk_mem_log.c mem watch, every 500 ms
    ballast_once();
    ballast_release_tick();
    uint64_t want = spare_size();
    if (!want || __atomic_load_n(&spare_phys, __ATOMIC_ACQUIRE) >= 0) return;
    if (spare_taken && ps5_largest_free_mib() < 2 * (want >> 20)) return;   // the first time, whatever is there
    if (__atomic_exchange_n(&spare_lock, 1, __ATOMIC_ACQUIRE)) return;
    int64_t at = -1;
    int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
    int64_t sceKernelGetDirectMemorySize(void);
    if (spare_phys < 0 && sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), want, 0x200000, 12, &at) == 0) {
        spare_bytes = want, spare_taken++;
        __atomic_store_n(&spare_phys, at, __ATOMIC_RELEASE);
        rt_logf("ps5: spare run of %llu MiB held (PW_PS5_SPARE_MIB; taken %llu times, used %llu)\n",
                (unsigned long long)(want >> 20), (unsigned long long)spare_taken, (unsigned long long)spare_used);
    }
    __atomic_store_n(&spare_lock, 0, __ATOMIC_RELEASE);
}
int ps5_spare_release(const char *why) {   // 1 if a held run was given back
    if (__atomic_load_n(&spare_phys, __ATOMIC_ACQUIRE) < 0) return 0;
    while (__atomic_exchange_n(&spare_lock, 1, __ATOMIC_ACQUIRE)) sceKernelUsleep(100);
    int64_t at = spare_phys;
    int done = 0;
    if (at >= 0) {
        int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
        done = sceKernelReleaseDirectMemory(at, spare_bytes) == 0;
        if (done) spare_used++;
        __atomic_store_n(&spare_phys, -1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&spare_lock, 0, __ATOMIC_RELEASE);
    if (done) rt_logf("ps5: spare run of %llu MiB given back for %s (largest free block now %llu MiB)\n",
                      (unsigned long long)(spare_bytes >> 20), why, (unsigned long long)ps5_largest_free_mib());
    return done;
}
void ps5_unit_stats(uint64_t s[6]) {
    s[0] = __atomic_load_n(&st_unit_n, __ATOMIC_RELAXED), s[1] = __atomic_load_n(&st_unit_ns, __ATOMIC_RELAXED);
    s[2] = __atomic_exchange_n(&st_unit_max, 0, __ATOMIC_RELAXED), s[3] = __atomic_load_n(&st_drop_n, __ATOMIC_RELAXED);
    s[4] = __atomic_load_n(&st_wait_n, __ATOMIC_RELAXED), s[5] = __atomic_load_n(&st_wait_ns, __ATOMIC_RELAXED);
}

static void big_enter(void) {
    uint64_t t0 = 0;
    int said = 0;
    while (!plat_mutex_trylock(&big_lock)) {
        if (!t0) t0 = plat_now_ns();
        else if (!said && plat_now_ns() - t0 > 2000000000ull) {
            said = 1;
            char name[32] = "?";
            int pthread_getname_np(pthread_t, char *, size_t);
            pthread_getname_np(pthread_self(), name, sizeof name);
            rt_logf("ps5: big_lock: thread '%s' (tid %d) waiting 2 s, held by tid %d\n", name,
                    (int)pthread_getthreadid_np(), (int)big_holder);
        }
        sceKernelUsleep(200);
    }
    if (t0) __atomic_add_fetch(&st_wait_n, 1, __ATOMIC_RELAXED),
            __atomic_add_fetch(&st_wait_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
    big_holder = (int32_t)pthread_getthreadid_np();
}

static void big_leave(void) {
    big_holder = 0;
    plat_mutex_unlock(&big_lock);
}

int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int32_t sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
int32_t sceKernelReserveVirtualRange(void **, size_t, int, size_t);
int64_t sceKernelGetDirectMemorySize(void);

static uint32_t big_slot(uint64_t b) { return (uint32_t)((b >> 21) * 0x9E3779B97F4A7C15ull >> 49) & (BIG_CAP - 1); }

static int32_t big_find_idx(uint64_t b) {   // under big_lock
    for (uint32_t i = big_slot(b), k = 0; k < BIG_CAP; i = (i + 1) & (BIG_CAP - 1), k++) {
        if (big_key[i] == b + 1) return (int32_t)i;
        if (!big_key[i]) return -1;
    }
    return -1;
}

// (fase 3c) the GPU side names [addr, addr + n) as storage of a texture it holds its own copy of; every 10 s from
// vk_texture_census (tex lock held; big_lock is never held while taking the tex lock, so the order is safe).
static uint32_t ps5_now_s(void);   // below
void ps5_mem_note_tex(uint64_t addr, uint64_t n) {
    if (big_on <= 0 || !n) return;
    uint32_t now = ps5_now_s();
    uint64_t lo = addr & ~(uint64_t)(UNIT - 1), hi = (addr + n + UNIT - 1) & ~(uint64_t)(UNIT - 1);
    big_enter();
    for (uint64_t s = lo; s < hi;) {
        uint64_t b = s & ~(BIG - 1), e = b + BIG < hi ? b + BIG : hi;
        int32_t idx = big_find_idx(b);
        if (idx >= 0)
            for (uint32_t u = (uint32_t)((s - b) / UNIT); b + (uint64_t)u * UNIT < e; u++) big_tex[idx][u] = now;
        s = e;
    }
    big_leave();
}

static int64_t *big_find(uint64_t b) {   // under big_lock
    int32_t i = big_find_idx(b);
    return i >= 0 ? big_unit[i] : NULL;
}

static int32_t big_put_idx(uint64_t b) {   // under big_lock: the block ours, no unit backed yet
    if (big_n >= BIG_CAP * 3 / 4) return -1;
    for (uint32_t i = big_slot(b);; i = (i + 1) & (BIG_CAP - 1))
        if (big_key[i] <= 1) {
            big_key[i] = b + 1, big_n++;
            for (uint32_t u = 0; u < BIG_UNITS; u++) {
                swap_back[i][u] = 0;   // p274
                big_unit[i][u] = -1;
                big_state[i][u] = U_NONE;
                big_gpu_pin[i][u] = 0;
                big_zblob[i][u] = NULL;
                big_zlen[i][u] = 0;
                big_stamp[i][u] = 0;
                big_io[i][u] = 0;
                big_incomp[i][u] = 0;
                big_texfree[i][u] = 0;
                big_tex[i][u] = 0;
            }
            return (int32_t)i;
        }
}

static void big_del(uint64_t b) {   // under big_lock
    for (uint32_t i = big_slot(b), k = 0; k < BIG_CAP; i = (i + 1) & (BIG_CAP - 1), k++) {
        if (big_key[i] == b + 1) {
            big_key[i] = 1, big_n--;   // a deleted slot keeps later probes going
            return;
        }
        if (!big_key[i]) return;
    }
}

static int block_empty(uint64_t b) {   // every guest page of the block reserved (inside a reservation), none committed by
    if (!pstate || b + BIG > PS_LIMIT) return 0;   // libps5platform: the whole block can be ours
    for (uint64_t p = b; p < b + BIG; p += PG)
        if (pstate[p / PG] != PS_RESERVED) return 0;
    return 1;
}

// A unit of a block backed: one direct allocation of 64 KiB mapped at its place with the game's protection (and the
// GPU's bits, as before for whole blocks: test A, run 45), zeroed and closed; a commit then opens what it asks. Under
// big_lock. The alignments libps5platform passes (64 KiB allocation, 16 KiB map): a larger map alignment may give large
// pages, under which the game's 16 KiB protections (guards, read-only data) would not hold (console runs 21-23 hung).
static int unit_back_do(uint64_t at_addr, int64_t *slot, uint32_t owner);
static int unit_back(uint64_t at_addr, int64_t *slot, uint32_t owner) {
    uint64_t t0 = plat_now_ns();
    int ok = unit_back_do(at_addr, slot, owner);
    uint64_t dt = plat_now_ns() - t0, m = __atomic_load_n(&st_unit_max, __ATOMIC_RELAXED);
    __atomic_add_fetch(&st_unit_n, 1, __ATOMIC_RELAXED), __atomic_add_fetch(&st_unit_ns, dt, __ATOMIC_RELAXED);
    while (dt > m && !__atomic_compare_exchange_n(&st_unit_max, &m, dt, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return ok;
}
// (Port World) PW_PS5_UNIT_BLOCKS (default 1; 0: one direct allocation per unit and each released when dropped, as
// before). The direct memory under the game's units comes from blocks of UBLOCK (halved down to one unit when none
// fits), cut unit after unit, and a unit the game gives back goes to a list of our own that the next units take first,
// not back to the kernel. As PS5 Longshot does (host/ps5/win32_ps5.c direct_take and its free_units; GPL-3 like this
// layer). Why: with one allocation per unit and each released on drop, tens of thousands of 64 KiB pieces came and
// went through a session and the direct memory ended in pieces: p146 and p148 (20/11) ended on a 53 MB staging buffer
// with ~850 MiB free and "largest free block 49 MiB" (Longshot: 842 MiB free in 203 pieces). The same calls, memory type
// and protections as before; only the size asked and that a drop keeps the memory. Under big_lock.
// (Port World) p207/p208: 4 MiB refcounted releasable direct-memory slabs (PW_PS5_UNIT_BLOCKS, default 1).
// Each slab holds 64 x 64 KiB units cut from the top of direct memory (ps5_unit_top); units are allocated in forward
// physical order (ctzll) so the kernel coalesces adjacent vm_map_entry mappings, and whenever a slab drains to 0 live
// units (and has no active background scan pin), the whole 4 MiB slab is returned to PS5 direct memory in one clean
// piece (keeping 256 free units = 16 MiB in reserve so normal alloc/free never churns syscalls). Under big_lock.
#define SLAB_BYTES (4ull << 20)
#define SLAB_SHIFT 22u
#define SLAB_UNITS 64u
#define SLAB_MAX 4096u
typedef struct {
    int64_t phys;
    uint32_t size;
    uint16_t nunits;
    uint16_t used;
    uint16_t scan_pin;
    uint8_t pin_only;     // p292: 1 = holds GPU-pinned / stack / module units only, keeping CPU slabs 100% compactable
    uint64_t free_mask;   // bit u == 1 -> unit u is free
} Slab;
static Slab g_slabs[SLAB_MAX];
static uint32_t g_slab_owner[SLAB_MAX][SLAB_UNITS];   // ((big_idx << 5) | big_u) + 1; 0 = free/untracked (1 MiB BSS)
static int16_t g_slab_by_4m[SLAB_MAX];   // fast O(1) hint indexed by phys >> 22 (+1; 0 = none)
static int32_t g_slab_cur = -1, g_slab_pin_cur = -1;
static uint64_t ub_blocks, ub_bytes, ufree_n, ufree_pin_n, g_pin_migrated;
static uint64_t g_slabs_released, g_slabs_released_bytes, g_slabs_compacted;

static int unit_blocks(void) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_UNIT_BLOCKS");
        on = !e || !*e || atoi(e) != 0;
        rt_logf("ps5: guest units %s (PW_PS5_UNIT_BLOCKS)\n",
                on ? "cut from releasable 4 MiB direct-memory slabs (p208)" : "one direct allocation each");
    }
    return on;
}
// (Port World) M1 (PW_PS5_UNIT_TOP, default 0): the game's blocks from the top of direct memory. RADV and our images take
// theirs first fit from the bottom (radv_ps5_platform.c: search from 0); the game's 4 MiB slabs come from the top so
// each kind stays on its own side and the free memory in one run between them.
#define TOP_STEP (256ll << 20)
static int unit_top(void) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_UNIT_TOP");
        on = e && *e && atoi(e) != 0;
        if (on) rt_logf("ps5: the game's memory blocks from the top of direct memory (PW_PS5_UNIT_TOP)\n");
    }
    return on;
}
// (fase 2, hueco mayor) The contiguous direct memory our own code asks for: the largest single request so far and the
// requests no free range could take, for the game's blocks (block_alloc) and the C heap / shm (ps5p_allocate_direct).
// RADV no longer needs one range per buffer (PS5_Mesa 53cc83ff: chunks), so these are what the largest free block is for.
static uint64_t contig_blk_max, contig_blk_fail, contig_heap_max, contig_heap_fail;
static void contig_note(uint64_t *mx, uint64_t bytes) {
    uint64_t m = __atomic_load_n(mx, __ATOMIC_RELAXED);
    while (bytes > m && !__atomic_compare_exchange_n(mx, &m, bytes, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
static int block_alloc(uint64_t size, int64_t *at) {   // 0 on success, as sceKernelAllocateDirectMemory
    const int64_t total = sceKernelGetDirectMemorySize();
    contig_note(&contig_blk_max, size);
    if (!unit_top()) {
        int r = sceKernelAllocateDirectMemory(0, total, size, UNIT, 12, at);
        if (r) __atomic_add_fetch(&contig_blk_fail, 1, __ATOMIC_RELAXED);
        return r;
    }
    for (int64_t start = total - TOP_STEP;; start -= TOP_STEP) {
        if (start < 0) start = 0;
        if (sceKernelAllocateDirectMemory(start, total, size, UNIT, 12, at) == 0) return 0;
        if (!start) { __atomic_add_fetch(&contig_blk_fail, 1, __ATOMIC_RELAXED); return -1; }
    }
}

// p215 (M2-2ZONES): route libps5platform's C-heap & shm direct-memory allocations top-down (--wrap=ps5p_allocate_direct)
// so long-lived CPU heap segments pack at the top of the 12 GiB pool with guest slabs & zpool instead of landing
// bottom-up between RADV's Vulkan textures and shattering largest_free_block. Safe before main() (no malloc, no cfg_get).
static int64_t g_heap_top_lo = INT64_MAX;
static uint64_t g_heap_top_cnt;
// (hoja de ruta de memoria, fase 0c) What the driver holds, by kind, without changing it: RADV's PS5 layer gives every
// buffer (VkDeviceMemory, VMA blocks, command streams, rings, shader arenas) through radv_ps5_memory_alloc and takes it
// back with radv_ps5_memory_free; both are wrapped at link time (ps5/toolchain/link_title.sh). The calls come from other
// objects of the archive (radv_ps5_bo.c, radv_ps5_cs.c, radv_ps5_winsys.c), which the wrap reaches; the platform file's
// own fallbacks do not count. Only the first two fields of PS5_Mesa 75238ae's struct radv_ps5_memory are read
// (cpu, bytes). Classes: [0] 32-bit window (command streams, rings, descriptors), then by size: [1] <= 64 KiB,
// [2] <= 2 MiB, [3] <= 8 MiB, [4] <= 32 MiB, [5] larger. Live count and bytes, and the peak bytes.
struct pw_radv_memory_head { uint8_t *cpu; uint64_t bytes; };
// p269 (fable.md P6): up to four of RADV's own big buffers, watched for the pages that left zero (ps5_radv_big_log)
static uint8_t *radv_big_cpu[4];
static uint64_t radv_big_bytes[4];
void ps5_radv_big_log(void) {   // once a minute (ps5_heapprof_log): pages of 64 KiB with a non-zero word (sampled)
    for (int i = 0; i < 4; i++) {
        uint8_t *p = __atomic_load_n(&radv_big_cpu[i], __ATOMIC_ACQUIRE);
        if (!p) continue;
        uint64_t pages = radv_big_bytes[i] >> 16, used = 0;
        for (uint64_t pg = 0; pg < pages; pg++) {
            const uint64_t *w = (const uint64_t *)(p + (pg << 16));
            for (uint32_t k = 0; k < 8192; k += 32)   // one word every 256 bytes
                if (w[k]) { used++; break; }
        }
        rt_logf("ps5: radv big buffer %d (%llu MiB at %p): %llu of %llu pages of 64 KiB not zero\n", i,
                (unsigned long long)(radv_big_bytes[i] >> 20), (void *)p, (unsigned long long)used,
                (unsigned long long)pages);
    }
}
static uint64_t radv_n[6], radv_b[6], radv_peak[6], radv_fail;
// (hoja de memoria, fase 2) Who owns each 64 KiB page of direct memory that RADV holds, one bit per page (12 GiB:
// 24 KiB), so the holes probe (ps5_holes_log) can say between whose allocations the free memory lies. Diagnostic only:
// the third field of PS5_Mesa's struct radv_ps5_memory is the direct-memory offset (-1 on the host).
// PS5_Mesa 75238ae (mesa7523): physical is -1 when several 2 MiB-aligned chunks back the buffer (53cc83ff82b,
// radv_ps5_memory_alloc_chunked: when no single free range fits); then chunks/chunk_count follow it.
struct pw_radv_chunk { int64_t physical; uint64_t offset, bytes; };
struct pw_radv_memory_full { uint8_t *cpu; uint64_t bytes; int64_t physical; struct pw_radv_chunk *chunks; uint32_t chunk_count; };
static uint64_t radv_chunked_n, radv_chunked_b, radv_chunked_pieces;   // live buffers made of chunks, bytes, chunks
#define OWN_PAGES (16ull << 30 >> 16)
static uint64_t radv_owner[OWN_PAGES / 64];
static void radv_owner_mark1(int64_t physical, uint64_t bytes, int on);
static void radv_owner_mark(const struct pw_radv_memory_full *m, int on) {
    if (m->physical >= 0) { radv_owner_mark1(m->physical, m->bytes, on); return; }
    if (!m->chunks || !m->chunk_count) return;
    for (uint32_t i = 0; i < m->chunk_count && i < 4096; i++) radv_owner_mark1(m->chunks[i].physical, m->chunks[i].bytes, on);
    int64_t d = on ? 1 : -1;
    __atomic_add_fetch(&radv_chunked_n, (uint64_t)d, __ATOMIC_RELAXED);
    __atomic_add_fetch(&radv_chunked_b, on ? m->bytes : -m->bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&radv_chunked_pieces, on ? (uint64_t)m->chunk_count : -(uint64_t)m->chunk_count, __ATOMIC_RELAXED);
}
static void radv_owner_mark1(int64_t physical, uint64_t bytes, int on) {
    if (physical < 0) return;
    for (uint64_t pg = (uint64_t)physical >> 16, end = ((uint64_t)physical + bytes + 0xffff) >> 16; pg < end && pg < OWN_PAGES; pg++) {
        if (on) __atomic_or_fetch(&radv_owner[pg / 64], 1ull << (pg % 64), __ATOMIC_RELAXED);
        else __atomic_and_fetch(&radv_owner[pg / 64], ~(1ull << (pg % 64)), __ATOMIC_RELAXED);
    }
}
static int radv_class(uint64_t bytes, int window32) {
    return window32 ? 0 : bytes <= (64u << 10) ? 1 : bytes <= (2u << 20) ? 2 : bytes <= (8u << 20) ? 3 : bytes <= (32u << 20) ? 4 : 5;
}
// (fase 2, «quién pide la memoria del controlador») RADV's buffers by the code that asked for them: on each
// radv_ps5_memory_alloc, the first four code addresses found on the stack above the wrap (RADV goes without frame
// pointers, so a scan, not a walk) make a site; live count and bytes per site, and which site each buffer came from (by
// its CPU address) so the free takes it off. mkw+offsets for llvm-addr2line on mkw.elf. Diagnostic only.
// PW_RSITE_PROBE 1 brings it back; off since p243 (its 2 MiB table answered the question, fase 2 closing).
#ifndef PW_RSITE_PROBE
#define PW_RSITE_PROBE 0
#endif
#if PW_RSITE_PROBE
#define RSITE_MAX 96
extern _Thread_local int pw_vk_alloc_tag;   // vk_device.c: 1 VMA's vkAllocateMemory, 2 ours (vk_mem_back.c), 0 neither
#define RLIVE_BITS 17
static struct { uint64_t w[6]; uint64_t n, b, peak; } rsite[RSITE_MAX];
static int rsite_n;
static struct { uintptr_t cpu; int16_t site; } rlive[1u << RLIVE_BITS];
static PlatMutex rsite_mx = PLAT_MUTEX_INIT;
static uint32_t rlive_slot(uintptr_t cpu) { return (uint32_t)((cpu >> 16) * 0x9E3779B97F4A7C15ull >> (64 - RLIVE_BITS)); }
__attribute__((noinline)) static void rsite_note(uintptr_t cpu, uint64_t bytes) {
    uint64_t w[6] = {0};
    // only RADV's code (p239: sizes such as 0x3c00000 passed for code addresses): mkw+0x11700000 up to the end of the
    // text (radv_gs_compute_setup at 0x1178b1a0 ... RADV last), each address once, up to four; the text is not read
    // (execute-only). p241: w[4] says who called vkAllocateMemory (pw_vk_alloc_tag: 1 VMA, 2 our own pools, 0 none:
    // RADV's own buffers), since its callers lie outside RADV and the stack scan cannot tell them from sizes.
    const uint64_t exe = plat_exe_base(), lo = 0x11700000ull, text = 0x11da8f25ull;
    const uint64_t *sp = (const uint64_t *)__builtin_frame_address(0);
    for (int i = 0, got = 0; i < 400 && got < 4; i++) {
        uint64_t o = sp[i] - exe;
        if (sp[i] <= exe || o < lo || o >= text || (got && w[got - 1] == o)) continue;
        w[got++] = o;
    }
    w[4] = (uint64_t)pw_vk_alloc_tag;
    plat_mutex_lock(&rsite_mx);
    int k = 0;
    while (k < rsite_n && memcmp(rsite[k].w, w, sizeof w)) k++;
    if (k == rsite_n) {
        if (rsite_n < RSITE_MAX) memcpy(rsite[rsite_n].w, w, sizeof w), rsite_n++;
        else k = RSITE_MAX - 1;   // the last site takes the overflow
    }
    rsite[k].n++, rsite[k].b += bytes;
    if (rsite[k].b > rsite[k].peak) rsite[k].peak = rsite[k].b;
    for (uint32_t j = rlive_slot(cpu), t = 0; t < (1u << RLIVE_BITS); t++, j = (j + 1) & ((1u << RLIVE_BITS) - 1))
        if (!rlive[j].cpu || rlive[j].cpu == (uintptr_t)1) { rlive[j].cpu = cpu, rlive[j].site = (int16_t)k; break; }
    plat_mutex_unlock(&rsite_mx);
}
static void rsite_drop(uintptr_t cpu, uint64_t bytes) {
    plat_mutex_lock(&rsite_mx);
    for (uint32_t j = rlive_slot(cpu), t = 0; t < (1u << RLIVE_BITS) && rlive[j].cpu; t++, j = (j + 1) & ((1u << RLIVE_BITS) - 1))
        if (rlive[j].cpu == cpu) {
            int k = rlive[j].site;
            rsite[k].n--, rsite[k].b -= bytes;
            rlive[j].cpu = (uintptr_t)1;   // a tombstone keeps the probe chains
            break;
        }
    plat_mutex_unlock(&rsite_mx);
}
// Once a minute with the holes: the eight sites holding most, live MiB (peak) and count, and their four addresses.
static void rsite_log(const char *tag) {
    int idx[RSITE_MAX], n;
    plat_mutex_lock(&rsite_mx);
    n = rsite_n;
    for (int i = 0; i < n; i++) idx[i] = i;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (rsite[idx[j]].b > rsite[idx[i]].b) { int t = idx[i]; idx[i] = idx[j], idx[j] = t; }
    char line[2000];
    int w = snprintf(line, sizeof line, "mem: radv sites %s t=%u (%d sites):", tag, ps5_now_s(), n);
    for (int r = 0; r < n && r < 10 && w < (int)sizeof line - 120; r++) {
        int k = idx[r];
        w += snprintf(line + w, sizeof line - (size_t)w, " [%llu MiB (peak %llu) x%llu %#llx %#llx %#llx %#llx %#llx %#llx]",
                      (unsigned long long)(rsite[k].b >> 20), (unsigned long long)(rsite[k].peak >> 20),
                      (unsigned long long)rsite[k].n, (unsigned long long)rsite[k].w[0], (unsigned long long)rsite[k].w[1],
                      (unsigned long long)rsite[k].w[2], (unsigned long long)rsite[k].w[3], (unsigned long long)rsite[k].w[4],
                      (unsigned long long)rsite[k].w[5]);
    }
    plat_mutex_unlock(&rsite_mx);
    rt_logf("%s\n", line);
}
#else
static inline void rsite_note(uintptr_t cpu, uint64_t bytes) { (void)cpu, (void)bytes; }
static inline void rsite_drop(uintptr_t cpu, uint64_t bytes) { (void)cpu, (void)bytes; }
static inline void rsite_log(const char *tag) { (void)tag; }
#endif
_Bool __real_radv_ps5_memory_alloc(uint64_t bytes, uint64_t alignment, _Bool window32, void *out);
_Bool __wrap_radv_ps5_memory_alloc(uint64_t bytes, uint64_t alignment, _Bool window32, void *out) {
    (void)window32;
    _Bool ok = __real_radv_ps5_memory_alloc(bytes, alignment, window32, out);
    if (!ok) { __atomic_add_fetch(&radv_fail, 1, __ATOMIC_RELAXED); return ok; }
    const struct pw_radv_memory_head *h = out;
    uint64_t got = h->bytes;
    int k = radv_class(got, (uintptr_t)h->cpu < (4ull << 30));   // the same rule as the free's: by address
    radv_owner_mark((const struct pw_radv_memory_full *)out, 1);
    rsite_note((uintptr_t)h->cpu, got);
    {   // (fase 4.5, p267) every buffer of 32 MiB or more RADV asks for itself (not VMA's, not our pools), once, with
        // the time since boot: which fixed reserves are made and when (the mesh ring of 128 MiB, the zero block)
        extern _Thread_local int pw_vk_alloc_tag;
        if (got >= (32ull << 20) && !pw_vk_alloc_tag) {
            // p269 (fable.md P6): the call site inside RADV (mkw+offset for llvm-addr2line) and, when the CPU maps it,
            // the buffer is kept to count the 64 KiB pages that are no longer zero (its real use; ps5_radv_big_log)
            uint64_t ra = (uint64_t)(uintptr_t)__builtin_return_address(0) - plat_exe_base();
            rt_logf("ps5: radv own buffer of %llu MiB at %u s (window32 %d, align %#llx, from mkw+%#llx, cpu %p)\n",
                    (unsigned long long)(got >> 20), ps5_now_s(), (int)window32, (unsigned long long)alignment,
                    (unsigned long long)ra, (void *)h->cpu);
            for (int i = 0; i < 4; i++)
                if (!__atomic_load_n(&radv_big_cpu[i], __ATOMIC_RELAXED) && h->cpu) {
                    radv_big_bytes[i] = got;
                    __atomic_store_n(&radv_big_cpu[i], h->cpu, __ATOMIC_RELEASE);
                    break;
                }
        }
    }
    __atomic_add_fetch(&radv_n[k], 1, __ATOMIC_RELAXED);
    uint64_t now = __atomic_add_fetch(&radv_b[k], got, __ATOMIC_RELAXED);
    if (now > __atomic_load_n(&radv_peak[k], __ATOMIC_RELAXED)) __atomic_store_n(&radv_peak[k], now, __ATOMIC_RELAXED);
    return ok;
}
void __real_radv_ps5_memory_free(void *memory);
void __wrap_radv_ps5_memory_free(void *memory) {
    const struct pw_radv_memory_head *m = memory;
    if (m && m->bytes) {
        int k = radv_class(m->bytes, (uintptr_t)m->cpu < (4ull << 30));
        radv_owner_mark((const struct pw_radv_memory_full *)memory, 0);
        rsite_drop((uintptr_t)m->cpu, m->bytes);
        __atomic_sub_fetch(&radv_n[k], 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&radv_b[k], m->bytes, __ATOMIC_RELAXED);
    }
    __real_radv_ps5_memory_free(memory);
}
void ps5_radv_mem_stats(uint64_t n[6], uint64_t bytes[6], uint64_t peak[6], uint64_t *fail) {
    for (int k = 0; k < 6; k++)
        n[k] = __atomic_load_n(&radv_n[k], __ATOMIC_RELAXED), bytes[k] = __atomic_load_n(&radv_b[k], __ATOMIC_RELAXED),
        peak[k] = __atomic_load_n(&radv_peak[k], __ATOMIC_RELAXED);
    *fail = __atomic_load_n(&radv_fail, __ATOMIC_RELAXED);
}

int32_t __real_ps5p_allocate_direct(size_t bytes, int64_t *out);
int32_t __wrap_ps5p_allocate_direct(size_t bytes, int64_t *out) {
    contig_note(&contig_heap_max, bytes);
    if (bytes && out) {
        const int64_t total = sceKernelGetDirectMemorySize();
        if (total > 0 && (int64_t)bytes <= total) {
            int64_t step = (int64_t)bytes > TOP_STEP ? (int64_t)bytes : TOP_STEP;
            for (int64_t start = total - step;; start -= step) {
                if (start < 0) start = 0;
                if (sceKernelAllocateDirectMemory(start, total, bytes, 0x10000, 12, out) == 0) {
                    __atomic_fetch_add(&g_heap_top_cnt, 1, __ATOMIC_RELAXED);
                    int64_t cur = __atomic_load_n(&g_heap_top_lo, __ATOMIC_RELAXED);
                    while (*out < cur && !__atomic_compare_exchange_n(&g_heap_top_lo, &cur, *out, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
                    return 0;
                }
                if (!start) break;
            }
        }
    }
    int32_t r = __real_ps5p_allocate_direct(bytes, out);
    if (r) __atomic_add_fetch(&contig_heap_fail, 1, __ATOMIC_RELAXED);
    return r;
}
static int32_t slab_find_locked(int64_t phys) {
    uint64_t idx4 = (uint64_t)phys >> SLAB_SHIFT;
    if (idx4 < SLAB_MAX) {
        int32_t h = (int32_t)g_slab_by_4m[idx4] - 1;
        if (h >= 0 && g_slabs[h].size && phys >= g_slabs[h].phys && phys < g_slabs[h].phys + (int64_t)g_slabs[h].size)
            return h;
    }
    for (uint32_t i = 0; i < SLAB_MAX; i++)
        if (g_slabs[i].size && phys >= g_slabs[i].phys && phys < g_slabs[i].phys + (int64_t)g_slabs[i].size)
            return (int32_t)i;
    return -1;
}
static void slab_try_release_locked(int32_t si) {
    Slab *s = &g_slabs[si];
    if (!s->size || s->used || s->scan_pin) return;
    // Keep at least 128 CPU free units (~8 MiB) in reserve across CPU slabs (and 64 pin units across pin_only slabs).
    uint64_t cpu_free = ufree_n >= ufree_pin_n ? ufree_n - ufree_pin_n : 0;
    if (!s->pin_only && cpu_free < (uint64_t)s->nunits + 128u) return;
    if (s->pin_only && ufree_pin_n < (uint64_t)s->nunits + 64u) return;
    int64_t p = s->phys;
    uint32_t sz = s->size;
    uint16_t nu = s->nunits;
    uint8_t was_pin = s->pin_only;
    uint64_t idx4 = (uint64_t)p >> SLAB_SHIFT;
    if (idx4 < SLAB_MAX && g_slab_by_4m[idx4] == si + 1) g_slab_by_4m[idx4] = 0;
    if (g_slab_cur == si) g_slab_cur = -1;
    if (g_slab_pin_cur == si) g_slab_pin_cur = -1;
    s->phys = 0, s->size = 0, s->nunits = 0, s->pin_only = 0, s->free_mask = 0;
    ufree_n -= nu;
    if (was_pin) ufree_pin_n = ufree_pin_n >= nu ? ufree_pin_n - nu : 0;
    ub_bytes -= sz;
    __atomic_store_n(&ub_bytes_seen, ub_bytes, __ATOMIC_RELAXED);
    g_slabs_released++;
    g_slabs_released_bytes += sz;
    sceKernelReleaseDirectMemory(p, sz);
}
static int64_t slab_take_from_locked(int32_t si, uint32_t owner) {
    Slab *s = &g_slabs[si];
    uint32_t u = (uint32_t)__builtin_ctzll(s->free_mask);
    s->free_mask &= ~(1ull << u);
    s->used++;
    ufree_n--;
    if (s->pin_only) {
        if (ufree_pin_n) ufree_pin_n--;
        g_slab_pin_cur = si;
    } else {
        g_slab_cur = si;
    }
    g_slab_owner[si][u] = owner;
    return s->phys + (int64_t)((uint64_t)u * UNIT);
}
static int64_t unit_take_kind(int32_t avoid_si, uint32_t owner, int no_new_slab, int want_pin) {   // big_lock held
    int64_t at = 0;
    want_pin = want_pin ? 1 : 0;
    if (!unit_blocks()) return no_new_slab ? -1 : sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), UNIT, UNIT, 12, &at) ? -1 : at;
    int32_t cur = want_pin ? g_slab_pin_cur : g_slab_cur;
    if (avoid_si < 0 && cur >= 0 && g_slabs[cur].size && g_slabs[cur].pin_only == want_pin &&
        g_slabs[cur].used < g_slabs[cur].nunits)
        return slab_take_from_locked(cur, owner);
    // Pick the fullest (and highest-phys on tie) non-full slab of the matching kind so lower/sparser slabs drain to 0.
    int32_t best = -1;
    uint16_t best_used = 0;
    int64_t best_phys = -1;
    int32_t empty_slot = -1;
    for (uint32_t i = 0; i < SLAB_MAX; i++) {
        if (!g_slabs[i].size) { if (empty_slot < 0) empty_slot = (int32_t)i; continue; }
        if ((int32_t)i == avoid_si || g_slabs[i].pin_only != want_pin) continue;
        if (g_slabs[i].used < g_slabs[i].nunits &&
            (best < 0 || g_slabs[i].used > best_used ||
             (g_slabs[i].used == best_used && g_slabs[i].phys > best_phys))) {
            best = (int32_t)i;
            best_used = g_slabs[i].used;
            best_phys = g_slabs[i].phys;
        }
    }
    if (best >= 0) return slab_take_from_locked(best, owner);
    if (no_new_slab || empty_slot < 0) return -1;
    uint64_t size = SLAB_BYTES;
    while (block_alloc(size, &at) != 0) {
        if (size <= UNIT) return -1;
        size = (size / 2 + UNIT - 1) & ~(UNIT - 1);
    }
    uint16_t nu = (uint16_t)(size / UNIT);
    Slab *s = &g_slabs[empty_slot];
    s->phys = at, s->size = (uint32_t)size, s->nunits = nu, s->used = 0, s->scan_pin = 0, s->pin_only = (uint8_t)want_pin;
    s->free_mask = nu >= 64 ? ~0ull : ((1ull << nu) - 1ull);
    memset(g_slab_owner[empty_slot], 0, sizeof g_slab_owner[empty_slot]);
    uint64_t idx4 = (uint64_t)at >> SLAB_SHIFT;
    if (idx4 < SLAB_MAX && !g_slab_by_4m[idx4]) g_slab_by_4m[idx4] = (int16_t)(empty_slot + 1);
    ub_blocks++;
    ub_bytes += size;
    ufree_n += nu;
    if (want_pin) ufree_pin_n += nu;
    if (ub_low < 0 || at < ub_low) __atomic_store_n(&ub_low, at, __ATOMIC_RELAXED);
    __atomic_store_n(&ub_bytes_seen, ub_bytes, __ATOMIC_RELAXED);
    if (ub_blocks <= 4 || !(ub_blocks & (ub_blocks - 1)) || size < SLAB_BYTES)
        rt_logf("ps5: guest memory slab %llu%s: %llu MiB of direct memory (%llu MiB in slabs, %llu MiB free in slabs)\n",
                (unsigned long long)ub_blocks, want_pin ? " (pin)" : "", (unsigned long long)(size >> 20),
                (unsigned long long)(ub_bytes >> 20), (unsigned long long)(ufree_n * UNIT >> 20));
    return slab_take_from_locked(empty_slot, owner);
}
static int64_t unit_take_avoid(int32_t avoid_si, uint32_t owner, int no_new_slab) {
    return unit_take_kind(avoid_si, owner, no_new_slab, 0);
}
static void unit_give(int64_t phys) {   // a unit's direct memory back (big_lock held)
    if (unit_blocks()) {
        int32_t si = slab_find_locked(phys);
        if (si < 0) return;
        Slab *s = &g_slabs[si];
        uint32_t u = (uint32_t)((uint64_t)(phys - s->phys) / UNIT);
        g_slab_owner[si][u] = 0;
        s->free_mask |= (1ull << u);
        if (s->used) s->used--;
        ufree_n++;
        if (s->pin_only) ufree_pin_n++;
        if (!s->used) slab_try_release_locked(si);
        return;
    }
    sceKernelReleaseDirectMemory(phys, UNIT);
}

// ---- signal-safe size-classed zpool for zstd-1 compressed cold units (zero libc malloc/free inside fault_handler!).
// Backed first by up to 200 MiB of PS5's unused flexible memory (leaving >= 140 MiB flexible free for RomFS),
// then up to 512 MiB of direct-memory 4 MiB chunks if ever needed. Fixed slot sizes {4K, 8K, 16K, 24K, 32K, 44K}.
#define ZPOOL_CLASSES 6
static const uint32_t zpool_sz[ZPOOL_CLASSES] = {4096, 8192, 16384, 24576, 32768, 45056};
static void *zpool_head[ZPOOL_CLASSES];
static PlatMutex zpool_lock = PLAT_MUTEX_INIT;
static uint64_t zpool_flex_bytes, zpool_dir_bytes, zpool_used_bytes;
// (fase 4.5, p254) the flexible part's cap: 200 MiB until p253, while ~115-123 MiB of the title's 720 flexible stayed
// free all race long (p252) and the zpool took 60 MiB of direct memory on top. PW_PS5_ZPOOL_FLEX_MIB (default 288)
// moves ~88 of them to flexible memory; a refused flexible map still falls back to direct chunks as before.
static uint64_t zpool_flex_max(void) {
    static uint64_t v;
    if (!v) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_ZPOOL_FLEX_MIB");
        long m = e && *e ? atol(e) : 288;
        if (m < 0) m = 0;
        if (m > 640) m = 640;
        v = ((uint64_t)m << 20) | 1;   // (bit 0: read)
        rt_logf("ps5: zpool flexible part up to %ld MiB (PW_PS5_ZPOOL_FLEX_MIB)\n", m);
    }
    return v & ~1ull;
}
#define ZPOOL_FLEX_MAX zpool_flex_max()
#define ZPOOL_DIR_MAX  (512ull << 20)
#define ZPOOL_CHUNK    (4ull << 20)

static int zpool_class(uint32_t len) {
    for (int c = 0; c < ZPOOL_CLASSES; c++) if (len <= zpool_sz[c]) return c;
    return -1;
}
static void *zpool_alloc(uint32_t len) {
    int c = zpool_class(len);
    if (c < 0) return NULL;
    plat_mutex_lock(&zpool_lock);
    if (!zpool_head[c]) {
        void *chunk = NULL;
        if (zpool_flex_bytes + ZPOOL_CHUNK <= ZPOOL_FLEX_MAX) {
            if (sceKernelMapFlexibleMemory(&chunk, ZPOOL_CHUNK, KPROT_READ | KPROT_WRITE, 0) == 0 && chunk)
                zpool_flex_bytes += ZPOOL_CHUNK;
            else chunk = NULL;
        }
        if (!chunk && zpool_dir_bytes + ZPOOL_CHUNK <= ZPOOL_DIR_MAX) {
            int64_t phys = -1;
            if (block_alloc(ZPOOL_CHUNK, &phys) == 0) {
                if (sceKernelMapDirectMemory(&chunk, ZPOOL_CHUNK, KPROT_READ | KPROT_WRITE, 0, phys, CPG) == 0 && chunk)
                    zpool_dir_bytes += ZPOOL_CHUNK;
                else { sceKernelReleaseDirectMemory(phys, ZPOOL_CHUNK); chunk = NULL; }
            }
        }
        if (chunk) {
            uint32_t step = zpool_sz[c];
            for (uint64_t off = 0; off + step <= ZPOOL_CHUNK; off += step) {
                void *node = (uint8_t *)chunk + off;
                *(void **)node = zpool_head[c];
                zpool_head[c] = node;
            }
        }
    }
    void *p = zpool_head[c];
    if (p) zpool_head[c] = *(void **)p, zpool_used_bytes += zpool_sz[c];
    plat_mutex_unlock(&zpool_lock);
    return p;
}
static void zpool_free(void *p, uint32_t len) {
    if (!p) return;
    int c = zpool_class(len);
    if (c < 0) return;
    plat_mutex_lock(&zpool_lock);
    *(void **)p = zpool_head[c];
    zpool_head[c] = p;
    if (zpool_used_bytes >= zpool_sz[c]) zpool_used_bytes -= zpool_sz[c];
    plat_mutex_unlock(&zpool_lock);
}

#define DCTX_POOL_N 8
static ZSTD_DCtx *g_dctx_pool[DCTX_POOL_N];   // pre-allocated before reclaim starts: zero malloc inside fault_handler
static uint32_t g_dctx_busy;
static int dctx_acquire(void) {
    for (;;) {
        uint32_t m = __atomic_load_n(&g_dctx_busy, __ATOMIC_ACQUIRE);
        for (int i = 0; i < DCTX_POOL_N; i++) {
            if (!(m & (1u << i)) && g_dctx_pool[i]) {
                if (__atomic_compare_exchange_n(&g_dctx_busy, &m, m | (1u << i), 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    return i;
                break;
            }
        }
        sceKernelUsleep(50);
    }
}
static void dctx_release(int slot) {
    __atomic_fetch_and(&g_dctx_busy, ~(1u << slot), __ATOMIC_RELEASE);
}
static uint64_t g_boot_ns;
static uint32_t ps5_now_s(void) {
    uint64_t b = __atomic_load_n(&g_boot_ns, __ATOMIC_RELAXED);
    if (!b) { b = plat_now_ns(); __atomic_store_n(&g_boot_ns, b, __ATOMIC_RELAXED); }
    return (uint32_t)((plat_now_ns() - b) / 1000000000ull);
}
static uint64_t st_park_n, st_zero_n, st_pack_n, st_wake_park, st_wake_zero, st_wake_pack;

static int map_unit_fixed_locked(uint64_t at_addr, int64_t phys, int close_after) {
    void *at = (void *)(uintptr_t)at_addr;
    int mapped = sceKernelMapDirectMemory(&at, UNIT, kp(KPROT_READ | KPROT_WRITE), 0x10 /* fixed */, phys, CPG);
    if (mapped != 0 && kp(KPROT_READ) != KPROT_READ) {   // the GPU's bits refused on this memory: CPU only, and say so
        static int said;
        if (!said++) rt_logf("ps5: a 64 KiB unit refused the GPU's bits (%#x): the game's memory stays CPU only\n", mapped);
        gpu_bits = 0;
        at = (void *)(uintptr_t)at_addr;
        mapped = sceKernelMapDirectMemory(&at, UNIT, KPROT_READ | KPROT_WRITE, 0x10, phys, CPG);
    }
    if (mapped != 0 || at != (void *)(uintptr_t)at_addr) {
        if (at == (void *)(uintptr_t)at_addr) {
            void *r = at;
            sceKernelReserveVirtualRange(&r, UNIT, 0x10, 0);
        }
        return 0;
    }
    if (close_after) sceKernelMprotect((void *)(uintptr_t)at_addr, UNIT, 0);
    return 1;
}
static int unit_back_do(uint64_t at_addr, int64_t *slot, uint32_t owner) {
    int want_pin = (at_addr < 0x1030000000ull || at_addr >= 0x7000000000ull);
    int64_t phys = unit_take_kind(-1, owner, 0, want_pin);
    if (phys < 0) return 0;
    // (Port World) E1 / PS5_PayloadSDK 3c22fb0: direct memory comes back with what it held before. Zero it through a
    // private temporary mapping BEFORE mapping at at_addr, so no guest thread can ever see unzeroed bytes or have a
    // concurrent write wiped by memset(at_addr, 0, UNIT).
    void *fill = NULL;
    if (sceKernelMapDirectMemory(&fill, UNIT, KPROT_READ | KPROT_WRITE, 0, phys, CPG) != 0 || !fill) {
        unit_give(phys);
        return 0;
    }
    memset(fill, 0, UNIT);
    sceKernelMunmap(fill, UNIT);
    if (!map_unit_fixed_locked(at_addr, phys, 1)) {
        unit_give(phys);
        return 0;
    }
    *slot = phys;
    return 1;
}

// ---- (fase 3 reabierta, p271; fable.md P3 27/11) Swap store: guest units cold for SWAP_AGE_S (p243's probe:
// 0 re-reads after 15 min) go to a file on the second internal drive when free memory is short: an incompressible
// parked unit as its 64 KiB, a packed unit as its zstd blob. A touch reads it back (fault path, outside big_lock, with
// the unit U_RESTORING as for a packed one) and checks its XXH3 hash. PW_PS5_SWAP=1; PW_PS5_SWAP_MIB (2048) the file's
// size; PW_PS5_SWAP_FREE_MIB (2000): only below that much free direct memory. Worst case: the title closes (a bad
// read); no kernel mapping beyond what packing does.
#define XXH_INLINE_ALL   // (as vk_texpre.c: the library is header-only in this build)
#include <xxhash.h>
static uint32_t SWAP_AGE_S = 1800u;   // p292: 30 min raw-only (~0.65 re-reads/min in p290; 900 s had 6.2/min in p291)
static int swap_once;   // PW_PS5_SWAP_ONCE=1: a unit read back is not swapped out again (p274: worse, off)
static int swap_packed_mode = 0;   // p291: PW_PS5_SWAP_PACKED (0 off by default: keep compressed ~4:1 blobs in RAM; 1 on)
static int swap_fd = -1;
static uint32_t *swap_wtime;   // p273: when each slot was written (s since boot)
static uint64_t st_swap_in_kind[2][4];   // p273: read back, raw unit / packed blob, by time on disk <1m <5m <15m >=15m
static uint32_t swap_slots, swap_nfree, *swap_freel;
static uint64_t *swap_hash;
static uint8_t *swap_rbuf[DCTX_POOL_N];   // a blob read back, one per decompression context (no malloc in faults)
static uint64_t st_swap_n, st_swap_out, st_swap_in, st_swap_bad, st_swap_in_ns_max;
static uint32_t swap_free_mib = 2000;
enum { WAKE_COMMIT, WAKE_PROTECT, WAKE_RESIDENT, WAKE_GPUPIN, WAKE_FAULT_RD, WAKE_FAULT_WR, WAKE_WHY_N };
static uint64_t st_wake_why[WAKE_WHY_N], st_wake_tex_why[WAKE_WHY_N];   // p290 (TRASPASO §8): wake caller attribution
static void note_wake_why_locked(int32_t idx, uint32_t u, int why) {
    if (why < 0 || why >= WAKE_WHY_N) return;
    st_wake_why[why]++;
    if (big_tex[idx][u] && ps5_now_s() - big_tex[idx][u] <= 30u) st_wake_tex_why[why]++;
}
static int swap_alloc_locked(uint32_t *slot) {
    if (!swap_nfree) return 0;
    *slot = swap_freel[--swap_nfree];
    return 1;
}
static void swap_free_locked(uint32_t slot) {
    if (slot < swap_slots && swap_nfree < swap_slots) swap_freel[swap_nfree++] = slot;
}
// Restore a U_PARKED, U_ZERO, U_PACKED or in-flight U_RESTORING unit to U_LIVE (RW+GPU).
// Called with big_lock held (via big_enter) and ALWAYS returns with big_lock held; releases big_lock during
// memset(64 KiB) and ZSTD_decompressDCtx(64 KiB) so concurrent faults/commits never stall on big_lock (p210).
static int unit_ensure_live_locked(int32_t idx, uint64_t b, uint32_t u, int why) {
    uint64_t ub = b + (uint64_t)u * UNIT;
    for (;;) {
        if (big_key[idx] != b + 1) return 0;
        uint8_t st = big_state[idx][u];
        if (st == U_LIVE) return 1;
        if (st == U_NONE) return 0;
        if (st == U_RESTORING) {
            big_leave();
            sceKernelUsleep(50);
            big_enter();
            continue;
        }
        if (st == U_PARKED) {
            int64_t phys = big_unit[idx][u];
            if (phys < 0 || !map_unit_fixed_locked(ub, phys, 0)) return 0;
            uint32_t parked_s = big_stamp[idx][u];
            big_state[idx][u] = U_LIVE;
            big_stamp[idx][u] = ps5_now_s() + 180u;   // hot: spare from parking for 3 min
            if (!big_incomp[idx][u] && st_park_n) st_park_n--;
            st_wake_park++;
            note_wake_why_locked(idx, u, why);
            if (big_incomp[idx][u]) {   // fase 3a: an incompressible unit the game wanted back
                uint32_t dt = ps5_now_s() - parked_s;
                st_incomp_wake[dt < 60u ? 0 : dt < 300u ? 1 : dt < 900u ? 2 : 3]++;
                big_incomp[idx][u] = 0;
                if (st_incomp_parked) st_incomp_parked--;
                if (big_tex[idx][u] && ps5_now_s() - big_tex[idx][u] <= 30u)
                    st_incomp_wake_tex[dt < 60u ? 0 : dt < 300u ? 1 : dt < 900u ? 2 : 3]++;
            }
            return 1;
        }
        if (st == U_ZERO) {
            uint32_t own = (((uint32_t)idx << 5) | u) + 1u;
            int want_pin = (why == WAKE_GPUPIN || b < 0x1030000000ull || b >= 0x7000000000ull || big_gpu_pin[idx][u] > 0);
            int64_t phys = unit_take_kind(-1, own, 0, want_pin);
            if (phys < 0) return 0;
            big_state[idx][u] = U_RESTORING;
            if (st_zero_n) st_zero_n--;
            st_wake_zero++;
            big_leave();
            int fill_ok = 0;
            void *fill = NULL;
            if (sceKernelMapDirectMemory(&fill, UNIT, KPROT_READ | KPROT_WRITE, 0, phys, CPG) == 0 && fill) {
                memset(fill, 0, UNIT);
                sceKernelMunmap(fill, UNIT);
                fill_ok = 1;
            }
            big_enter();
            if (fill_ok && map_unit_fixed_locked(ub, phys, 0)) {
                big_unit[idx][u] = phys;
                big_state[idx][u] = U_LIVE;
                big_stamp[idx][u] = ps5_now_s() + 180u;
                note_wake_why_locked(idx, u, why);
                return 1;
            }
            unit_give(phys);
            big_state[idx][u] = U_ZERO;
            st_zero_n++;
            return 0;
        }
        if (st == U_SWAPPED) {   // p271: read back from the swap store
            uint32_t slot = (uint32_t)((uintptr_t)big_zblob[idx][u] - 1);
            uint16_t zl = big_zlen[idx][u];
            if (swap_fd < 0 || slot >= swap_slots) return 0;
            uint32_t own = (((uint32_t)idx << 5) | u) + 1u;
            int want_pin = (why == WAKE_GPUPIN || b < 0x1030000000ull || b >= 0x7000000000ull || big_gpu_pin[idx][u] > 0);
            int64_t phys = unit_take_kind(-1, own, 0, want_pin);
            if (phys < 0) return 0;
            big_state[idx][u] = U_RESTORING;
            big_leave();
            uint64_t t0 = plat_now_ns();
            int ok = 0;
            void *fill = NULL;
            int ds = dctx_acquire();
            if (sceKernelMapDirectMemory(&fill, UNIT, KPROT_READ | KPROT_WRITE, 0, phys, CPG) == 0 && fill) {
                off_t off = (off_t)slot * UNIT;
                if (!zl) ok = pread(swap_fd, fill, UNIT, off) == (ssize_t)UNIT && XXH3_64bits(fill, UNIT) == swap_hash[slot];
                else if (swap_rbuf[ds] && pread(swap_fd, swap_rbuf[ds], zl, off) == (ssize_t)zl &&
                         XXH3_64bits(swap_rbuf[ds], zl) == swap_hash[slot]) {
                    size_t dec = ZSTD_decompressDCtx(g_dctx_pool[ds], fill, UNIT, swap_rbuf[ds], zl);
                    ok = !ZSTD_isError(dec) && dec == UNIT;
                }
                sceKernelMunmap(fill, UNIT);
            }
            dctx_release(ds);
            big_enter();
            if (!ok || !map_unit_fixed_locked(b + (uint64_t)u * UNIT, phys, 0)) {
                unit_give(phys);
                big_state[idx][u] = U_SWAPPED;
                if (!ok) {
                    st_swap_bad++;
                    rt_logf("ps5: FATAL swap store: unit %#llx did not read back from slot %u (%u bytes)\n",
                            (unsigned long long)(b + (uint64_t)u * UNIT), slot, (unsigned)zl);
                }
                return 0;
            }
            swap_back[idx][u] = 1;   // p274
            {   // p273: what comes back, and how long it was out
                uint32_t out = swap_wtime ? ps5_now_s() - swap_wtime[slot] : 0;
                st_swap_in_kind[zl != 0][out < 60u ? 0 : out < 300u ? 1 : out < 900u ? 2 : 3]++;
            }
            swap_free_locked(slot);
            big_zblob[idx][u] = NULL, big_zlen[idx][u] = 0;
            big_unit[idx][u] = phys;
            big_state[idx][u] = U_LIVE;
            big_stamp[idx][u] = ps5_now_s() + 300u;
            if (st_swap_n) st_swap_n--;
            st_swap_in++;
            note_wake_why_locked(idx, u, why);
            uint64_t dt = plat_now_ns() - t0;
            if (dt > st_swap_in_ns_max) st_swap_in_ns_max = dt;
            return 1;
        }
        if (st == U_PACKED) {
            void *blob = big_zblob[idx][u];
            uint16_t zlen = big_zlen[idx][u];
            if (!blob || !zlen || !g_dctx_pool[0]) return 0;
            uint32_t own = (((uint32_t)idx << 5) | u) + 1u;
            int want_pin = (why == WAKE_GPUPIN || b < 0x1030000000ull || b >= 0x7000000000ull || big_gpu_pin[idx][u] > 0);
            int64_t phys = unit_take_kind(-1, own, 0, want_pin);
            if (phys < 0) return 0;
            big_state[idx][u] = U_RESTORING;
            if (st_pack_n) st_pack_n--;
            st_wake_pack++;
            big_leave();
            int dec_ok = 0;
            size_t dec = 0;
            void *fill = NULL;
            int ds = dctx_acquire();
            if (sceKernelMapDirectMemory(&fill, UNIT, KPROT_READ | KPROT_WRITE, 0, phys, CPG) == 0 && fill) {
                dec = ZSTD_decompressDCtx(g_dctx_pool[ds], fill, UNIT, blob, zlen);
                sceKernelMunmap(fill, UNIT);
                if (!ZSTD_isError(dec) && dec == UNIT) dec_ok = 1;
            }
            dctx_release(ds);
            big_enter();
            if (!dec_ok) {
                unit_give(phys);
                big_state[idx][u] = U_PACKED;
                st_pack_n++;
                rt_logf("ps5: FATAL zstd decompress unit %#llx failed (%zu)\n", (unsigned long long)ub, dec);
                return 0;
            }
            if (!map_unit_fixed_locked(ub, phys, 0)) {
                unit_give(phys);
                big_state[idx][u] = U_PACKED;
                st_pack_n++;
                return 0;
            }
            big_zblob[idx][u] = NULL, big_zlen[idx][u] = 0;
            big_unit[idx][u] = phys;
            big_state[idx][u] = U_LIVE;
            big_stamp[idx][u] = ps5_now_s() + 300u;   // warmed from pack: spare for 5 min
            note_wake_why_locked(idx, u, why);
            zpool_free(blob, zlen);
            return 1;
        }
        return 0;
    }
}

// A unit given back: its place reserved again (nothing mapped), its direct memory released. Under big_lock.
static int unit_drop(uint64_t at_addr, int64_t *slot) {
    void *r = (void *)(uintptr_t)at_addr;
    if (sceKernelReserveVirtualRange(&r, UNIT, 0x10, 0) != 0 || r != (void *)(uintptr_t)at_addr) return 0;
    unit_give(*slot);
    *slot = -1;
    __atomic_add_fetch(&st_drop_n, 1, __ATOMIC_RELAXED);
    return 1;
}

// The units [lo, hi) touches backed (lo, hi inside one block). Under big_lock.
static int units_back_idx(int32_t idx, uint64_t b, uint64_t lo, uint64_t hi) {
    for (uint32_t u = (uint32_t)((lo - b) / UNIT); (uint64_t)u * UNIT + b < hi; u++) {
        uint8_t st = big_state[idx][u];
        if (st == U_NONE) {
            uint32_t own = (((uint32_t)idx << 5) | u) + 1u;
            if (!unit_back(b + (uint64_t)u * UNIT, &big_unit[idx][u], own)) return 0;
            big_state[idx][u] = U_LIVE;
            big_stamp[idx][u] = ps5_now_s() + 30u;
        } else if (st != U_LIVE) {
            if (!unit_ensure_live_locked(idx, b, u, WAKE_COMMIT)) return 0;
        }
    }
    return 1;
}

static int lib_commit(uint64_t a, uint64_t n) {
    int e = ps5_vrange_commit((void *)(uintptr_t)a, (size_t)n, PS5_SHM_READ | PS5_SHM_WRITE);
    if (e) last_commit_err = e, last_commit_addr = a;
    // CPU only: no GPU bits are ever added to memory mapped without them (runs 43-44: adding them by mprotect, to this
    // and other memory, hung the whole console twice: guest units carry them from their mapping only)
    return e == 0;
}

int plat_mem_commit(uint64_t addr, size_t n) {
    if (!n) return 1;
    if (big_on < 0) {   // PW_PS5_BIGCOMMIT, or ps5_bigcommit in portworld.ini: 0 keeps every commit on libps5platform
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_BIGCOMMIT");
        big_on = e && *e == '1';   // off unless asked: with it the game hung before its first frame (runs 21-26)
        rt_logf("ps5: guest memory in 2 MiB blocks %s (PW_PS5_BIGCOMMIT)\n", big_on ? "on" : "off");
    }
    int ok = 1;
    big_enter();
    for (uint64_t s = addr, end = addr + n; ok && s < end;) {
        uint64_t b = down(s, BIG), e = b + BIG < end ? b + BIG : end;
        int32_t idx = big_on ? big_find_idx(b) : -1;
        if (big_on && idx < 0 && block_empty(b)) idx = big_put_idx(b);
        if (idx >= 0) {
            uint64_t lo = down(s, CPG), hi = up(e, CPG);
            ok = units_back_idx(idx, b, lo, hi) &&
                 sceKernelMprotect((void *)(uintptr_t)lo, (size_t)(hi - lo), kp(KPROT_READ | KPROT_WRITE)) == 0;
        } else {
            ok = lib_commit(s, e - s);
        }
        s = e;
    }
    if (ok) ps_set(addr, n, PS_RW);
    big_leave();
    ps5_ww_note(addr, n);   // fresh zero pages: their contents changed
    return ok;
}

// Units wholly inside are given back (no access, zero at their next commit); the part of a unit only partly inside is
// zeroed and stays as it was, which a later commit or the lazy hook finds holding zeros, as a fresh page. A 2 MiB block
// of ours: given back whole when the range covers it, else zeroed in the range and its whole console pages closed.
int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (!n) return 1;
    int ok = 1;
    big_enter();
    for (uint64_t e = addr + n; ok && e > addr;) {
        uint64_t b = down(e - 1, BIG), s = b > addr ? b : addr;
        int32_t idx = big_on > 0 ? big_find_idx(b) : -1;
        if (idx < 0) {
            ok = ps5_vrange_decommit((void *)(uintptr_t)s, (size_t)(e - s)) == 0;
        } else {
            int64_t *units = big_unit[idx];
            uint32_t u0 = (uint32_t)((s - b) / UNIT);
            uint32_t u1 = (uint32_t)((e - b + UNIT - 1) / UNIT);
            for (uint32_t u = u1; ok && u-- > u0;) {
                while (big_key[idx] == b + 1 && big_state[idx][u] == U_RESTORING) {
                    big_leave();
                    sceKernelUsleep(50);
                    big_enter();
                }
                if (big_key[idx] != b + 1) break;
                uint64_t ub = b + (uint64_t)u * UNIT, us = s > ub ? s : ub, ue = e < ub + UNIT ? e : ub + UNIT;
                uint8_t st = big_state[idx][u];
                if (st == U_NONE) continue;
                if (us == ub && ue == ub + UNIT) {
                    if (st == U_LIVE) {
                        if (unit_drop(ub, &units[u])) {
                            big_state[idx][u] = U_NONE;
                            continue;
                        }
                        us = ub, ue = ub + UNIT;
                    } else if (st == U_PARKED) {
                        unit_give(units[u]);
                        units[u] = -1;
                        big_state[idx][u] = U_NONE;
                        if (big_incomp[idx][u]) {   // fase 3a: not in st_park_n
                            big_incomp[idx][u] = 0;
                            if (st_incomp_parked) st_incomp_parked--;
                        } else if (st_park_n) st_park_n--;
                        __atomic_add_fetch(&st_drop_n, 1, __ATOMIC_RELAXED);
                        continue;
                    } else if (st == U_ZERO) {
                        big_state[idx][u] = U_NONE;
                        if (st_zero_n) st_zero_n--;
                        continue;
                    } else if (st == U_PACKED) {
                        zpool_free(big_zblob[idx][u], big_zlen[idx][u]);
                        big_zblob[idx][u] = NULL, big_zlen[idx][u] = 0;
                        big_state[idx][u] = U_NONE;
                        if (st_pack_n) st_pack_n--;
                        continue;
                    } else if (st == U_SWAPPED) {   // p271: its slot back
                        swap_free_locked((uint32_t)((uintptr_t)big_zblob[idx][u] - 1));
                        big_zblob[idx][u] = NULL, big_zlen[idx][u] = 0;
                        big_state[idx][u] = U_NONE;
                        if (st_swap_n) st_swap_n--;
                        continue;
                    }
                } else {
                    // Partial-unit decommit: if already U_ZERO it is all zeros & unmapped; otherwise restore first.
                    if (st == U_ZERO) continue;
                    if (st != U_LIVE && !unit_ensure_live_locked(idx, b, u, WAKE_COMMIT)) { ok = 0; break; }
                }
                uint64_t lo = down(us, CPG), hi = up(ue, CPG);
                ok = sceKernelMprotect((void *)(uintptr_t)lo, (size_t)(hi - lo), kp(KPROT_READ | KPROT_WRITE)) == 0;
                if (ok) {
                    memset((void *)(uintptr_t)us, 0, (size_t)(ue - us));
                    uint64_t clo = up(us, CPG), chi = down(ue, CPG);   // only console pages wholly inside close
                    if (chi > clo) ok = sceKernelMprotect((void *)(uintptr_t)clo, (size_t)(chi - clo), 0) == 0;
                }
            }
            if (ok) {
                ps_set(s, e - s, PS_RESERVED);
                int any = 0;
                for (uint32_t u = 0; u < BIG_UNITS; u++)
                    any |= (big_state[idx][u] != U_NONE || big_gpu_pin[idx][u] != 0);
                if (!any) {
                    void *rb = (void *)(uintptr_t)b;
                    (void)sceKernelReserveVirtualRange(&rb, BIG, 0x10, 0);
                    big_del(b);
                }
            }
        }
        if (ok && idx < 0) ps_set(s, e - s, PS_RESERVED);
        e = s;
    }
    big_leave();
    ps5_ww_note(addr, n);   // zeroed or given back
    return ok;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (!n) return 1;
    uint64_t lo = down(addr, CPG), hi = up(addr + n, CPG);
    if (prot != PLAT_PROT_RW && (lo != addr || hi != addr + n)) return 0;   // closing: whole console pages only
    int k = prot == PLAT_PROT_RW ? KPROT_READ | KPROT_WRITE : prot == PLAT_PROT_READ ? KPROT_READ : 0;
    big_enter();
    int ok = 1;
    for (uint64_t c = lo; ok && c < hi;) {
        uint64_t b = down(c, BIG), ce = b + BIG < hi ? b + BIG : hi;
        int32_t idx = big_on > 0 ? big_find_idx(b) : -1;
        if (idx < 0) {
            if (sceKernelMprotect((void *)(uintptr_t)c, (size_t)(ce - c), k) != 0) ok = 0;
        } else {
            for (uint32_t u = (uint32_t)((c - b) / UNIT); ok && b + (uint64_t)u * UNIT < ce; u++) {
                if (big_key[idx] != b + 1) break;
                uint8_t st = big_state[idx][u];
                if (st == U_NONE) continue;
                if (st != U_LIVE && !unit_ensure_live_locked(idx, b, u, WAKE_PROTECT)) { ok = 0; break; }
                uint64_t us = b + (uint64_t)u * UNIT > c ? b + (uint64_t)u * UNIT : c;
                uint64_t ue = b + (uint64_t)(u + 1) * UNIT < ce ? b + (uint64_t)(u + 1) * UNIT : ce;
                if (sceKernelMprotect((void *)(uintptr_t)us, (size_t)(ue - us), k ? kp(k) : 0) != 0) ok = 0;
            }
        }
        c = ce;
    }
    if (ok) {
        if (prot == PLAT_PROT_RW && pstate && hi <= PS_LIMIT)
            for (uint64_t p = lo; p < hi; p += PG) {
                if (pstate[p / PG] >= PS_NONE) pstate[p / PG] = PS_RW;
            }
        else ps_set(addr, n, (uint8_t)(PS_NONE + prot));
    }
    big_leave();
    return ok;
}

void ps5_mem_ensure_resident(uint64_t addr, uint64_t n) {
    if (big_on <= 0 || !n) return;
    uint64_t lo = down(addr, UNIT), hi = up(addr + n, UNIT);
    uint32_t hot_until = ps5_now_s() + 180u, io_until = ps5_now_s() + 10u;
    big_enter();
    for (uint64_t s = lo; s < hi;) {
        uint64_t b = down(s, BIG), e = b + BIG < hi ? b + BIG : hi;
        int32_t idx = big_find_idx(b);
        if (idx >= 0) {
            for (uint32_t u = (uint32_t)((s - b) / UNIT); b + (uint64_t)u * UNIT < e; u++) {
                if (big_key[idx] != b + 1) break;
                uint8_t st = big_state[idx][u];
                if (U_NOT_LIVE(st))
                    (void)unit_ensure_live_locked(idx, b, u, WAKE_RESIDENT);
                if (big_key[idx] == b + 1 && big_state[idx][u] == U_LIVE) {
                    if (big_stamp[idx][u] < hot_until) big_stamp[idx][u] = hot_until;
                    if (big_io[idx][u] < io_until) big_io[idx][u] = io_until;   // p292b: 10s protects active pread/recv
                }
            }
        }
        s = e;
    }
    big_leave();
}

static int unit_all_rw(uint64_t ub);
void ps5_mem_gpu_pin(uint64_t addr, uint64_t n, int delta) {
    if (big_on <= 0 || !n || !delta) return;
    uint64_t lo = down(addr, UNIT), hi = up(addr + n, UNIT);
    big_enter();
    for (uint64_t s = lo; s < hi;) {
        uint64_t b = down(s, BIG), e = b + BIG < hi ? b + BIG : hi;
        int32_t idx = big_find_idx(b);
        if (idx >= 0) {
            for (uint32_t u = (uint32_t)((s - b) / UNIT); b + (uint64_t)u * UNIT < e; u++) {
                if (big_key[idx] != b + 1) break;
                if (delta > 0) {
                    uint8_t st = big_state[idx][u];
                    if (U_NOT_LIVE(st))
                        (void)unit_ensure_live_locked(idx, b, u, WAKE_GPUPIN);
                    // p292/p292b: before RADV maps this unit (vkAllocateMemory runs after ps5_mem_gpu_pin), migrate an
                    // unpinned U_LIVE unit out of a CPU slab into a dedicated pin_only slab. Note: vk_mem_back.c calls
                    // mem_commit_range -> ps5_mem_ensure_resident on this same thread right before ps5_mem_gpu_pin, so
                    // do not gate on big_io here.
                    uint64_t ub = b + (uint64_t)u * UNIT;
                    if (big_key[idx] == b + 1 && big_state[idx][u] == U_LIVE && big_gpu_pin[idx][u] == 0 && unit_blocks()) {
                        int64_t old_phys = big_unit[idx][u];
                        int32_t si = old_phys >= 0 ? slab_find_locked(old_phys) : -1;
                        if (si >= 0 && !g_slabs[si].pin_only && unit_all_rw(ub)) {
                            uint32_t own = (((uint32_t)idx << 5) | u) + 1u;
                            int64_t new_phys = unit_take_kind(-1, own, 0, 1);
                            void *r = (void *)(uintptr_t)ub;
                            if (new_phys >= 0 && sceKernelReserveVirtualRange(&r, UNIT, 0x10, 0) == 0 && r == (void *)(uintptr_t)ub) {
                                big_state[idx][u] = U_RESTORING;
                                g_slabs[si].scan_pin++;
                                big_leave();
                                int copy_ok = 0;
                                void *sv = NULL, *dv = NULL;
                                if (sceKernelMapDirectMemory(&sv, UNIT, KPROT_READ, 0, old_phys, CPG) == 0 && sv) {
                                    if (sceKernelMapDirectMemory(&dv, UNIT, KPROT_READ | KPROT_WRITE, 0, new_phys, CPG) == 0 && dv) {
                                        memcpy(dv, sv, UNIT);
                                        sceKernelMunmap(dv, UNIT);
                                        copy_ok = 1;
                                    }
                                    sceKernelMunmap(sv, UNIT);
                                }
                                big_enter();
                                if (g_slabs[si].scan_pin) g_slabs[si].scan_pin--;
                                if (copy_ok && map_unit_fixed_locked(ub, new_phys, 0)) {
                                    big_unit[idx][u] = new_phys;
                                    big_state[idx][u] = U_LIVE;
                                    uint32_t hot = ps5_now_s() + 5u;
                                    if (big_stamp[idx][u] < hot) big_stamp[idx][u] = hot;
                                    unit_give(old_phys);
                                    g_pin_migrated++;
                                } else {
                                    (void)map_unit_fixed_locked(ub, old_phys, 0);
                                    big_state[idx][u] = U_LIVE;
                                    unit_give(new_phys);
                                }
                            } else if (new_phys >= 0) {
                                unit_give(new_phys);
                            }
                        }
                    }
                    if (big_key[idx] == b + 1 && big_gpu_pin[idx][u] < 65535u) big_gpu_pin[idx][u]++;
                } else {
                    if (big_gpu_pin[idx][u] > 0) big_gpu_pin[idx][u]--;
                }
            }
        }
        s = e;
    }
    big_leave();
}

static int ps5_unit_restore_fault(uint64_t addr, long err) {
    if (big_on <= 0 || addr >= PS_LIMIT || (err & 16)) return 0;   // never handle instruction fetches
    uint64_t b = down(addr, BIG);
    uint32_t u = (uint32_t)((addr - b) / UNIT);
    static __thread uint64_t live_retry_addr;
    static __thread uint32_t live_retry_n;
    big_enter();
    int32_t idx = big_find_idx(b);
    int handled = 0;
    if (idx >= 0) {
        uint8_t st = big_state[idx][u];
        if (U_NOT_LIVE(st)) {
            handled = unit_ensure_live_locked(idx, b, u, (err & 2) ? WAKE_FAULT_WR : WAKE_FAULT_RD);
            live_retry_n = 0;
        } else if (st == U_LIVE && pstate && pstate[addr / PG] == PS_RW && big_stamp[idx][u] > ps5_now_s()) {
            // Concurrent fault race: another thread restored this exact unit from U_PARKED/U_ZERO/U_PACKED while
            // our SIGSEGV was in flight in the kernel. Allow up to 2 retries on the same address; never loop forever.
            if (addr == live_retry_addr) live_retry_n++;
            else live_retry_addr = addr, live_retry_n = 1;
            if (live_retry_n <= 2u) handled = 1;
        }
    }
    big_leave();
    return handled;
}

// A placed map undone (vk_memory.c): fresh zero read-write pages over the range.
int plat_mem_replace_anon(uint64_t addr, uint64_t n) {
    return plat_mem_decommit(addr, n) && plat_mem_commit(addr, (size_t)n);
}

// No /proc/self/mem: nothing writes through the protection, so memory.c sets no read traps (as on Windows).
int plat_mem_poke(uint64_t addr, const void *src, size_t n) { return (void)addr, (void)src, (void)n, 0; }
int plat_mem_peek(void *dst, uint64_t addr, size_t n) { return memcpy(dst, (const void *)(uintptr_t)addr, n), 1; }

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    if (!pstate || addr >= PS_LIMIT) {
        *end = limit;
        return PLAT_MEM_FREE;
    }
    uint64_t lim = limit < PS_LIMIT ? limit : PS_LIMIT, i = addr / PG;
    uint8_t v = pstate[i];
    while ((i + 1) * PG < lim && pstate[i + 1] == v) i++;
    *end = (i + 1) * PG < lim ? (i + 1) * PG : lim;
    return v == PS_FREE ? PLAT_MEM_FREE : v == PS_RESERVED ? PLAT_MEM_RESERVED : v - PS_NONE;
}

// ---- soft write watch (plat_mem_written): docs/FASE4_DISENO.md §3, step 2
// The game's code marks a byte per 4 KiB page at every store (cpu.h WW_MARK, after the store); the runtime marks what it
// and the kernel write into guest memory (ps5_ww_note: commit, decommit, file reads, sockets). A query lists the marked
// pages of the range and, on reset, clears them (an exchange per page: a store marking after the clear is seen next
// time). Nothing here touches page protection: the protection watch (mprotect, CPU read-only with the GPU's bits) hung
// the whole console at its fourth run (p83f, 2026-11-19). Only with PW_PS5_WRITE_WATCH=1 while it is validated (the
// marks are made either way); otherwise untracked (UINT64_MAX), as version 1.
#define WW_TABLE (1ull << 27)   // cpu.h WW_PAGES: PS_LIMIT / PG
uint8_t *rt_ww_mark;            // cpu.h; set before any game code runs (ww_init from the first plat_mem_reserve)
static int ww_state = -1;       // -1 not asked yet, 0 off, 1 on

void rt_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));   // cpu/dispatch.c

static void ww_init(void) {   // the table: lazy, a 64 KiB unit backed at the first mark in it (256 MiB of guest)
    if (!rt_ww_mark) rt_ww_mark = ps5_lazy_alloc(WW_TABLE, 0);
    if (!rt_ww_mark) rt_fatal("ps5: no room for the write watch's marks (%s)", ps5_lazy_why);
}

static int ww_on(void) {
    if (ww_state < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_WRITE_WATCH");
        ww_state = rt_ww_mark && e && *e == '1';   // off (untracked) until validated: ps5_write_watch = 1
        rt_logf("ps5: soft write watch %s (PW_PS5_WRITE_WATCH)\n", ww_state ? "on" : "off");
    }
    return ww_state;
}

void ps5_ww_note(uint64_t addr, uint64_t n) {   // ps5_int.h: [addr, addr + n) written by the runtime or the kernel
    if (!rt_ww_mark || !n || addr >= PS_LIMIT) return;
    uint64_t end = addr + n < PS_LIMIT ? addr + n : PS_LIMIT;
    for (uint64_t p = addr / PG; p <= (end - 1) / PG; p++) __atomic_store_n(&rt_ww_mark[p], 1, __ATOMIC_RELEASE);
}
void ps5_ww_prepare(uint64_t addr, uint64_t n) { ps5_ww_note(addr, n); }   // before a kernel write: marked again after

uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    if (!max || !n) return 0;
    if (!ww_on() || addr + n > PS_LIMIT) return UINT64_MAX;
    uint64_t got = 0, p1 = (addr + n + PG - 1) / PG;
    for (uint64_t p = addr / PG; p < p1 && got < max;) {
        if (!(p & 31) && p + 32 <= p1) {   // 32 marks a load while none is set (most of a range at a query)
            uint64_t w[4];
            memcpy(w, &rt_ww_mark[p], 32);
            if (!(w[0] | w[1] | w[2] | w[3])) {
                p += 32;
                continue;
            }
        }
        if (__atomic_load_n(&rt_ww_mark[p], __ATOMIC_RELAXED) &&
            (!reset || __atomic_exchange_n(&rt_ww_mark[p], 0, __ATOMIC_ACQUIRE)))
            pages[got++] = p * PG;
        p++;
    }
    return got;
}

// The committed, readable runs, as on Windows: the guest's pages are committed when first touched.
// The game's memory the GPU may use without any protection change: wholly in our 2 MiB blocks, mapped with the GPU's
// bits from the start (ps5_gpu_access). Anywhere else the import would make RADV add them by mprotect (runs 43-44).
int plat_mem_live(uint64_t addr) {
    if (big_on <= 0) return 1;
    uint64_t b = down(addr, BIG);
    uint32_t u = (uint32_t)((addr - b) / UNIT);
    big_enter();
    int32_t idx = big_find_idx(b);
    int live = idx < 0 || (big_key[idx] == b + 1 && big_state[idx][u] == U_LIVE);   // not a block of ours: no restore
    big_leave();
    return live;
}

int plat_mem_zero(uint64_t addr) {
    if (big_on <= 0) return 0;
    uint64_t b = down(addr, BIG);
    uint32_t u = (uint32_t)((addr - b) / UNIT);
    big_enter();
    int32_t idx = big_find_idx(b);
    int zero = idx >= 0 && big_key[idx] == b + 1 && big_state[idx][u] == U_ZERO;
    big_leave();
    return zero;
}

// p264: the 64 KiB unit holding addr copied into buf (UNIT bytes) without waking it: a parked unit's memory read
// through a read-only map of its own (as the compactor does), a packed one decompressed, a zeroed one zeros. The unit
// is U_RESTORING while big_lock is released (faults, decommit and the packer wait or skip, as for a restore) and goes
// back to the state it had. 1 copied; 0 live, not ours, unbacked or failed (the caller reads it directly or skips).
int plat_mem_peek_unit(uint64_t addr, void *buf) {
    if (big_on <= 0 || !buf) return 0;
    uint64_t b = down(addr, BIG), ub = down(addr, UNIT);
    uint32_t u = (uint32_t)((addr - b) / UNIT);
    big_enter();
    int32_t idx = big_find_idx(b);
    while (idx >= 0 && big_key[idx] == b + 1 && big_state[idx][u] == U_RESTORING) {
        big_leave();
        sceKernelUsleep(50);
        big_enter();
        idx = big_find_idx(b);
    }
    if (idx < 0 || big_key[idx] != b + 1) { big_leave(); return 0; }
    uint8_t st = big_state[idx][u];
    if (st == U_ZERO) { big_leave(); memset(buf, 0, UNIT); return 1; }
    if (st == U_LIVE) {
        int r = plat_mem_readable(ub, UNIT);
        if (r) memcpy(buf, (const void *)(uintptr_t)ub, UNIT);
        big_leave();
        return r;
    }
    if (st != U_PARKED && st != U_PACKED && st != U_SWAPPED) { big_leave(); return 0; }
    int64_t phys = big_unit[idx][u];
    void *blob = big_zblob[idx][u];
    uint16_t zlen = big_zlen[idx][u];
    uint32_t slot = st == U_SWAPPED ? (uint32_t)((uintptr_t)blob - 1) : 0;
    if (st == U_PARKED ? phys < 0 :
        st == U_PACKED ? (!blob || !zlen || !g_dctx_pool[0]) :
                         (swap_fd < 0 || slot >= swap_slots || (zlen && !g_dctx_pool[0]))) {
        big_leave();
        return 0;
    }
    big_state[idx][u] = U_RESTORING;
    big_leave();
    int ok = 0;
    if (st == U_PARKED) {
        void *sv = NULL;
        if (sceKernelMapDirectMemory(&sv, UNIT, KPROT_READ, 0, phys, CPG) == 0 && sv) {
            memcpy(buf, sv, UNIT);
            sceKernelMunmap(sv, UNIT);
            ok = 1;
        }
    } else if (st == U_PACKED) {
        int ds = dctx_acquire();
        size_t dec = ZSTD_decompressDCtx(g_dctx_pool[ds], buf, UNIT, blob, zlen);
        dctx_release(ds);
        ok = !ZSTD_isError(dec) && dec == UNIT;
    } else {   // p291: U_SWAPPED descriptor peek without waking (fixes block-94 walk stop in p290)
        off_t off = (off_t)slot * UNIT;
        if (!zlen) {
            ok = pread(swap_fd, buf, UNIT, off) == (ssize_t)UNIT && XXH3_64bits(buf, UNIT) == swap_hash[slot];
        } else {
            int ds = dctx_acquire();
            if (swap_rbuf[ds] && pread(swap_fd, swap_rbuf[ds], zlen, off) == (ssize_t)zlen &&
                XXH3_64bits(swap_rbuf[ds], zlen) == swap_hash[slot]) {
                size_t dec = ZSTD_decompressDCtx(g_dctx_pool[ds], buf, UNIT, swap_rbuf[ds], zlen);
                ok = !ZSTD_isError(dec) && dec == UNIT;
            }
            dctx_release(ds);
        }
    }
    big_enter();
    if (big_key[idx] == b + 1 && big_state[idx][u] == U_RESTORING) big_state[idx][u] = st;   // as it was
    big_leave();
    return ok;
}

int plat_mem_gpu_ready(uint64_t addr, uint64_t n) {
    if (big_on <= 0 || kp(KPROT_READ) == KPROT_READ || !n) return 0;
    uint64_t lo = down(addr, CPG), hi = up(addr + n, CPG);
    big_enter();
    int all = 1;
    for (uint64_t b = down(lo, BIG); b < hi && all; b += BIG) {   // every unit it touches backed (mapped with the bits)
        int32_t idx = big_find_idx(b);
        all = idx >= 0;
        for (uint32_t u = 0; all && u < BIG_UNITS; u++)
            if (b + (uint64_t)(u + 1) * UNIT > lo && b + (uint64_t)u * UNIT < hi) {
                if (big_key[idx] != b + 1) { all = 0; break; }
                uint8_t st = big_state[idx][u];
                if (U_NOT_LIVE(st))
                    all = unit_ensure_live_locked(idx, b, u, WAKE_GPUPIN);
                else all = (st == U_LIVE && big_unit[idx][u] >= 0);
            }
    }
    big_leave();
    return all;
}

uint64_t plat_mem_populated(uint64_t addr, uint64_t n, uint64_t (*runs)[2], uint64_t max) {
    uint64_t got = 0;
    for (uint64_t at = addr, end = addr + n, next; at < end && got < max; at = next) {
        int st = plat_mem_state(at, end, &next);
        if (st != PLAT_PROT_RW && st != PLAT_PROT_READ) continue;
        if (got && runs[got - 1][1] == at) runs[got - 1][1] = next;
        else runs[got][0] = at, runs[got][1] = next, got++;
    }
    return got;
}

// ---- the fault handler. A SIGSEGV or SIGBUS (FreeBSD reports some protection faults as the latter) goes to:
// memory backed on touch, memory.c's lazy hook (reads too), a diagnostic write watch, memory.c's fault hook (a frozen
// region's write), then the crash hook for a fault in this executable or at no code at all. Runs on the thread's
// signal stack (alt_stack, ps5.c).
static int (*fault_hook)(uint64_t addr);
static int (*lazy_hook)(uint64_t addr);
static int (*watch_fn)(uint64_t addr, uint64_t rip);
static void (*crash_fn)(const PlatCrash *c);

_Thread_local int plat_fault_write;   // platform.h
_Thread_local uint64_t plat_fault_pc, plat_fault_ret;

extern char __ehdr_start[];   // the executable's first byte (lld): crash offsets are from it
static uintptr_t code_lo, code_hi;   // the executable's code (ps5_exe_code), read before the handler is installed

#define UC_PC(u) PS5_UC_PC(u)   // ps5_int.h
#define UC_SP(u) PS5_UC_SP(u)
#define UC_ERR(u) PS5_UC_ERR(u)

static void fault_handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    uint64_t addr = (uint64_t)(uintptr_t)si->si_addr;
    long err = (long)UC_ERR(u);
    int mem = sig == SIGSEGV || sig == SIGBUS;
    if (mem && lazy_alloc_fault(addr, (err & 2) != 0)) return;
    if (mem && ps5_unit_restore_fault(addr, err)) return;
    // the same page faulting again and again (console run 29: a game store retried for ever with 2 MiB blocks on):
    // once, what the page is in our books and what the kernel says
    static __thread uint64_t rep_page, rep_n;
    if ((addr & ~(PG - 1)) == rep_page) {
        if (++rep_n == 100000) {
            void *s0 = NULL, *e0 = NULL;
            uint32_t kp = 0;
            int q = sceKernelQueryMemoryProtection((void *)(uintptr_t)addr, &s0, &e0, &kp);
            int64_t *ph = NULL;
            if (big_on > 0) ph = big_find(addr & ~(BIG - 1));   // read without big_lock: a report
            rt_logf("ps5: page %#llx faulted 100000 times (err %#lx, rip %#llx): our state %d, 2 MiB block %s; kernel "
                    "query %d: %p-%p prot %#x\n", (unsigned long long)addr, err, (unsigned long long)UC_PC(u),
                    pstate && addr < PS_LIMIT ? pstate[addr / PG] : -1, ph ? "ours" : "not ours", q, s0, e0, kp);
        }
    } else rep_page = addr & ~(PG - 1), rep_n = 0;
    if (mem && lazy_hook && lazy_hook(addr)) return;
    if (mem && watch_fn && (err & 2) && watch_fn(addr, (uint64_t)UC_PC(u))) return;
    plat_fault_write = (err & 2) != 0, plat_fault_pc = (uint64_t)UC_PC(u);
    // a leaf (libc memcpy): its caller, as on Linux; not when the stack itself is not readable (a lazy stack unit that
    // could not be backed): reading it faulted inside this handler and hid the first fault (runs 69, 73, 74c)
    {
        uint64_t sp = (uint64_t)UC_SP(u);
        plat_fault_ret = sp && !(sp & 7) && plat_mem_readable(sp, 8) ? *(const uint64_t *)(uintptr_t)sp : 0;
    }
    if (lazy_fail_addr)
        rt_logf("ps5: a lazy unit could not be backed at %#llx (error %#llx); this fault at %#llx, rip %#llx, sp %#llx\n",
                (unsigned long long)lazy_fail_addr, (unsigned long long)lazy_fail_err, (unsigned long long)addr,
                (unsigned long long)UC_PC(u), (unsigned long long)UC_SP(u));
    if (mem && fault_hook && fault_hook(addr)) return;
    uintptr_t rip = (uintptr_t)UC_PC(u), exe = (uintptr_t)__ehdr_start;
    int ours = rip >= code_lo && rip < code_hi, readable = plat_mem_readable(rip, 1);
    if (crash_fn && (ours || !readable)) {   // the title (runtime and game code are one executable) or a wild jump
        if (mem) lazy_whose(addr);   // a lazy region, live or given back: whose
        PlatCrash c = {sig == SIGSEGV ? "access violation" : sig == SIGBUS ? "bus error"
                       : sig == SIGILL ? "illegal instruction" : sig == SIGABRT ? "abort" : "arithmetic exception",
                       (uint32_t)sig, rip, ours ? rip - exe : rip, -1, 0, ours ? "mkw" : "no module", 0};
        uintptr_t sp = (uintptr_t)UC_SP(u);   // a wild call left its return address there
        if (!ours && sp && !(sp & 7) && plat_mem_readable(sp, 8)) c.ret = *(const uintptr_t *)sp;
        if (mem) c.access = (err & 16) ? 8 : (err & 2) ? 1 : 0, c.addr = addr;
        // (ps5) which thread, and the code addresses on its stack: RADV and much else are built without frame pointers,
        // so the words on the stack that point into the title's code are its likely callers, for llvm-addr2line on
        // mkw.elf (ninth console run, 2026-11-18: a vkFreeMemory of freed memory, with no way to see who called it)
        char name[32] = "?";
        int pthread_getname_np(pthread_t, char *, size_t);   // libkernel exports this name, not FreeBSD's get_name
        pthread_getname_np(pthread_self(), name, sizeof name);
        rt_logf("ps5: crash on thread '%s' (tid %d); code words on its stack (mkw+offset, innermost first):", name,
                (int)pthread_getthreadid_np());
        const uint64_t *w = (const uint64_t *)(uintptr_t)UC_SP(u);
        for (int i = 0, n = 0; i < 4096 && n < 32 && plat_mem_readable((uint64_t)(uintptr_t)(w + i), 8); i++)
            if (w[i] >= code_lo && w[i] < code_hi) rt_logf("%s %#llx", n++ % 8 ? "" : "\n ", (unsigned long long)(w[i] - exe));
        rt_logf("\n");
        crash_fn(&c);
    } else {
        char name[32] = "?";
        int pthread_getname_np(pthread_t, char *, size_t);
        pthread_getname_np(pthread_self(), name, sizeof name);
        rt_logf("FATAL: ps5 signal %d (%s) on thread '%s' (tid %d) at %#lx (outside mkw) addr %#lx err %#lx; stack (mkw+offset):",
                sig, sig == SIGABRT ? "SIGABRT" : sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : "other",
                name, (int)pthread_getthreadid_np(), (unsigned long)rip, (unsigned long)addr, (unsigned long)err);
        const uint64_t *w = (const uint64_t *)(uintptr_t)UC_SP(u);
        for (int i = 0, n = 0; i < 4096 && n < 32 && plat_mem_readable((uint64_t)(uintptr_t)(w + i), 8); i++)
            if (w[i] >= code_lo && w[i] < code_hi) rt_logf("%s %#llx", n++ % 8 ? "" : "\n ", (unsigned long long)(w[i] - exe));
        rt_logf("\n");
        ps5_mem_live_log();
        ps5_log_sync();
    }
    signal(sig, SIG_DFL);   // back into the faulting instruction, which faults again with the default action
}

static void fault_install_once(void) {
    ps5_exe_code(&code_lo, &code_hi);
    alt_stack();
    struct sigaction sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

static void fault_install(void) {   // once, and every caller returns after it is in place
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, fault_install_once);
}

void plat_mem_lazy_hook(int (*fn)(uint64_t addr)) {
    lazy_hook = fn;
    fault_install();
}

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    fault_install();
}

void plat_mem_watch_hook(int (*fn)(uint64_t addr, uint64_t rip)) {
    watch_fn = fn;
    fault_install();
}

void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    crash_fn = fn;
    fault_install();
}

// A title cannot run itself again: the start screen that needs it is not built for the console (main.c).
void plat_reexec(void) {
    fprintf(stderr, "FATAL: re-running the process is not possible on the console\n");
    _exit(70);
}

// Reads that cannot fault: write() into a pipe copies from our memory and answers EFAULT where it cannot read.
static int probe_pipe[2] = {-1, -1};

int plat_mem_read(uint64_t addr, void *out, size_t n) {
    static PlatMutex lock = PLAT_MUTEX_INIT;
    plat_mutex_lock(&lock);
    if (probe_pipe[0] < 0 && pipe(probe_pipe)) probe_pipe[0] = probe_pipe[1] = -1;
    int ok = probe_pipe[0] >= 0;
    for (size_t at = 0; ok && at < n;) {
        size_t k = n - at < 4096 ? n - at : 4096;
        ssize_t w = write(probe_pipe[1], (const void *)(uintptr_t)(addr + at), k);
        if (w > 0 && read(probe_pipe[0], (char *)out + at, (size_t)w) != w) ok = 0;
        if (w <= 0) ok = 0;
        else at += (size_t)w;
    }
    plat_mutex_unlock(&lock);
    return ok;
}

// Guest pages our books say are committed and readable (PS_READ, PS_RW) answer at once; the rest (memory that is not
// the guest's, pages reserved or closed) go through the pipe probe, two system calls under a lock a page. The HUD's
// ui_full_screen (patches.c) checks a pane at every pane draw, and svc.c checks the game's pointers.
int plat_mem_readable(uint64_t addr, uint64_t n) {
    uint8_t b;
    uint64_t end = addr + (n ? n : 1);
    for (uint64_t a = addr; a < end; a = (a | (PG - 1)) + 1) {
        if (pstate && a < PS_LIMIT && pstate[a / PG] >= PS_READ) continue;
        if (!plat_mem_read(a, &b, 1)) return 0;
    }
    return 1;
}

void *plat_aligned_alloc(size_t size, size_t align) {   // posix_memalign: the platform's heap (--wrap, radv-link.sh)
    void *p = NULL;
    return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) ? NULL : p;
}

void plat_aligned_free(void *p) { free(p); }

// PW_PS5_ZERO_SCAN=1 (ps5_zero_scan, from the heartbeat once a minute): how much of the guest's 2 MiB blocks holds
// nothing but zeros, in the pages that are committed and readable: memory the console backs that the game never wrote
// Each block is read under big_lock, the lock commit and decommit back and drop units under, so a
// unit cannot be unmapped mid-read (run 64 faulted at 782 s reading one under vm_lock, which they do not take); a
// minute's scan of 7 GB holds the lock about 30 us a block. Still racy against plat_mem_protect closing a page (it takes
// no lock): a diagnostic for short runs, off in long ones.
void ps5_zero_scan(double at_s) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_ZERO_SCAN");
        on = e && e[0] == '1';
    }
    if (!on || !pstate) return;
    uint64_t blocks = 0, readable = 0, zero = 0, zero_units = 0, empty_blocks = 0, uncommitted = 0, sealed = 0, backed = 0;
    for (uint32_t i = 0; i < BIG_CAP; i++) {
        big_enter();   // commit and decommit back and drop units under big_lock
        uint64_t key = big_key[i];
        if (key > 1) {
            uint64_t b = key - 1, blk_read = 0, blk_zero = 0;
            blocks++;
            for (uint64_t u = b; u < b + BIG; u += UNIT) {
                uint64_t u_read = 0, u_zero = 0;
                if (big_unit[i][(u - b) / UNIT] < 0) continue;   // not backed: no memory held, nothing mapped to read
                backed += UNIT;
                for (uint64_t p = u; p < u + UNIT; p += PG) {
                    uint8_t st = p < PS_LIMIT ? pstate[p / PG] : PS_FREE;
                    if (st < PS_NONE) uncommitted += PG;   // backed by the block, never committed by the guest
                    else if (st == PS_NONE) sealed += PG;  // committed, no access
                    if (st < PS_READ) continue;
                    const uint64_t *w = (const uint64_t *)(uintptr_t)p;
                    uint64_t acc = 0;
                    for (size_t k = 0; k < PG / 8; k++) acc |= w[k];
                    u_read += PG;
                    if (!acc) u_zero += PG;
                }
                if (u_read && u_zero == u_read && u_read == UNIT) zero_units++;
                blk_read += u_read, blk_zero += u_zero;
            }
            readable += blk_read, zero += blk_zero;
            if (blk_read && blk_zero == blk_read) empty_blocks++;
        }
        big_leave();
    }
    rt_logf("ps5: zero scan at %.0f s: %llu blocks, %llu MiB backed, %llu MiB readable, %llu MiB of it zeros (%llu whole 64 KiB "
            "units, %llu blocks wholly zero); not readable: %llu MiB never committed, %llu MiB committed without access\n", at_s, (unsigned long long)blocks, (unsigned long long)(backed >> 20),
            (unsigned long long)(readable >> 20), (unsigned long long)(zero >> 20), (unsigned long long)zero_units,
            (unsigned long long)empty_blocks, (unsigned long long)(uncommitted >> 20), (unsigned long long)(sealed >> 20));
}

// (Port World) P12: PS5 flexible memory (347 MiB idle on retail PS5) for large CPU-only buffers (RomFS Zstd
// decompression in nup_read, pipeline cache save buffer) that never touch the GPU and must not fail when direct
// memory is fragmented (p183-mesa7523-bc7: 46.2 MB .bntx.zs failed with largest free block 15 MiB while 347 MiB
// of flexible memory sat empty).
int32_t sceKernelMapFlexibleMemory(void **addr_in_out, size_t len, int prot, int flags);
static PlatMutex flex_lock = PLAT_MUTEX_INIT;
enum { FLEX_SLOTS = 256, FLEX_MIN = 256 << 10 };
static struct { void *ptr; size_t mapped; int64_t *pieces; } flex_tab[FLEX_SLOTS];   // pieces: p273
static uint64_t flex_live_bytes, flex_allocs;

void *plat_flex_alloc(size_t n) {
    if (!n) n = 1;
    if (n >= FLEX_MIN) {
        size_t aligned = (n + CPG - 1) & ~(size_t)(CPG - 1);
        void *addr = NULL;
        if (sceKernelMapFlexibleMemory(&addr, aligned, KPROT_READ | KPROT_WRITE, 0) == 0 && addr) {
            plat_mutex_lock(&flex_lock);
            int slot = -1;
            for (int i = 0; i < FLEX_SLOTS; i++)
                if (!flex_tab[i].ptr) { slot = i; break; }
            if (slot >= 0) {
                flex_tab[slot].ptr = addr;
                flex_tab[slot].mapped = aligned;
                flex_live_bytes += aligned;
                uint64_t c = ++flex_allocs;
                plat_mutex_unlock(&flex_lock);
                if (c == 1 || (c <= 64 && !(c & (c - 1))))
                    rt_logf("ps5: flex_alloc #%llu: %zu KiB (live %.1f MiB in flexible memory)\n",
                            (unsigned long long)c, aligned >> 10, (double)flex_live_bytes / 1048576.0);
                return addr;
            }
            plat_mutex_unlock(&flex_lock);
            sceKernelMunmap(addr, aligned);
        }
    }
    // (fase 2/4, p273; fable.md P5) a large buffer the flexible memory cannot take (it holds the zpool) is not a heap
    // block: p272's 74 MiB malloc (nup_read's destination, a romfs file) was the heap's largest contiguous request.
    // Here it is 2 MiB pieces of direct memory, each found on its own, mapped one after another in a reserved range:
    // no contiguous run needed. CPU only, as the heap.
    if (n >= (16u << 20)) {
        int32_t sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
        int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
        int32_t sceKernelReserveVirtualRange(void **, size_t, int, size_t);
        int64_t sceKernelGetDirectMemorySize(void);
        const size_t P = 2u << 20;
        size_t aligned = (n + P - 1) & ~(P - 1), np = aligned / P, got = 0;
        int64_t *pieces = malloc(sizeof *pieces * np);
        void *va = NULL;
        if (pieces && sceKernelReserveVirtualRange(&va, aligned, 0, P) == 0 && va) {
            for (; got < np; got++) {
                int64_t ph = -1;
                if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), P, P, 12, &ph) != 0) break;
                void *at = (uint8_t *)va + got * P;
                if (sceKernelMapDirectMemory(&at, P, KPROT_READ | KPROT_WRITE, 0x10 /* fixed */, ph, P) != 0 ||
                    at != (uint8_t *)va + got * P) {
                    sceKernelReleaseDirectMemory(ph, P);
                    break;
                }
                pieces[got] = ph;
            }
            int slot = -1;
            if (got == np) {
                plat_mutex_lock(&flex_lock);
                for (int i = 0; i < FLEX_SLOTS; i++)
                    if (!flex_tab[i].ptr) { slot = i; break; }
                if (slot >= 0) {
                    flex_tab[slot].ptr = va, flex_tab[slot].mapped = aligned, flex_tab[slot].pieces = pieces;
                    flex_live_bytes += aligned;
                }
                plat_mutex_unlock(&flex_lock);
            }
            if (slot >= 0) {
                static int said;
                if (said++ < 8) rt_logf("ps5: large buffer of %zu MiB in 2 MiB pieces of direct memory (no contiguous run)\n",
                                        aligned >> 20);
                return va;
            }
            sceKernelMunmap(va, aligned);
            for (size_t k = 0; k < got; k++) sceKernelReleaseDirectMemory(pieces[k], P);
        }
        free(pieces);
    }
    return malloc(n);
}

void plat_flex_free(void *p) {
    if (!p) return;
    size_t mapped = 0;
    int64_t *pieces = NULL;
    plat_mutex_lock(&flex_lock);
    for (int i = 0; i < FLEX_SLOTS; i++) {
        if (flex_tab[i].ptr == p) {
            mapped = flex_tab[i].mapped;
            pieces = flex_tab[i].pieces;
            flex_tab[i].ptr = NULL;
            flex_tab[i].mapped = 0;
            flex_tab[i].pieces = NULL;
            if (flex_live_bytes >= mapped) flex_live_bytes -= mapped;
            break;
        }
    }
    plat_mutex_unlock(&flex_lock);
    if (mapped) sceKernelMunmap(p, mapped);
    else free(p);
    if (pieces) {   // p273: the direct memory behind it
        int32_t sceKernelReleaseDirectMemory(int64_t, size_t);
        for (size_t k = 0; k < mapped / (2u << 20); k++) sceKernelReleaseDirectMemory(pieces[k], 2u << 20);
        free(pieces);
    }
}

// (Port World) p206: read-only 1:1 guest-memory audit probe (PW_PS5_MEM_PROBE=1, off by default).
// Runs once on the background heartbeat thread to measure exact backed MiB by NVN pool kind (heap, GPU-imported,
// lazy unimported, 0x18c physical), all-zero units, and zstd -1 compressibility without stalling any game thread.
void ps5_mem_probe_log(void) {
    const char *cfg_get(const char *name);
    const char *e = cfg_get("PW_PS5_MEM_PROBE");
    if (!e || atoi(e) == 0) return;
    extern int vk_mem_guest_kind(uint64_t addr) __attribute__((weak));
    extern void vram_log_now(void) __attribute__((weak));
    typedef struct { uint64_t va; int64_t phys; } Pair;
    size_t cap = 163840, n = 0;
    Pair *list = malloc(cap * sizeof *list);
    if (!list) return;
    big_enter();
    for (uint32_t i = 0; i < BIG_CAP && n < cap; i++) {
        if (big_key[i] <= 1) continue;
        uint64_t b = big_key[i] - 1;
        for (uint32_t u = 0; u < BIG_UNITS && n < cap; u++)
            if (big_state[i][u] == U_LIVE && big_unit[i][u] >= 0) list[n++] = (Pair){b + (uint64_t)u * UNIT, big_unit[i][u]};
    }
    uint64_t ub_snap = ub_bytes, uf_snap = (uint64_t)ufree_n * UNIT;
    uint32_t bn_snap = big_n;
    big_leave();

    // Sample 1 in 4 backed units for zero-check, and 1 in 4 of those non-zero for zstd -1 compressibility.
    uint64_t cnt[4] = {0}, samp[4] = {0}, zcnt[4] = {0}, zsamp[4] = {0}, zraw[4] = {0}, zcmp[4] = {0};
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    size_t zcap = ZSTD_compressBound(UNIT);
    void *zbuf = malloc(zcap);
    uint64_t t0 = plat_now_ns();
    for (size_t i = 0; i < n; i++) {
        int k = vk_mem_guest_kind ? vk_mem_guest_kind(list[i].va) : 0;
        if (k < 0 || k > 3) k = 0;
        cnt[k]++;
        if ((i & 3u) != 0) continue;
        void *tmp = NULL;
        if (sceKernelMapDirectMemory(&tmp, UNIT, KPROT_READ, 0, list[i].phys, CPG) != 0 || !tmp) continue;
        samp[k]++;
        const uint64_t *q = (const uint64_t *)tmp;
        uint64_t acc = 0;
        for (size_t w = 0; w < UNIT / 8; w += 8) acc |= q[w] | q[w + 1] | q[w + 2] | q[w + 3] | q[w + 4] | q[w + 5] | q[w + 6] | q[w + 7];
        if (!acc) {
            zcnt[k]++;
        } else if (cctx && zbuf && (samp[k] & 3u) == 0) {
            size_t r = ZSTD_compressCCtx(cctx, zbuf, zcap, tmp, UNIT, 1);
            if (!ZSTD_isError(r)) zsamp[k]++, zraw[k] += UNIT, zcmp[k] += r;
        }
        sceKernelMunmap(tmp, UNIT);
    }
    double ms = (double)(plat_now_ns() - t0) / 1e6;
    if (cctx) ZSTD_freeCCtx(cctx);
    free(zbuf);
    free(list);
    static const char *const kn[4] = {"heap/alias(CPU)", "GPU-imported", "lazy-NVN(CPU)", "phys-0x18c(CPU)"};
    rt_logf("ps5: PROBE 1:1 guest memory (%zu units = %.0f MiB live, ub=%.0f MiB, ufree=%.0f MiB, big_n=%u, scan %.0f ms):\n",
            n, (double)n * 64.0 / 1024.0, (double)ub_snap / 1048576.0, (double)uf_snap / 1048576.0, bn_snap, ms);
    double tot_zero_cpu = 0, tot_zsave_cpu = 0;
    for (int k = 0; k < 4; k++) {
        double mib = (double)cnt[k] * 64.0 / 1024.0;
        double zfrac = samp[k] ? (double)zcnt[k] / (double)samp[k] : 0.0;
        double zero_mib = mib * zfrac;
        double nz_mib = mib - zero_mib;
        double ratio = zraw[k] ? (double)zcmp[k] / (double)zraw[k] : 1.0;
        double zsave = nz_mib * (1.0 - ratio);
        if (k != 1) tot_zero_cpu += zero_mib, tot_zsave_cpu += zsave;
        rt_logf("ps5:   %-15s: %6.0f MiB | all-zero %5.0f MiB (%4.1f%%) | non-zero %5.0f MiB -> zstd-1 %.1f%% (saves %5.0f MiB)\n",
                kn[k], mib, zero_mib, zfrac * 100.0, nz_mib, ratio * 100.0, zsave);
    }
    rt_logf("ps5: PROBE 1:1 CPU-only reclaim potential: all-zero %.0f MiB + zstd-1 %.0f MiB = %.0f MiB TOTAL (0 GPU-imported touched)\n",
            tot_zero_cpu, tot_zsave_cpu, tot_zero_cpu + tot_zsave_cpu);
    if (vram_log_now) vram_log_now();
}

// ---- (Port World) p207: background 1:1 cold guest-memory reclaimer (PW_PS5_RECLAIM, default 1).
// Two-pass cooling (inspired by ps5-lichii's kernel-calls.md):
//   1. Park cold unpinned PS_RW CPU-only 64 KiB units (keeping phys for >= 4 s; warm-back ~2 us if touched).
//   2. Reclaim units untouched for >= 4 s: all-zero -> U_ZERO (0 B), compressible -> zstd-1 in flexible-memory zpool,
//      returning freed 64 KiB units to 8 MiB slabs that release back to PS5 direct memory when empty.
static int unit_all_rw(uint64_t ub) {
    if (!pstate || ub + UNIT > PS_LIMIT) return 0;
    const uint8_t *p = pstate + ub / PG;
    for (uint32_t k = 0; k < UNIT / PG; k++) if (p[k] != PS_RW) return 0;
    return 1;
}

// (hoja de ruta de memoria, fase 3b) PW_PS5_SWAP_BENCH_MIB=<MiB> (0 = off): on the reclaimer's thread, before it
// starts, write that many MiB to swap/bench.bin in the data folder (the external drive: the working directory) in
// 64 KiB units, read them back in a scrambled order, compare, log the speeds and delete the file. What a swap store's
// unit costs on this drive. Measurement only.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
static void swap_bench(void) {
    const char *cfg_get(const char *name);
    const char *e = cfg_get("PW_PS5_SWAP_BENCH_MIB");
    long mib = e && *e ? atol(e) : 0;
    if (mib <= 0) return;
    uint32_t n = (uint32_t)(mib * 16);   // 64 KiB units
    uint8_t *buf = malloc(UNIT), *chk = malloc(UNIT);
    if (!buf || !chk) { free(buf), free(chk); return; }
    // an absolute path: the console's open() refused the relative one with EINVAL (p221, 23/11)
    const char *root = getenv("PW_PS5_ROOT");
    char dir[160], path[192];
    snprintf(dir, sizeof dir, "%s/swap", root && *root ? root : "/mnt/ext1/homebrew/PPSA99180/mkwps5");
    snprintf(path, sizeof path, "%s/bench.bin", dir);
    mkdir(dir, 0777);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { rt_logf("ps5: swap bench: cannot open %s (errno %d)\n", path, errno); free(buf), free(chk); return; }
    uint64_t t0 = plat_now_ns(), worst_w = 0, worst_r = 0;
    uint32_t bad = 0, werr = 0, rerr = 0;
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t w = 0; w < UNIT / 8; w++) ((uint64_t *)buf)[w] = (uint64_t)i * 0x9E3779B97F4A7C15ull + w;
        uint64_t a = plat_now_ns();
        if (pwrite(fd, buf, UNIT, (off_t)i * UNIT) != (ssize_t)UNIT) werr++;
        uint64_t d = plat_now_ns() - a;
        if (d > worst_w) worst_w = d;
    }
    fsync(fd);
    uint64_t t1 = plat_now_ns();
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = (uint32_t)(((uint64_t)k * 2654435761u) % n);   // scrambled order (n is a multiple of 16)
        uint64_t a = plat_now_ns();
        if (pread(fd, chk, UNIT, (off_t)i * UNIT) != (ssize_t)UNIT) { rerr++; continue; }
        uint64_t d = plat_now_ns() - a;
        if (d > worst_r) worst_r = d;
        if (((uint64_t *)chk)[7] != (uint64_t)i * 0x9E3779B97F4A7C15ull + 7) bad++;
    }
    uint64_t t2 = plat_now_ns();
    close(fd);
    unlink(path);
    double ws = (double)(t1 - t0) / 1e9, rs = (double)(t2 - t1) / 1e9;
    rt_logf("ps5: swap bench: %ld MiB in 64 KiB units: write %.0f MiB/s (worst unit %.2f ms, %u errors), scrambled read "
            "%.0f MiB/s, %.0f us a unit (worst %.2f ms, %u errors, %u wrong)\n", mib, ws > 0 ? mib / ws : 0.0,
            worst_w / 1e6, werr, rs > 0 ? mib / rs : 0.0, n ? rs * 1e6 / n : 0.0, worst_r / 1e6, rerr, bad);
    free(buf), free(chk);
}

// p271: the swap store's file and tables, on the reclaimer's thread before it starts (PW_PS5_SWAP=1)
static void swap_init(void) {
    const char *cfg_get(const char *name);
    const char *e = cfg_get("PW_PS5_SWAP");
    if (!(e && *e && atoi(e) != 0)) return;
    const char *m = cfg_get("PW_PS5_SWAP_MIB"), *f = cfg_get("PW_PS5_SWAP_FREE_MIB");
    long mib = m && *m ? atol(m) : 2048;
    if (f && *f) swap_free_mib = (uint32_t)atol(f);
    const char *so = cfg_get("PW_PS5_SWAP_ONCE");
    swap_once = so && *so && atoi(so) != 0;
    const char *sp = cfg_get("PW_PS5_SWAP_PACKED");
    if (sp && *sp) swap_packed_mode = atoi(sp) != 0 ? 1 : 0;
    const char *ag = cfg_get("PW_PS5_SWAP_AGE_S");
    if (ag && *ag && atol(ag) >= 60) SWAP_AGE_S = (uint32_t)atol(ag);
    if (mib < 64 || mib > 16384) mib = 2048;
    uint32_t n = (uint32_t)(mib * 16);
    const char *root = getenv("PW_PS5_ROOT");
    char dir[160], path[192];
    snprintf(dir, sizeof dir, "%s/swap", root && *root ? root : "/mnt/ext1/homebrew/PPSA99180/mkwps5");
    snprintf(path, sizeof path, "%s/store.bin", dir);
    mkdir(dir, 0777);
    swap_freel = malloc(sizeof *swap_freel * n), swap_hash = calloc(n, sizeof *swap_hash);
    swap_wtime = calloc(n, sizeof *swap_wtime);
    for (int i = 0; i < DCTX_POOL_N; i++) swap_rbuf[i] = malloc(UNIT);
    int fd = -1;
    // p279: PW_PS5_SWAP_SHM=1 keeps the store in system RAM instead of the drive: the shared object /mkwps5store, made
    // and held by the shmkeep.elf payload (p278 measured that the title maps it). Same pread/pwrite; pages only cost RAM
    // once written. It must be at least the store's size; otherwise the store stays off.
    const char *sh = cfg_get("PW_PS5_SWAP_SHM");
    if (sh && *sh && atoi(sh) != 0) {
        fd = shm_open("/mkwps5store", O_RDWR, 0);
        struct stat stt;
        if (fd >= 0 && (fstat(fd, &stt) != 0 || stt.st_size < (off_t)mib << 20)) {
            rt_logf("ps5: swap store: off (shared object %lld MiB, needs %ld)\n", (long long)(stt.st_size >> 20), mib);
            close(fd);
            return;
        }
        snprintf(path, sizeof path, "shared object /mkwps5store (system RAM)");
    } else {
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);   // disposable: a new one each run
    }
    if (fd < 0 || !swap_freel || !swap_hash) {
        rt_logf("ps5: swap store: off (%s: errno %d)\n", path, fd < 0 ? errno : ENOMEM);
        if (fd >= 0) close(fd);
        return;
    }
    for (uint32_t i = 0; i < n; i++) swap_freel[i] = n - 1 - i;
    swap_slots = n, swap_nfree = n;
    swap_fd = fd;
    rt_logf("ps5: swap store on: %s, %ld MiB in 64 KiB slots; units cold for %u s or more, below %u MiB free "
            "(PW_PS5_SWAP, fase 3)\n", path, mib, SWAP_AGE_S, swap_free_mib);
}

// p271: one pass of the swap store's writer (the reclaimer's thread): up to max units cold for SWAP_AGE_S (incompressible
// parked ones, packed ones) go to the file; each one is U_RESTORING while big_lock is released for its write.
static void swap_pass(uint32_t now, uint32_t max) {
    if (swap_fd < 0 || ps5_direct_free_mib(NULL, NULL, NULL) >= swap_free_mib) return;
    uint32_t done = 0;
    for (uint32_t i = 0; i < BIG_CAP && done < max; i++) {
        if (big_key[i] <= 1) continue;
        for (uint32_t u = 0; u < BIG_UNITS && done < max; u++) {
            big_enter();
            uint8_t st = big_state[i][u];
            uint64_t b = big_key[i] - 1;
            if (swap_once && swap_back[i][u] && (st == U_PARKED || st == U_PACKED)) {   // p274 (off: p274 worse)
                big_leave();
                continue;
            }
            uint32_t age = big_texfree[i][u] && texfree_swap_s ? texfree_swap_s : SWAP_AGE_S;   // p282/p283
            // p290: U_PACKED blobs live in zpool_flex (0 direct memory) unless zpool spills to direct or is >=87.5% full;
            // swapping packed blobs out when zpool_flex has room saved 0 direct MiB and caused 96% of swap re-reads (p289).
            int pack_ok = swap_packed_mode == 1 ||
                          (swap_packed_mode < 0 && (zpool_dir_bytes > 0 || zpool_used_bytes >= (ZPOOL_FLEX_MAX * 7) / 8));
            int want = (st == U_PARKED && big_incomp[i][u] && !big_gpu_pin[i][u] && big_unit[i][u] >= 0 &&
                        now >= big_stamp[i][u] + age) ||
                       (pack_ok && st == U_PACKED && big_zblob[i][u] && big_zlen[i][u] && now >= big_stamp[i][u] + age);
            uint32_t slot;
            if (!want || !swap_alloc_locked(&slot)) {
                big_leave();
                if (want) return;   // the file is full
                continue;
            }
            int64_t phys = big_unit[i][u];
            void *blob = big_zblob[i][u];
            uint16_t zl = st == U_PACKED ? big_zlen[i][u] : 0;
            big_state[i][u] = U_RESTORING;
            big_leave();
            int ok = 0;
            uint64_t h = 0;
            off_t off = (off_t)slot * UNIT;
            if (st == U_PARKED) {
                void *sv = NULL;
                if (sceKernelMapDirectMemory(&sv, UNIT, KPROT_READ, 0, phys, CPG) == 0 && sv) {
                    h = XXH3_64bits(sv, UNIT);
                    ok = pwrite(swap_fd, sv, UNIT, off) == (ssize_t)UNIT;
                    sceKernelMunmap(sv, UNIT);
                }
            } else {
                h = XXH3_64bits(blob, zl);
                ok = pwrite(swap_fd, blob, zl, off) == (ssize_t)zl;
            }
            big_enter();
            if (big_key[i] == b + 1 && big_state[i][u] == U_RESTORING && ok) {
                swap_hash[slot] = h;
                if (swap_wtime) swap_wtime[slot] = now;
                big_state[i][u] = U_SWAPPED;
                big_zblob[i][u] = (void *)(uintptr_t)(slot + 1), big_zlen[i][u] = zl;
                if (big_texfree[i][u]) st_texfree_swapped++;   // p282
                if (st == U_PARKED) {
                    unit_give(phys);
                    big_unit[i][u] = -1;
                    big_incomp[i][u] = 0;
                    if (st_incomp_parked) st_incomp_parked--;
                } else {
                    zpool_free(blob, zl);
                    if (st_pack_n) st_pack_n--;
                }
                st_swap_n++, st_swap_out++, done++;
            } else {
                if (big_key[i] == b + 1 && big_state[i][u] == U_RESTORING) big_state[i][u] = st;
                swap_free_locked(slot);
            }
            big_leave();
        }
    }
}

// (hoja de ruta de memoria, fase 0, cierre: el cuadre) One line with every owner of the title's memory taken now, by
// this one thread, in this order: libps5platform's heap (fresh, not the 30 s cache), its shared memory, RADV by class,
// the game's blocks (ub), the zpool, the spare run and the ballast, direct free and flexible free and configured; then
// the process's mappings walked with sceKernelVirtualQuery (bytes committed as flexible, direct, stack and other, and
// the names that hold the most of each). tools/run/cuadre.py checks that the owners plus free make 12,016 + 720 MiB
// within 150. PW_CUADRE_S (default 60, 0 off) between lines; also at the reclaim thread's second 1 (boot1s) and at
// the first frame (frame1, from vk_mem_log.c): the boot photograph of step 0f. took: how long it all took.
// (hoja de memoria, fase 2, sonda «huecos») The free runs of direct memory: how many, by size, where, and between whose
// allocations (R: RADV, G: the game's 4 MiB slabs, O: anything else: C heap, shm, zpool, spare, our own), plus the
// five largest. Says whether the largest free block is cut by RADV's own churn (2e/2d), by the game's slabs or by the
// boundary between the two zones. Read-only: sceKernelDirectMemoryQuery, the RADV bitmap and the slab table (racy reads,
// fine for a once-a-minute picture).
static char own_of(int64_t at) {   // owner of the 64 KiB page at the direct offset `at` (an allocated page)
    if (at < 0) return '-';
    uint64_t pg = (uint64_t)at >> 16;
    if (pg < OWN_PAGES && (__atomic_load_n(&radv_owner[pg / 64], __ATOMIC_RELAXED) >> (pg % 64) & 1)) return 'R';
    for (uint32_t i = 0; i < SLAB_MAX; i++) {
        int64_t p = g_slabs[i].phys;
        uint32_t sz = g_slabs[i].size;
        if (sz && at >= p && at < p + (int64_t)sz) return 'G';
    }
    return 'O';
}
static void ps5_holes_log(const char *tag) {
    struct { int64_t start, end; int type; } q;
    int sceKernelDirectMemoryQuery(int64_t offset, int flags, void *info, size_t size);
    int64_t sceKernelGetDirectMemorySize(void);
    const int64_t total = sceKernelGetDirectMemorySize();
    const uint64_t M = 1ull << 20;
    static const uint64_t lim[5] = {2ull << 20, 8ull << 20, 32ull << 20, 128ull << 20, UINT64_MAX};
    uint64_t hn[5] = {0}, hb[5] = {0}, pn[6] = {0}, pb[6] = {0}, band[24] = {0}, n = 0, freeb = 0;
    static const char *pname[6] = {"RR", "RG", "RO", "GG", "GO", "OO"};
    struct { int64_t at; uint64_t len; char lo, hi; } top[5] = {{0}};
    int64_t off = 0, last_end = 0;
    char last_own = '-';
    for (int guard = 0; guard < 100000; guard++) {
        int ok = off < total && sceKernelDirectMemoryQuery(off, 1, &q, sizeof q) == 0 && q.end > q.start;
        int64_t hs = last_end, he = ok ? q.start : total;
        if (he > hs) {   // a free run [hs, he)
            uint64_t len = (uint64_t)(he - hs);
            char lo = last_own, hi = ok ? own_of(q.start) : '-';
            int c = 0;
            while (len > lim[c]) c++;
            hn[c]++, hb[c] += len, n++, freeb += len;
            for (int64_t a = hs; a < he;) {   // free bytes per 512 MiB band of the offset space
                int64_t bend = ((a >> 29) + 1) << 29;
                if (bend > he) bend = he;
                if ((a >> 29) < 24) band[a >> 29] += (uint64_t)(bend - a);
                a = bend;
            }
            char x = lo < hi ? lo : hi, y = lo < hi ? hi : lo;   // pair, order-free; '-' (an edge) counts as O
            if (x == '-') x = 'O';
            if (y == '-') y = 'O';
            if (x > y) { char t = x; x = y; y = t; }
            int pi = x == 'G' ? (y == 'G' ? 3 : y == 'O' ? 4 : 1) : x == 'O' ? (y == 'R' ? 2 : y == 'G' ? 4 : 5) : (y == 'R' ? 0 : y == 'G' ? 1 : 2);
            pn[pi]++, pb[pi] += len;
            for (int k = 0; k < 5; k++)
                if (len > top[k].len) {
                    for (int j = 4; j > k; j--) top[j] = top[j - 1];
                    top[k].at = hs, top[k].len = len, top[k].lo = lo, top[k].hi = hi;
                    break;
                }
        }
        if (!ok) break;
        last_own = own_of(q.end - 0x10000), last_end = off = q.end;
    }
    char line[1200];
    int w = snprintf(line, sizeof line, "mem: huecos %s t=%u: %llu runs, %llu MiB free; by size <=2M %llu/%llu, <=8M %llu/%llu, "
                     "<=32M %llu/%llu, <=128M %llu/%llu, more %llu/%llu; between", tag, ps5_now_s(), (unsigned long long)n,
                     (unsigned long long)(freeb / M), (unsigned long long)hn[0], (unsigned long long)(hb[0] / M),
                     (unsigned long long)hn[1], (unsigned long long)(hb[1] / M), (unsigned long long)hn[2],
                     (unsigned long long)(hb[2] / M), (unsigned long long)hn[3], (unsigned long long)(hb[3] / M),
                     (unsigned long long)hn[4], (unsigned long long)(hb[4] / M));
    for (int i = 0; i < 6; i++)
        if (pn[i]) w += snprintf(line + w, sizeof line - (size_t)w, " %s %llu/%llu", pname[i], (unsigned long long)pn[i], (unsigned long long)(pb[i] / M));
    w += snprintf(line + w, sizeof line - (size_t)w, "; largest");
    for (int k = 0; k < 5 && top[k].len; k++)
        w += snprintf(line + w, sizeof line - (size_t)w, " %llu@%llu(%c|%c)", (unsigned long long)(top[k].len / M),
                      (unsigned long long)(top[k].at / M), top[k].lo, top[k].hi);
    w += snprintf(line + w, sizeof line - (size_t)w, "; ours contiguous: blocks max %llu MiB (%llu failed), heap/shm max %llu MiB (%llu failed)",
                  (unsigned long long)(__atomic_load_n(&contig_blk_max, __ATOMIC_RELAXED) / M),
                  (unsigned long long)__atomic_load_n(&contig_blk_fail, __ATOMIC_RELAXED),
                  (unsigned long long)(__atomic_load_n(&contig_heap_max, __ATOMIC_RELAXED) / M),
                  (unsigned long long)__atomic_load_n(&contig_heap_fail, __ATOMIC_RELAXED));
    w += snprintf(line + w, sizeof line - (size_t)w, "; radv in chunks %llu buffers %llu MiB %llu chunks",
                  (unsigned long long)__atomic_load_n(&radv_chunked_n, __ATOMIC_RELAXED),
                  (unsigned long long)(__atomic_load_n(&radv_chunked_b, __ATOMIC_RELAXED) / M),
                  (unsigned long long)__atomic_load_n(&radv_chunked_pieces, __ATOMIC_RELAXED));
    w += snprintf(line + w, sizeof line - (size_t)w, "; free per 512M band:");
    for (int b = 0; b < 24 && (int64_t)b << 29 < total; b++) w += snprintf(line + w, sizeof line - (size_t)w, " %llu", (unsigned long long)(band[b] / M));
    rt_logf("%s (count/MiB)\n", line);
}
void ps5_heapprof_log(void);   // ps5_heapprof.c (fase 4): the C heap by caller, once a minute when on
static void ps5_texheap_census(void);   // p281, below
static void ps5_heap_census(void);      // p284, below
static void ps5_region_census(void);    // p285, below
void ps5_cuadre_log(const char *tag) {
    uint64_t t0 = plat_now_ns();
    struct ps5_heap_stats h = {0};
    ps5_heap_stats(&h);
    struct ps5_shm_stats sh = {0};
    ps5_shm_live(&sh);
    uint64_t rn[6] = {0}, rb[6] = {0}, rpk[6] = {0}, rfail = 0, radv = 0;
    ps5_radv_mem_stats(rn, rb, rpk, &rfail);
    for (int i = 0; i < 6; i++) radv += rb[i];
    uint64_t ub = __atomic_load_n(&ub_bytes_seen, __ATOMIC_RELAXED);
    uint64_t zf = __atomic_load_n(&zpool_flex_bytes, __ATOMIC_RELAXED), zd = __atomic_load_n(&zpool_dir_bytes, __ATOMIC_RELAXED);
    uint64_t spare = __atomic_load_n(&spare_phys, __ATOMIC_RELAXED) >= 0 ? __atomic_load_n(&spare_bytes, __ATOMIC_RELAXED) : 0;
    uint64_t ballast = __atomic_load_n(&g_ballast_bytes, __ATOMIC_RELAXED);
    uint64_t dfree = ps5_direct_free_mib(NULL, NULL, NULL), dlarge = ps5_largest_free_mib();
    int64_t sceKernelGetDirectMemorySize(void);
    int32_t sceKernelAvailableFlexibleMemorySize(size_t *);
    int32_t sceKernelConfiguredFlexibleMemorySize(uint64_t *);
    size_t ffree = 0;
    uint64_t fconf = 0;
    sceKernelAvailableFlexibleMemorySize(&ffree);
    sceKernelConfiguredFlexibleMemorySize(&fconf);
    uint64_t dtotal = (uint64_t)sceKernelGetDirectMemorySize();
    uint64_t t1 = plat_now_ns();
    // the mappings: committed bytes by class, and the names that hold the most in each class
    int32_t sceKernelVirtualQuery(const void *addr, int flags, void *info, size_t size);
    struct { uint64_t start, end, offset; int32_t prot, type; uint8_t bits; char name[32]; uint8_t pad[64]; } vq;
    enum { C_FLEX, C_DIR, C_STACK, C_OTHER, C_N };
    static struct { char name[32]; uint64_t bytes; int cls; } by[64];
    int nby = 0;
    uint64_t at = 0, entries = 0, cls_b[C_N] = {0}, reserved = 0;
    while (entries < 200000 && sceKernelVirtualQuery((const void *)(uintptr_t)at, 1, &vq, 72) == 0 && vq.end > at) {
        uint64_t len = vq.end - vq.start;
        entries++, at = vq.end;
        if (!(vq.bits & 0x10)) { reserved += len; continue; }   // not committed: an address range only
        int c = (vq.bits & 4) ? C_STACK : (vq.bits & 1) ? C_FLEX : (vq.bits & 2) ? C_DIR : C_OTHER;
        cls_b[c] += len;
        vq.name[31] = 0;
        int i = 0;
        while (i < nby && (by[i].cls != c || strcmp(by[i].name, vq.name))) i++;
        if (i == nby && nby < 64) snprintf(by[nby].name, sizeof by[nby].name, "%s", vq.name), by[nby].bytes = 0, by[nby].cls = c, nby++;
        if (i < nby) by[i].bytes += len;
    }
    uint64_t t2 = plat_now_ns();
    const uint64_t M = 1ull << 20;
    rt_logf("mem: cuadre %s t=%u: direct total %llu free %llu (largest %llu) = game_ub %llu + radv %llu (failed %llu) + "
            "heap_c %llu (in use %llu, peak %llu, segs %u, arenas %u, libc fallbacks %llu) + zpool_dir %llu + spare %llu + "
            "ballast %llu; shm committed %llu objects %llu views %llu ranges %llu; flexible configured %llu free %llu, "
            "zpool_flex %llu; mapped committed: flexible %llu direct %llu stack %llu other %llu (reserved %llu, %llu "
            "mappings); took %.1f + %.1f ms (MiB)\n",
            tag, ps5_now_s(), (unsigned long long)(dtotal / M), (unsigned long long)dfree, (unsigned long long)dlarge,
            (unsigned long long)(ub / M), (unsigned long long)(radv / M), (unsigned long long)rfail,
            (unsigned long long)(h.mapped_bytes / M), (unsigned long long)(h.in_use_bytes / M),
            (unsigned long long)(h.peak_bytes / M), h.segments, h.arenas, h.libc_fallbacks, (unsigned long long)(zd / M),
            (unsigned long long)(spare / M), (unsigned long long)(ballast / M), (unsigned long long)(sh.committed_bytes / M),
            (unsigned long long)(sh.object_bytes / M), (unsigned long long)(sh.view_bytes / M),
            (unsigned long long)(sh.range_bytes / M), (unsigned long long)(fconf / M), (unsigned long long)(ffree / M),
            (unsigned long long)(zf / M), (unsigned long long)(cls_b[C_FLEX] / M), (unsigned long long)(cls_b[C_DIR] / M),
            (unsigned long long)(cls_b[C_STACK] / M), (unsigned long long)(cls_b[C_OTHER] / M),
            (unsigned long long)(reserved / M), (unsigned long long)entries, (t1 - t0) / 1e6, (t2 - t1) / 1e6);
    static const char *cname[C_N] = {"flexible", "direct", "stack", "other"};
    for (int c = 0; c < C_N; c++) {   // the eight names holding most of each class, 1 MiB and over
        char line[640];
        int n = snprintf(line, sizeof line, "mem: cuadre %s names %s:", tag, cname[c]);
        for (int k = 0; k < 8; k++) {
            int best = -1;
            for (int i = 0; i < nby; i++)
                if (by[i].cls == c && by[i].bytes >= M && (best < 0 || by[i].bytes > by[best].bytes)) best = i;
            if (best < 0) break;
            n += snprintf(line + n, sizeof line - (size_t)n, " '%s' %llu", by[best].name[0] ? by[best].name : "-",
                          (unsigned long long)(by[best].bytes / M));
            by[best].bytes = 0;
            if (n >= (int)sizeof line - 40) break;
        }
        rt_logf("%s\n", line);
    }
    ps5_holes_log(tag);
    rsite_log(tag);
    ps5_heapprof_log();
    ps5_texheap_census();   // p281
    ps5_heap_census();      // p284
    ps5_region_census();    // p285
}

// p281 (Pit Stop fff608d/578bbb7, MIT; P3 of docs/HOJA_DE_RUTA_MEMORIA.md): PW_PS5_TEXHEAP_CENSUS=1 walks, once a
// minute, agl::TextureDataMgr's compactible heap over its texture pool (nvn_api_core.c finds the pool), read only, and
// logs its blocks by mark with how much of each is live (backed), parked, packed or swapped, zero: on their console the
// free blocks held 300-1,349 MiB backed, the game's growth. Layout (1.8.0, theirs): the control object right after the
// storage (vtable main+0x363d030 or its base's main+0x363d120; +0x1c18 managed base, +0x1c20 size, +0x1bc8 head and
// +0x1bd0 tail sentinel descriptors); a 0x48-byte descriptor: +0 u32 magic (0xad000d1e sentinels, 0xd15ab1ed the free
// block a reset makes), +4 s32 next in 8-byte units, +0x18 address, +0x20 size. Only live units are read: a walk never
// brings a parked, packed or swapped unit back.
extern uint64_t nvn_agl_tex_pool_base, nvn_agl_tex_pool_size;
uint64_t rt_main_addr(uint64_t main_offset);   // core/boot/version.h
// p283: a descriptor in a parked or packed unit is read through plat_mem_peek_unit (no wake), one unit cached per walk
// (th_walk_begin): p282b's walk stopped at min ~20 when the heap's descriptors had been parked. Reclaimer thread only.
static uint8_t *th_buf;
static uint64_t th_buf_unit = UINT64_MAX;
static void th_walk_begin(void) { th_buf_unit = UINT64_MAX; }
static int th_rd(uint64_t a, uint64_t *out) {
    if (a & 7) return 0;
    if (plat_mem_readable(a, 8) && plat_mem_live(a)) {
        *out = *(const volatile uint64_t *)(uintptr_t)a;
        return 1;
    }
    uint64_t ub = down(a, UNIT);
    if (th_buf_unit != ub) {
        if (!th_buf && !(th_buf = malloc(UNIT))) return 0;
        if (!plat_mem_peek_unit(ub, th_buf)) return 0;
        th_buf_unit = ub;
    }
    memcpy(out, th_buf + (a - ub), 8);
    return 1;
}
static void th_states(uint64_t addr, uint64_t n, uint64_t st[4]) {   // live, parked, packed/swapped, zero/none
    big_enter();
    for (uint64_t a = addr; a < addr + n;) {
        uint64_t ue = down(a, UNIT) + UNIT, e = ue < addr + n ? ue : addr + n, b = down(a, BIG);
        int32_t idx = big_find_idx(b);
        int k = (pstate && a < PS_LIMIT && pstate[a / PG] >= PS_NONE) ? 0 : 3;
        if (idx >= 0 && big_key[idx] == b + 1) {
            uint8_t v = big_state[idx][(a - b) / UNIT];
            k = v == U_LIVE || v == U_RESTORING ? 0 : v == U_PARKED ? 1 : v == U_PACKED || v == U_SWAPPED ? 2 : 3;
        }
        st[k] += e - a;
        a = e;
    }
    big_leave();
}
static void ps5_texheap_census(void) {
    static int on = -1;
    static uint32_t last;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_TEXHEAP_CENSUS");
        on = e && *e && atoi(e) != 0;
    }
    uint64_t base = __atomic_load_n(&nvn_agl_tex_pool_base, __ATOMIC_ACQUIRE), size = nvn_agl_tex_pool_size;
    uint32_t now = (uint32_t)(plat_now_ns() / 1000000000ull);
    if (!on || !base || now < last + 60) return;
    last = now;
    th_walk_begin();
    uint64_t h = (base + size + 7) & ~7ull, vt = 0, mbase = 0, msize = 0, d = 0, tail = 0, t0 = plat_now_ns();
    if (!th_rd(h, &vt) || (vt != rt_main_addr(0x363d030) && vt != rt_main_addr(0x363d120)) || !th_rd(h + 0x1c18, &mbase) ||
        !th_rd(h + 0x1c20, &msize) || !th_rd(h + 0x1bc8, &d) || !th_rd(h + 0x1bd0, &tail)) {
        rt_logf("mem: texture heap t=%u: no control object at %#llx (vtable %#llx)\n", now, (unsigned long long)h,
                (unsigned long long)vt);
        return;
    }
    struct { uint32_t magic; uint64_t n, bytes, st[4]; } m[8];
    memset(m, 0, sizeof m);
    int nm = 0, broken = 0;
    uint64_t blocks = 0, lo = mbase, hi = mbase + msize, last_end = mbase;
    for (; d != tail; blocks++) {
        uint64_t w0, addr, bsize;
        if (blocks > 1000000 || !th_rd(d, &w0) || !th_rd(d + 0x18, &addr) || !th_rd(d + 0x20, &bsize)) { broken = 1; break; }
        uint32_t magic = (uint32_t)w0;
        int32_t next = (int32_t)(w0 >> 32);
        if (magic != 0xad000d1eu) {
            if (addr < lo || addr > hi || bsize > hi - addr || addr < last_end) { broken = 1; break; }
            last_end = addr + bsize;
            int k = 0;
            while (k < nm && m[k].magic != magic) k++;
            if (k == nm && nm < 8) m[nm++].magic = magic;
            if (k < nm) m[k].n++, m[k].bytes += bsize, th_states(addr, bsize, m[k].st);
        }
        if (!next) { broken = 1; break; }
        d += (uint64_t)((int64_t)next * 8);
    }
    const double M = 1048576.0;
    uint64_t all[4] = {0};
    th_states(mbase, msize, all);
    rt_logf("mem: texture heap t=%u: %.0f MiB managed at %#llx, %llu blocks%s, %.1f ms; whole heap live %.0f parked %.0f "
            "packed %.0f zero %.0f MiB\n", now, msize / M, (unsigned long long)mbase, (unsigned long long)blocks,
            broken ? " (changed during the walk, or a descriptor not live: partial)" : "", (plat_now_ns() - t0) / 1e6,
            all[0] / M, all[1] / M, all[2] / M, all[3] / M);
    for (int k = 0; k < nm; k++)
        rt_logf("mem: texture heap t=%u: blocks marked %#010x%s: %llu, %.1f MiB: live %.1f, parked %.1f, packed %.1f, "
                "zero %.1f MiB\n", now, m[k].magic, m[k].magic == 0xd15ab1edu ? " (free)" : "", (unsigned long long)m[k].n,
                m[k].bytes / M, m[k].st[0] / M, m[k].st[1] / M, m[k].st[2] / M, m[k].st[3] / M);
}

// p285 (P3): PW_PS5_REGION_CENSUS=1, every 120 s, the game's resident memory (live + parked 64 KiB units of our 2 MiB
// blocks) by 256 MiB of guest address, the 12 largest regions: p284 showed game_ub growing outside the heap tree.
static void ps5_region_census(void) {
    static int on = -1;
    static uint32_t last;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_REGION_CENSUS");
        on = e && *e && atoi(e) != 0;
    }
    uint32_t now = (uint32_t)(plat_now_ns() / 1000000000ull);
    if (!on || now < 60 || now < last + 120) return;
    last = now;
    enum { NR = 2048 };   // 256 MiB regions up to 512 GiB
    static uint32_t live[NR], parked[NR];
    memset(live, 0, sizeof live), memset(parked, 0, sizeof parked);
    big_enter();
    for (uint32_t i = 0; i < BIG_CAP; i++) {
        if (big_key[i] <= 1) continue;
        uint64_t r = (big_key[i] - 1) >> 28;
        if (r >= NR) continue;
        for (uint32_t u = 0; u < BIG_UNITS; u++) {
            uint8_t v = big_state[i][u];
            if (v == U_LIVE || v == U_RESTORING) live[r]++;
            else if (v == U_PARKED) parked[r]++;
        }
    }
    big_leave();
    char line[900];
    int n = snprintf(line, sizeof line, "mem: region census t=%u (MiB live+parked by 256 MiB):", now);
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int r = 0; r < NR; r++)
            if (live[r] + parked[r] && (best < 0 || live[r] + parked[r] > live[best] + parked[best])) best = r;
        if (best < 0) break;
        n += snprintf(line + n, sizeof line - (size_t)n, " %#llx:%u+%u", (unsigned long long)((uint64_t)best << 28),
                      live[best] / 16, parked[best] / 16);
        live[best] = parked[best] = 0;
        if (n > (int)sizeof line - 40) break;
    }
    rt_logf("%s\n", line);
}

// p284 (P3; Pit Stop a6f38b8 MKW_HEAP_CENSUS, MIT, adapted): PW_PS5_HEAP_CENSUS=1 walks the game's heap tree every 120 s,
// read only (th_rd: parked units peeked, never woken), and logs the heaps holding the most resident memory (live +
// parked units over the heap's range), with ExpHeap free blocks still resident. The question: which heap grows in
// game_ub from min 25 to 40 (p283), outside agl::TextureDataMgr's. 1.8.0 layout (theirs): roots main+0x37be5f0 (count,
// array); a heap: +0 vtable, +0x20 name, +0x30 size, +0x38 parent, children list sentinel +0x40, count/offset +0x50;
// ExpHeap (vtable main+0x363a300): free list sentinel +0xd0, count/offset +0xe0, block size at +0x18, payload +0x20.
#define HC_MAX 2048
typedef struct { uint64_t addr, size, res, free_res; char name[32]; int depth, exp; } hc_row;
static hc_row hc_rows[HC_MAX];
static int hc_n;
// p287: collect mode (heapfree_collect): ExpHeap free blocks of 1 MiB or more appended to these, no residency sums
static int hc_collect;
static uint64_t (*hc_out)[2];
static int hc_out_n, hc_out_max;
static void hc_name(uint64_t p, char *out, size_t cap) {
    snprintf(out, cap, "?");
    if (!p) return;
    size_t i = 0;
    for (; i + 1 < cap; i++) {
        uint64_t w;
        if (!th_rd((p + i) & ~7ull, &w)) break;
        char ch = (char)(w >> (((p + i) & 7) * 8));
        if (!ch) break;
        out[i] = (ch >= 32 && ch < 127) ? ch : '.';
    }
    out[i ? i : 1] = 0;
}
static void hc_visit(uint64_t h, int depth, uint64_t exp_vt) {
    if (hc_n >= HC_MAX || depth > 16) return;
    for (int i = 0; i < hc_n; i++)
        if (hc_rows[i].addr == h) return;
    hc_row *r = &hc_rows[hc_n];
    memset(r, 0, sizeof *r);
    uint64_t vt = 0, name_p = 0, parent = 0, cl = 0, n;
    if (!th_rd(h, &vt) || !th_rd(h + 0x20, &name_p) || !th_rd(h + 0x30, &r->size) || !th_rd(h + 0x38, &parent)) return;
    if (!r->size || r->size > (64ull << 30)) return;
    hc_n++;
    r->addr = h, r->depth = depth, r->exp = vt == exp_vt;
    hc_name(name_p, r->name, sizeof r->name);
    uint64_t st[4] = {0};
    if (!hc_collect) th_states(h, r->size, st);
    r->res = st[0] + st[1];
    if (r->exp) {   // free blocks still resident
        uint64_t head = h + 0xd0, co = 0;
        if (th_rd(h + 0xe0, &co) && th_rd(head, &n)) {
            int32_t count = (int32_t)(uint32_t)co, off = (int32_t)(uint32_t)(co >> 32);
            for (int32_t i = 0; count >= 0 && off >= 0 && off < 0x20 && n != head && i <= count + 16; i++) {
                uint64_t blk = n - (uint64_t)off, bs;
                if (blk < h + 0x100 || blk >= h + r->size || !th_rd(blk + 0x18, &bs) || bs > r->size) break;
                uint64_t fs[4] = {0};
                if (hc_collect) {
                    if (bs >= (1ull << 20) && hc_out_n < hc_out_max)
                        hc_out[hc_out_n][0] = blk + 0x20, hc_out[hc_out_n][1] = blk + 0x20 + bs, hc_out_n++;
                } else {
                    th_states(blk + 0x20, bs, fs);
                }
                r->free_res += fs[0] + fs[1];
                if (!th_rd(n, &n)) break;
            }
        }
    }
    uint64_t head = h + 0x40;
    if (!th_rd(h + 0x50, &cl) || !th_rd(head, &n)) return;
    int32_t count = (int32_t)(uint32_t)cl, off = (int32_t)(uint32_t)(cl >> 32);
    if (count < 0 || off <= 0 || off > 0x200) return;
    for (int32_t i = 0; n != head && i <= count + 4; i++) {
        hc_visit(n - (uint64_t)off, depth + 1, exp_vt);
        if (!th_rd(n, &n)) break;
    }
}
static void ps5_heap_census(void) {
    static int on = -1;
    static uint32_t last;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_HEAP_CENSUS");
        on = e && *e && atoi(e) != 0;
    }
    uint32_t now = (uint32_t)(plat_now_ns() / 1000000000ull);
    if (!on || now < 60 || now < last + 120) return;
    last = now;
    th_walk_begin();
    uint64_t t0 = plat_now_ns(), roots = rt_main_addr(0x37be5f0), exp_vt = rt_main_addr(0x363a300), cnt = 0, arr = 0;
    hc_n = 0;
    if (th_rd(roots, &cnt) && th_rd(roots + 8, &arr))
        for (int32_t i = 0; i < (int32_t)(uint32_t)cnt && i < 64; i++) {
            uint64_t h;
            if (th_rd(arr + (uint64_t)i * 8, &h) && h) hc_visit(h, 0, exp_vt);
        }
    // leaves count once: a heap's resident bytes include its children's, so rank only heaps with no child inside
    const double M = 1048576.0;
    uint64_t top_res = 0;
    for (int i = 0; i < hc_n; i++)
        if (!hc_rows[i].depth) top_res += hc_rows[i].res;
    rt_logf("mem: heap census t=%u: %d heaps, roots resident %.0f MiB, %.1f ms\n", now, hc_n, top_res / M,
            (plat_now_ns() - t0) / 1e6);
    for (int k = 0; k < 15; k++) {   // the 15 deepest-leaf heaps by resident memory
        int best = -1;
        for (int i = 0; i < hc_n; i++) {
            if (hc_rows[i].res == UINT64_MAX) continue;
            int leaf = 1;
            for (int j = 0; j < hc_n && leaf; j++)
                if (hc_rows[j].addr > hc_rows[i].addr && hc_rows[j].addr < hc_rows[i].addr + hc_rows[i].size) leaf = 0;
            if (leaf && (best < 0 || hc_rows[i].res > hc_rows[best].res)) best = i;
        }
        if (best < 0 || !hc_rows[best].res) break;
        hc_row *r = &hc_rows[best];
        rt_logf("mem: heap census t=%u: %-30s %7.1f MiB resident of %7.1f%s, free resident %.1f (%#llx, depth %d)\n",
                now, r->name, r->res / M, r->size / M, r->exp ? " ExpHeap" : "", r->free_res / M,
                (unsigned long long)r->addr, r->depth);
        r->res = UINT64_MAX;
    }
}

// p287 (P3's criterion: free >= 1,500): PW_PS5_HEAPFREE=1 adds the free blocks (1 MiB or more) of every game
// ExpHeap to the ranges texfree parks and, with PW_PS5_TEXFREE_DISCARD, discards: p284 found ~560 MiB of nearly empty
// heaps (an unnamed 274 MiB, EnvMap 220, BancComposeHeap 70) resident the whole session. Same safety as the texture
// heap's: a free block holds nothing the game reads, and only units untouched for 60 s are discarded.
static int heapfree_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_HEAPFREE");
        on = e && *e && atoi(e) != 0;
        if (on) rt_logf("ps5: free blocks of the game's ExpHeaps go with the texture heap's (PW_PS5_HEAPFREE, p287)\n");
    }
    return on;
}
static int heapfree_collect(uint64_t (*out)[2], int max) {
    uint64_t roots = rt_main_addr(0x37be5f0), exp_vt = rt_main_addr(0x363a300), cnt = 0, arr = 0;
    th_walk_begin();
    hc_collect = 1, hc_out = out, hc_out_n = 0, hc_out_max = max, hc_n = 0;
    if (th_rd(roots, &cnt) && th_rd(roots + 8, &arr))
        for (int32_t i = 0; i < (int32_t)(uint32_t)cnt && i < 64; i++) {
            uint64_t h;
            if (th_rd(arr + (uint64_t)i * 8, &h) && h) hc_visit(h, 0, exp_vt);
        }
    hc_collect = 0;
    return hc_out_n;
}

// p282 (P3; Pit Stop 3beddac MKW_PACK_TEXFREE, MIT, adapted): PW_PS5_TEXFREE=1. p281 measured the texture heap's free
// block still live: 1,991 MiB at boot, 860-1,170 MiB while racing, memory the game does not use. Its 64 KiB units go
// first: parked before the round-robin phase (cold 2 s, not GPU-pinned, read-write, the usual checks), then packed
// by phase 1 and, when they do not compress, sent to the swap store after TEXFREE_SWAP_S instead of SWAP_AGE_S.
// Lossless as all of it: a block the game allocates meanwhile comes back with its bytes at the first touch.
#define TEXFREE_MAX 512
static uint64_t texfree_r[TEXFREE_MAX][2];
static int texfree_n;
static int texfree_tail = 50;
static int texfree_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_TEXFREE");
        on = e && *e && atoi(e) != 0;
        const char *t = cfg_get("PW_PS5_TEXFREE_TAIL");   // p283: % of each free block from its start left alone
        texfree_tail = t && *t ? atoi(t) : 50;
        if (texfree_tail < 0 || texfree_tail > 95) texfree_tail = 50;
        const char *w = cfg_get("PW_PS5_TEXFREE_SWAP_S");  // p283: 0 (default) = the store's usual age, no shortcut
        texfree_swap_s = w && *w ? (uint32_t)atol(w) : 0;
        if (on) rt_logf("ps5: texture heap free blocks go first (PW_PS5_TEXFREE, p283): the last %d%% of each block, swap age %u s\n", 100 - texfree_tail, texfree_swap_s ? texfree_swap_s : SWAP_AGE_S);
    }
    return on;
}
static void texfree_refresh(uint32_t now) {   // the free blocks, read only (th_rd: live units only)
    static uint32_t last_log;
    if (now >= last_log + 60u) {
        last_log = now;
        uint64_t fb = 0;
        for (int i = 0; i < texfree_n; i++) fb += texfree_r[i][1] - texfree_r[i][0];
        rt_logf("ps5: texture heap free blocks t=%u: %d blocks, %llu MiB; parked from them %llu units, swapped %llu "
                "(PW_PS5_TEXFREE), discarded %llu\n", now, texfree_n, (unsigned long long)(fb >> 20),
                (unsigned long long)st_texfree_parked, (unsigned long long)st_texfree_swapped,
                (unsigned long long)st_texfree_discarded);
    }
    uint64_t base = __atomic_load_n(&nvn_agl_tex_pool_base, __ATOMIC_ACQUIRE), size = nvn_agl_tex_pool_size;
    texfree_n = 0;
    do {   // the texture heap's free blocks (p282), then the ExpHeaps' (p287)
    if (!base) break;
    th_walk_begin();
    uint64_t h = (base + size + 7) & ~7ull, vt = 0, mbase = 0, msize = 0, d = 0, tail = 0;
    if (!th_rd(h, &vt) || (vt != rt_main_addr(0x363d030) && vt != rt_main_addr(0x363d120)) || !th_rd(h + 0x1c18, &mbase) ||
        !th_rd(h + 0x1c20, &msize) || !th_rd(h + 0x1bc8, &d) || !th_rd(h + 0x1bd0, &tail))
        break;
    uint64_t lo = mbase, hi = mbase + msize, last_end = mbase;
    for (uint64_t blocks = 0; d != tail && texfree_n < TEXFREE_MAX && blocks < 1000000; blocks++) {
        uint64_t w0, addr, bsize;
        if (!th_rd(d, &w0) || !th_rd(d + 0x18, &addr) || !th_rd(d + 0x20, &bsize)) break;
        uint32_t magic = (uint32_t)w0;
        int32_t next = (int32_t)(w0 >> 32);
        if (magic != 0xad000d1eu) {
            if (addr < lo || addr > hi || bsize > hi - addr || addr < last_end) break;
            last_end = addr + bsize;
            if (magic == 0xd15ab1edu && bsize >= UNIT) texfree_r[texfree_n][0] = addr, texfree_r[texfree_n][1] = addr + bsize, texfree_n++;
        }
        if (!next) break;
        d += (uint64_t)((int64_t)next * 8);
    }
    } while (0);
    if (heapfree_on()) texfree_n += heapfree_collect(texfree_r + texfree_n, TEXFREE_MAX - texfree_n);
}
static uint64_t texfree_from(uint64_t lo, uint64_t hi) {
    uint64_t guard = (hi - lo) / 100 * (uint64_t)texfree_tail;
    if (guard < 4 * UNIT) guard = 4 * UNIT;   // p291: leave >=256 KiB at the low allocation frontier
    return lo + guard < hi ? (lo + guard + UNIT - 1) & ~(UNIT - 1) : hi;
}
// Parks up to budget units wholly inside the free blocks (top-down from the end of each block, furthest from the
// bottom-up allocation cursor); returns how many. Ignores previous-race fault wake cooldowns (only respects big_io).
static uint32_t texfree_park(uint32_t now, uint32_t budget, uint32_t cap) {
    uint32_t parked = 0;
    for (int r = 0; r < texfree_n && parked < budget; r++) {
        uint64_t first = texfree_from(texfree_r[r][0], texfree_r[r][1]);
        uint64_t end = texfree_r[r][1] & ~(UNIT - 1);
        for (uint64_t ub = end; ub >= first + UNIT && parked < budget;) {
            ub -= UNIT;
            uint64_t b = down(ub, BIG);
            uint32_t u = (uint32_t)((ub - b) / UNIT);
            big_enter();
            int32_t idx = big_find_idx(b);
            if (st_park_n >= cap) { big_leave(); return parked; }
            if (idx < 0 || big_key[idx] != b + 1 || big_state[idx][u] != U_LIVE || big_gpu_pin[idx][u] != 0 ||
                big_unit[idx][u] < 0 || big_io[idx][u] > now || !unit_all_rw(ub)) {
                big_leave();
                continue;
            }
            void *rr = (void *)(uintptr_t)ub;
            if (sceKernelReserveVirtualRange(&rr, UNIT, 0x10, 0) == 0 && rr == (void *)(uintptr_t)ub) {
                big_state[idx][u] = U_PARKED;
                big_stamp[idx][u] = now;
                big_incomp[idx][u] = 0;
                big_texfree[idx][u] = 1;
                st_park_n++, st_texfree_parked++;
                parked++;
            }
            big_leave();
        }
    }
    return parked;
}

// p286/p291 (free what the game no longer uses): PW_PS5_TEXFREE_DISCARD=1. Any unit wholly inside a verified
// free block (>=256 KiB past its low frontier) that is U_PARKED, U_PACKED or U_SWAPPED and untouched for >=15 s
// (whether parked by texfree_park or earlier by Phase 2 before the reset) holds dead data: an allocation writes its
// new texture first. Discarded to U_ZERO (direct memory / zpool / swap slot returned immediately).
static int texfree_discard_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_TEXFREE_DISCARD");
        on = e && *e && atoi(e) != 0;
        if (on) rt_logf("ps5: texture heap free blocks discarded after 15 s untouched (PW_PS5_TEXFREE_DISCARD, p291)\n");
    }
    return on;
}
static void texfree_discard(uint32_t now) {
    if (!texfree_discard_on()) return;
    for (int r = 0; r < texfree_n; r++) {
        uint64_t first = texfree_from(texfree_r[r][0], texfree_r[r][1]);
        uint64_t end = texfree_r[r][1] & ~(UNIT - 1);
        for (uint64_t ub = first; ub + UNIT <= end; ub += UNIT) {
            uint64_t b = down(ub, BIG);
            uint32_t u = (uint32_t)((ub - b) / UNIT);
            void *blob = NULL;
            uint16_t zl = 0;
            big_enter();
            int32_t idx = big_find_idx(b);
            if (idx >= 0 && big_key[idx] == b + 1 && big_gpu_pin[idx][u] == 0 && big_io[idx][u] <= now &&
                big_stamp[idx][u] <= now && now >= big_stamp[idx][u] + 15u) {
                uint8_t st = big_state[idx][u];
                if (st == U_PARKED && big_unit[idx][u] >= 0) {
                    unit_give(big_unit[idx][u]);
                    big_unit[idx][u] = -1;
                    if (big_incomp[idx][u]) {   // p290: decrement st_incomp_parked on discard (matches plat_mem_decommit)
                        big_incomp[idx][u] = 0;
                        if (st_incomp_parked) st_incomp_parked--;
                    } else if (st_park_n) st_park_n--;
                    big_texfree[idx][u] = 0;
                    big_state[idx][u] = U_ZERO, st_zero_n++, st_texfree_discarded++;
                } else if (st == U_PACKED && big_zblob[idx][u]) {
                    blob = big_zblob[idx][u], zl = big_zlen[idx][u];
                    big_zblob[idx][u] = NULL, big_zlen[idx][u] = 0;
                    if (st_pack_n) st_pack_n--;
                    big_texfree[idx][u] = 0;
                    big_state[idx][u] = U_ZERO, st_zero_n++, st_texfree_discarded++;
                } else if (st == U_SWAPPED && big_zblob[idx][u]) {
                    swap_free_locked((uint32_t)((uintptr_t)big_zblob[idx][u] - 1));
                    big_zblob[idx][u] = NULL, big_zlen[idx][u] = 0;
                    if (st_swap_n) st_swap_n--;
                    big_texfree[idx][u] = 0;
                    big_state[idx][u] = U_ZERO, st_zero_n++, st_texfree_discarded++;
                }
            }
            big_leave();
            if (blob) zpool_free(blob, zl);
        }
    }
}

// p278 (CANDIDATAS «almacén en RAM del sistema»): PW_PS5_SHM_PROBE=1 waits up to 120 s for the shared object
// /mkwps5store (256 MiB, made by the shmhold.elf payload), maps it read-only and checks its pattern: can the title see
// memory a payload holds? Off by default; it only reads, and any failure just logs.
static void shm_probe(void) {
    const char *cfg_get(const char *name);
    const char *e = cfg_get("PW_PS5_SHM_PROBE");
    if (!(e && *e && atoi(e) != 0)) return;
    const size_t n = 256u << 20;
    int fd = -1, err = 0;
    for (int i = 0; i < 60 && fd < 0; i++) {
        fd = shm_open("/mkwps5store", O_RDONLY, 0);
        if (fd < 0) err = errno, sleep(2);
    }
    if (fd < 0) { rt_logf("ps5: shm probe: /mkwps5store not visible (errno %d)\n", err); return; }
    const uint64_t *p = mmap(NULL, n, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { rt_logf("ps5: shm probe: opened, mmap failed (errno %d)\n", errno); close(fd); return; }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    size_t bad = 0;
    for (size_t i = 0; i < n / 8; i++) if (p[i] != (uint64_t)i * 0x9e3779b97f4a7c15ull) bad++;
    clock_gettime(CLOCK_MONOTONIC, &b);
    rt_logf("ps5: shm probe: /mkwps5store mapped, 256 MiB read in %.1f ms, %zu bad\n",
            (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6, bad);
    munmap((void *)p, n);
    close(fd);
}

static void *ps5_reclaim_thread(void *arg) {
    (void)arg;
    alt_stack();
    swap_bench();
    swap_init();   // p271
    shm_probe();   // p278
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    size_t zcap = ZSTD_compressBound(UNIT);
    void *zbuf = malloc(zcap);
    if (!cctx || !zbuf) { if (cctx) ZSTD_freeCCtx(cctx); free(zbuf); return NULL; }
    uint32_t park_cur = 0, scan_cur = 0;
    uint32_t last_log_s = 0, last_heap_trim_s = 0;
    rt_logf("ps5: 1:1 cold guest-memory reclaimer active (PW_PS5_RECLAIM=1, 4 MiB releasable slabs + flex zpool %llu MiB)\n",
            (unsigned long long)(ZPOOL_FLEX_MAX >> 20));
    for (;;) {
        uint32_t now = ps5_now_s();
        uint64_t free_mib = ps5_direct_free_mib(NULL, NULL, NULL);
        uint64_t lrg_mib = ps5_largest_free_mib();
        // p214: periodically return empty segments and free tops of libps5platform's 8 dlmalloc arenas to direct memory.
        uint32_t trim_iv = (free_mib < 640 || lrg_mib < 128) ? 3u : 15u;
        if (now >= 30u && now >= last_heap_trim_s + trim_iv) {
            last_heap_trim_s = now;
            plat_heap_trim();
        }
        // p290: order guest reclaim watermarks ABOVE PW_SYS_FREE_MIN_MIB (1536) so guest reclaim/compaction acts at full
        // rate before GPU texture pressure trims live textures (in p289 urgent=1280 was below sys_free_min_mib=1600).
        int urgent = free_mib < 1728 || lrg_mib < 512;
        int need = free_mib < 2048 || lrg_mib < 640;
        if (now < 45u || !need || big_on <= 0) {
            sceKernelUsleep(1500000);
            continue;
        }
        uint32_t scan_budget = urgent ? 512u : 128u;
        uint32_t park_budget = urgent ? 512u : 128u;
        uint32_t park_cap = urgent ? 8192u : 4096u;

        // Phase 1: Reclaim U_PARKED units untouched for >= 15 s (filters out warm active pages cleanly).
        uint32_t scanned = 0;
        for (uint32_t step = 0; step < BIG_CAP && scanned < scan_budget; step++) {
            uint32_t idx = (scan_cur + step) & (BIG_CAP - 1);
            if (big_key[idx] <= 1) continue;
            for (uint32_t u = 0; u < BIG_UNITS && scanned < scan_budget; u++) {
                big_enter();
                if (big_key[idx] <= 1 || big_state[idx][u] != U_PARKED || big_gpu_pin[idx][u] != 0 ||
                    big_unit[idx][u] < 0 || now < big_stamp[idx][u] + 15u || big_incomp[idx][u]) {
                    big_leave();
                    continue;
                }
                uint64_t b = big_key[idx] - 1;
                int64_t phys = big_unit[idx][u];
                int32_t si = slab_find_locked(phys);
                if (si < 0) { big_leave(); continue; }
                g_slabs[si].scan_pin++;
                big_leave();

                // Outside big_lock: map phys read-only, check all-zero, compress with zstd -1 if non-zero.
                int is_zero = 0, ok_read = 0;
                size_t zlen = 0;
                void *blob = NULL;
                void *tmp = NULL;
                if (sceKernelMapDirectMemory(&tmp, UNIT, KPROT_READ, 0, phys, CPG) == 0 && tmp) {
                    ok_read = 1;
                    const uint64_t *q = (const uint64_t *)tmp;
                    uint64_t acc = 0;
                    for (size_t w = 0; w < UNIT / 8; w += 8)
                        acc |= q[w] | q[w + 1] | q[w + 2] | q[w + 3] | q[w + 4] | q[w + 5] | q[w + 6] | q[w + 7];
                    if (!acc) {
                        is_zero = 1;
                    } else {
                        size_t r = ZSTD_compressCCtx(cctx, zbuf, zcap, tmp, UNIT, 1);
                        if (!ZSTD_isError(r) && r <= zpool_sz[ZPOOL_CLASSES - 1]) zlen = r;
                    }
                    sceKernelMunmap(tmp, UNIT);
                }
                if (ok_read && !is_zero && zlen > 0) {
                    blob = zpool_alloc((uint32_t)zlen);
                    if (blob) memcpy(blob, zbuf, zlen);
                }

                big_enter();
                if (g_slabs[si].scan_pin) g_slabs[si].scan_pin--;
                int still = ok_read && big_key[idx] == b + 1 && big_state[idx][u] == U_PARKED &&
                            big_unit[idx][u] == phys && big_gpu_pin[idx][u] == 0;
                if (still && is_zero) {
                    big_unit[idx][u] = -1;
                    big_state[idx][u] = U_ZERO;
                    if (st_park_n) st_park_n--;
                    st_zero_n++;
                    unit_give(phys);
                } else if (still && blob) {
                    big_zblob[idx][u] = blob;
                    big_zlen[idx][u] = (uint16_t)zlen;
                    big_unit[idx][u] = -1;
                    big_state[idx][u] = U_PACKED;
                    if (st_park_n) st_park_n--;
                    st_pack_n++;
                    unit_give(phys);
                    blob = NULL;
                } else if (still) {
                    // Incompressible (>52 KiB) or zpool full: wake back to U_LIVE with 15-min cooldown (p213) so we
                    // stop re-parking and re-compressing incompressible pages every 60 s.
                    uint64_t ub = b + (uint64_t)u * UNIT;
                    if ((incomp_park_on() || (big_texfree[idx][u] && texfree_discard_on())) && blob == NULL && zlen == 0) {   // fase 3a / p291: keep original park stamp if big_texfree so 15s discard fires on time
                        big_incomp[idx][u] = 1;
                        if (!big_texfree[idx][u]) big_stamp[idx][u] = now;
                        st_incomp_parked++;
                        if (st_park_n) st_park_n--;   // counted apart: the parking cap stays for the others
                    } else if (map_unit_fixed_locked(ub, phys, 0)) {
                        big_state[idx][u] = U_LIVE;
                        big_stamp[idx][u] = now + 900u;
                        if (st_park_n) st_park_n--;
                    }
                }
                if (g_slabs[si].size && !g_slabs[si].used && !g_slabs[si].scan_pin) slab_try_release_locked(si);
                big_leave();
                if (blob) zpool_free(blob, (uint32_t)zlen);
                scanned++;
            }
            scan_cur = (idx + 1) & (BIG_CAP - 1);
        }

        if (texfree_on()) {   // p282/p291: refresh & discard every 5 s, dedicated +256 MiB park headroom, 2x budget when urgent
            static uint32_t texfree_at;
            if (now >= texfree_at + 5u) texfree_at = now, texfree_refresh(now), texfree_discard(now);
            texfree_park(now, urgent ? 1024u : 256u, park_cap + 4096u);
        }

        // Phase 2: Park cold unpinned PS_RW U_LIVE units inside guest heap/alias only (never stacks < 0x1030000000
        // or loaded module data/BSS >= 0x7000000000; tiny lock holds <= 4 units per acquire; cap parked at 256 MiB).
        uint32_t parked = 0;
        for (uint32_t step = 0; step < BIG_CAP && parked < park_budget; step++) {
            uint32_t idx = (park_cur + step) & (BIG_CAP - 1);
            if (big_key[idx] <= 1) continue;
            uint64_t bk = big_key[idx] - 1;
            if (bk < 0x1030000000ull || bk >= 0x7000000000ull) { park_cur = (idx + 1) & (BIG_CAP - 1); continue; }
            for (uint32_t u0 = 0; u0 < BIG_UNITS && parked < park_budget;) {
                uint32_t batch = 0;
                big_enter();
                if (st_park_n >= park_cap || big_key[idx] <= 1) { big_leave(); break; }
                uint64_t b = big_key[idx] - 1;
                for (; u0 < BIG_UNITS && batch < 4u && parked < park_budget && st_park_n < park_cap; u0++) {
                    if (big_state[idx][u0] != U_LIVE || big_gpu_pin[idx][u0] != 0 || big_unit[idx][u0] < 0) continue;
                    if (big_stamp[idx][u0] > now) continue;
                    uint64_t ub = b + (uint64_t)u0 * UNIT;
                    if (!unit_all_rw(ub)) continue;
                    void *r = (void *)(uintptr_t)ub;
                    if (sceKernelReserveVirtualRange(&r, UNIT, 0x10, 0) == 0 && r == (void *)(uintptr_t)ub) {
                        big_state[idx][u0] = U_PARKED;
                        big_stamp[idx][u0] = now;
                        big_incomp[idx][u0] = 0;   // fase 3a: a flag left from an earlier life of this unit
                        big_texfree[idx][u0] = 0;   // p282
                        st_park_n++;
                        parked++;
                        batch++;
                    }
                }
                big_leave();
                if (batch) sceKernelUsleep(200);
            }
            park_cur = (idx + 1) & (BIG_CAP - 1);
            if (st_park_n >= park_cap) break;
        }

        // Phase 3 (p211/p213/p216/p292): Compact sparse CPU 4 MiB slabs (lowest phys first) into fuller/higher CPU slabs so
        // reclaimed units return to PS5 direct memory and grow largest_free_block (pin_only slabs keep GPU pins apart).
        uint32_t compact_max = urgent ? 32u : 12u;
        uint16_t max_used = urgent ? 62u : 58u;
        for (uint32_t cs = 0; cs < compact_max; cs++) {
            int32_t src_si = -1;
            int64_t best_phys = INT64_MAX;
            big_enter();
            uint64_t cpu_free = ufree_n >= ufree_pin_n ? ufree_n - ufree_pin_n : 0;
            if (cpu_free >= 192u) {
                for (uint32_t i = 0; i < SLAB_MAX; i++) {
                    Slab *s = &g_slabs[i];
                    if (s->pin_only || s->size != SLAB_BYTES || !s->used || s->used > max_used || s->scan_pin) continue;
                    // Quick check: every occupied unit in this slab must be CPU-only migratable (0 GPU pins).
                    uint64_t occ = ~s->free_mask;
                    int ok_slab = 1;
                    while (occ) {
                        uint32_t su = (uint32_t)__builtin_ctzll(occ);
                        occ &= occ - 1;
                        uint32_t own = g_slab_owner[i][su];
                        if (!own) { ok_slab = 0; break; }
                        uint32_t bidx = (own - 1u) >> 5, bu = (own - 1u) & 31u;
                        if (bidx >= BIG_CAP || big_key[bidx] <= 1) { ok_slab = 0; break; }
                        uint64_t bb = big_key[bidx] - 1;
                        if (bb < 0x1030000000ull || bb >= 0x7000000000ull) { ok_slab = 0; break; }
                        if (big_gpu_pin[bidx][bu] != 0 || big_unit[bidx][bu] != s->phys + (int64_t)((uint64_t)su * UNIT)) {
                            ok_slab = 0; break;
                        }
                        uint8_t st = big_state[bidx][bu];
                        // p291: protect only active syscall I/O (big_io from ps5_mem_ensure_resident); never block slab compaction on fault wake cooldowns.
                        if (st != U_PARKED && !(st == U_LIVE && unit_all_rw(bb + (uint64_t)bu * UNIT) && big_io[bidx][bu] <= now)) {
                            ok_slab = 0; break;
                        }
                    }
                    if (!ok_slab) continue;
                    // Always peel off the LOWEST-phys eligible slab first to coalesce free space right into the big central gap.
                    if (src_si < 0 || s->phys < best_phys) {
                        src_si = (int32_t)i;
                        best_phys = s->phys;
                    }
                }
            }
            big_leave();
            if (src_si < 0) break;

            int progressed = 0;
            for (uint32_t su = 0; su < SLAB_UNITS; su++) {
                big_enter();
                Slab *s = &g_slabs[src_si];
                if (s->size != SLAB_BYTES || !s->used) { big_leave(); break; }
                if (s->free_mask & (1ull << su)) { big_leave(); continue; }
                uint32_t own = g_slab_owner[src_si][su];
                if (!own) { big_leave(); break; }
                uint32_t bidx = (own - 1u) >> 5, bu = (own - 1u) & 31u;
                int64_t old_phys = s->phys + (int64_t)((uint64_t)su * UNIT);
                if (bidx >= BIG_CAP || big_key[bidx] <= 1 || big_gpu_pin[bidx][bu] != 0 || big_unit[bidx][bu] != old_phys) {
                    big_leave();
                    break;
                }
                uint64_t bb = big_key[bidx] - 1;
                uint64_t ub = bb + (uint64_t)bu * UNIT;
                uint8_t old_st = big_state[bidx][bu];
                if (old_st != U_PARKED && !(old_st == U_LIVE && unit_all_rw(ub) && big_io[bidx][bu] <= now)) {
                    big_leave();
                    break;
                }
                int64_t new_phys = unit_take_avoid(src_si, own, 1);
                if (new_phys < 0) { big_leave(); break; }
                if (old_st == U_LIVE) {
                    void *r = (void *)(uintptr_t)ub;
                    if (sceKernelReserveVirtualRange(&r, UNIT, 0x10, 0) != 0 || r != (void *)(uintptr_t)ub) {
                        unit_give(new_phys);
                        big_leave();
                        break;
                    }
                }
                big_state[bidx][bu] = U_RESTORING;
                s->scan_pin++;
                big_leave();

                int copy_ok = 0;
                void *sv = NULL, *dv = NULL;
                if (sceKernelMapDirectMemory(&sv, UNIT, KPROT_READ, 0, old_phys, CPG) == 0 && sv) {
                    if (sceKernelMapDirectMemory(&dv, UNIT, KPROT_READ | KPROT_WRITE, 0, new_phys, CPG) == 0 && dv) {
                        memcpy(dv, sv, UNIT);
                        sceKernelMunmap(dv, UNIT);
                        copy_ok = 1;
                    }
                    sceKernelMunmap(sv, UNIT);
                }

                big_enter();
                if (g_slabs[src_si].scan_pin) g_slabs[src_si].scan_pin--;
                int was_alive = g_slabs[src_si].size != 0;
                if (copy_ok && old_st == U_LIVE) {
                    if (map_unit_fixed_locked(ub, new_phys, 0)) {
                        big_unit[bidx][bu] = new_phys;
                        big_state[bidx][bu] = U_LIVE;
                        if (big_stamp[bidx][bu] < now + 5u) big_stamp[bidx][bu] = now + 5u;
                        unit_give(old_phys);
                        progressed = 1;
                    } else {
                        (void)map_unit_fixed_locked(ub, old_phys, 0);
                        big_state[bidx][bu] = U_LIVE;
                        unit_give(new_phys);
                    }
                } else if (copy_ok && old_st == U_PARKED) {
                    big_unit[bidx][bu] = new_phys;
                    big_state[bidx][bu] = U_PARKED;
                    unit_give(old_phys);
                    progressed = 1;
                } else {
                    if (old_st == U_LIVE) (void)map_unit_fixed_locked(ub, old_phys, 0);
                    big_state[bidx][bu] = old_st;
                    unit_give(new_phys);
                }
                if (g_slabs[src_si].size && !g_slabs[src_si].used && !g_slabs[src_si].scan_pin)
                    slab_try_release_locked(src_si);
                if (was_alive && !g_slabs[src_si].size) g_slabs_compacted++;
                big_leave();
            }
            if (!progressed) break;
            sceKernelUsleep(200);
        }

        {   // (fase 0, cierre) the cuadre line: at second 1, then every PW_CUADRE_S (default 60)
            static int cuadre_s = -1;
            static uint32_t last_cuadre_s;
            if (cuadre_s < 0) {
                const char *cfg_get(const char *name);
                const char *e = cfg_get("PW_CUADRE_S");
                cuadre_s = e && *e ? atoi(e) : 60;
                int rt_player_mode(void);
                if (rt_player_mode()) cuadre_s = 0;   // player mode: no memory reports
            }
            if (cuadre_s > 0 && now >= 1u && (!last_cuadre_s || now >= last_cuadre_s + (uint32_t)cuadre_s)) {
                ps5_cuadre_log(last_cuadre_s ? "tick" : "reclaim1");
                last_cuadre_s = now;
            }
        }
        {   // p271: the swap store's writer, every 5 s, 256 units (16 MiB) at most
            static uint32_t last_swap_s;
            if (swap_fd >= 0 && now >= last_swap_s + 5u) last_swap_s = now, swap_pass(now, 256);
        }
        if (now >= last_log_s + 10u) {   // (fase 0a) every 10 s: work/tools/ledger.py reads it
            last_log_s = now;
            uint64_t pinned_u = 0, incomp_u = 0, live_u = 0, incomp_tex_u = 0;
            uint64_t age_pk[4] = {0}, age_ic[4] = {0}, age_pc[4] = {0};   // p269 (fase 3, fable.md P3): cold units by age
            uint64_t dup_u[8] = {0}, ww[WAKE_WHY_N], wtw[WAKE_WHY_N];   // p290 (TRASPASO §8): dup_tex residency & wake callers
            big_enter();
            uint64_t pk = st_park_n, zr = st_zero_n, pc = st_pack_n;
            uint64_t wp = st_wake_park, wz = st_wake_zero, wc = st_wake_pack;
            uint64_t sr = g_slabs_released, srb = g_slabs_released_bytes, sc = g_slabs_compacted;
            uint64_t ubm = ub_bytes, ufm = ufree_n * UNIT, ufp = ufree_pin_n * UNIT, pmig = g_pin_migrated;
            memcpy(ww, st_wake_why, sizeof ww);
            memcpy(wtw, st_wake_tex_why, sizeof wtw);
            for (uint32_t i = 0; i < BIG_CAP; i++) {
                if (big_key[i] <= 1) continue;
                uint64_t bb = big_key[i] - 1;
                for (uint32_t u = 0; u < BIG_UNITS; u++) {
                    uint8_t st = big_state[i][u];
                    if (st == U_NONE) continue;
                    int is_dup = big_tex[i][u] && now - big_tex[i][u] <= 30u;
                    if (is_dup) {
                        if (big_gpu_pin[i][u]) dup_u[2]++;
                        else if (st == U_LIVE || st == U_RESTORING) dup_u[unit_all_rw(bb + (uint64_t)u * UNIT) ? 0 : 1]++;
                        else if (st == U_PARKED) dup_u[big_incomp[i][u] ? 4 : 3]++;
                        else if (st == U_PACKED) dup_u[5]++;
                        else if (st == U_SWAPPED) dup_u[6]++;
                        else if (st == U_ZERO) dup_u[7]++;
                    }
                    if (st == U_PARKED && big_incomp[i][u] && is_dup)
                        incomp_tex_u++;
                    {   // p269: parked (and incompressible parked) and packed units by the time since they went cold
                        if (st == U_PARKED || st == U_PACKED) {
                            uint32_t age = now > big_stamp[i][u] ? now - big_stamp[i][u] : 0;
                            int k = age < 60u ? 0 : age < 300u ? 1 : age < 900u ? 2 : 3;
                            if (st == U_PACKED) age_pc[k]++;
                            else if (big_incomp[i][u]) age_ic[k]++;
                            else age_pk[k]++;
                        }
                    }
                    if (big_gpu_pin[i][u]) pinned_u++;
                    else if (st == U_LIVE) {
                        live_u++;
                        if (big_stamp[i][u] > now + 200u) incomp_u++;
                    }
                }
            }
            big_leave();
            uint64_t fr2 = ps5_direct_free_mib(NULL, NULL, NULL), lr2 = ps5_largest_free_mib();
            uint64_t h_use = 0, h_map = 0;
            uint32_t h_seg = 0;
            ps5_heap_stats_cached(&h_use, &h_map, &h_seg);
            int64_t hlo = __atomic_load_n(&g_heap_top_lo, __ATOMIC_RELAXED);
            uint64_t hlo_m = hlo < INT64_MAX ? (uint64_t)(hlo >> 20) : 0;
            rt_logf("ps5: reclaim: parked %llu MiB, zero %llu MiB, packed %llu MiB, live %llu MiB (incomp %llu MiB), pin %llu MiB "
                    "(zpool flex %llu + dir %llu MiB, used %llu MiB); heap %llu/%llu MiB (%us, top>=%llu MiB); "
                    "slabs rel %llu (%llu MiB, comp %llu), ub %llu MiB (ufree %llu MiB); wakes %llu/%llu/%llu; free %llu MiB (largest %llu MiB); "
                    "incomp parked %llu MiB, woken <1m %llu <5m %llu <15m %llu later %llu; "
                    "of textures parked %llu MiB, woken <1m %llu <5m %llu <15m %llu later %llu\n",
                    (unsigned long long)(pk * 64 / 1024), (unsigned long long)(zr * 64 / 1024),
                    (unsigned long long)(pc * 64 / 1024), (unsigned long long)(live_u * 64 / 1024),
                    (unsigned long long)(incomp_u * 64 / 1024), (unsigned long long)(pinned_u * 64 / 1024),
                    (unsigned long long)(zpool_flex_bytes >> 20),
                    (unsigned long long)(zpool_dir_bytes >> 20), (unsigned long long)(zpool_used_bytes >> 20),
                    (unsigned long long)h_use, (unsigned long long)h_map, (unsigned)h_seg, (unsigned long long)hlo_m,
                    (unsigned long long)sr, (unsigned long long)(srb >> 20), (unsigned long long)sc,
                    (unsigned long long)(ubm >> 20), (unsigned long long)(ufm >> 20),
                    (unsigned long long)wp, (unsigned long long)wz, (unsigned long long)wc,
                    (unsigned long long)fr2, (unsigned long long)lr2, (unsigned long long)(st_incomp_parked * 64 / 1024),
                    (unsigned long long)st_incomp_wake[0], (unsigned long long)st_incomp_wake[1],
                    (unsigned long long)st_incomp_wake[2], (unsigned long long)st_incomp_wake[3],
                    (unsigned long long)(incomp_tex_u * 64 / 1024), (unsigned long long)st_incomp_wake_tex[0],
                    (unsigned long long)st_incomp_wake_tex[1], (unsigned long long)st_incomp_wake_tex[2],
                    (unsigned long long)st_incomp_wake_tex[3]);
            if (swap_fd >= 0)   // p271
                rt_logf("ps5: swap store: %llu MiB out now (%llu units written, %llu read back, worst %.2f ms, %llu bad); "
                        "%u of %u slots free; back raw %llu/%llu/%llu/%llu, packed %llu/%llu/%llu/%llu (<1m/<5m/<15m/>=15m out)\n",
                        (unsigned long long)(st_swap_n >> 4), (unsigned long long)st_swap_out,
                        (unsigned long long)st_swap_in, st_swap_in_ns_max / 1e6, (unsigned long long)st_swap_bad,
                        swap_nfree, swap_slots, (unsigned long long)st_swap_in_kind[0][0],
                        (unsigned long long)st_swap_in_kind[0][1], (unsigned long long)st_swap_in_kind[0][2],
                        (unsigned long long)st_swap_in_kind[0][3], (unsigned long long)st_swap_in_kind[1][0],
                        (unsigned long long)st_swap_in_kind[1][1], (unsigned long long)st_swap_in_kind[1][2],
                        (unsigned long long)st_swap_in_kind[1][3]);
            rt_logf("ps5: cold by age (MiB, <1m/<5m/<15m/>=15m): parked %llu/%llu/%llu/%llu, incomp parked "
                    "%llu/%llu/%llu/%llu, packed %llu/%llu/%llu/%llu\n",
                    (unsigned long long)(age_pk[0] >> 4), (unsigned long long)(age_pk[1] >> 4), (unsigned long long)(age_pk[2] >> 4),
                    (unsigned long long)(age_pk[3] >> 4), (unsigned long long)(age_ic[0] >> 4), (unsigned long long)(age_ic[1] >> 4),
                    (unsigned long long)(age_ic[2] >> 4), (unsigned long long)(age_ic[3] >> 4), (unsigned long long)(age_pc[0] >> 4),
                    (unsigned long long)(age_pc[1] >> 4), (unsigned long long)(age_pc[2] >> 4), (unsigned long long)(age_pc[3] >> 4));
            rt_logf("ps5: dup_tex (MiB, seen <=30s): live_rw %llu, live_ro %llu, pinned %llu, parked %llu, incomp %llu, "
                    "packed %llu, swapped %llu, zero %llu; wakes commit/prot/res/pin/rd/wr %llu/%llu/%llu/%llu/%llu/%llu "
                    "(dup_tex %llu/%llu/%llu/%llu/%llu/%llu); ufree cpu/pin %llu/%llu MiB (pin_mig %llu)\n",
                    (unsigned long long)(dup_u[0] >> 4), (unsigned long long)(dup_u[1] >> 4),
                    (unsigned long long)(dup_u[2] >> 4), (unsigned long long)(dup_u[3] >> 4),
                    (unsigned long long)(dup_u[4] >> 4), (unsigned long long)(dup_u[5] >> 4),
                    (unsigned long long)(dup_u[6] >> 4), (unsigned long long)(dup_u[7] >> 4),
                    (unsigned long long)ww[0], (unsigned long long)ww[1], (unsigned long long)ww[2],
                    (unsigned long long)ww[3], (unsigned long long)ww[4], (unsigned long long)ww[5],
                    (unsigned long long)wtw[0], (unsigned long long)wtw[1], (unsigned long long)wtw[2],
                    (unsigned long long)wtw[3], (unsigned long long)wtw[4], (unsigned long long)wtw[5],
                    (unsigned long long)((ufm >= ufp ? ufm - ufp : 0) >> 20), (unsigned long long)(ufp >> 20),
                    (unsigned long long)pmig);
        }
        sceKernelUsleep(urgent ? 500000 : 1500000);
    }
    return NULL;
}

void ps5_reclaim_start(void) {
    const char *cfg_get(const char *name);
    const char *e = cfg_get("PW_PS5_RECLAIM");
    if (e && *e && atoi(e) == 0) {
        rt_logf("ps5: 1:1 cold guest-memory reclaimer off (PW_PS5_RECLAIM=0)\n");
        return;
    }
    for (int i = 0; i < DCTX_POOL_N; i++)
        if (!g_dctx_pool[i]) g_dctx_pool[i] = ZSTD_createDCtx();
    if (!g_dctx_pool[0]) return;
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256 << 10);
    if (pthread_create(&th, &a, ps5_reclaim_thread, NULL) == 0) {
        pthread_set_name_np(th, "ps5 reclaim");
        pthread_detach(th);
    }
    pthread_attr_destroy(&a);
}
