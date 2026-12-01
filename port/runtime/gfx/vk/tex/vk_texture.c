// Vulkan textures of the graphics layer: a VkImage cache keyed by storage
// GPU address plus descriptor, uploads through staging buffers with block-linear deswizzle and ASTC decode (vk_astc.c),
// re-uploads when page write generations (vk_memory.c) show the storage written, ReadTexels / WriteTexels, the texture
// and sampler descriptor slots, and VkSamplers. The cache state lives here; the parts, sharing vk_tex_internal.h:
// vk_tex_image.c (images, released entries), vk_tex_upload.c, vk_tex_alias.c (aliases, GPU writes into mirrored
// storage), vk_tex_slots.c (descriptor slots, samplers) and vk_tex_texel.c (ReadTexels / WriteTexels, CPU reads).
//
// Which textures mirror their pool memory, the "GPU-owned" rule that stops re-uploads once the GPU rendered into a
// mirrored texture, the live texture at a storage address that a slot of a finalized texture follows, ReadTexels /
// WriteTexels, image creation, upload regions and samplers: Copyright (c) 2026 jhaizhou; Copyright (c) 2026 Peiikai.
// MIT License.
//
// Every image lives in VK_IMAGE_LAYOUT_GENERAL. Uploads are recorded into the upload batch of vk_memory.c; the replay
// submits it (vk_upload_flush) before a submission that samples the textures.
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

PlatRMutex tex_lock;
// (fase 2, congelamientos) Who holds tex_lock, for the hang report: thread id (0 free) and depth. Racy read, no lock.
void vk_tex_lock_owner(uint32_t *owner, uint32_t *depth) {
    *owner = __atomic_load_n(&tex_lock.owner, __ATOMIC_RELAXED), *depth = tex_lock.depth;
}
PlatOnce tex_once = PLAT_ONCE_INIT;
nvn_hmap by_key = {.klen = sizeof(TexKey)};
nvn_hmap by_addr = {.klen = 8};
TexSlot *tslot_pages[TSLOT_PAGES];
int ntslots;
SampSlot *sslots;
int nsslots;
nvn_hmap samplers = {.klen = sizeof(samp_par)};
int nreleased;
uint64_t released_bytes;
Tex *rel_head, *rel_tail;   // released entries in release order (sweep_released drops from the head)
uint64_t n_uploads, n_reuploads;
// Re-uploads since the last perf line (tex_lock): all, and those of textures a WriteTexels wrote since their last upload.
uint64_t ru_n, ru_bytes, ru_ns, ru_wt_n, ru_wt_bytes, ru_wt_ns;
// PW_TEX_ALIAS (default on; =0: a new image over live storage starts empty): a new descriptor over the storage of a
// live image that the GPU wrote gets that image's content (alias_copy). Counts since the last log line.
int tex_alias = -1;
uint64_t n_alias_copied, n_alias_upload, n_alias_uninit;
uint32_t submit_epoch = 1;   // bumped per queue submit: draw bindings check a texture's storage once per submit
// Mirrored textures the GPU wrote into, sorted by address (vk_texture_cpu_stale, vk_texture_write_back). Changed under
// tex_lock and owned_lock; read under either.
PlatMutex owned_lock = PLAT_MUTEX_INIT;
Tex **owned;
int nowned, cowned;
uint64_t max_owned;   // largest storage size in owned[]
uint64_t gpu_writes;  // GPU writes into mirrored textures so far: Tex.gpu_seq
// Bumped whenever the entry a slot resolves to can change: an entry created or destroyed, released or taken back into
// use (the slot lookup and the follow of a finalized slot read only by_key, by_addr and the released flags).
uint32_t tex_gen = 1;
// Bumped with tex_gen and whenever a slot is registered: what vk_texture_by_id returns for any slot may have changed.
uint32_t slots_gen = 1;
uint32_t samp_gen = 1;   // bumped whenever a sampler slot is registered: vk_sampler_by_id may answer otherwise
uint64_t n_checks;    // draw-binding storage checks (make_fresh_snap) since the last perf line
// tex_gen per storage address (hashed): a slot resolves through the entries at its own address only (slot_resolve), so
// a slot's resolution stays valid while its address's generation does. TotK finalizes and initializes transient
// textures every frame: about 90 tex_gen and 160 slots_gen bumps per frame in the monsters fight, one every 16 draws,
// which emptied every cache keyed on the global generations.
uint32_t agen[AGEN_N];
// Per slot id, for vk_texture_slot_token without the lock: the registration serial (bits 16-47; 0: never registered)
// and the address generation index (bits 0-15), one word so a reader gets a consistent pair. Fixed-size (slot ids are
// 20 bits), unlike tslots, which moves when it grows.
uint64_t *sinfo;
// Per slot id, for vk_texture_checked without the lock: the submit_epoch of the slot's last freshness check (bits
// 32-63) and the agen its entry was resolved under (bits 0-31); 0 after a registration. Fixed-size like sinfo.
uint64_t *schk;
uint32_t reg_serial;

