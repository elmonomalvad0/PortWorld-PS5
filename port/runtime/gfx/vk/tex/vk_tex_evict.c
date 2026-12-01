#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_tex_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- released entries, eviction and the owned list
// Out of memory with no released entry left: live textures that mirror CPU-visible storage (uploaded again from it
// on their next use), that nothing looked up in the last EVICT_IDLE submissions and the GPU did not write, go oldest
// use first. By the draw bindings' check alone (checked), a texture the replay used only as a copy source
// (vk_texture_get) looked idle while a part being recorded could name it: the likely cause of a view destroyed with
// that part not yet sent (PW_GPU_GUARD, tsvp1 frame 1 477 and tsvp2, 08/11/2026, both after evictions). The race's downscaled render targets (bloom, the final composite's inputs) found the heap full of decoded
// ASTC textures and got no image: a black race (run-race4, 31/10/2026).
#define EVICT_IDLE 64
#define EVICT_GPU_IDLE 240u    // ~60 frames (~1 s): a GPU render target/texture unused this long is from a finished scene/race
#define EVICT_TILE_IDLE 2400u  // ~10 s in hard-OOM; 14400u (~60 s) in normal periodic trims (p210: stops brown->black road edges)
#define EVICT_TILE_PERIODIC 14400u

// True for MKW's per-tile terrain textures (260x260/516x516 R16/RG8/RGBA8/R11G11B10F/BC1/BC3 and 68x68 RGBA16)
// sampled by DriveRefreshUber.Procedural for sand/dirt/skidmark terrain detail.
static inline int is_terrain_tile(const Tex *e) {
    return (e->key.d.width == 260 && e->key.d.height == 260) || (e->key.d.width == 68 && e->key.d.height == 68) ||
           (e->key.d.width == 516 && e->key.d.height == 516);
}

static inline uint32_t min_idle_for(const Tex *e, uint32_t base_idle) {
    if (!is_terrain_tile(e)) return base_idle;
    uint32_t floor_tile = vk_trim_free_mib >= 384.f ? EVICT_TILE_PERIODIC : EVICT_TILE_IDLE;
    return base_idle < floor_tile ? floor_tile : base_idle;
}

static uint64_t n_evicted, evicted_bytes;
VkResult evict_idle(VkCtx *c, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkImage *img,
                    VmaAllocation *alloc) {
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (int round = 0; r == VK_ERROR_OUT_OF_DEVICE_MEMORY && round < 4; round++) {
        Tex *cand[64];
        int n = 0;
        for (uint32_t i = 0; i < by_key.cap && n < 64; i++) {
            Tex *e = by_key.vals ? by_key.vals[i] : NULL;
            if (e && e->alloc && e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && !e->released &&
                (uint32_t)(submit_epoch - e->seen) > min_idle_for(e, EVICT_IDLE))
                cand[n++] = e;
        }
        // Fallback when heap is full during a dense course load and every mirrored texture was touched within the last
        // EVICT_IDLE (64) submissions: evict non-terrain mirrored textures unused for > 16 submissions (~4 frames) so
        // render targets and new course textures never fail with VK_ERROR_OUT_OF_DEVICE_MEMORY. Never touches gpu_owned.
        if (!n) {
            for (uint32_t i = 0; i < by_key.cap && n < 64; i++) {
                Tex *e = by_key.vals ? by_key.vals[i] : NULL;
                if (e && e->alloc && e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && !e->released &&
                    !is_terrain_tile(e) && (uint32_t)(submit_epoch - e->seen) > 16u)
                    cand[n++] = e;
            }
        }
        if (!n) break;
        for (int i = 0; i < n; i++) {
            VmaAllocationInfo vi = {0};
            vmaGetAllocationInfo(c->vma, cand[i]->alloc, &vi);
            n_evicted++, evicted_bytes += vi.size;
            destroy_idle(cand[i]);
        }
        vk_mem_collect();
        r = vma_image(c, ci, ai, img, alloc);
    }
    if (n_evicted && !(n_evicted & (n_evicted - 1)))
        rt_log("vk: %llu idle mirrored textures evicted for room (%.0f MiB)", (unsigned long long)n_evicted,
               evicted_bytes / 1048576.0);
    return r;
}

