#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_pool_index.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_mem_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- census
static volatile int64_t traffic[VK_MCLS_N][VK_MUSE_N];

// Every caller is the replay (vk_exec*, under vk_sync_submit's lock), about ten adds per draw: one writer at a time, so
// a plain add, not a locked one. An add racing the census's reset may be lost.
void vk_mem_count(int cls, int use, uint64_t bytes) {
    if ((unsigned)cls < VK_MCLS_N && (unsigned)use < VK_MUSE_N)
        __atomic_store_n(&traffic[cls][use], __atomic_load_n(&traffic[cls][use], __ATOMIC_RELAXED) + (int64_t)bytes,
                         __ATOMIC_RELAXED);
}

void flag_names(uint32_t f, char *buf, size_t n) {
    static const char *const names[] = {"CPU_NO_ACCESS", "CPU_UNCACHED", "CPU_CACHED", "GPU_NO_ACCESS", "GPU_UNCACHED",
                                        "GPU_CACHED", "SHADER_CODE", "COMPRESSIBLE", "PHYSICAL", "VIRTUAL"};
    size_t k = 0;
    buf[0] = 0;
    for (int i = 0; i < 10; i++)
        if (f >> i & 1) k += (size_t)snprintf(buf + k, k < n ? n - k : 0, "%s%s", k ? "|" : "", names[i]);
    if (!k) snprintf(buf, n, "none");
}

// One line per (kind, flags) group of the live pools, then the bytes the replay bound or copied per frame by pool
// class since the previous census (the first one: since frame 1200). Logged at frame 1800 (in the world from the
// run-game saves), at frame 600, and with PW_TRACE=perf every 1800 frames.



// PW_VRAM_LOG=<frames> (diagnosis, off by default): the "mem: vram" line every that many presented frames, without
// the rest of PW_TRACE=perf (its GPU timestamps change the frame being measured). For a session whose frame rate falls
// after some courses on an 8 GB GPU (7.5 of 8 GB in use, the menu drawn in 80 ms, 12/11/2026): what grows from course
// to course, and whether it is ever given back. The ctl command "vram" logs one now.
static uint64_t vram_every(void) {
    static int64_t n = -1;
    if (n < 0) {
        const char *e = cfg_get("PW_VRAM_LOG");
        n = e && *e ? atoll(e) : 0;
        if (n < 0) n = 0;
        if (n) rt_log("mem: the vram line every %lld frames (PW_VRAM_LOG)", (long long)n);
    }
    return (uint64_t)n;
}

// A capture holds a few frames (build/cap/race: 3), so the per-60-frames summaries above never come in a replay: the
// same lines once at its end, averaged over the frames it presented (mir-base, 14/11/2026).
void vk_mem_replay_log(uint64_t frames) {
    mirror_log(frames);
    shadow_log(frames);
}

// PW_SYS_FREE_MIN_MIB=<MiB> (1024 on PS5, 0 = off elsewhere): every 30 frames, with less system memory free than that,
// released and idle mirrored textures go (vk_texture_trim's rule: uploaded again from their storage on next use), up
// to half as much again as the shortfall. On the PS5 the game's memory and the GPU's share 12 GB: the game grew to
// 6.3 GB in 8 minutes while VMA stayed far below its own cap (gpu_mem_limit), so no texture ever went and the game's
// next commit failed (runs 51-53, 280-517 s; Lichii's expected/critical thresholds look at VRAM a console lacks).
static void relieve(uint64_t bytes) {   // rt_relieve_memory: another part of the runtime is out of memory
    vk_texture_trim(bytes);
    vk_mem_collect();
}

// (Port World) The free memory, read by a thread of its own every 500 ms: plat_mem_info on the PS5 (heap and shared
// memory statistics and the system's query) took 20-50 ms on the present path, one frame in 30 at 14-26 fps
// (run p94, 2026-11-19: PW_FLIGHT, every slow frame at frame % 30 == 1, no other work in it).
// g_total_mib: the total of the same read; g_read_ns: when that read began (P21: a trim waits for a read begun after it).
static volatile float g_free_mib = -1, g_total_mib = -1;
static volatile uint64_t g_read_ns;
static void mem_watch(void *arg) {
    (void)arg;
    for (;;) {
        float used, total, proc;
        uint64_t t = plat_now_ns();
        plat_mem_info(&used, &total, &proc);
        g_total_mib = total;
        g_free_mib = total > 0 ? total - used : -1;
        __atomic_store_n(&g_read_ns, t, __ATOMIC_RELEASE);
#ifdef __PROSPERO__
        { void ps5_spare_tick(void); ps5_spare_tick(); }   // P28: the spare run taken, or taken again (ps5_mem.c)
#endif
        // P25 (PW_MEM_WATCH_SLOW, diagnosis, 0 by default; "ab": in the B blocks of PW_AB): a read every 2 s instead of
        // 500 ms. p150/p152 kept one frame over 50 ms in nearly every 60-frame window of the second half of the
        // session, with no read on the present path left: if the mem watch's read (30-55 ms, growing with the session)
        // stalls the other threads, the B blocks have a quarter of those reads and fewer slow windows.
        static int slow = -1;
        if (slow < 0) {
            slow = rt_knob("MEM_WATCH_SLOW", "0");
            if (slow) rt_log("mem: the mem watch reads every 2 s%s (PW_MEM_WATCH_SLOW)", slow == 2 ? " in the B blocks" : "");
        }
        plat_sleep_ms(RT_KNOB_ON(slow) ? 2000 : 500);
    }
}