uint32_t agen_idx(uint64_t addr) { return (uint32_t)(addr * 0x9E3779B97F4A7C15ull >> 52); }

void tex_gen_bump(uint64_t addr) {
    if (!++tex_gen) tex_gen = 1;
    uint32_t *g = &agen[agen_idx(addr)];
    __atomic_store_n(g, *g + 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&slots_gen, 1, __ATOMIC_RELEASE);
}

volatile int32_t tex_ready;
void tex_init(void *p) {
    (void)p;
    __atomic_store_n(&tex_ready, 1, __ATOMIC_RELEASE);
    return;
}


// Flags that do not change where the texels are: two descriptors of one storage that differ only in them are one image.
// MKW writes from compute through an IMAGE descriptor and samples the same storage through another without the flag;
// as two images, the readers never saw the writes (the race's wave simulation and 3D LUTs, run-race33, 31/10/2026).
#define KEY_FREE_FLAGS (NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL | \
                        NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL)

void make_key(const tex_t *t, TexKey *k) {
    memset(k, 0, sizeof *k);
    k->addr = (uintptr_t)t->mem;
    k->d = t->d;
    k->d.flags &= ~KEY_FREE_FLAGS;
    k->has_layout = t->has_layout;
    memcpy(k->layout, t->layout, 8);
}

// Keys equal apart from the descriptor's swizzle selectors: the same storage, format and geometry.
int same_but_swizzle(const TexKey *a, const TexKey *b) {
    TexKey x = *a, y = *b;
    x.d.swizzle_r = x.d.swizzle_g = x.d.swizzle_b = x.d.swizzle_a = 0;
    y.d.swizzle_r = y.d.swizzle_g = y.d.swizzle_b = y.d.swizzle_a = 0;
    return !memcmp(&x, &y, sizeof x);
}

// MNG nvn_mtl.m tex_mirrored: textures whose content the CPU provides in pool memory. Display, compressible, zcull,
// depth, multisample and GPU-only storage stays GPU-owned.
int tex_mirrored(const tex_t *t) {
    if (!t->mem || nvn_gpu_only((uintptr_t)t->mem)) return 0;
    if (t->has_layout) return 1;
    const pool_t *p = t->pool;
    if (!p || !(p->flags & (NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_CPU_CACHED))) return 0;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL |
                      NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR | NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL))
        return 0;
    if (t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    if (t->d.format >= 0x31 && t->d.format <= 0x36) return 0;   // stencil / depth formats
    return 1;
}

void log_limited(volatile int32_t *n, const char *fmt, ...) {
    if (plat_inc32(n) > 16) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("vk: %s", buf);
}

void barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 sa, VkPipelineStageFlags2 dst,
                    VkAccessFlags2 da) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src, .srcAccessMask = sa,
                           .dstStageMask = dst, .dstAccessMask = da};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}
// ---------------------------------------------------------------- statistics and shutdown
void vk_texture_stats(uint64_t *images, uint64_t *uploads, uint64_t *reuploads) {
    lock();
    if (images) *images = by_key.n;
    if (uploads) *uploads = n_uploads;
    if (reuploads) *reuploads = n_reuploads;
    unlock();
}