// vk_staging out of memory: released entries, oldest first (as create_tex), then idle mirrored textures (evict_idle's
// rule), worth at least bytes, when the texture lock is free or this thread's (a thread holding it may wait for the
// upload lock the caller holds). 1 if any went. tt4 (09/11/2026) died on a staging buffer with 1 249 released entries
// holding 946 MiB: the idle ones alone were looked at.
// (Port World) PW_TRIM_GUARD (default 0; 1 on, see trim_guard), after Fritchii v6.2's FRITCHII_TC_THRASH_GUARD (GPL-3: the idea only).
// On the PS5 the room for textures shrinks through a session (the game's memory grows), and from the second race the
// memory-pressure trims (vk_mem_log.c, every 30 frames under PW_SYS_FREE_MIN_MIB) take textures the game wants back
// within frames: p137, the same course in the second Grand Prix, 215 textures made per 60 frames (45 in the first) and
// the hitches x50; p145 (more room) halved that. The trimmed ones are remembered by their key (8 192 slots); when 8 or
// more a second come back, the trims leave alone the textures used within 1.25 x the 90th percentile of how long the
// returning ones had been unused (at most TG_MAX submissions, about 600 frames), until 10 s pass without returns. Only
// for the pressure check's trims and only while the free memory stays at or above TG_HARD_MIB: under it, or when an
// allocation needs room (vk_staging), they go as before; running out of direct memory ends the title (p142).
#define TG_SLOTS 8192
#define TG_MAX 2400u        // submissions (~600 frames at ~4 a frame)
#define TG_HARD_MIB 384.f
float vk_trim_free_mib = -1;   // the pressure check's free memory around its trim, -1 otherwise (vk_mem_log.c)
static struct { uint64_t h; uint32_t seen; } tg_gone[TG_SLOTS];   // tex_lock
static uint32_t tg_gap[256], tg_ngap, tg_floor;                    // tex_lock
static uint64_t tg_win_ns, tg_last_ns, tg_returns, tg_kept;        // tex_lock
static uint32_t tg_win_n;
static int trim_guard(void) {
    static int on = -1;
    // default off (p146, 20/11: with ~0.5-1 GiB free it kept so much that a 53 MB staging buffer found no block of that
    // size at 780 s and the title ended; it waits for more room, docs/CANDIDATAS.md P12-P13, P17-P18); 1 turns it on
    if (on < 0) on = cfg_get("PW_TRIM_GUARD") && atoi(cfg_get("PW_TRIM_GUARD")) != 0;
    return on;
}
static uint64_t tex_key_hash(const TexKey *k) {
    const uint8_t *p = (const uint8_t *)k;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof *k; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h | 1;   // 0 marks an empty slot
}
static int by_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
// PW_FLK F4 (vk_tex_slots.c): the keys the trims took and the frame, whatever PW_TRIM_GUARD says (tex_lock held)
// kind 1: a memory-pressure trim took it, 2: another drop (idle, released, overwritten); vk_tex_flk_gone_gap returns the
// frames since, plus 1 << 40 for kind 2, -1 when its key was not dropped
static struct { uint64_t h, frame; int kind; } fg_gone[TG_SLOTS];
static void fg_note(const Tex *e, int kind) {
    uint64_t h = tex_key_hash(&e->key), s = h & (TG_SLOTS - 1), f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (kind == 2 && fg_gone[s].h == h && fg_gone[s].frame == f) return;   // the trim noted it just before
    fg_gone[s].h = h, fg_gone[s].frame = f, fg_gone[s].kind = kind;
}
long long vk_tex_flk_gone_gap(const TexKey *k) {
    uint64_t h = tex_key_hash(k), s = h & (TG_SLOTS - 1);
    if (fg_gone[s].h != h) return -1;
    fg_gone[s].h = 0;
    long long gap = (long long)(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) - fg_gone[s].frame);
    return fg_gone[s].kind == 2 ? gap | (1ll << 40) : gap;
}
static void tg_note_gone(const Tex *e) {   // a trim took e (tex_lock held)
    if (vk_tex_flk_on()) fg_note(e, 1);
    if (!trim_guard()) return;
    uint64_t h = tex_key_hash(&e->key);
    tg_gone[h & (TG_SLOTS - 1)].h = h, tg_gone[h & (TG_SLOTS - 1)].seen = e->seen;
}
void vk_texture_trim_returned(const TexKey *k) {   // entry_of made a texture (tex_lock held)
    if (!trim_guard()) return;
    uint64_t h = tex_key_hash(k);
    uint32_t s = (uint32_t)(h & (TG_SLOTS - 1));
    if (tg_gone[s].h != h) return;
    tg_gone[s].h = 0;
    tg_gap[tg_ngap++ & 255] = submit_epoch - tg_gone[s].seen;
    tg_returns++;
    uint64_t now = plat_now_ns();
    if (now - tg_win_ns > 1000000000ull) tg_win_ns = now, tg_win_n = 0;
    if (++tg_win_n < 8) return;
    uint32_t n = tg_ngap < 256 ? tg_ngap : 256, v[256];
    memcpy(v, tg_gap, sizeof *v * n);
    qsort(v, n, sizeof *v, by_u32);
    uint64_t f = (uint64_t)v[n * 9 / 10] * 5 / 4;
    tg_floor = f < TG_MAX ? (uint32_t)f : TG_MAX;
    tg_last_ns = now;
}
void vk_texture_trim_guard_stats(uint64_t *returns, uint32_t *floor, uint64_t *kept) {
    *returns = tg_returns, *floor = tg_floor, *kept = tg_kept;
}
static uint64_t n_trim_oldest;    // PW_TRIM_OLDEST: textures the trims took oldest use first
static uint32_t trim_epoch;       // submit_epoch while a trim sorts (tex_lock held)
static int by_seen(const void *a, const void *b) {   // the longest unused first: the larger submit_epoch - seen
    uint32_t x = trim_epoch - (*(Tex *const *)a)->seen, y = trim_epoch - (*(Tex *const *)b)->seen;
    return (x < y) - (x > y);
}
static int recreatable(const Tex *e);
static uint64_t drop_overwritten_budget(uint64_t budget);
static uint64_t trim_gpu_dropped, trim_gpu_spared, trim_ow_freed, trim_gpu_rel_reused, trim_calls;
void vk_tex_note_gpu_rel_reused(void) { trim_gpu_rel_reused++; }