// P21 (PW_PRESSURE_SYNC, 0 by default; 1 = as before, "ab" = as before in the B blocks of PW_AB): plat_mem_info takes
// 30-55 ms on the PS5 (P7, run p137), and under the line this check used to call it twice on the present path (before
// the trim and after it, the second only for a log written once in 64), every 30 frames: from the second race on the
// PS5 lives under the line, so 60-110 ms about twice a second (auditar.md §13.1.1). Now it trims from the mem watch's
// last read, and after a trim waits for a read begun once the trim ended (the earlier one still counts the textures that
// went). The time the check takes (reads, trim, collect) goes in its log line either way.
static void system_pressure(uint64_t frame) {
    static int64_t min_mib = -1;
    static int sync_mode;
    rt_relieve_memory = relieve;
    if (race_scene_clean_take()) {
        vk_texture_scene_clean();
        vk_mem_collect();
    }
    static uint64_t trims, trimmed_mib, spent_ns, spent_max_ns, trim_end_ns, empty_until_ns, empty_skips;
    static int64_t empty_ms = -1;
    if (min_mib < 0) {
        const char *e = cfg_get("PW_SYS_FREE_MIN_MIB");
#ifdef __PROSPERO__
        min_mib = e && *e ? atoll(e) : 1024;
#else
        min_mib = e && *e ? atoll(e) : 0;
#endif
        if (min_mib < 0) min_mib = 0;
        const char *em = cfg_get("PW_TRIM_EMPTY_MS");
        empty_ms = em && *em ? atoll(em) : 3000;
        if (empty_ms < 0) empty_ms = 0;
        sync_mode = rt_knob("PRESSURE_SYNC", "0");
        if (min_mib) rt_log("mem: textures trimmed below %lld MiB of free system memory (PW_SYS_FREE_MIN_MIB); "
                            "memory read %s (PW_PRESSURE_SYNC); empty-trim backoff %lld ms (PW_TRIM_EMPTY_MS)",
                            (long long)min_mib,
                            sync_mode == 2 ? "on the present path in the B blocks" : sync_mode ? "on the present path"
                                                                                                 : "by the mem watch only",
                            (long long)empty_ms);
    }
    if (!min_mib || frame % 30) return;
    static int32_t watching;
    if (!plat_xchg32(&watching, 1) && !plat_thread_spawn(mem_watch, NULL, "mem watch", 0)) watching = 2;
    int sync = watching == 2 || RT_KNOB_ON(sync_mode);
    uint64_t t0 = plat_now_ns();
    float free_mib = g_free_mib, total = g_total_mib, used, proc;
    if (watching == 2) {   // no thread: read here, as before
        plat_mem_info(&used, &total, &proc);
        free_mib = total > 0 ? total - used : -1;
    }
    // P22b: room inside the texture pool counts as free, but not under 384 MiB of system memory free: the game's and
    // the CPU's allocations cannot use the pool (p157's last failure was a RomFS buffer). Keep real_free separate so
    // P22b never inflates vk_trim_free_mib into keeping old textures until heap1 spills into heap0 (p202-p22-32m).
    float real_free = free_mib;
    float pool_mib = (float)vk_tex_pool_free_bytes() / 1048576.f;
    if (free_mib >= 384.f) free_mib += pool_mib;
    else pool_mib = 0;
    // (Port World) p201/p203: separate heap1 anti-spill guard. Never inflate trim size above trim_cap_mib when real
    // system RAM (real_free) is healthy (>= 384 MiB). Subtract pool_mib from heap1 blockBytes so free holes inside
    // P22 blocks do not trigger redundant trimming.
    static int64_t h1_lim_mib = -1;
    if (h1_lim_mib < 0) {
        const char *h1 = cfg_get("PW_GPU_MEM_LIMIT_HEAP1");
        h1_lim_mib = h1 && *h1 ? atoll(h1) : 0;
        if (h1_lim_mib < 0) h1_lim_mib = 0;
    }
    float h1_hr = -1.f;
    if (h1_lim_mib > 0) {
        VkCtx *vc = vk_ctx();
        if (vc && vc->vma && vc->mem_props.memoryHeapCount > 1) {
            VmaBudget vb[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(vc->vma, vb);
            float h1_used = (float)((double)vb[1].statistics.blockBytes / 1048576.0) - pool_mib;
            if (h1_used < 0.f) h1_used = 0.f;
            h1_hr = (float)h1_lim_mib - h1_used;
            if (h1_hr < 0.f) h1_hr = 0.f;
        }
    }
    int sys_low = free_mib >= 0.f && free_mib < (float)min_mib;
    int h1_low = h1_hr >= 0.f && h1_hr < 256.f;
    if (!sys_low && !h1_low) return;
    if (sync) {
        plat_mem_info(&used, &total, &proc);   // the exact figures for the trim and the log
        if (total <= 0) return;
        real_free = total - used;
        free_mib = real_free >= 384.f ? real_free + pool_mib : real_free;
        sys_low = free_mib < (float)min_mib;
        if (!sys_low && !h1_low) return;
    } else if (sys_low && !h1_low && __atomic_load_n(&g_read_ns, __ATOMIC_ACQUIRE) <= trim_end_ns) {
        return;   // the mem watch has not read since the last trim ended
    }
    // (Port World) p210: only lower vk_trim_free_mib to h1_hr when heap1 is truly about to spill (< 128 MiB);
    // otherwise keep real_free so mild heap1 trims only evict old textures (>= 2400 subs / ~10 s) and never
    // collapse into 64-submission F4 thrashing while gigabytes of system RAM are free.
    float eff_free = (h1_low && h1_hr < 128.f && (real_free < 0.f || h1_hr < real_free)) ? h1_hr : real_free;
    if (empty_ms > 0 && real_free >= 384.f && !h1_low && t0 < empty_until_ns) {
        empty_skips++;
        return;   // P30: last trim found nothing to evict; back off instead of scanning every 30 frames
    }
    float short_mib = sys_low ? (float)min_mib - free_mib : (256.f - h1_hr);
    if (short_mib < 0.f) short_mib = 0.f;
    uint64_t want = (uint64_t)(short_mib * 1.5f + 64.f) << 20;
    // (Port World) P23 (PW_TRIM_CAP_MIB, default 0 = uncapped): cap each memory-pressure trim to at most this many
    // MiB while real system free memory stays at or above 384 MiB (below 384 MiB, allow up to 256 MiB per check).
    static int64_t trim_cap_mib = -1;
    if (trim_cap_mib < 0) {
        const char *ec = cfg_get("PW_TRIM_CAP_MIB");
        trim_cap_mib = ec && *ec ? atoll(ec) : 0;
        if (trim_cap_mib > 0)
            rt_log("mem: memory-pressure trims capped to %lld MiB per check above 384 MiB free (PW_TRIM_CAP_MIB)",
                   (long long)trim_cap_mib);
    }
    if (trim_cap_mib > 0 && real_free >= 384.f && want > (uint64_t)trim_cap_mib << 20)
        want = (uint64_t)trim_cap_mib << 20;
    else if (want > (256ull << 20))
        want = 256ull << 20;   // (Port World) p197/p201: smooth recovery below 384 MiB free without 1 GiB nukes
    vk_trim_free_mib = eff_free;   // PW_TRIM_GUARD / p201/p203: tier idle floor by min(real_free, h1_hr when < 384)
    int went = vk_texture_trim(want);
    vk_trim_free_mib = -1;
    vk_mem_collect_async();
    float after = -1;
    if (sync) {
        float used2, total2;
        plat_mem_info(&used2, &total2, &proc);
        after = total2 - used2;
    }
    trim_end_ns = plat_now_ns();
    if (went) empty_until_ns = 0;
    else if (empty_ms > 0 && real_free >= 384.f) empty_until_ns = trim_end_ns + (uint64_t)empty_ms * 1000000ull;
    uint64_t took = trim_end_ns - t0;
    spent_ns += took;
    if (took > spent_max_ns) spent_max_ns = took;
    trims++;
    if (went) trimmed_mib += (uint64_t)(want >> 20);
    uint64_t g_ret, g_kept;
    uint32_t g_floor;
    vk_texture_trim_guard_stats(&g_ret, &g_floor, &g_kept);
    if (trims <= 16 || !(trims & (trims - 1)) || !(trims % 64))
        rt_log("mem: frame %llu: %.0f MiB free of %.0f (below %lld): textures trimmed (%s, asked %llu MiB), %.0f MiB free "
               "after (-1: not read, P21); %llu checks under the line so far (%llu skipped empty), %llu MiB asked in all; guard: %llu came "
               "back, floor %u submissions, %llu kept; this check %.2f ms (%s), all %.0f ms, longest %.2f ms; texture pool "
               "free %.0f MiB (counted as free, P22b)",
               (unsigned long long)frame, free_mib, total, (long long)min_mib, went ? "some went" : "none could go",
               (unsigned long long)(want >> 20), after, (unsigned long long)trims, (unsigned long long)empty_skips,
               (unsigned long long)trimmed_mib,
               (unsigned long long)g_ret, g_floor, (unsigned long long)g_kept, took / 1e6, sync ? "sync" : "watch",
               spent_ns / 1e6, spent_max_ns / 1e6, pool_mib);
}

// (Port World, hoja de ruta de memoria, fase 0a) PW_LEDGER=<frames> (default 600; 0 off): one line with what holds GPU
// memory, whatever PW_TRACE and PW_VRAM_LOG say; work/tools/ledger.py reads it with the PS5 layer's reclaim line.
// driver: what the heaps hold beyond VMA's blocks (the driver's own buffers).
void ps5_radv_mem_stats(uint64_t n[6], uint64_t bytes[6], uint64_t peak[6], uint64_t *fail) __attribute__((weak));
static void ledger_log(uint64_t frame) {
    static int every = -1;
    if (every < 0) {
        const char *e = cfg_get("PW_LEDGER");
        every = e && *e ? atoi(e) : 600;
    }
    if (!every || frame % (uint64_t)every) return;
    VkCtx *c = vk_ctx();
    if (!c) return;
    VmaBudget vb[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, vb);
    uint64_t blocks = 0, allocs = 0, usage = 0;
    for (uint32_t h = 0; h < c->mem_props.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
        blocks += vb[h].statistics.blockBytes, allocs += vb[h].statistics.allocationBytes, usage += vb[h].usage;
    vk_texture_reap_overlapped();   // (fase 1) PW_TARGET_REAP
    VkTexCensus t;
    vk_texture_census(&t);
    const double M = 1048576.0;
    rt_log("mem: ledger frame %llu: gpu_usage %.0f gpu_vma %.0f gpu_alloc %.0f gpu_driver %.0f tex_live %llu %.0f "
           "tex_released %llu %.0f astc_bc7 %.0f astc_rgba8 %.0f targets %llu %.0f targets_stale %llu %.0f "
           "targets_over %llu %.0f targets_old %.0f targets_dead %.0f big %.0f dup %llu %.0f dup_astc %.0f "
           "phys_chunks %.0f placed %.0f shadow %.0f pending %d (MiB)",
           (unsigned long long)frame, usage / M, blocks / M, allocs / M, usage > blocks ? (usage - blocks) / M : 0.0,
           (unsigned long long)t.live, t.bytes_live / M, (unsigned long long)t.released, t.bytes_released / M,
           (t.astc_bytes - t.astc_rgba_bytes) / M, t.astc_rgba_bytes / M, (unsigned long long)t.target_n, t.target_bytes / M,
           (unsigned long long)t.target_stale_n, t.target_stale_bytes / M, (unsigned long long)t.target_over_n,
           t.target_over_bytes / M, t.target_old_bytes / M, t.target_dead_bytes / M, t.big_bytes / M,
           (unsigned long long)t.dup_n, t.dup_store_bytes / M, t.dup_astc_store_bytes / M, phys_backed_bytes / M,
           placed_bytes / M, s_live_bytes / M, dead_pending());
    if (ps5_radv_mem_stats) {   // fase 0c: what RADV holds, by kind (platform/ps5_mem.c, PS5 only)
        uint64_t n[6], b[6], pk[6], fail;
        ps5_radv_mem_stats(n, b, pk, &fail);
        rt_log("mem: ledger radv frame %llu: window32 %llu %.0f (peak %.0f), le64k %llu %.0f (peak %.0f), le2m %llu %.0f "
               "(peak %.0f), le8m %llu %.0f (peak %.0f), le32m %llu %.0f (peak %.0f), big %llu %.0f (peak %.0f), failed %llu (MiB)",
               (unsigned long long)frame, (unsigned long long)n[0], b[0] / M, pk[0] / M, (unsigned long long)n[1], b[1] / M,
               pk[1] / M, (unsigned long long)n[2], b[2] / M, pk[2] / M, (unsigned long long)n[3], b[3] / M, pk[3] / M,
               (unsigned long long)n[4], b[4] / M, pk[4] / M, (unsigned long long)n[5], b[5] / M, pk[5] / M,
               (unsigned long long)fail);
    }
    if (frame % ((uint64_t)every * 6) == 0) rt_log("mem: ledger targets frame %llu: %s", (unsigned long long)frame, t.target_top);
    if (frame % ((uint64_t)every * 6) == 0)   // (fase 1, medida) what the targets would hold on the console, and by last use
        rt_log("mem: ledger targets2 frame %llu: images %.0f union %.0f storage %.0f; not sparse: images %.0f storage %.0f; "
               "used <=60 %.0f, 61-600 %.0f, older %.0f; written by the GPU %.0f, uploaded only %.0f; %u classes, "
               "past the top 20 %.0f, past the cap %.0f; "
               "classes (image/storage): %s (MiB)", (unsigned long long)frame,
               t.target_bytes / M, t.target_union_bytes / M, t.target_storage_bytes / M, t.target_ns_img_bytes / M,
               t.target_ns_sto_bytes / M, t.target_age60_bytes / M, t.target_age600_bytes / M, t.target_ageold_bytes / M,
               t.target_gpu_bytes / M, t.target_cpu_bytes / M, t.target_ncl, t.target_rest_bytes / M, t.target_lost_bytes / M, t.target_top20);
    if (frame % ((uint64_t)every * 6) == 0)
    {
        uint64_t sb, ss, st;
        int64_t si, sbn;
        vk_sparse_mem(&sb, &ss, &st, &si, &sbn);
        rt_log("mem: ledger targets3 frame %llu: sparse targets %llu: %s (image/storage MiB); sparse resident: blocks %.0f "
               "slots %.0f tails %.0f MiB, %lld images, %lld blocks bound so far", (unsigned long long)frame,
               (unsigned long long)t.sparse_n, t.sparse_top, sb / 1048576.0, ss / 1048576.0, st / 1048576.0,
               (long long)si, (long long)sbn);
    }
    if (frame % ((uint64_t)every * 6) == 0)
        rt_log("mem: ledger targets4 frame %llu: %s (MiB)", (unsigned long long)frame, t.target_stale_top);
}

void ps5_cuadre_log(const char *tag) __attribute__((weak));   // platform/ps5_mem.c (fase 0f: the first frame's photo)
void vk_mem_census(uint64_t frame) {
    static uint64_t window_start;
    static int cuadre_first;
    if (ps5_cuadre_log && !cuadre_first) cuadre_first = 1, ps5_cuadre_log("frame1");
    system_pressure(frame);
    ledger_log(frame);
    gen_release_unused(frame);
    if (frame % 600 == 0) {   // p259: SPIR-V of idle shaders (fase 4.4)
        extern void gfx_shader_spirv_trim(void) __attribute__((weak));
        if (gfx_shader_spirv_trim) gfx_shader_spirv_trim();
    }
    mem_early_log(frame);   // PW_EARLY_READ
    uint64_t every = vram_every();
    if (((rt_trace & RT_TRACE_PERF) && frame % 150 == 0) || (every && frame % every == 0)) vram_log(frame);
    if (vk_dirty_census && !vk_mirror_on) dirty_frame(frame);
    if ((rt_trace & RT_TRACE_PERF) ? frame % 60 == 0 : frame == 600 || frame == 1800)
        mirror_log(frame), shadow_log(frame);   // mirror_log also logs the write-watch line
    if (frame == 1200) {   // loading is over: the first window starts here
        for (int c = 0; c < VK_MCLS_N; c++)
            for (int u = 0; u < VK_MUSE_N; u++) plat_xchg64(&traffic[c][u], 0);
        window_start = frame;
        return;
    }
    // Frame 600 as well: runs on slow machines end before 1800.
    if (frame != 600 && (frame % 1800 || !(frame == 1800 || (rt_trace & RT_TRACE_PERF)))) return;
    typedef struct { int kind; uint32_t flags; uint64_t n, bytes; } Group;
    Group g[64];
    int ng = 0;
    uint64_t total[4] = {0}, count[4] = {0};
    plat_mutex_lock_shared(&pool_lock);
    for (int i = 0; i < pool_index.n; i++) {
        const PoolRec *r = pool_index.e[i].buf;
        int j = 0;
        while (j < ng && (g[j].kind != r->kind || g[j].flags != r->flags)) j++;
        if (j == ng && ng < 64) g[ng++] = (Group){r->kind, r->flags, 0, 0};
        if (j < ng) g[j].n++, g[j].bytes += r->size;
        total[r->kind] += r->size, count[r->kind]++;
    }
    plat_mutex_unlock_shared(&pool_lock);
    rt_log("mem: census at frame %llu: import %llu pools %.1f MiB (%d backing failures so far), physical %llu pools %.1f MiB, "
           "virtual %llu pools %.1f MiB of address space",
           (unsigned long long)frame, (unsigned long long)count[POOL_IMPORT], total[POOL_IMPORT] / 1048576.0,
           __atomic_load_n(&n_import_failures, __ATOMIC_RELAXED), (unsigned long long)count[POOL_PHYS],
           total[POOL_PHYS] / 1048576.0,
           (unsigned long long)count[POOL_VIRT], total[POOL_VIRT] / 1048576.0);
    static const char *const kinds[] = {"", "import", "physical", "virtual"};
    for (int j = 0; j < ng; j++) {
        char f[160];
        flag_names(g[j].flags, f, sizeof f);
        rt_log("mem:   %s %#x %s: %llu pools, %.1f MiB", kinds[g[j].kind], g[j].flags, f, (unsigned long long)g[j].n,
               g[j].bytes / 1048576.0);
    }
    uint64_t frames = window_start && frame > window_start ? frame - window_start : frame;
    static const char *const cls[] = {"", "host CPU_NO_ACCESS", "host CPU_UNCACHED", "host CPU_CACHED", "device", "scratch"};
    rt_log("mem: traffic per frame over %llu frames, MiB (bound ranges, not bytes read): class: vertex index uniform "
           "storage indirect copy-src gpu-write cpu-read", (unsigned long long)frames);
    for (int c = 1; c < VK_MCLS_N; c++) {
        double v[VK_MUSE_N];
        for (int u = 0; u < VK_MUSE_N; u++) v[u] = plat_xchg64(&traffic[c][u], 0) / 1048576.0 / (double)(frames ? frames : 1);
        rt_log("mem:   %s: %.2f %.2f %.2f %.2f %.3f %.2f %.2f %.3f", cls[c], v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
    }
    window_start = frame;
}

static int g_discrete;   // vk_mem_class_log: the device class is discrete

// PW_VRAM_USED (default: vma on a discrete GPU, driver otherwise; "ab"): what counts as VRAM in use against the
// driver's budget. The driver's heap usage on NVIDIA's Windows driver includes the host memory the runtime imports
// (VK_EXT_external_memory_host): in a race on a GTX 1050 Ti it said 7 657 MiB of device-local memory in use for a
// 3 437 MiB budget, while Windows counted 3 517 MiB of dedicated memory and VMA held 3 335 (wrace4, wcnt3,
// 06/11/2026); no mirror could fit and 700 pools stayed in host memory, read over PCIe. "vma": VMA's blocks on the
// device-local heaps, what the runtime itself put there. On a UMA device (one memory) the driver's figure is kept.
static int vram_used_vma(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = cfg_get("PW_VRAM_USED");
        mode = e && !strcmp(e, "driver") ? 0 : e && !strcmp(e, "vma") ? 1 : e && !strcmp(e, "ab") ? 2 : g_discrete;
        rt_log("mem: VRAM in use counted from %s (PW_VRAM_USED)",
               mode == 2 ? "VMA in the B blocks, the driver in the A blocks" : mode ? "VMA's device-local blocks" : "the driver's heap usage");
    }
    return RT_KNOB_ON(mode);
}

int vk_mem_vram(uint64_t *used, uint64_t *budget, int *exact) {
    VkCtx *c = vk_ctx();
    *used = *budget = 0, *exact = 0;
    if (!c) return 0;
    const VkPhysicalDeviceMemoryProperties *mp = &c->mem_props;
    if (c->has_memory_budget && vram_used_vma()) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &b};
        vkGetPhysicalDeviceMemoryProperties2(c->phys, &p2);
        VmaBudget vb[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(c->vma, vb);
        for (uint32_t h = 0; h < p2.memoryProperties.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
            if (p2.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                *used += vb[h].statistics.blockBytes, *budget += b.heapBudget[h];
        *exact = 1;
        return *budget != 0;
    }
    if (c->has_memory_budget) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &b};
        vkGetPhysicalDeviceMemoryProperties2(c->phys, &p2);
        for (uint32_t h = 0; h < p2.memoryProperties.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
            if (p2.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                *used += b.heapUsage[h], *budget += b.heapBudget[h];
        *exact = 1;
        return *budget != 0;
    }
    VmaBudget vb[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, vb);
    for (uint32_t h = 0; h < mp->memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
        if (mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            *used += vb[h].statistics.blockBytes, *budget += mp->memoryHeaps[h].size;
    return *budget != 0;
}

// With PW_TRACE=perf every 600 frames: what holds device-local memory, to see what grows over a long session.
// VMA's blocks and allocations on the device-local heaps, texture entries with their own memory, the VRAM mirrors and
// the objects waiting for their last submission to retire.
void vram_log_now(void) { vram_log(0); }

void vram_log(uint64_t frame) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    VmaBudget vb[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, vb);
    uint64_t blocks = 0, block_bytes = 0, allocs = 0, alloc_bytes = 0;
    char heaps[160] = "";
    for (uint32_t h = 0, o = 0; h < c->mem_props.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++) {
        if (c->mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            blocks += vb[h].statistics.blockCount, block_bytes += vb[h].statistics.blockBytes,
                allocs += vb[h].statistics.allocationCount, alloc_bytes += vb[h].statistics.allocationBytes;
        if (o < sizeof heaps - 40)   // every heap, also the host one (UMA: both are system RAM)
            o += (uint32_t)snprintf(heaps + o, sizeof heaps - o, " heap%u %.0f/%.0f MiB", h,
                                    vb[h].statistics.blockBytes / 1048576.0, vb[h].usage / 1048576.0);
    }
    VkTexCensus t;
    vk_texture_census(&t);
    const double M = 1048576.0;
    rt_log("mem: vram frame %llu: vma %llu blocks %.0f MiB, %llu allocations %.0f MiB; textures live %llu (own memory %llu, "
           "%.0f MiB), released %llu (own memory %llu, %.0f MiB); mirrors %lld %.0f MiB; releases pending %d; vma/driver usage%s; "
           "placed pools %lld %.0f MiB, shadow %lld %.0f MiB, physical chunks %lld %.0f MiB (%lld failed); own texture "
           "memory: ASTC decoded %llu %.0f MiB (RGBA8 %.0f), targets %llu %.0f MiB, images over 64 MiB %.0f MiB; "
           "held twice: %llu textures' game storage %.0f MiB (ASTC %.0f MiB)",
           (unsigned long long)frame, (unsigned long long)blocks, block_bytes / M, (unsigned long long)allocs,
           alloc_bytes / M, (unsigned long long)t.live, (unsigned long long)t.own_live, t.bytes_live / M,
           (unsigned long long)t.released, (unsigned long long)t.own_released, t.bytes_released / M, (long long)m_live_n,
           m_live_bytes / M, dead_pending(), heaps, (long long)placed_n, placed_bytes / M, (long long)s_live_n,
           s_live_bytes / M, (long long)phys_backed_n, phys_backed_bytes / M, (long long)phys_failed_n,
           (unsigned long long)t.astc_n, t.astc_bytes / M, t.astc_rgba_bytes / M, (unsigned long long)t.target_n, t.target_bytes / M,
           t.big_bytes / M, (unsigned long long)t.dup_n, t.dup_store_bytes / M, t.dup_astc_store_bytes / M);
#ifdef __PROSPERO__
    {   // p290 (TRASPASO §8): breakdown of live imported (GPU-pinned) vs lazy pools and overlap with agl::TextureDataMgr
        extern uint64_t nvn_agl_tex_pool_base, nvn_agl_tex_pool_size;
        uint64_t tbase = __atomic_load_n(&nvn_agl_tex_pool_base, __ATOMIC_ACQUIRE), tend = tbase + nvn_agl_tex_pool_size;
        uint32_t imp_n = 0, lazy_n = 0, agl_n = 0;
        uint64_t imp_b = 0, lazy_b = 0, agl_b = 0;
        plat_mutex_lock_shared(&pool_lock);
        for (int i = 0; i < pool_index.n; i++) {
            const PoolRec *r = pool_index.e[i].buf;
            if (!r || r->kind != POOL_IMPORT) continue;
            if (r->mem && !r->placed && r->import_hi > r->import_lo) {
                uint64_t sz = r->import_hi - r->import_lo;
                imp_n++, imp_b += sz;
                if (tbase && r->import_lo < tend && r->import_hi > tbase) {
                    uint64_t olo = r->import_lo > tbase ? r->import_lo : tbase;
                    uint64_t ohi = r->import_hi < tend ? r->import_hi : tend;
                    agl_n++, agl_b += ohi - olo;
                }
            } else if (r->lazy) {
                lazy_n++, lazy_b += r->size;
            }
        }
        plat_mutex_unlock_shared(&pool_lock);
        rt_log("mem: imported pools: %u backed %.0f MiB (agl_tex %u %.0f MiB), %u lazy %.0f MiB, %d reinit",
               imp_n, imp_b / M, agl_n, agl_b / M, lazy_n, lazy_b / M, (int)n_pool_reinit);
    }
#endif
}

// PW_MEMORY and the knobs of every part of the memory layer, once the device class is known.
static void mirror_mode(int discrete) {
    const char *e = cfg_value("PW_MEMORY");
    int mode = discrete ? 1 : 0;   // 0 import, 1 mirror, 2 verify
    const char *why = discrete ? "auto, discrete gpu" : "auto, uma";
    if (strcmp(e, "auto")) {
        if (!strcmp(e, "import")) mode = 0, why = "PW_MEMORY=import";
        else if (!strcmp(e, "mirror")) mode = 1, why = "PW_MEMORY=mirror";
        else if (!strcmp(e, "verify")) mode = 2, why = "PW_MEMORY=verify";
        else rt_log("mem: PW_MEMORY=%s is not import, mirror, verify or auto: auto", e);
    }
    vk_mirror_on = mode > 0;
    mirror_verify = mode == 2;
    const char *g = cfg_get("PW_MIRROR_GAP");
    mirror_gap = g && *g ? atoi(g) : 2;
    if (mirror_gap < 0) mirror_gap = 0;
    mirror_cpu_gen = rt_knob("MIRROR_CPU_GEN", "1");
    shadow_cpu_gen = rt_knob("SHADOW_CPU_GEN", "1");
    // Submissions a region stays unwritten before it is frozen. 60 rather than 300: in a fight 100 of the 257 MiB
    // queried a frame lay in regions idle for 30-299 submissions, and a thaw by a write costs about 60 us.
    // p290: on PS5 with soft write-watch (PW_PS5_WRITE_WATCH=1), plat_mem_written is a user-space byte scan (~0.04 ms/f,
    // zero syscalls), whereas mem_freeze calls plat_mem_protect(PLAT_PROT_READ), waking every parked/packed/swapped/zero
    // unit in the 2 MiB region and setting PS_READ so ps5_reclaim can never park or compact cold texture pools.
    const char *fi = cfg_get("PW_FREEZE_IDLE");
#ifdef __PROSPERO__
    const char *pww = cfg_get("PW_PS5_WRITE_WATCH");
    int soft_ww = !pww || !*pww || atoi(pww) != 0;
    freeze_idle = fi && *fi ? atoi(fi) : (soft_ww ? 0 : 60);
    if (freeze_idle < 0) freeze_idle = 0;
    rt_log("mem: freeze_idle %d%s (PW_FREEZE_IDLE)", freeze_idle,
           (!fi || !*fi) && soft_ww ? " (PS5 soft write-watch: guest pages stay PS_RW for reclaim)" : "");
#else
    freeze_idle = fi && *fi ? atoi(fi) : 60;
    if (freeze_idle < 0) freeze_idle = 0;
#endif
    const char *sh = cfg_get("PW_SHADOW");
#ifdef _WIN32
    shadow_on = sh && *sh && strcmp(sh, "0");
#else
    shadow_on = !sh || !*sh || strcmp(sh, "0");
#endif
    if (shadow_on) rt_log("mem: shadow storage: CPU-visible pools are host-visible copies of guest memory, not imports%s",
                          sh && *sh ? " (PW_SHADOW)" : "");
    const char *dc = cfg_get("PW_DIRTY_CENSUS");
    vk_dirty_census = (rt_trace & RT_TRACE_PERF) && dc && *dc && strcmp(dc, "0");
    const char *rt = cfg_get("PW_READ_TRAPS");
    read_traps = !rt || !*rt || strcmp(rt, "0");
    wb_defer = rt_knob("SHADOW_WB_DEFER", "1");
    if (shadow_on) rt_log("mem: fence write-backs %s shadow_lock (PW_SHADOW_WB_DEFER)",
                          wb_defer == 2 ? "queued while another thread holds it in the B blocks; else wait for" :
                          wb_defer ? "queued while another thread holds" : "wait for");
    rt_log("mem: mode %s (%s): %s", mode == 2 ? "verify" : mode ? "mirror" : "import", why,
           mode ? "pools used as buffers get a device-local mirror" : "every CPU-visible pool is imported host memory");
}

// Device class: INTEGRATED -> uma; a discrete GPU with a DEVICE_LOCAL heap of 1 GiB or more beside a
// heap that is not device-local (host memory) -> discrete; otherwise uma (import everywhere). Sets the mirror mode.
void vk_mem_class_log(const VkPhysicalDeviceProperties *p, const VkPhysicalDeviceMemoryProperties *m) {
    int big_local = -1, host_heap = -1;
    for (uint32_t h = 0; h < m->memoryHeapCount; h++) {
        if (m->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            if (m->memoryHeaps[h].size >= (1ull << 30) && big_local < 0) big_local = (int)h;
        } else if (host_heap < 0) host_heap = (int)h;
    }
    static const char *const types[] = {"other", "integrated", "discrete", "virtual", "cpu"};
    int t = (int)p->deviceType;
    const char *tn = t >= 0 && t <= 4 ? types[t] : "unknown";
    const char *cls, *why;
    if (p->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) cls = "uma", why = "integrated gpu";
    else if (p->deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) cls = "uma", why = "not a discrete gpu";
    else if (big_local < 0) cls = "uma", why = "no device-local heap of 1 GiB or more";
    else if (host_heap < 0) cls = "uma", why = "every heap is device-local";
    else cls = "discrete", why = "device-local heap separate from host memory";
    int discrete = cls[0] == 'd';
    g_discrete = discrete;
    char line[2048];
    size_t k = (size_t)snprintf(line, sizeof line, "mem: class %s (%s; device type %d %s, %s)", cls, why, t, tn, p->deviceName);
    for (uint32_t h = 0; h < m->memoryHeapCount; h++)
        k += (size_t)snprintf(line + k, k < sizeof line ? sizeof line - k : 0, "; heap %u %.0f MiB flags %#x%s%s", h,
                              m->memoryHeaps[h].size / 1048576.0, m->memoryHeaps[h].flags,
                              m->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "",
                              m->memoryHeaps[h].flags & VK_MEMORY_HEAP_MULTI_INSTANCE_BIT ? " MULTI_INSTANCE" : "");
    rt_log("%s", line);
    k = (size_t)snprintf(line, sizeof line, "mem: types");
    for (uint32_t i = 0; i < m->memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = m->memoryTypes[i].propertyFlags;
        k += (size_t)snprintf(line + k, k < sizeof line ? sizeof line - k : 0, "; %u heap %u flags %#x%s%s%s%s%s", i,
                              m->memoryTypes[i].heapIndex, f, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "",
                              f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " HOST_VISIBLE" : "",
                              f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " HOST_COHERENT" : "",
                              f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " HOST_CACHED" : "",
                              f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT ? " LAZY" : "");
    }
    rt_log("%s", line);
    mirror_mode(discrete);
}
