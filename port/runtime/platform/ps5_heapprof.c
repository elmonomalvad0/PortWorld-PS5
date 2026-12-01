// (hoja de ruta de memoria, fase 4, paso 1) The C heap by caller: which code holds its memory, and which grows.
// SPDX-License-Identifier: GPL-3.0-or-later  (modelled on PS5 Lichii's ps5/src/heap_profile.cpp, GPL-3)
//
// ps5_heap_profile = 1 (PW_PS5_HEAP_PROFILE): one allocation in every 256 KiB the heap hands out is kept with the
// frame-pointer chain that made it until it is freed; every 60 s the line «mem: heap profile» gives the live MiB by
// sample and the ten stacks holding most, as offsets from the executable's base (llvm-addr2line -f -C -e mkw.elf).
// The hook: the link wraps the platform heap's ps5_heap_malloc/calloc/realloc/memalign/free (link_title.sh), the
// functions its own __wrap_malloc family calls, so every allocation of ours, RADV's, libc++'s and VMA's passes here.
// Off (the default): each call is one load and a forward. Tables are taken from the heap itself when it switches on.
// Nothing here allocates or logs under the lock: the heap calls in from every malloc and free on every thread.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/platform.h"
#include "ps5_int.h"

void *__real_ps5_heap_malloc(size_t n);
void *__real_ps5_heap_calloc(size_t c, size_t n);
void *__real_ps5_heap_realloc(void *p, size_t n);
void *__real_ps5_heap_memalign(size_t a, size_t n);
void __real_ps5_heap_free(void *p);

typedef struct {
    void *start, *end;
    int64_t offset;
    int32_t protection, memory_type;
    uint8_t flexible : 1, direct : 1, stack : 1, pooled : 1, committed : 1;
    char name[32];
} HpVq;
int32_t sceKernelVirtualQuery(const void *address, int flags, HpVq *info, size_t size);

#define HP_SAMPLE (256u << 10)
#define HP_FRAMES 10
#define HP_STACKS (1u << 12)
#define HP_LIVE (1u << 16)
typedef struct { uint64_t hash, live, peak, blocks, base; uintptr_t f[HP_FRAMES]; } HpStack;   // base: live at the first log
typedef struct { uintptr_t p; uint32_t stack, samples; } HpLive;
static HpStack *hp_st;
static HpLive *hp_live;
static volatile int hp_on;   // 1 once the tables are there
static volatile int hp_spin;
static uint64_t hp_alloc_bytes, hp_dropped, hp_samples_live;

static void hp_lock(void) { while (__atomic_exchange_n(&hp_spin, 1, __ATOMIC_ACQUIRE)) while (__atomic_load_n(&hp_spin, __ATOMIC_RELAXED)) __builtin_ia32_pause(); }
static void hp_unlock(void) { __atomic_store_n(&hp_spin, 0, __ATOMIC_RELEASE); }
static uint32_t hp_slot(uintptr_t p) { return (uint32_t)((p >> 4) * 0x9E3779B97F4A7C15ull >> 48) & (HP_LIVE - 1); }

// Under the lock: the entry leaves and the ones after it close up (linear probing without tombstones).
static void hp_remove(uint32_t s) {
    HpStack *st = &hp_st[hp_live[s].stack];
    st->live -= (uint64_t)hp_live[s].samples * HP_SAMPLE, st->blocks--;
    hp_samples_live -= hp_live[s].samples;
    uint32_t hole = s;
    for (uint32_t n = (s + 1) & (HP_LIVE - 1);; n = (n + 1) & (HP_LIVE - 1)) {
        uintptr_t p = __atomic_load_n(&hp_live[n].p, __ATOMIC_RELAXED);
        if (!p) break;
        uint32_t home = hp_slot(p);
        if (((n - home) & (HP_LIVE - 1)) >= ((n - hole) & (HP_LIVE - 1))) {
            hp_live[hole].stack = hp_live[n].stack, hp_live[hole].samples = hp_live[n].samples;
            __atomic_store_n(&hp_live[hole].p, p, __ATOMIC_RELAXED);
            hole = n;
        }
    }
    __atomic_store_n(&hp_live[hole].p, 0, __ATOMIC_RELAXED);
}