static int trim_keep_gpu(void) {
    static int mode = -1;
    if (mode < 0) {
        mode = rt_knob("TRIM_KEEP_GPU", "0");
        if (mode) rt_log("vk: memory-pressure trims keep live GPU-written released textures%s (PW_TRIM_KEEP_GPU)",
                         mode == 2 ? " in the B blocks" : "");
    }
    return RT_KNOB_ON(mode);
}

int vk_texture_trim(uint64_t bytes) { return vk_texture_trim_ex(bytes, 0); }

int vk_texture_trim_ex(uint64_t bytes, int urgent) {
    VkCtx *c = vk_ctx();
    if (!c || !plat_rmutex_trylock(&tex_lock)) return 0;
    uint64_t freed = 0;
    int dropped = 0;
    int keep_gpu = trim_keep_gpu();
    if (keep_gpu) {
        // (Port World) T10b (PW_TRIM_KEEP_GPU): match sweep_released()'s safety rule in memory-pressure trims:
        // drop recreatable (CPU-mirrored, not GPU-written) released entries first, then GPU-written ones already
        // overwritten by a later GPU write, preserving live GPU-written released targets the game may take back.
        for (Tex *e = rel_head, *next; e && freed < bytes; e = next) {
            next = e->rel_next;
            if (!recreatable(e)) { trim_gpu_spared++; continue; }
            VmaAllocationInfo vi = {0};
            if (e->alloc) vmaGetAllocationInfo(c->vma, e->alloc, &vi);
            freed += vi.size, dropped++;
            destroy_idle(e);
        }
        if (freed < bytes) {
            uint64_t ow = drop_overwritten_budget(bytes - freed);
            freed += ow, trim_ow_freed += ow;
            if (ow) dropped++;
        }
    } else {
        while (rel_head && freed < bytes) {
            VmaAllocationInfo vi = {0};
            if (rel_head->alloc) vmaGetAllocationInfo(c->vma, rel_head->alloc, &vi);
            if (!recreatable(rel_head)) trim_gpu_dropped++;
            freed += vi.size, dropped++;
            destroy_idle(rel_head);
        }
    }
    // (Port World) Never evict live unfinalized gpu_owned/gpu_dirty textures mid-race: persistent GPU-rendered
    // textures (kart contact shadows, baked decals, LUTs) have no CPU mirror and come back empty if evicted.
    // Large (>= 2 MiB) dead render targets from finished races are cleaned only between races in vk_texture_scene_clean().
    // (Port World) The idle mirrored textures go oldest use first (PW_TRIM_OLDEST, default 1; 0: the table's order, as
    // before). On the PS5 the system memory sits under PW_SYS_FREE_MIN_MIB from the second race on and this runs every
    // 30 frames (p137: 1 024 times, 303 GB asked); EVICT_IDLE is 64 submissions, about 16 frames at 4 a frame, and in the
    // table's order the textures went whatever their last use, among them the ones just out of view, which came back and
    // were made and uploaded again a few frames later on the replay thread (p137: uploads 3 300 -> 15-22 000 every 2
    // min, the replay thread's time a frame doubled, the hitches grew race by race). Same rule for what may go
    // (destroy_idle's), only the order changes: the longest unused first, and only as many as the bytes asked.
    static int oldest = -1;
    if (oldest < 0) oldest = !cfg_get("PW_TRIM_OLDEST") || atoi(cfg_get("PW_TRIM_OLDEST")) != 0;
    // (Port World) p198/p210: tiered idle floor for periodic trims so active course & rear-view camera (X) textures
    // stay resident while free RAM is healthy, while freeing genuinely old previous-track textures:
    // >= 640 MiB -> 2400 subs (~10 s), >= 448 MiB -> 480 subs (~2 s), else 64 subs.
    uint32_t idle = vk_trim_free_mib >= 640.f ? 2400u : vk_trim_free_mib >= 448.f ? 480u : EVICT_IDLE;
    if (trim_guard() && vk_trim_free_mib >= TG_HARD_MIB && tg_floor) {
        if (plat_now_ns() - tg_last_ns > 10000000000ull) tg_floor = 0;
        else if (tg_floor > idle) idle = tg_floor;
    }
    Tex **cand = oldest && freed < bytes ? malloc(sizeof *cand * (size_t)(by_key.n + 1)) : NULL;
    if (cand) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < by_key.cap; i++) {
            Tex *e = by_key.vals ? by_key.vals[i] : NULL;
            if (e && e->alloc && e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && !e->released &&
                (uint32_t)(submit_epoch - e->seen) > min_idle_for(e, EVICT_IDLE)) {
                if ((uint32_t)(submit_epoch - e->seen) > min_idle_for(e, idle)) cand[n++] = e;
                else tg_kept++;
            }
        }
        trim_epoch = submit_epoch;
        qsort(cand, n, sizeof *cand, by_seen);
        for (uint32_t k = 0; k < n && freed < bytes; k++) {
            VmaAllocationInfo vi = {0};
            vmaGetAllocationInfo(c->vma, cand[k]->alloc, &vi);
            freed += vi.size, n_evicted++, evicted_bytes += vi.size, n_trim_oldest++;
            tg_note_gone(cand[k]);
            destroy_idle(cand[k]);
        }
        free(cand);
    }
    for (uint32_t i = 0; i < by_key.cap && freed < bytes; i++) {
        Tex *e = by_key.vals ? by_key.vals[i] : NULL;
        if (!e || !e->alloc || !e->pub.mirrored || e->pub.gpu_owned || e->gpu_dirty || e->released ||
            (uint32_t)(submit_epoch - e->seen) <= min_idle_for(e, idle))
            continue;
        VmaAllocationInfo vi = {0};
        vmaGetAllocationInfo(c->vma, e->alloc, &vi);
        freed += vi.size, n_evicted++, evicted_bytes += vi.size;
        tg_note_gone(e);
        destroy_idle(e);
        i--;   // the table shifted an entry into this slot
    }
    // (Port World) p194/p197/p199/p200: hard OOM ONLY (vk_mem_relieve, vk_trim_free_mib < 0) when textures older than
    // EVICT_IDLE (64) were not enough: for urgent callers (render targets, staging, transient buffers, physical pool
    // chunks) try >= 2 submissions first and, only if still short, >= 1 submission (previous submit, never current
    // submit_epoch) so a main render target never fails mid-load; for normal texture allocations prefer > 16
    // submissions skipping active terrain tiles, and only if that still leaves freed < bytes fall back to >= 4
    // submissions (skipping terrain tiles and the current frame). Never touches gpu_owned textures.
    if (freed < bytes && vk_trim_free_mib < 0) {
        const uint32_t ages[2] = {urgent ? 2u : 17u, urgent ? 1u : 4u};
        Tex **ecand = malloc(sizeof *ecand * (size_t)(by_key.n + 1));
        if (ecand) {
            for (int pass = 0; pass < 2 && freed < bytes; pass++) {
                uint32_t min_age = ages[pass];
                uint32_t en = 0;
                for (uint32_t i = 0; i < by_key.cap; i++) {
                    Tex *e = by_key.vals ? by_key.vals[i] : NULL;
                    if (e && e->alloc && e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && !e->released &&
                        (urgent || !is_terrain_tile(e)) && (uint32_t)(submit_epoch - e->seen) >= min_age)
                        ecand[en++] = e;
                }
                trim_epoch = submit_epoch;
                qsort(ecand, en, sizeof *ecand, by_seen);
                for (uint32_t k = 0; k < en && freed < bytes; k++) {
                    VmaAllocationInfo vi = {0};
                    vmaGetAllocationInfo(c->vma, ecand[k]->alloc, &vi);
                    freed += vi.size, n_evicted++, evicted_bytes += vi.size;
                    tg_note_gone(ecand[k]);
                    destroy_idle(ecand[k]);
                }
            }
            free(ecand);
        }
    }
    if (keep_gpu && freed < bytes && (vk_trim_free_mib < 0 || vk_trim_free_mib < TG_HARD_MIB)) {
        // Hard OOM (vk_staging / relieve) or emergency low memory (< TG_HARD_MIB): last-resort drop of remaining
        // released entries older than 16 submissions (~4 frames), sparing active ring-buffered targets (e.g. MKW's
        // 2560x1440x2/0x25 and 3072x3072x3/0x32 shadow map finalized and taken back every 2-3 frames).
        for (Tex *e = rel_head, *next; e && freed < bytes; e = next) {
            next = e->rel_next;
            if (!recreatable(e) && (uint32_t)(submit_epoch - e->seen) <= 16) { trim_gpu_spared++; continue; }
            VmaAllocationInfo vi = {0};
            if (e->alloc) vmaGetAllocationInfo(c->vma, e->alloc, &vi);
            if (!recreatable(e)) trim_gpu_dropped++;
            freed += vi.size, dropped++;
            destroy_idle(e);
        }
    }
    if (urgent && !freed && !dropped) {
        static uint32_t zero_logs;
        if (++zero_logs <= 4) {
            uint64_t b_nomir = 0, b_gpu = 0, b_age0 = 0, b_age1 = 0, b_other = 0;
            uint32_t n_nomir = 0, n_gpu = 0, n_age0 = 0, n_age1 = 0, n_other = 0;
            for (uint32_t i = 0; i < by_key.cap; i++) {
                Tex *e = by_key.vals ? by_key.vals[i] : NULL;
                if (!e || !e->alloc || e->released) continue;
                VmaAllocationInfo vi = {0};
                vmaGetAllocationInfo(c->vma, e->alloc, &vi);
                if (!e->pub.mirrored) n_nomir++, b_nomir += vi.size;
                else if (e->pub.gpu_owned || e->gpu_dirty) n_gpu++, b_gpu += vi.size;
                else if (submit_epoch == e->seen) n_age0++, b_age0 += vi.size;
                else if ((uint32_t)(submit_epoch - e->seen) == 1u) n_age1++, b_age1 += vi.size;
                else n_other++, b_other += vi.size;
            }
            rt_log("vk: urgent trim freed 0: !mirrored %u (%.0f MiB), gpu_owned/dirty %u (%.0f MiB), age0 %u (%.0f MiB), "
                   "age1 %u (%.0f MiB), other %u (%.0f MiB)",
                   n_nomir, b_nomir / 1048576.0, n_gpu, b_gpu / 1048576.0, n_age0, b_age0 / 1048576.0,
                   n_age1, b_age1 / 1048576.0, n_other, b_other / 1048576.0);
        }
    }
    trim_calls++;
    if (trim_calls <= 8 || !(trim_calls & (trim_calls - 1)) || !(trim_calls % 32))
        rt_log("vk: trim #%llu (keep_gpu=%d): freed %.1f/%.1f MiB, gpu_rel dropped %llu spared %llu reused %llu, "
               "overwritten freed %.1f MiB, rel_left %d (%.1f MiB)",
               (unsigned long long)trim_calls, keep_gpu, freed / 1048576.0, bytes / 1048576.0,
               (unsigned long long)trim_gpu_dropped, (unsigned long long)trim_gpu_spared,
               (unsigned long long)trim_gpu_rel_reused, trim_ow_freed / 1048576.0, nreleased,
               released_bytes / 1048576.0);
    unlock();
    return freed > 0 || dropped;
}