typedef struct { uint64_t lo, hi, fence, bytes; int cls; } CensusSpan;
#define CENSUS_CL 512   // (fase 1) target classes counted (96 dropped the 6144x6144 sparse ones in p229-p232)
void ps5_mem_note_tex(uint64_t addr, uint64_t n) __attribute__((weak));   // platform/ps5_mem.c; absent elsewhere
static int census_by_lo(const void *a, const void *b) {
    uint64_t x = ((const CensusSpan *)a)->lo, y = ((const CensusSpan *)b)->lo;
    return (x > y) - (x < y);
}

void vk_texture_census(VkTexCensus *s) {
    VkCtx *c = vk_ctx();
    static PlatMutex census_mx = PLAT_MUTEX_INIT;   // (fase 1) the static class tables below
    plat_mutex_lock(&census_mx);
    memset(s, 0, sizeof *s);
    lock();
    CensusSpan *sp = malloc(sizeof *sp * (size_t)(by_key.n + 1));
    int nsp = 0, ncl = 0;
    static struct { uint32_t w, h, fmt, n; uint64_t bytes, stale, sto, st600, ov, gpu; uint32_t n600, small600; } cl[CENSUS_CL];   // under lock
    uint64_t cl_lost = 0;
    struct { uint32_t w, h, d, fmt, n; uint64_t bytes, sto; } scl[32];   // (fase 1) sparse targets by class
    int nscl = 0;
    for (uint32_t i = 0; i < by_key.cap; i++) {
        const Tex *e = by_key.vals[i];
        if (!e) continue;
        uint64_t bytes = 0;
        if (e->alloc && c) {
            VmaAllocationInfo ai;
            vmaGetAllocationInfo(c->vma, e->alloc, &ai);
            bytes = ai.size;
        }
        if (e->released) s->released++, s->own_released += e->alloc != NULL, s->bytes_released += bytes;
        else {
            s->live++, s->own_live += e->alloc != NULL, s->bytes_live += bytes;
            int fmt = e->t.d.format;
            if (fmt >= 0x79 && fmt <= 0x94) {
                s->astc_bytes += bytes, s->astc_n += bytes != 0;
                if (!e->f.astc_bc7) s->astc_rgba_bytes += bytes;
            }
            else if (e->pub.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                s->target_bytes += bytes, s->target_n += bytes != 0;
                if (e->pub.gpu_owned) s->target_gpu_bytes += bytes;   // (fase 1) written by the GPU: a real render target
                else if (e->pub.mirrored) s->target_cpu_bytes += bytes;   // uploaded from its storage, never rendered
                uint32_t age = (uint32_t)(submit_epoch - e->seen);
                if (bytes) {   // (fase 1, medida) by last use
                    if (age <= 60) s->target_age60_bytes += bytes;
                    else if (age <= 600) s->target_age600_bytes += bytes;
                    else s->target_ageold_bytes += bytes;
                    s->target_storage_bytes += e->t.L.size;
                    if (!(e->t.d.flags & NVN_TEXTURE_FLAGS_SPARSE))
                        s->target_ns_img_bytes += bytes, s->target_ns_sto_bytes += e->t.L.size;
                    else {
                        s->sparse_n++;
                        uint32_t dd = e->t.d.depth;
                        int k = 0;
                        while (k < nscl && !(scl[k].w == e->t.d.width && scl[k].h == e->t.d.height && scl[k].d == dd &&
                                             scl[k].fmt == (uint32_t)fmt)) k++;
                        if (k == nscl && nscl < 32) scl[nscl++] = (typeof(scl[0])){e->t.d.width, e->t.d.height, dd, (uint32_t)fmt, 0, 0, 0};
                        if (k < nscl) scl[k].n++, scl[k].bytes += bytes, scl[k].sto += e->t.L.size;
                    }
                }
                if (bytes && age > 600) s->target_stale_n++, s->target_stale_bytes += bytes;
                if (bytes && age > 7200) s->target_old_bytes += bytes;
                if (bytes && age > 36000) s->target_dead_bytes += bytes;
                if (bytes) {
                    int k = 0;
                    while (k < ncl && !(cl[k].w == e->t.d.width && cl[k].h == e->t.d.height && cl[k].fmt == (uint32_t)fmt)) k++;
                    if (k == ncl && ncl < CENSUS_CL) cl[ncl++] = (typeof(cl[0])){e->t.d.width, e->t.d.height, (uint32_t)fmt, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                    if (k == ncl) cl_lost += bytes;
                    if (k < ncl) {
                        cl[k].n++, cl[k].bytes += bytes, cl[k].stale += age > 7200 ? bytes : 0, cl[k].sto += e->t.L.size;
                        if (e->pub.gpu_owned) cl[k].gpu += bytes;
                        if (age > 600) cl[k].st600 += bytes, cl[k].n600++, cl[k].small600 += e->t.L.size < (2ull << 20);
                    }
                    if (sp && e->t.L.size && e->key.addr)
                        sp[nsp++] = (CensusSpan){e->key.addr, e->key.addr + e->t.L.size, e->wr_fence, bytes, k < ncl ? k : -1};
                }
            }
            if (bytes > (64ull << 20)) s->big_bytes += bytes;
            if (e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && bytes) {
                s->dup_n++, s->dup_store_bytes += e->t.L.size;
                if (ps5_mem_note_tex) ps5_mem_note_tex(e->pub.addr, e->t.L.size);   // fase 3c (PS5 only)
                if (fmt >= 0x79 && fmt <= 0x94) s->dup_astc_store_bytes += e->t.L.size;
            }
        }
    }
    unlock();
    {   // (fase 1, medida) the twenty largest classes, before the six-class loop below empties them
        static int idx[CENSUS_CL];
        int n = 0, o = 0;
        uint64_t top = 0;
        for (int k = 0; k < ncl; k++) idx[n++] = k;
        for (int a1 = 0; a1 < n; a1++)
            for (int b1 = a1 + 1; b1 < n; b1++)
                if (cl[idx[b1]].bytes > cl[idx[a1]].bytes) { int x = idx[a1]; idx[a1] = idx[b1]; idx[b1] = x; }
        for (int r = 0; r < n && r < 20 && o < (int)sizeof s->target_top20 - 64; r++) {
            int k = idx[r];
            top += cl[k].bytes;
            o += snprintf(s->target_top20 + o, sizeof s->target_top20 - (size_t)o, "%s%ux%u/%#x x%u %.0f/%.0f gpu %.0f", r ? ", " : "",
                          cl[k].w, cl[k].h, cl[k].fmt, cl[k].n, cl[k].bytes / 1048576.0, cl[k].sto / 1048576.0,
                          cl[k].gpu / 1048576.0);
        }
        uint64_t all = 0;
        for (int k = 0; k < ncl; k++) all += cl[k].bytes;
        s->target_ncl = (uint32_t)ncl, s->target_rest_bytes = all - top, s->target_lost_bytes = cl_lost;
    }
    for (int r = 0, o = 0; r < 10; r++) {   // (fase 1) the ten largest sparse classes
        int bst = -1;
        for (int k = 0; k < nscl; k++)
            if (scl[k].bytes && (bst < 0 || scl[k].bytes > scl[bst].bytes)) bst = k;
        if (bst < 0 || o >= (int)sizeof s->sparse_top - 64) break;
        o += snprintf(s->sparse_top + o, sizeof s->sparse_top - (size_t)o, "%s%ux%ux%u/%#x x%u %.0f/%.0f", r ? ", " : "",
                      scl[bst].w, scl[bst].h, scl[bst].d, scl[bst].fmt, scl[bst].n, scl[bst].bytes / 1048576.0,
                      scl[bst].sto / 1048576.0);
        scl[bst].bytes = 0;
    }
    for (int o = 0, done = 0; done < 6 && done < ncl; done++) {   // the six largest classes
        int b = 0;
        for (int k = 1; k < ncl; k++)
            if (cl[k].bytes > cl[b].bytes) b = k;
        if (!cl[b].bytes) break;
        o += snprintf(s->target_top + o, sizeof s->target_top - (size_t)o, "%s%ux%u/%#x x%u %.0f (old %.0f)", done ? ", " : "",
                      cl[b].w, cl[b].h, cl[b].fmt, cl[b].n, cl[b].bytes / 1048576.0, cl[b].stale / 1048576.0);
        cl[b].bytes = 0;
        if (o >= (int)sizeof s->target_top - 48) break;
    }
    if (sp) {   // a target is counted once when any target written later shares bytes of its storage
        qsort(sp, (size_t)nsp, sizeof *sp, census_by_lo);
        for (int i = 0; i < nsp; i++) {
            int over = 0;
            for (int j = i + 1; j < nsp && sp[j].lo < sp[i].hi && !over; j++) over = sp[j].fence > sp[i].fence;
            for (int j = i - 1; j >= 0 && i - j <= 64 && !over; j--) over = sp[j].hi > sp[i].lo && sp[j].fence > sp[i].fence;
            if (over) {
                s->target_over_n++, s->target_over_bytes += sp[i].bytes;
                if (sp[i].cls >= 0) cl[sp[i].cls].ov += sp[i].bytes;
            }
        }
        // (fase 1, medida) the twelve classes with most stale (> 600 submissions) or overlapped bytes
        for (int r = 0, o = 0; r < 12; r++) {
            int bst = -1;
            for (int k = 0; k < ncl; k++)
                if (cl[k].st600 + cl[k].ov && (bst < 0 || cl[k].st600 + cl[k].ov > cl[bst].st600 + cl[bst].ov)) bst = k;
            if (bst < 0 || o >= (int)sizeof s->target_stale_top - 80) break;
            o += snprintf(s->target_stale_top + o, sizeof s->target_stale_top - (size_t)o,
                          "%s%ux%u/%#x stale %.1f (x%u, %u under 2 MiB) over %.1f", r ? ", " : "", cl[bst].w, cl[bst].h,
                          cl[bst].fmt, cl[bst].st600 / 1048576.0, cl[bst].n600, cl[bst].small600, cl[bst].ov / 1048576.0);
            cl[bst].st600 = cl[bst].ov = 0;
        }
        // (fase 1, medida) the union of the storage ranges: sorted by lo, merged
        uint64_t cur_lo = 0, cur_hi = 0;
        for (int i = 0; i < nsp; i++) {
            if (!i || sp[i].lo > cur_hi) { if (i) s->target_union_bytes += cur_hi - cur_lo; cur_lo = sp[i].lo, cur_hi = sp[i].hi; }
            else if (sp[i].hi > cur_hi) cur_hi = sp[i].hi;
        }
        if (nsp) s->target_union_bytes += cur_hi - cur_lo;
        free(sp);
    }
    plat_mutex_unlock(&census_mx);
}

void vk_texture_shutdown(void) {
    VkCtx *c = vk_ctx();
    lock();
    Tex **list = malloc(sizeof *list * (size_t)(by_key.n + 1));
    int n = 0;
    for (uint32_t i = 0; i < by_key.cap; i++)
        if (by_key.vals[i]) list[n++] = by_key.vals[i];
    for (int i = 0; i < n; i++) destroy_tex(list[i]);
    free(list);
    for (uint32_t i = 0; i < samplers.cap; i++)
        if (samplers.vals[i] && c) vkDestroySampler(c->device, (VkSampler)samplers.vals[i], NULL);
    free(by_key.keys), free(by_key.vals), free(by_addr.keys), free(by_addr.vals), free(samplers.keys), free(samplers.vals);
    by_key = (nvn_hmap){.klen = sizeof(TexKey)};
    by_addr = (nvn_hmap){.klen = 8};
    samplers = (nvn_hmap){.klen = sizeof(samp_par)};
    for (int i = 0; i < TSLOT_PAGES; i++) free(tslot_pages[i]), tslot_pages[i] = NULL;
    free(sslots);
    sslots = NULL, ntslots = nsslots = 0, nreleased = 0, released_bytes = 0;
    rel_head = rel_tail = NULL;
    if (sinfo) memset(sinfo, 0, sizeof *sinfo << 20);   // no slot is registered: tokens 0
    if (schk) memset(schk, 0, sizeof *schk << 20);
    unlock();
}