static void hp_freed(void *block) {
    uintptr_t p = (uintptr_t)block;
    if (!p) return;
    for (uint32_t s = hp_slot(p);; s = (s + 1) & (HP_LIVE - 1)) {   // without the lock first: almost never sampled
        uintptr_t h = __atomic_load_n(&hp_live[s].p, __ATOMIC_RELAXED);
        if (!h) return;
        if (h == p) break;
    }
    hp_lock();
    for (uint32_t s = hp_slot(p);; s = (s + 1) & (HP_LIVE - 1)) {
        uintptr_t h = __atomic_load_n(&hp_live[s].p, __ATOMIC_RELAXED);
        if (!h) break;
        if (h == p) { hp_remove(s); break; }
    }
    hp_unlock();
}

// p269 (fable.md P5): blocks of 16 MiB or more, by their first three callers, kept here (no logging inside malloc)
// and logged once a minute: who makes the largest contiguous request of the heap
#define HP_BIG 16
static struct { uintptr_t f[3]; uint64_t max, n; } hp_big[HP_BIG];
static uint32_t hp_nbig;
__attribute__((noinline)) static void hp_allocated(void *block, size_t bytes) {
    if (!block) return;
    uint64_t before = __atomic_fetch_add(&hp_alloc_bytes, bytes, __ATOMIC_RELAXED);
    uint64_t samples = (before + bytes) / HP_SAMPLE - before / HP_SAMPLE;
    if (!samples) return;
    // The callers by frame pointer, inside the mapping the frame is in (a guest thread runs on a stack of its own).
    uintptr_t f[HP_FRAMES] = {0};
    uintptr_t *fr = (uintptr_t *)__builtin_frame_address(0);
    HpVq vq;
    memset(&vq, 0, sizeof vq);
    if (sceKernelVirtualQuery(fr, 0, &vq, sizeof vq) == 0) {
        uintptr_t lo = (uintptr_t)vq.start, hi = (uintptr_t)vq.end;
        for (int d = 0; d < HP_FRAMES + 2; d++) {
            uintptr_t at = (uintptr_t)fr;
            if (at < lo || at + 16 > hi || (at & 7)) break;
            if (d >= 2) f[d - 2] = fr[1];   // (the first two: this wrap and the platform's __wrap_malloc)
            uintptr_t *next = (uintptr_t *)fr[0];
            if (next <= fr) break;
            fr = next;
        }
    }
    if (bytes >= (16u << 20)) {   // p269
        hp_lock();
        uint32_t i = 0;
        for (; i < hp_nbig; i++)
            if (hp_big[i].f[0] == f[0] && hp_big[i].f[1] == f[1] && hp_big[i].f[2] == f[2]) break;
        if (i == hp_nbig && hp_nbig < HP_BIG) hp_big[hp_nbig].f[0] = f[0], hp_big[hp_nbig].f[1] = f[1], hp_big[hp_nbig].f[2] = f[2], hp_nbig++;
        if (i < hp_nbig) {
            hp_big[i].n++;
            if (bytes > hp_big[i].max) hp_big[i].max = bytes;
        }
        hp_unlock();
    }
    uint64_t hash = 0xcbf29ce484222325ull;
    for (int i = 0; i < HP_FRAMES; i++) hash = (hash ^ f[i]) * 0x100000001b3ull;
    hash |= 1;
    uintptr_t p = (uintptr_t)block;
    hp_lock();
    uint32_t k = (uint32_t)(hash >> 20) & (HP_STACKS - 1);
    for (int probes = 0; hp_st[k].hash != hash; probes++) {
        if (!hp_st[k].hash) { hp_st[k].hash = hash, memcpy(hp_st[k].f, f, sizeof f); break; }
        if (probes == 256) { hp_dropped++, hp_unlock(); return; }
        k = (k + 1) & (HP_STACKS - 1);
    }
    uint32_t s = hp_slot(p);
    for (int probes = 0;; probes++) {
        uintptr_t h = __atomic_load_n(&hp_live[s].p, __ATOMIC_RELAXED);
        if (h == p) { hp_remove(s), s = hp_slot(p), probes = -1; continue; }   // (its free was missed)
        if (!h) break;
        if (probes == 4096) { hp_dropped++, hp_unlock(); return; }
        s = (s + 1) & (HP_LIVE - 1);
    }
    hp_live[s].stack = k, hp_live[s].samples = (uint32_t)samples;
    __atomic_store_n(&hp_live[s].p, p, __ATOMIC_RELAXED);
    hp_st[k].live += samples * HP_SAMPLE, hp_st[k].blocks++;
    if (hp_st[k].live > hp_st[k].peak) hp_st[k].peak = hp_st[k].live;
    hp_samples_live += samples;
    hp_unlock();
}