// (Port World) Between-races / map-load cleanup (2026-11-22): when a race ends or the map/loading transition
// begins (3D race scene is not active), purge all released textures, all idle recreatable course textures (> 16
// submissions), and all overlapped or old (> 32 submissions) gpu_owned render targets (< 64 MiB) from the finished
// race at once so direct memory coalesces before the next course allocates its textures and targets.
void vk_texture_scene_clean(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    if (!plat_rmutex_trylock(&tex_lock)) {
        // Re-arm if tex_lock was busy on this frame so the next frame performs the cleanup.
        return;
    }
    uint64_t freed = 0;
    uint32_t n_tex = 0, n_gpu = 0;
    while (rel_head) {
        VmaAllocationInfo vi = {0};
        if (rel_head->alloc) vmaGetAllocationInfo(c->vma, rel_head->alloc, &vi);
        if (rel_head->pub.gpu_owned || rel_head->gpu_dirty) n_gpu++;
        freed += vi.size, n_tex++;
        destroy_idle(rel_head);
    }
    uint64_t ow = drop_overwritten_budget(UINT64_MAX);
    freed += ow, trim_ow_freed += ow;
    Tex **cand = malloc(sizeof *cand * (size_t)(by_key.n + 1));
    if (cand) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < by_key.cap; i++) {
            Tex *e = by_key.vals ? by_key.vals[i] : NULL;
            if (!e || !e->alloc || e->sparse || e->released || e->t.L.size >= (64ull << 20)) continue;
            uint32_t age = (uint32_t)(submit_epoch - e->seen);
            if (recreatable(e) ? age > 16 : (age > 300 && e->t.L.size >= (2ull << 20)))
                cand[n++] = e;
        }
        for (uint32_t k = 0; k < n; k++) {
            VmaAllocationInfo vi = {0};
            vmaGetAllocationInfo(c->vma, cand[k]->alloc, &vi);
            if (cand[k]->pub.gpu_owned || cand[k]->gpu_dirty) n_gpu++;
            freed += vi.size, n_tex++;
            destroy_idle(cand[k]);
        }
        free(cand);
    }
    vk_texture_oom_cool_clear();
    unlock();
    vk_mem_collect();
    if (n_tex || ow)
        rt_log("vk: between-races cleanup freed %.1f MiB (%u textures, %u GPU targets, %.1f MiB overwritten)",
               freed / 1048576.0, n_tex, n_gpu, ow / 1048576.0);
}