void *__wrap_ps5_heap_malloc(size_t n) {
    void *r = __real_ps5_heap_malloc(n);
    if (hp_on) hp_allocated(r, n);
    return r;
}
void *__wrap_ps5_heap_calloc(size_t c, size_t n) {
    void *r = __real_ps5_heap_calloc(c, n);
    if (hp_on) hp_allocated(r, c * n);
    return r;
}
void *__wrap_ps5_heap_memalign(size_t a, size_t n) {
    void *r = __real_ps5_heap_memalign(a, n);
    if (hp_on) hp_allocated(r, n);
    return r;
}
void *__wrap_ps5_heap_realloc(void *p, size_t n) {
    if (!hp_on) return __real_ps5_heap_realloc(p, n);
    void *r = __real_ps5_heap_realloc(p, n);
    if (r || !n) {   // the old block is gone (moved, grown in place or freed): it leaves, the result comes in
        hp_freed(p);
        if (r) hp_allocated(r, n);
    }
    return r;
}
void __wrap_ps5_heap_free(void *p) {
    if (hp_on && p) hp_freed(p);
    __real_ps5_heap_free(p);
}

// From ps5_cuadre_log (every ~10 s): switches on at the first call when the ini asks for it; logs once a minute.
void ps5_heapprof_log(void) {
    static int checked;
    static uint32_t last;
    if (!checked) {
        checked = 1;
        const char *cfg_get(const char *name);
        const char *e = cfg_get("PW_PS5_HEAP_PROFILE");
        if (!(e && *e && atoi(e) != 0)) return;
        hp_st = __real_ps5_heap_calloc(HP_STACKS, sizeof *hp_st);
        hp_live = __real_ps5_heap_calloc(HP_LIVE, sizeof *hp_live);
        if (!hp_st || !hp_live) { rt_logf("mem: heap profile: no memory for its tables, off\n"); return; }
        __atomic_store_n(&hp_on, 1, __ATOMIC_RELEASE);
        rt_logf("mem: heap profile on: one sample per %u KiB allocated, %u stacks, %u live slots\n", HP_SAMPLE >> 10,
                HP_STACKS, HP_LIVE);
        last = (uint32_t)(plat_now_ns() / 1000000000ull);
        return;
    }
    if (!hp_on) return;
    uint32_t now = (uint32_t)(plat_now_ns() / 1000000000ull);
    if (now - last < 60u) return;
    last = now;
    // A copy of the table taken under the lock (memcpy, no allocation), then sorted outside it: the ten stacks holding
    // most, the ten that grew most since the first log (p245: what the slope is made of), and the growth by the first
    // frame alone (the code that called malloc, whatever called it), the «origen» of the hoja's fase 4 step 1.
    static HpStack *snap;
    static int based;
    if (!snap && !(snap = __real_ps5_heap_calloc(HP_STACKS, sizeof *snap))) return;
    uint64_t total, dropped, stacks = 0;
    hp_lock();
    if (!based) {
        for (uint32_t i = 0; i < HP_STACKS; i++) hp_st[i].base = hp_st[i].live;
        based = 1;
    }
    memcpy(snap, hp_st, sizeof *snap * HP_STACKS);
    total = hp_samples_live * HP_SAMPLE, dropped = hp_dropped;
    hp_unlock();
    for (uint32_t i = 0; i < HP_STACKS; i++) stacks += snap[i].hash != 0;
    const uintptr_t exe = plat_exe_base();
    rt_logf("mem: heap profile t=%u: %llu MiB live by sample, %llu MiB allocated in all, %llu stacks, %llu dropped\n",
            now, (unsigned long long)(total >> 20), (unsigned long long)(hp_alloc_bytes >> 20),
            (unsigned long long)stacks, (unsigned long long)dropped);
    enum { TOP = 10 };
    for (int pass = 0; pass < 2; pass++) {   // 0: by live bytes, 1: by growth since the first log
        int idx[TOP], n = 0;
        for (uint32_t i = 0; i < HP_STACKS; i++) {
            if (!snap[i].hash) continue;
            int64_t v = pass ? (int64_t)snap[i].live - (int64_t)snap[i].base : (int64_t)snap[i].live;
            if (v <= 0) continue;
            int at;
            if (n < TOP) at = n++;
            else {
                const HpStack *w = &snap[idx[TOP - 1]];
                if ((pass ? (int64_t)w->live - (int64_t)w->base : (int64_t)w->live) >= v) continue;
                at = TOP - 1;
            }
            idx[at] = (int)i;
            for (; at > 0; at--) {
                const HpStack *x = &snap[idx[at - 1]], *y = &snap[idx[at]];
                int64_t vx = pass ? (int64_t)x->live - (int64_t)x->base : (int64_t)x->live;
                int64_t vy = pass ? (int64_t)y->live - (int64_t)y->base : (int64_t)y->live;
                if (vx >= vy) break;
                int t = idx[at - 1]; idx[at - 1] = idx[at], idx[at] = t;
            }
        }
        for (int r = 0; r < n; r++) {
            const HpStack *k = &snap[idx[r]];
            char line[400];
            int w = snprintf(line, sizeof line, "mem: heap profile %s%d %llu MiB (%+lld since first, peak %llu) in %llu:",
                             pass ? "grow#" : "#", r, (unsigned long long)(k->live >> 20),
                             (long long)(((int64_t)k->live - (int64_t)k->base) / (1 << 20)),
                             (unsigned long long)(k->peak >> 20), (unsigned long long)k->blocks);
            for (int i = 0; i < HP_FRAMES && k->f[i] && w < (int)sizeof line - 24; i++)
                w += snprintf(line + w, sizeof line - (size_t)w, " %#llx",
                              (unsigned long long)(k->f[i] > exe ? k->f[i] - exe : k->f[i]));
            rt_logf("%s\n", line);
        }
    }
    // growth by caller of malloc (first frame): a small open table on the stack of the logging thread
    enum { NC = 256 };
    struct { uintptr_t f; int64_t grow; uint64_t live; } by[NC];
    memset(by, 0, sizeof by);
    for (uint32_t i = 0; i < HP_STACKS; i++) {
        if (!snap[i].hash) continue;
        uintptr_t f = snap[i].f[0];
        uint32_t h = (uint32_t)((f * 0x9E3779B97F4A7C15ull) >> 56);
        for (uint32_t t = 0; t < NC; t++, h = (h + 1) & (NC - 1))
            if (!by[h].f || by[h].f == f) {
                by[h].f = f ? f : 1, by[h].grow += (int64_t)snap[i].live - (int64_t)snap[i].base, by[h].live += snap[i].live;
                break;
            }
    }
    char line[600];
    int w = snprintf(line, sizeof line, "mem: heap profile callers t=%u (MiB grown since first / live):", now);
    for (int r = 0; r < 8; r++) {
        int best = -1;
        for (int i = 0; i < NC; i++)
            if (by[i].f && by[i].grow > 0 && (best < 0 || by[i].grow > by[best].grow)) best = i;
        if (best < 0) break;
        w += snprintf(line + w, sizeof line - (size_t)w, " [%#llx %+.1f/%.1f]",
                      (unsigned long long)(by[best].f > exe ? by[best].f - exe : by[best].f),
                      by[best].grow / 1048576.0, by[best].live / 1048576.0);
        by[best].grow = 0;
    }
    rt_logf("%s\n", line);
    extern void nvn_copy_stats(uint64_t out[32]) __attribute__((weak));
    if (nvn_copy_stats) {
        uint64_t c[32];
        nvn_copy_stats(c);
        rt_logf("mem: heap profile copies t=%u: %llu live recording copies, %.1f MiB, %llu released but still queued, %llu made; "
                "by submissions since last use: never %llu (of them made >=6000 ago %llu), <600 %llu, <6000 %llu, <60000 %llu, "
                "older %llu (unused >=6000: %.1f MiB); control pages %llu; used again after >=6000 %llu, >=20000 %llu, "
                ">=60000 %llu, >=600000 %llu idle (longest %llu); sweeps %llu released %llu (last %llu us, max %llu us; longest lock hold %llu us; resident-skipped pages %llu); grave %llu (%.1f MiB), freed from it %llu, brought back %llu; peeked pages %llu, marks gone on them %llu; store slabs %.1f MiB, cells live %.1f MiB; zero pages swept %llu\n",
                now, (unsigned long long)c[0], c[1] / 1048576.0, (unsigned long long)c[2], (unsigned long long)c[3],
                (unsigned long long)c[4], (unsigned long long)c[11], (unsigned long long)c[5], (unsigned long long)c[6],
                (unsigned long long)c[7], (unsigned long long)c[8], c[9] / 1048576.0, (unsigned long long)c[10],
                (unsigned long long)c[12], (unsigned long long)c[13], (unsigned long long)c[14], (unsigned long long)c[15],
                (unsigned long long)c[16], (unsigned long long)c[17], (unsigned long long)c[18], (unsigned long long)c[19],
                (unsigned long long)c[20], (unsigned long long)c[21], (unsigned long long)c[22], (unsigned long long)c[23],
                c[24] / 1048576.0, (unsigned long long)c[25], (unsigned long long)c[26], (unsigned long long)c[27],
                (unsigned long long)c[28], c[29] / 1048576.0, c[30] / 1048576.0, (unsigned long long)c[31]);
    }
    for (uint32_t i = 0; i < hp_nbig; i++)   // p269 (fable.md P5)
        rt_logf("mem: heap big block t=%u: %llu MiB at most, %llu times, from mkw+%#llx mkw+%#llx mkw+%#llx\n", now,
                (unsigned long long)(hp_big[i].max >> 20), (unsigned long long)hp_big[i].n,
                (unsigned long long)(hp_big[i].f[0] ? hp_big[i].f[0] - plat_exe_base() : 0),
                (unsigned long long)(hp_big[i].f[1] ? hp_big[i].f[1] - plat_exe_base() : 0),
                (unsigned long long)(hp_big[i].f[2] ? hp_big[i].f[2] - plat_exe_base() : 0));
    extern void nvn_first_use_stats(uint64_t out[7]) __attribute__((weak));
    if (nvn_first_use_stats) {   // p276
        uint64_t c[7];
        nvn_first_use_stats(c);
        rt_logf("mem: copies first used t=%u: %llu in all; after <6000 %llu, <60000 %llu, <600000 %llu, more %llu "
                "submissions (longest %llu); never used and old, to the grave %llu\n", now, (unsigned long long)c[5],
                (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[3],
                (unsigned long long)c[4], (unsigned long long)c[6]);
    }
    extern void nvn_byaddr_stats(uint64_t out[6]) __attribute__((weak));
    if (nvn_byaddr_stats) {   // p270 (fable.md P1)
        uint64_t c[6];
        nvn_byaddr_stats(c);
        if (c[5])
            rt_logf("mem: copies by place t=%u: %llu recordings, %llu new places, %llu again in place, %llu written over "
                    "(to the grave), %llu live\n", now, (unsigned long long)c[0], (unsigned long long)c[1],
                    (unsigned long long)c[2], (unsigned long long)c[3], (unsigned long long)c[4]);
    }
    extern void ps5_radv_big_log(void) __attribute__((weak));
    if (ps5_radv_big_log) ps5_radv_big_log();   // p269
    extern void nvn_cmdmem_stats(uint64_t out[16]) __attribute__((weak));
    if (nvn_cmdmem_stats) {   // p267
        uint64_t c[16];
        nvn_cmdmem_stats(c);
        if (c[11])
            rt_logf("mem: cmdmem t=%u: %llu recordings, ours %.1f MiB against the console's %.1f MiB; %llu past the game's "
                    "command memory (worst %llu %%); %llu adds over %llu pages; %llu uses, %llu after the memory was given "
                    "again (%llu copies, longest %llu submissions after made)\n", now, (unsigned long long)c[0],
                    c[1] / 1048576.0, c[2] / 1048576.0, (unsigned long long)c[3], (unsigned long long)c[4],
                    (unsigned long long)c[5], (unsigned long long)c[6], (unsigned long long)c[7], (unsigned long long)c[8],
                    (unsigned long long)c[9], (unsigned long long)c[10]);
        if (c[11])
            rt_logf("mem: cmdmem overwritten t=%u: same start and bytes %llu, same start other bytes %llu, partial %llu, "
                    "writer gone %llu\n", now, (unsigned long long)c[12], (unsigned long long)c[13],
                    (unsigned long long)c[14], (unsigned long long)c[15]);
    }
    extern void nvn_copy_cold_stats(uint64_t out[8]) __attribute__((weak));
    if (nvn_copy_cold_stats) {   // p265
        uint64_t c[8];
        nvn_copy_cold_stats(c);
        if (c[7])
            rt_logf("mem: heap profile cold copies t=%u: %llu packed (%.1f MiB raw in %.1f MiB, %llu blocks), %llu thawed now, "
                    "%llu thaws, %llu dropped again\n", now, (unsigned long long)c[0], c[1] / 1048576.0, c[2] / 1048576.0,
                    (unsigned long long)c[3], (unsigned long long)c[4], (unsigned long long)c[5], (unsigned long long)c[6]);
    }
    extern void vk_sync_timeline_stats(uint64_t out[4]) __attribute__((weak));
    if (vk_sync_timeline_stats) {
        uint64_t v[4];
        vk_sync_timeline_stats(v);
        rt_logf("mem: heap profile timelines t=%u: main submitted %llu reached %llu (lag %lld), parts submitted %llu reached %llu (lag %lld)\n",
                now, (unsigned long long)v[0], (unsigned long long)v[1], (long long)(v[0] - v[1]), (unsigned long long)v[2],
                (unsigned long long)v[3], (long long)(v[2] - v[3]));
    }
    extern void gfx_shader_spirv_stats(uint64_t out[6]) __attribute__((weak));
    if (gfx_shader_spirv_stats) {
        uint64_t v[6];
        gfx_shader_spirv_stats(v);
        rt_logf("mem: heap profile spirv t=%u: kept %llu shaders %.1f MiB, prepared %llu %.1f MiB, released %llu\n", now,
                (unsigned long long)v[0], v[1] / 1048576.0, (unsigned long long)v[2], v[3] / 1048576.0,
                (unsigned long long)v[4]);
    }
}