// (Port World, fase 1 p234; hoja de ruta de memoria, fase 1 paso 1) PW_TARGET_REAP=1: render targets with their own
// memory whose storage shares bytes with a target the GPU wrote later (larger wr_fence) are dead on the console (their
// bytes were overwritten), and once they have also gone unused for more than 600 submissions they are destroyed
// (destroy_idle: after the submissions that used them). Never one seen in the submission being recorded, a sparse one,
// one with a write-back pending (gpu_dirty) or a released one. Called every ledger line (vk_mem_log.c).
typedef struct { uint64_t lo, hi, fence; Tex *e; int target; } ReapSpan;
static int reap_by_lo(const void *a, const void *b) {
    const ReapSpan *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}
static uint64_t reaped_n, reaped_bytes;
void vk_texture_reap_stats(uint64_t *n, uint64_t *bytes) { *n = reaped_n, *bytes = reaped_bytes; }
void vk_texture_reap_overlapped(void) {
    static int on = -1;
    if (on < 0) {
        on = cfg_get("PW_TARGET_REAP") ? atoi(cfg_get("PW_TARGET_REAP")) : 0;
        if (on > 0)
            rt_log("vk: target reap %d: overlapped render targets unused for 600 submissions go%s (PW_TARGET_REAP)", on,
                   on >= 2 ? ", and those whose storage a texture made after their last use took" : "");
    }
    VkCtx *c = vk_ctx();
    if (!on || !c) return;
    lock();
    ReapSpan *sp = malloc(sizeof *sp * (size_t)(by_key.n + 1));
    Tex **gone = malloc(sizeof *gone * (size_t)(by_key.n + 1));
    int nsp = 0, ng = 0;
    for (uint32_t i = 0; sp && gone && i < by_key.cap; i++) {
        Tex *e = by_key.vals ? by_key.vals[i] : NULL;
        if (!e || e->released || !e->t.L.size || !e->key.addr) continue;
        int target = e->alloc && !e->sparse && e->pub.gpu_owned &&
                     (e->pub.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
        if (!target && on < 2) continue;   // mode 1: targets against targets only
        sp[nsp++] = (ReapSpan){e->key.addr, e->key.addr + e->t.L.size, e->wr_fence, e, target};
    }
    if (sp && gone) {
        qsort(sp, (size_t)nsp, sizeof *sp, reap_by_lo);
        for (int i = 0; i < nsp; i++) {
            Tex *e = sp[i].e;
            if (!sp[i].target || (uint32_t)(submit_epoch - e->seen) <= 600 || e->gpu_dirty) continue;
            // dead on the console: a target the GPU wrote later shares its bytes, or (mode 2) any texture made after
            // its last use took its storage (the game gave that memory to something else)
            #define DEAD(j) (sp[j].target ? sp[j].fence > sp[i].fence : 0) || \
                            (on >= 2 && (int32_t)(sp[j].e->born - e->seen) > 0)
            int over = 0;
            for (int j = i + 1; j < nsp && sp[j].lo < sp[i].hi && !over; j++) over = DEAD(j);
            for (int j = i - 1; j >= 0 && i - j <= 256 && !over; j--) over = sp[j].hi > sp[i].lo && (DEAD(j));
            #undef DEAD
            if (over) gone[ng++] = e;
        }
        uint64_t freed = 0;
        for (int k = 0; k < ng; k++) {
            VmaAllocationInfo vi = {0};
            vmaGetAllocationInfo(c->vma, gone[k]->alloc, &vi);
            freed += vi.size;
            destroy_idle(gone[k]);
        }
        reaped_n += (uint64_t)ng, reaped_bytes += freed;
        if (ng) rt_log("vk: targets reaped %d (%.1f MiB; %llu, %.1f MiB so far)", ng, freed / 1048576.0,
                       (unsigned long long)reaped_n, reaped_bytes / 1048576.0);
    }
    free(sp), free(gone);
    unlock();
}

int owned_lower(uint64_t a) {
    int lo = 0, hi = nowned;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (owned[m]->pub.addr < a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

void own_add(Tex *e) {
    if (e->listed) return;
    plat_mutex_lock(&owned_lock);
    if (nowned == cowned) {
        cowned = cowned ? 2 * cowned : 256;
        if (!(owned = realloc(owned, sizeof *owned * (size_t)cowned))) rt_fatal("vk: out of memory for the owned-texture list");
    }
    int i = owned_lower(e->pub.addr);
    memmove(owned + i + 1, owned + i, sizeof *owned * (size_t)(nowned - i));
    owned[i] = e;
    __atomic_store_n(&nowned, nowned + 1, __ATOMIC_RELEASE);
    if (e->t.L.size > max_owned) max_owned = e->t.L.size;
    e->listed = 1;
    plat_mutex_unlock(&owned_lock);
}

static void own_remove(Tex *e) {
    if (!e->listed) return;
    plat_mutex_lock(&owned_lock);
    for (int i = owned_lower(e->pub.addr); i < nowned && owned[i]->pub.addr == e->pub.addr; i++)
        if (owned[i] == e) {
            memmove(owned + i, owned + i + 1, sizeof *owned * (size_t)(nowned - i - 1));
            __atomic_store_n(&nowned, nowned - 1, __ATOMIC_RELEASE);
            break;
        }
    e->listed = 0;
    plat_mutex_unlock(&owned_lock);
}

void rel_append(Tex *e) {
    VkCtx *c = vk_ctx();
    VmaAllocationInfo vi = {0};
    if (e->alloc && c) vmaGetAllocationInfo(c->vma, e->alloc, &vi);
    e->rel_bytes = vi.size, released_bytes += vi.size;
    e->rel_next = NULL;
    e->rel_prev = rel_tail;
    if (rel_tail) rel_tail->rel_next = e;
    else rel_head = e;
    rel_tail = e;
}

void rel_unlink(Tex *e) {
    released_bytes -= e->rel_bytes, e->rel_bytes = 0;
    if (e->rel_prev) e->rel_prev->rel_next = e->rel_next;
    else rel_head = e->rel_next;
    if (e->rel_next) e->rel_next->rel_prev = e->rel_prev;
    else rel_tail = e->rel_prev;
    e->rel_prev = e->rel_next = NULL;
}

void destroy_tex(Tex *e) {
    own_remove(e);
    tex_gen_bump(e->key.addr);
    nvn_hm_del(&by_key, &e->key);
    Tex *head = nvn_hm_get(&by_addr, &e->key.addr);
    if (head == e) {
        if (e->next_at) nvn_hm_put(&by_addr, &e->key.addr, e->next_at);
        else nvn_hm_del(&by_addr, &e->key.addr);
    } else {
        for (Tex *p = head; p; p = p->next_at)
            if (p->next_at == e) { p->next_at = e->next_at; break; }
    }
    if (e->released) nreleased--, rel_unlink(e);
    vk_mem_defer_use(e->use);   // PW_GPU_GUARD: the image and its views
    vk_exec_image_gone(e->pub.image);
    // A sparse image also waits for its binds: they are queue operations the parts sent do not cover (vk_sparse.c).
    uint64_t binds = e->sparse ? vk_sparse_destroy(e->pub.image) : 0, prev = 0;
    if (binds) prev = vk_mem_defer_fence(0), vk_mem_defer_fence(prev > binds ? prev : binds);
    vk_defer_image(e->pub.image, e->alloc);
    if (binds) vk_mem_defer_fence(prev);
    vk_mem_defer_use(0);
    free(e->gpu_base);
    free(e);
}

// A released entry is not named by the submission being recorded (taking one back clears released), nor an idle one:
// they go once the parts already sent are done (vk_mem_defer_idle).
// Not when the submission being recorded looked it up (seen): a released entry replaced at a new descriptor of its
// address (entry_of) was still named by the part being recorded, and its view went with the parts already sent only
// (PW_GPU_GUARD stack, gstack1 08/11/2026). Then it waits for that submission (the replay records one at a time).
void destroy_idle(Tex *e) {
    if (vk_tex_flk_on()) fg_note(e, 2);
    if (e->seen == submit_epoch) {
        vk_mem_defer_fence(vk_sync_issued() + 1);
        destroy_tex(e);
        vk_mem_defer_fence(0);
        return;
    }
    vk_mem_defer_idle(1);
    destroy_tex(e);
    vk_mem_defer_idle(0);
}

// Released entries with another descriptor at the same address are replaced; past RELEASED_MAX released entries the
// oldest one goes at each release (it comes back on demand, a mirrored one re-uploaded from its storage). TotK
// finalizes and initializes transient textures every frame, so a released entry is mostly taken back within frames.
// Dropping all of them at once when the count passed 4096 destroyed thousands of images in one frame: 333-422 ms
// frames every 40-50 s on a GTX 1050 Ti, then the textures still in use were created and uploaded again.
// The count alone let them hold 1 603 MiB on an 8 GB RTX 4070 Laptop (2 032 entries, at the character select after the
// title's menus, 12/11/2026): with the rest, 7 333 MiB against the driver's 7 180 MiB budget, so Windows moved memory
// out of the GPU and the game ran at 0.24x (the GPU 80-444 ms a frame at 33 W); the ctl "trim" of them brought it back
// to 1.00x at once, under the budget. Their memory is bounded too: PW_TEX_RELEASED_MIB (default a twelfth of the
// device-local budget at start, 256 MiB to 2 GiB: ~600 MiB on 8 GB, 2 GiB from 24 GB), the oldest recreatable ones
// going first.
#define RELEASED_MAX 2048
static uint64_t released_cap(void) {
    static uint64_t cap;
    if (cap) return cap;
    const char *e = cfg_get("PW_TEX_RELEASED_MIB");
    uint64_t used, budget;
    int exact;
    if (e && *e) cap = (uint64_t)atoll(e) << 20;
    else if (vk_mem_vram(&used, &budget, &exact) && budget) cap = budget / 12;
    else cap = 512ull << 20;
    if (!(e && *e)) cap = cap < (256ull << 20) ? 256ull << 20 : cap > (2048ull << 20) ? 2048ull << 20 : cap;
    if (!cap) cap = 1;   // PW_TEX_RELEASED_MIB=0: none kept
    rt_log("vk: released textures keep at most %d entries and %llu MiB (PW_TEX_RELEASED_MIB)", RELEASED_MAX,
           (unsigned long long)(cap >> 20));
    return cap;
}

// Past the count the oldest goes, as before. Past the memory only entries whose contents come back with them go: a
// mirror of CPU-visible storage the GPU never wrote, re-uploaded on demand (evict_idle's rule). A render target or
// another GPU-written image taken back at the same address would come back without what was drawn there, which the
// console keeps (the same memory); the count's rule takes that risk only past 2 048 entries. On the 8 GB laptop the
// recreatable ones were enough: the cap was never passed in two cups (no "over the cap" line).
static int recreatable(const Tex *e) { return e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty; }

// A released GPU-written entry is kept for what was drawn in it, which the console keeps in the same memory. But only
// until another image is written over that memory: then the console holds the newer contents there, and the entry has
// nothing of its own left to come back with. 1.8.0 makes its shadow map again at each scene, at a new place in the
// render-buffer pool 0x24000 bytes past the last (ph4, 16/11/2026: 4096x4096 D16, 96 MiB each, 61 addresses in 4
// minutes of the title's demo runs): every one overlaps the next, all were kept as GPU-written, and the released ones
// held 9.9 GB until the device ran out of memory (amdgpu: "Not enough memory for command submission", then device
// lost); with the console's map, 3.3 GB after 50 s of a two-player race (sp1). Those whose memory a later write
// (a newer wr_fence; an equal one is not counted) covers in part go, oldest first and only until the cap holds: the
// game takes many back at the same key, and each one dropped is made again (the first version dropped every one it
// found: 2 522 shadow maps made in rel1 against 204, the turbo's speed 1.67x against 1.90x). Writers larger than
// WRITER_SPAN are left out of the search (the window it scans before each entry): they are textures, not render
// targets.
#define WRITER_SPAN (512ull << 20)
typedef struct { uint64_t lo, hi, fence; } Span;
static int by_lo(const void *a, const void *b) {
    uint64_t x = ((const Span *)a)->lo, y = ((const Span *)b)->lo;
    return (x > y) - (x < y);
}
static uint64_t overwritten_n, overwritten_bytes;
static uint64_t drop_overwritten_budget(uint64_t over) {
    if (!over || !nreleased) return 0;
    Span *w = malloc(sizeof *w * (size_t)(by_key.n + 1));
    Tex **gone = malloc(sizeof *gone * (size_t)(nreleased + 1));
    if (!w || !gone) { free(w), free(gone); return 0; }
    int nw = 0, ng = 0;
    for (uint32_t i = 0; i < by_key.cap; i++) {
        Tex *e = by_key.vals[i];
        if (e && e->wr_fence && e->t.L.size && e->t.L.size <= WRITER_SPAN)
            w[nw++] = (Span){e->key.addr, e->key.addr + e->t.L.size, e->wr_fence};
    }
    qsort(w, (size_t)nw, sizeof *w, by_lo);
    uint64_t freed = 0;
    for (Tex *e = rel_head; e && freed < over; e = e->rel_next) {
        if (recreatable(e) || e->sparse || !e->wr_fence || !e->t.L.size) continue;
        if ((uint32_t)(submit_epoch - e->seen) <= 16) continue;
        uint64_t lo = e->key.addr, hi = lo + e->t.L.size, from = lo > WRITER_SPAN ? lo - WRITER_SPAN : 0;
        int a = 0, b = nw;   // the first writer starting at from or later
        while (a < b) {
            int m = (a + b) / 2;
            if (w[m].lo < from) a = m + 1;
            else b = m;
        }
        for (int k = a; k < nw && w[k].lo < hi; k++)
            if (w[k].hi > lo && w[k].fence > e->wr_fence) { gone[ng++] = e, freed += e->rel_bytes; break; }
    }
    for (int i = 0; i < ng; i++) overwritten_n++, overwritten_bytes += gone[i]->rel_bytes, destroy_idle(gone[i]);
    free(w), free(gone);
    return freed;
}

static void drop_overwritten(void) {
    if (released_bytes > released_cap()) drop_overwritten_budget(released_bytes - released_cap());
}

void sweep_released(void) {
    while (nreleased > RELEASED_MAX && rel_head) destroy_idle(rel_head);
    if (released_bytes <= released_cap()) return;
    for (Tex *e = rel_head, *next; e && released_bytes > released_cap(); e = next) {
        next = e->rel_next;
        if (recreatable(e)) destroy_idle(e);
    }
    // The search walks every entry: only once the kept ones grew 64 MiB since the last one (a release at a time
    // otherwise, on the replay thread).
    // PW_TEX_OVERWRITTEN=0 (a measurement): kept as before, for comparing a run with and without.
    static uint64_t searched_at;
    static int on = -1;
    if (on < 0) on = rt_knob("TEX_OVERWRITTEN", "1") != 0;
    if (on && released_bytes > released_cap() && released_bytes >= searched_at + (64ull << 20)) {
        uint64_t n0 = overwritten_n, b0 = overwritten_bytes;
        drop_overwritten();
        searched_at = released_bytes;
        static int logs;            // the first 8, then at each GiB more in all (ab1: ~4 000 dropped in 7 minutes)
        static uint64_t logged_gib;
        if (overwritten_n > n0 && (logs++ < 8 || (overwritten_bytes >> 30) > logged_gib))
            rt_log("vk: released textures written over by a later image: %llu dropped (%llu MiB), %llu in all (%llu MiB)",
                   (unsigned long long)(overwritten_n - n0), (unsigned long long)((overwritten_bytes - b0) >> 20),
                   (unsigned long long)overwritten_n, (unsigned long long)(overwritten_bytes >> 20)),
            logged_gib = overwritten_bytes >> 30;
    }
    static uint64_t logged_at;   // what stays over the cap: released images the GPU wrote (render targets and such)
    if (released_bytes > released_cap() && released_bytes > logged_at + (256ull << 20)) {
        logged_at = released_bytes;
        rt_log("vk: released textures hold %llu MiB, over the %llu MiB cap: the rest are GPU-written, kept",
               (unsigned long long)(released_bytes >> 20), (unsigned long long)(released_cap() >> 20));
    }
}

