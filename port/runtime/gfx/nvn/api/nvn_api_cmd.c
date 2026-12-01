// NVN front end, command-buffer slice: command buffers, their memory, recording
// as op records (nvn_obj.h), recording copies behind command handles, and the submit-time resolution of deferred binds
// (nvn_submit_prepare, called by nvnQueueSubmitCommands in nvn_api_core.c), with the *Deferred and memory-callback
// entry points. Copyright (c) 2026 jhaizhou. MIT License.
//
// Records are written into a growable host buffer per command buffer, never into the game's command memory: games hand
// the same command memory to several command buffers recording at once (budgeted for real NVN encodings), and our
// records are larger. The game's command and control memory is accounted only. EndRecording copies the finished
// recording into host memory; the handle is that copy (a flat OP_BEGIN ... OP_END sequence) and lives until the game
// adds the same control memory again. CallCommands and CopyCommands inline the called recording, so copies hold no
// The render-state entry points (payloads of nvn_obj.h) are in nvn_api_state.c; nvn_cmd_internal.h is what they
// share.
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "gfx.h"
#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_cmd_internal.h"
#include "platform/platform.h"

#define CMD_MAGIC MAGIC('C', 'M', 'D', 'B')
#define COPY_MAGIC 0x59504f43444d43ull     // "CMDCOPY": prefix of a live recording copy
#define OP_RESERVE 24                       // room always kept at the end of the recording buffer
#define MIN_COMMAND_SIZE 512                // NVN_DEVICE_INFO_COMMAND_BUFFER_MIN_COMMAND_SIZE (nvn_api_core.c devinfo)
#define MIN_CONTROL_SIZE 256                // NVN_DEVICE_INFO_COMMAND_BUFFER_MIN_CONTROL_SIZE
#define CTL_PER_RECORDING 64                // control memory one recording is reported to use
#define COPY_PAGE_SHIFT 16                  // recording copy index granularity (release_copies)

// ---------- memory callbacks
// NVN calls the game's memory callback when a recording needs command or control memory and none is left. Records
// live in host memory here, so the callback is called only where the hardware certainly would: a recording starts
// without any command memory, or ends without any control memory. It runs on the calling guest thread through
// rt_call; whatever memory it adds is accounted. Set{Command,Control}MemoryCallbackEnabled(false) suppress it.
enum { CB_NO_COMMAND = 1, CB_NO_CONTROL = 2 };
static PlatMutex cb_lock = PLAT_MUTEX_INIT;
static nvn_hmap cb_off = {.klen = 8};       // command buffer -> disabled callback kinds | 0x100

static unsigned cb_disabled(const cmd_t *o) {
    plat_mutex_lock_shared(&cb_lock);
    uintptr_t v = (uintptr_t)nvn_hm_get(&cb_off, &o);
    plat_mutex_unlock_shared(&cb_lock);
    return (unsigned)v & 0xff;
}

static void cb_set_disabled(const cmd_t *o, unsigned kind, int disabled) {
    plat_mutex_lock(&cb_lock);
    unsigned v = (unsigned)(uintptr_t)nvn_hm_get(&cb_off, &o) & 0xff;
    v = disabled ? v | kind : v & ~kind;
    if (v) nvn_hm_put(&cb_off, &o, (void *)(uintptr_t)(v | 0x100));
    else nvn_hm_del(&cb_off, &o);
    plat_mutex_unlock(&cb_lock);
}

static void memory_event(Cpu *c, cmd_t *o, int event, uint64_t min) {
    if (!o->cb || (cb_disabled(o) & (event == NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY ? CB_NO_COMMAND
                                                                                                     : CB_NO_CONTROL)))
        return;
    NVN_LOG("command buffer %p: memory callback %p (%s memory, %llu bytes)", (void *)o, (void *)o->cb,
            event == NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY ? "command" : "control",
            (unsigned long long)min);
    rt_call(c, (uint64_t)(uintptr_t)o->cb, 4, (uint64_t)(uintptr_t)o, (uint64_t)event, min,
            (uint64_t)(uintptr_t)o->cb_data);
}

// ---------- recording buffer
static void put_hdr(uint8_t *p, uint32_t op, uint32_t size) {
    op_hdr h = {op, size};
    memcpy(p, &h, sizeof h);
}

static void cmd_relieve(size_t need, const char *why) {
    plat_heap_trim();
    if (rt_relieve_memory) rt_relieve_memory(need < (64ull << 20) ? (64ull << 20) : need);
#ifdef __PROSPERO__
    extern int ps5_spare_release(const char *why);
    ps5_spare_release(why);
#else
    (void)why;
#endif
    plat_heap_trim();
}

static void cmd_reserve(cmd_t *o, size_t need) {
    if (o->seg && o->cur + need + OP_RESERVE <= o->end) return;
    size_t used = o->seg ? (size_t)(o->cur - o->seg) : 0;
    size_t cap = o->seg ? (size_t)(o->end - o->seg) : 0;
    if (!cap) cap = 64 << 10;
    while (used + need + OP_RESERVE > cap) cap *= 2;
    uint8_t *b = rt_fail_site("cmd_buf") ? NULL : realloc(o->seg, cap);
    if (!b) {
        cmd_relieve(cap, "cmd_buf");
        b = realloc(o->seg, cap);
    }
    if (!b) rt_fatal("nvn: command recording buffer of %zu bytes", cap);
    o->seg = b;
    o->cur = b + used;
    o->end = b + cap;
}

// Space for one record (header included); the header's op is filled by the caller.
static uint8_t *cmd_alloc(cmd_t *o, uint32_t size) {
    size = (size + 7) & ~7u;
    cmd_reserve(o, size);
    uint8_t *p = o->cur;
    o->cur += size;
    o->cmd_used += size;
    o->hw_used += size;
    o->last_rec = size;
    put_hdr(p, 0, size);
    return p;
}

// The game sums nvnCommandBufferGetCommandMemoryUsed over recordings to size resource heaps, so usage must be what the
// real NVN push-buffer encoding takes, not our record size. Known encodings (Maxwell methods, from a real recording):
// DrawElements 12 words, DrawElementsBaseVertex 11, BindVertexAttribState 1+16, BindVertexStreamState 16+n,
// BindVertexBuffer 6 words each.
void cmd_hw_fix(cmd_t *o, size_t bytes) {
    o->hw_used += bytes;
    o->hw_used -= o->last_rec;
    o->last_rec = bytes;
}

// A zeroed payload of one record.
void *cmd_rec(cmd_t *o, uint32_t op, size_t payload) {
    uint32_t sz = (uint32_t)((8 + payload + 7) & ~(size_t)7);
    uint8_t *p = cmd_alloc(o, sz);
    put_hdr(p, op, sz);
    memset(p + 8, 0, sz - 8);
    return p + 8;
}

// Only what the view sets: the game builds views on its stack, and the fields of a part it does not set (and the
// padding) hold whatever was there, different every frame. Every reader checks the set_ flags; caches that compare
// views by their bytes (PW_REUSE's key: 1.5 % of render-target states repeated two frames later, ru10) need the rest
// zero.
void cmd_copy_view(view_t *dst, uint8_t *has, const NVNtextureView *v) {
    *has = v != NULL;
    if (!v) return;
    const view_t *s = (const view_t *)v;
    memset(dst, 0, sizeof *dst);
    dst->set_levels = s->set_levels, dst->set_layers = s->set_layers, dst->set_format = s->set_format;
    dst->set_target = s->set_target, dst->set_swizzle = s->set_swizzle, dst->set_dsmode = s->set_dsmode;
    if (s->set_levels) dst->base_level = s->base_level, dst->nlevels = s->nlevels;
    if (s->set_layers) dst->min_layer = s->min_layer, dst->nlayers = s->nlayers;
    if (s->set_format) dst->format = s->format;
    if (s->set_target) dst->target = s->target;
    if (s->set_swizzle) memcpy(dst->swz, s->swz, sizeof dst->swz);
    if (s->set_dsmode) dst->dsmode = s->dsmode;
}

// ---------- texture pins
// Recordings refer to textures by pointer, but the game may finalize or reuse an NVNtexture after recording and before
// the submit (NVN itself captured only GPU state). Records therefore point at an immutable host copy per texture
// initialization (tex_t.serial). p215: MKW initializes/finalizes transient RTs every frame (>1.5M in 43 min), so
// finalized pins are retired and swept once all recordings that could reference them have been released and replayed.
static uint64_t nsubmits;

typedef struct {
    tex_t tex;                  // must stay first: callers receive &p->tex
    uint64_t created_at;        // conservative nsubmits lower bound when pinned
    uint64_t retired_at;        // nsubmits when nvnTextureFinalize retired this serial
    uint8_t shared;             // S1: in pin_dedup, shared by every serial with the same content; never retired or freed
} pin_t;
static PlatMutex pin_lock = PLAT_MUTEX_INIT;
static nvn_hmap pins = {.klen = 8};         // serial -> pin_t *
static pin_t **pin_retired;
static uint32_t n_pin_retired, cap_pin_retired;
static uint64_t n_pins_freed;
// S1 (auditoria total 23/11/2026): MKW initializes its transient targets again every frame over the same memory with the
// same description (~36,000 new serials a minute, p215), and each took a malloc'd pin the sweep could not free (p216:
// 1,040,022 retired waiting, 6,578 freed, and the sweep walked them all every 64 submissions under pin_lock). A pin is
// an immutable copy of the object, and the back end already takes a texture initialized again over the same memory as
// the same image (vk_exec_reuse.c tex_id), so every serial whose object bytes equal an earlier pin's, serial aside,
// shares that pin: one per distinct texture, kept for the session. PIN_DEDUP_MAX bounds them; past it, the old path.
// PW_PIN_DEDUP=0 restores the old path for an A/B.
#define PIN_DEDUP_MAX 65536u
static nvn_hmap pin_dedup = {.klen = sizeof(tex_t)};   // object bytes with serial 0 -> shared pin_t *
static uint64_t n_pin_reused;
static int pin_dedup_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("PW_PIN_DEDUP");
        on = !e || !*e || atoi(e) != 0;
        rt_log("nvn: texture pins shared by content %s (PW_PIN_DEDUP, S1)", on ? "on" : "off");
    }
    return on;
}

const tex_t *cmd_tex_pin(const NVNtexture *nt) {
    const tex_t *t = (const tex_t *)nt;
    if (!t) return NULL;
    uint64_t serial = t->serial;
    if (!serial) rt_fatal("nvn: a recording references the uninitialized texture object %p", (const void *)t);
    plat_mutex_lock_shared(&pin_lock);
    const pin_t *r = nvn_hm_get(&pins, &serial);
    plat_mutex_unlock_shared(&pin_lock);
    if (r) return &r->tex;
    plat_mutex_lock(&pin_lock);
    r = nvn_hm_get(&pins, &serial);
    tex_t key;
    int dedup = !r && pin_dedup_on();
    if (dedup) {
        key = *t;
        key.serial = 0;
        pin_t *sh = nvn_hm_get(&pin_dedup, &key);
        if (sh) {
            nvn_hm_put(&pins, &serial, sh);
            n_pin_reused++;
            r = sh;
        }
    }
    if (!r) {
        pin_t *copy = rt_fail_site("tex_pin") ? NULL : malloc(sizeof *copy);
        if (!copy) {
            cmd_relieve(sizeof *copy, "tex_pin");
            copy = malloc(sizeof *copy);
        }
        if (!copy) rt_fatal("nvn: texture pin copy");
        uint64_t sub = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
        copy->tex = *t;
        copy->created_at = sub ? sub - 1 : 0;
        copy->retired_at = 0;
        copy->shared = dedup && pin_dedup.n < PIN_DEDUP_MAX;
        if (copy->shared) nvn_hm_put(&pin_dedup, &key, copy);
        nvn_hm_put(&pins, &serial, copy);
        r = copy;
    }
    plat_mutex_unlock(&pin_lock);
    return &r->tex;
}

void nvn_cmd_tex_unpin(uint64_t serial) {
    if (!serial) return;
    plat_mutex_lock(&pin_lock);
    pin_t *p = nvn_hm_del(&pins, &serial);
    if (p && p->shared) p = NULL;   // S1: the content's pin stays for the next serial with the same bytes
    if (p) {
        p->retired_at = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
        if (n_pin_retired == cap_pin_retired) {
            uint32_t nc = cap_pin_retired ? cap_pin_retired * 2 : 256;
            pin_t **nr = realloc(pin_retired, sizeof *pin_retired * (size_t)nc);
            if (!nr) {
                cmd_relieve(sizeof *pin_retired * (size_t)nc, "pin_retired");
                nr = realloc(pin_retired, sizeof *pin_retired * (size_t)nc);
            }
            if (nr) pin_retired = nr, cap_pin_retired = nc;
        }
        if (n_pin_retired < cap_pin_retired) pin_retired[n_pin_retired++] = p;
    }
    plat_mutex_unlock(&pin_lock);
}

// ---------- recording copies
// A handle points just past a copy_prefix. Copies are indexed by the 64 KiB block of their control-memory position, so
// adding control memory again releases the copies recorded there without walking every live copy. 4 KiB pages cost
// about 500 lookups per AddControlMemory under the exclusive lock (1.4.3 field: 53 calls a frame, 2 MiB ranges, 3.7
// copies per page), and the recording threads waited on it.
#define COPY_COLD_BIT 0x100ull            // (p265) in copy_prefix.deferred; also defined with the cold copies below
typedef struct { uint64_t magic, bytes, made_at, used_at, deferred, cm_page, cm_gen, ba_lo, ba_len; } copy_prefix;   // ba_*: p270   // cm_*: p267 probe   // deferred: 0 unknown, 1 none, 2 some
_Static_assert(sizeof(copy_prefix) % 8 == 0, "records stay 8-byte aligned");
typedef struct { uintptr_t lo, hi; uint8_t *copy; int marked; } cmd_copy;   // marked: a copy mark sits at lo
typedef struct { cmd_copy *v; uint32_t n, cap; } copy_bucket;
static PlatMutex copy_lock = PLAT_MUTEX_INIT;    // guards the two maps, the counters and every prefix
static nvn_hmap copy_pages = {.klen = 8};   // page -> copy_bucket
static nvn_hmap copy_live = {.klen = 8};    // handle -> copy_prefix of a live copy
static uint64_t ncopies, copy_bytes, copies_made;
static uint64_t copy_gap_n[4], copy_gap_max;
// p276 (fase 4): the FIRST use of a copy, submissions after it was made: < 6.000 / 60.000 / 600.000 / more, and the
// longest. If no first use comes late, copies never used after some age could go (half the live ones are never used)
static uint64_t first_use_n[4], first_use_max, first_use_all;
static uint64_t sweep_never;   // p276: copies sent to the grave by PW_COPY_NEVER_AGE
static void first_use_note(const copy_prefix *pf, uint64_t now) {
    if (__atomic_load_n(&pf->used_at, __ATOMIC_RELAXED)) return;
    uint64_t gap = now - pf->made_at;
    __atomic_add_fetch(&first_use_n[gap < 6000 ? 0 : gap < 60000 ? 1 : gap < 600000 ? 2 : 3], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&first_use_all, 1, __ATOMIC_RELAXED);
    for (uint64_t m = __atomic_load_n(&first_use_max, __ATOMIC_RELAXED); gap > m;)
        if (__atomic_compare_exchange_n(&first_use_max, &m, gap, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
}
void nvn_first_use_stats(uint64_t out[7]) {
    for (int i = 0; i < 4; i++) out[i] = __atomic_load_n(&first_use_n[i], __ATOMIC_RELAXED);
    out[4] = __atomic_load_n(&first_use_max, __ATOMIC_RELAXED), out[5] = __atomic_load_n(&first_use_all, __ATOMIC_RELAXED);
    out[6] = sweep_never;   // (p276, read without the lock: a count)
}   // p247: uses after >= 6.000 / 20.000 / 60.000 / 600.000 submissions idle; the longest
// p252: what the sweep retires waits in a grave for GRAVE_SUBMITS submissions before its memory goes: p251 closed on
// a handle the sweep had let go (mark overwritten, recording still called, 1 of 45.567). A call to a buried handle
// brings it back (it stays live for good, out of the sweep) and logs what had overwritten its mark and how long ago.
#define GRAVE_SUBMITS 120000u
typedef struct { copy_prefix *pf; uintptr_t lo; uint64_t at, seen[2]; } grave_ent;
static nvn_hmap grave = {.klen = 8};   // handle -> grave_ent (copy_lock)
static uint64_t grave_n, grave_bytes, grave_freed, resurrected;
// Asynchronous replay: copies released by the game, and per-submission clones, that a queued submission still reads.
// Freed once gfx_replayed_submits() reaches their used_at. Empty with synchronous replay.
static copy_prefix **zombies;
static uint32_t nzombies, cap_zombies;

// (fase 4, p259) Recording copies come from a store of their own: cells of fixed size classes carved from 1 MiB slabs
// the heap gives once, each class with its free list. 2,5 million copies of varied sizes are made and freed every half
// hour (p255), and from the general heap that churn left it ~0,6 MiB/min more mapped than used. Cells are reused by
// later copies of their class and slabs never go back, so the store's footprint follows the peak of live copies.
// Bigger than the largest class: the heap, as before. PW_COPY_STORE=0: the heap for all (before p259).
static const uint32_t cs_size[] = {64, 96, 128, 160, 192, 256, 320, 384, 512, 640, 768, 1024, 1536, 2048, 3072, 4096};
enum { CS_N = sizeof cs_size / sizeof *cs_size, CS_SLAB = 1 << 20 };
static void *cs_free[CS_N];
// p261: a freed cell waits CS_QUARANTINE_NS before it is handed out again (FIFO per class; the cell keeps the next
// pointer and the time it was freed): p259 closed with a vertex buffer read as garbage in a 'vk chunks' thread, and the
// suspicion is a copy still read shortly after its submission counted as replayed. With malloc that copy kept its bytes;
// a cell reused at once did not. If the quarantine stops the closes, the suspicion holds.
#define CS_QUARANTINE_NS 2000000000ull
static void *cs_qhead[CS_N], *cs_qtail[CS_N];
static uint8_t *cs_cur[CS_N], *cs_end[CS_N];
static volatile int cs_spin;
static uint64_t cs_slab_bytes, cs_cells_live[CS_N], cs_big_live;
static int cs_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("PW_COPY_STORE");   // off by default since p263: p262 mapped more with it (slabs)
        on = e && *e && atoi(e) != 0;
        rt_log("nvn: recording copies in their own size-class store %s (PW_COPY_STORE, fase 4)", on ? "on" : "off");
    }
    return on;
}
static int cs_class(size_t n) {
    for (int c = 0; c < CS_N; c++) if (n <= cs_size[c]) return c;
    return -1;
}
static void cs_lock(void) { while (__atomic_exchange_n(&cs_spin, 1, __ATOMIC_ACQUIRE)) while (__atomic_load_n(&cs_spin, __ATOMIC_RELAXED)) __builtin_ia32_pause(); }
static void cs_unlock(void) { __atomic_store_n(&cs_spin, 0, __ATOMIC_RELEASE); }
static void *copy_mem_alloc(size_t n) {   // n: prefix + body
    int c = cs_on() ? cs_class(n) : -1;
    if (c < 0) {
        void *p = malloc(n);
        if (p && cs_on()) __atomic_add_fetch(&cs_big_live, 1, __ATOMIC_RELAXED);
        return p;
    }
    uint64_t now = plat_now_ns();
    cs_lock();
    void *p = NULL;
    if (cs_qhead[c] && now - ((uint64_t *)cs_qhead[c])[1] >= CS_QUARANTINE_NS) {
        p = cs_qhead[c];
        cs_qhead[c] = *(void **)p;
        if (!cs_qhead[c]) cs_qtail[c] = NULL;
    }
    if (!p) {
        if (cs_cur[c] + cs_size[c] > cs_end[c]) {
            cs_unlock();
            uint8_t *slab = malloc(CS_SLAB);   // outside the spin: malloc may take a while
            if (!slab) return NULL;            // the caller's out-of-memory path, as a failed malloc
            cs_lock();
            cs_slab_bytes += CS_SLAB;
            cs_cur[c] = slab, cs_end[c] = slab + CS_SLAB;   // the rest of an older slab of this class is left unused
        }
        p = cs_cur[c], cs_cur[c] += cs_size[c];
    }
    cs_cells_live[c]++;
    cs_unlock();
    return p;
}
// The cell's class comes from the copy's own size (the prefix holds it), so no header is needed.
static void copy_mem_free(copy_prefix *pf) {
    size_t n = sizeof *pf + pf->bytes;
    int c = cs_on() ? cs_class(n) : -1;
    if (c < 0) {
        if (cs_on()) __atomic_sub_fetch(&cs_big_live, 1, __ATOMIC_RELAXED);
        free(pf);
        return;
    }
    uint64_t now = plat_now_ns();
    cs_lock();
    ((void **)pf)[0] = NULL, ((uint64_t *)pf)[1] = now;   // to the tail of the class's quarantine
    if (cs_qtail[c]) *(void **)cs_qtail[c] = pf;
    else cs_qhead[c] = pf;
    cs_qtail[c] = pf;
    cs_cells_live[c]--;
    cs_unlock();
}

static void zombie_add(copy_prefix *pf) {   // copy_lock held
    if (nzombies == cap_zombies) {
        cap_zombies = cap_zombies ? cap_zombies * 2 : 64;
        zombies = realloc(zombies, sizeof *zombies * cap_zombies);
        if (!zombies) rt_fatal("nvn: out of memory (released recording copies)");
    }
    zombies[nzombies++] = pf;
}

static void zombie_sweep(uint64_t replayed) {   // copy_lock held
    for (uint32_t i = 0; i < nzombies;) {
        if (zombies[i]->used_at <= replayed) {
            copy_mem_free(zombies[i]);
            zombies[i] = zombies[--nzombies];
        } else {
            i++;
        }
    }
}

static copy_prefix *copy_find(uint64_t handle) {   // copy_lock held
    return nvn_hm_get(&copy_live, &handle);
}

// ---- (fase 4, p267) Probe for recording in the game's command memory (kart-recomp's way, no copies; audit of 26/11):
// 1. do our records fit the command memory the game gives? (our bytes against the console's, recordings whose bytes
// pass the memory's end); 2. does the game give command memory out again while a recording made there is still used?
// (a generation per 64 KiB command page, bumped by AddCommandMemory; a copy remembers its page's generation; a use
// after the generation moved is counted). PW_CMDMEM_PROBE=1; read once.
static PlatMutex cm_lock = PLAT_MUTEX_INIT;
static nvn_hmap cm_gen = {.klen = 8};   // command page -> generation (as a pointer value, from 1)
static uint64_t cm_recs, cm_our, cm_hw, cm_over, cm_over_max_pct, cm_adds, cm_add_pages, cm_uses, cm_reused_uses,
    cm_reused_copies, cm_reused_gap_max;
// p269 (fable.md P1): what wrote over a used recording: a live copy starting at the same address (same bytes or not),
// one starting elsewhere (partial overlap), or a writer no longer live
static uint64_t cm_same_eq, cm_same_ne, cm_partial, cm_gone;
static int cm_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("PW_CMDMEM_PROBE");
        on = e && *e && atoi(e) != 0;
        rt_log("nvn: command memory probe %s (PW_CMDMEM_PROBE, fase 4)", on ? "on" : "off");
    }
    return on;
}
static uint64_t cm_gen_of_locked(uint64_t page) { return (uint64_t)(uintptr_t)nvn_hm_get(&cm_gen, &page); }
static void cm_add(uintptr_t base, size_t n) {   // AddCommandMemory
    if (!cm_on() || !base || !n) return;
    plat_mutex_lock(&cm_lock);
    cm_adds++, cm_add_pages += (n + 0xffff) >> 16;   // p268: handing memory out is not writing it; only counted
    plat_mutex_unlock(&cm_lock);
}
static void cm_record(copy_prefix *pf, const cmd_t *o) {   // EndRecording
    if (!cm_on() || !o->cmd_base || !o->game_size) return;
    uint64_t ours = pf->bytes, hw = o->hw_used > o->hw_start ? o->hw_used - o->hw_start : 0;
    uint64_t pct = (uint64_t)o->cmd_used * 100 / o->game_size;
    // p268: what the console's driver would write, [cmd_base + hw_start, cmd_base + hw_used), bumps the generation of
    // each 256-byte chunk it covers; a recording is watched by its first chunk when it reaches past that chunk (so the
    // next recording, written from its end on, starts in a later chunk); a use after its first chunk was written by
    // another recording is a use of a handle the console would have overwritten
    uint64_t lo = o->cmd_base + o->hw_start, hi = o->cmd_base + o->hw_used;
    // p272: what passes the end of the memory the game gave is not there on the console (its driver asks for more
    // memory and goes on elsewhere): p269 counted 42.6 M partial overlaps and no same-start one, a third of the
    // recordings passing that end (worst 156 %)
    if (hi > o->cmd_base + o->game_size) hi = o->cmd_base + o->game_size;
    if (lo >= hi) return;
    plat_mutex_lock(&cm_lock);
    if (cm_gen.n > (4u << 20)) hi = lo, cm_over_max_pct |= 1ull << 63;   // the table is capped (4 M chunks): said in the line
    for (uint64_t ch = lo >> 8; hi > lo && ch <= (hi - 1) >> 8; ch++)   // p269: the chunk's latest writer (handle)
        nvn_hm_put(&cm_gen, &ch, (void *)(pf + 1));
    if (hi > lo && (hi - 1) >> 8 > lo >> 8) pf->cm_page = lo >> 8, pf->cm_gen = lo;
    cm_recs++, cm_our += ours, cm_hw += hw;
    if (o->cmd_used > o->game_size) cm_over++;
    if (pct > cm_over_max_pct) cm_over_max_pct = pct;
    plat_mutex_unlock(&cm_lock);
}
static void cm_use(copy_prefix *pf, uint64_t now) {   // a submission or call uses the recording
    if (!pf->cm_page || !cm_on()) return;
    plat_mutex_lock(&cm_lock);
    cm_uses++;
    const uint64_t CM_SEEN = 1ull << 63;   // in cm_page: this copy was counted once already (cm_gen keeps its start)
    uint64_t w = cm_gen_of_locked(pf->cm_page & ~CM_SEEN);
    if (w && w != (uint64_t)(uintptr_t)(pf + 1)) {
        cm_reused_uses++;
        const copy_prefix *wp = copy_find(w);   // (copy_lock held by every caller)
        if (!wp) cm_gone++;
        else if (wp->cm_gen != pf->cm_gen) cm_partial++;
        else if (wp->bytes == pf->bytes && !((wp->deferred | pf->deferred) & COPY_COLD_BIT) &&
                 !memcmp(wp + 1, pf + 1, pf->bytes)) cm_same_eq++;
        else cm_same_ne++;
        uint64_t gap = now - pf->made_at;
        if (gap > cm_reused_gap_max) cm_reused_gap_max = gap;
        if (!(pf->cm_page & CM_SEEN)) pf->cm_page |= CM_SEEN, cm_reused_copies++;   // copies counted once
    }
    plat_mutex_unlock(&cm_lock);
}
void nvn_cmdmem_stats(uint64_t out[16]) {
    plat_mutex_lock(&cm_lock);
    out[0] = cm_recs, out[1] = cm_our, out[2] = cm_hw, out[3] = cm_over, out[4] = cm_over_max_pct, out[5] = cm_adds;
    out[6] = cm_add_pages, out[7] = cm_uses, out[8] = cm_reused_uses, out[9] = cm_reused_copies;
    out[10] = cm_reused_gap_max, out[11] = cm_on() > 0;
    out[12] = cm_same_eq, out[13] = cm_same_ne, out[14] = cm_partial, out[15] = cm_gone;
    plat_mutex_unlock(&cm_lock);
}

// ---- (fase 4, p265) Cold copies. p264: the copies MKW leaves behind sit in control memory it never writes again (0 of
// 9,321 parked pages had a mark gone), so no sweep can tell they are dead, and p247 saw copies used again after 790,000
// idle submissions: none may be let go. Their bodies can be kept smaller instead: a copy idle for COLD_AGE submissions
// (and replayed) has its body packed with others into a zstd block; its own block shrinks in place to the prefix and a
// cold_ref (the handle, its address, stays the game's). A use thaws it into a separate block (hot), which the
// asynchronous submission hands to the replay in place of the handle, as it does a clone; an idle hot body is dropped
// again (the packed bytes stay). Only with the asynchronous replay (the synchronous one and CallCommands' callers read
// the handle itself; CallCommands goes through copy_touch, which thaws) and without the copy store. PW_COPY_COLD=1.
#define COPY_COLD_BIT 0x100ull            // in copy_prefix.deferred: the body is packed; the block holds a cold_ref
#define COPY_HOT_MAGIC 0x544f48594d43ull  // a thawed body: not a handle the game holds
#define COLD_AGE 20000u
#define COLD_BLOCK (64u << 10)
#define COLD_PER_PASS 4u                  // blocks one sweep pass may fill
typedef struct cold_blk { uint32_t zlen, raw, refs, pad; uint8_t z[]; } cold_blk;
typedef struct { cold_blk *blk; copy_prefix *hot; uint32_t off, pad; } cold_ref;
static uint64_t cold_n, cold_raw, cold_z, cold_blocks, cold_hot, cold_thaws, cold_refrozen;
static int cs_on(void);
static int cold_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("PW_COPY_COLD");
        on = e && *e && atoi(e) != 0 && gfx_replay_async() && !cs_on();
        rt_log("nvn: idle recording copies packed (cold) %s (PW_COPY_COLD, fase 4)", on ? "on" : "off");
    }
    return on;
}
static void copy_mem_free(copy_prefix *pf);
static void zombie_add(copy_prefix *pf);
static int byaddr_on(void);   // p270, below
// The block a use reads: the copy's own, or its body thawed. copy_lock held exclusively.
static copy_prefix *copy_body_locked(copy_prefix *pf) {
    if (!(pf->deferred & COPY_COLD_BIT)) return pf;
    cold_ref *r = (cold_ref *)(pf + 1);
    if (r->hot) return r->hot;
    copy_prefix *hot = malloc(sizeof *hot + pf->bytes);
    uint8_t *raw = malloc(r->blk->raw);
    if (!hot || !raw) rt_fatal("nvn: out of memory (thawing a recording copy, %llu bytes)", (unsigned long long)pf->bytes);
    size_t d = ZSTD_decompress(raw, r->blk->raw, r->blk->z, r->blk->zlen);
    if (ZSTD_isError(d) || d != r->blk->raw || (uint64_t)r->off + pf->bytes > r->blk->raw)
        rt_fatal("nvn: a cold recording copy (%p) did not unpack", (void *)(pf + 1));
    memcpy(hot + 1, raw + r->off, pf->bytes);
    free(raw);
    *hot = (copy_prefix){COPY_HOT_MAGIC, pf->bytes, pf->made_at, 0, pf->deferred & ~COPY_COLD_BIT};
    r->hot = hot;
    cold_hot++, cold_thaws++;
    return hot;
}
// A copy that leaves (released, or freed from the grave): its packed bytes and hot body go. copy_lock held exclusively.
static void cold_release_locked(copy_prefix *pf, uint64_t replayed) {
    if (!(pf->deferred & COPY_COLD_BIT)) return;
    cold_ref *r = (cold_ref *)(pf + 1);
    if (r->hot) {
        if (r->hot->used_at > replayed) r->hot->magic = 0, zombie_add(r->hot);   // a queued submission still reads it
        else copy_mem_free(r->hot);
        r->hot = NULL, cold_hot--;
    }
    if (r->blk && !--r->blk->refs) cold_z -= r->blk->zlen, cold_raw -= r->blk->raw, cold_blocks--, free(r->blk);
    if (r->blk) cold_n--;
    r->blk = NULL;
    pf->deferred &= ~COPY_COLD_BIT;
}
static int cold_idle(const copy_prefix *pf, uint64_t now, uint64_t replayed) {
    uint64_t u = __atomic_load_n(&pf->used_at, __ATOMIC_RELAXED), last = u ? u : pf->made_at;
    return now - last >= COLD_AGE && u <= replayed && pf->bytes <= COLD_BLOCK;
}
// Up to COLD_PER_PASS blocks from the candidates (handles); an idle hot body goes back to its packed bytes. copy_lock
// held exclusively.
static void cold_freeze_locked(const uint64_t *cand, size_t n, uint64_t now, uint64_t replayed) {
    static uint8_t *raw;
    static copy_prefix **mem;
    if (!raw) raw = malloc(COLD_BLOCK), mem = malloc(sizeof *mem * (COLD_BLOCK / 16));
    if (!raw || !mem) return;
    uint32_t at = 0, nm = 0, blocks = 0;
    for (size_t i = 0;; i++) {
        copy_prefix *pf = NULL;
        if (i < n) {
            pf = copy_find(cand[i]);
            // p266: only split copies (a stub and its body apart, since birth); a body goes whole, so its block is
            // free for the next body of its size (p265 shrank copies in place: their tails, between stubs, stayed
            // unused and the mapped heap did not go down)
            if (!pf || pf->magic != COPY_MAGIC || !(pf->deferred & COPY_COLD_BIT) || !cold_idle(pf, now, replayed)) continue;
            cold_ref *r = (cold_ref *)(pf + 1);
            if (!r->hot || r->hot->used_at > replayed) continue;
            if (r->blk) {   // packed already: the thawed body goes again
                copy_mem_free(r->hot), r->hot = NULL, cold_hot--, cold_refrozen++;
                continue;
            }
        }
        if (nm && (!pf || at + pf->bytes > COLD_BLOCK)) {   // the block so far, packed
            size_t bound = ZSTD_compressBound(at);
            cold_blk *b = malloc(sizeof *b + bound);
            size_t zl = b ? ZSTD_compress(b->z, bound, raw, at, 3) : 0;
            if (b && !ZSTD_isError(zl)) {
                cold_blk *t = realloc(b, sizeof *b + zl);
                if (t) b = t;
                b->zlen = (uint32_t)zl, b->raw = at, b->refs = 0, b->pad = 0;
                for (uint32_t m = 0, off = 0; m < nm; off += (uint32_t)mem[m]->bytes, m++) {
                    cold_ref *r = (cold_ref *)(mem[m] + 1);
                    copy_mem_free(r->hot);
                    *r = (cold_ref){b, NULL, off, 0};
                    b->refs++, cold_n++, cold_hot--;
                }
                cold_z += zl, cold_raw += at, cold_blocks++;
            } else {
                free(b);
            }
            at = nm = 0;
            if (++blocks == COLD_PER_PASS) break;
        }
        if (!pf) break;
        memcpy(raw + at, ((cold_ref *)(pf + 1))->hot + 1, pf->bytes);
        mem[nm++] = pf, at += (uint32_t)pf->bytes;
    }
}
void nvn_copy_cold_stats(uint64_t out[8]) {
    plat_mutex_lock_shared(&copy_lock);
    out[0] = cold_n, out[1] = cold_raw, out[2] = cold_z, out[3] = cold_blocks;
    out[4] = cold_hot, out[5] = cold_thaws, out[6] = cold_refrozen, out[7] = cold_on() > 0;
    plat_mutex_unlock_shared(&copy_lock);
}

int nvn_handle_live(uint64_t handle) {
    plat_mutex_lock_shared(&copy_lock);
    int live = copy_find(handle) != NULL;
    plat_mutex_unlock_shared(&copy_lock);
    return live;
}

uint64_t nvn_handle_bytes(uint64_t handle) {
    plat_mutex_lock_shared(&copy_lock);
    const copy_prefix *pf = copy_find(handle);
    uint64_t n = pf ? pf->bytes : 0;
    plat_mutex_unlock_shared(&copy_lock);
    return n;
}

// Marks a live copy used by submission now; its size from OP_BEGIN to OP_END inclusive.
// copy_lock held exclusively. A handle the sweep buried, back among the live copies (for good: out of the sweep's
// buckets); NULL when it is not in the grave either. p254: the asynchronous submission path (nvn_submit_prepare_async,
// the one MKW takes) looked only at the live copies, so p252's grave never brought anything back there.
static copy_prefix *grave_resurrect_locked(uint64_t handle, uint64_t now, const char *what) {
    grave_ent *g = nvn_hm_del(&grave, &handle);
    if (!g) return NULL;
    copy_prefix *pf = g->pf;
    nvn_hm_put(&copy_live, &handle, pf);
    ncopies++, copy_bytes += pf->bytes, grave_n--, grave_bytes -= pf->bytes;
    if (resurrected++ < 40)
        rt_log("nvn: %s: recording %#llx brought back from the sweep's grave after %llu submissions (made %llu ago, "
               "last used %llu ago); its mark at %#llx held %#llx %#llx", what, (unsigned long long)handle,
               (unsigned long long)(now - g->at), (unsigned long long)(now - pf->made_at),
               (unsigned long long)(pf->used_at ? now - pf->used_at : 0), (unsigned long long)g->lo,
               (unsigned long long)g->seen[0], (unsigned long long)g->seen[1]);
    __atomic_store_n(&pf->used_at, now, __ATOMIC_RELAXED);
    free(g);
    return pf;
}

static uint64_t copy_touch(uint64_t handle, uint64_t now, const char *what, const uint8_t **body) {
    plat_mutex_lock_shared(&copy_lock);
    copy_prefix *pf = copy_find(handle);
    uint64_t bytes = 0;
    if (pf && (pf->deferred & COPY_COLD_BIT) && ((cold_ref *)(pf + 1))->hot) {   // p266: its body apart, there now
        copy_prefix *hb = ((cold_ref *)(pf + 1))->hot;   // (freed only under the exclusive lock)
        __atomic_store_n(&pf->used_at, now, __ATOMIC_RELAXED);
        __atomic_store_n(&hb->used_at, now, __ATOMIC_RELAXED);
        bytes = pf->bytes;
        if (body) *body = (const uint8_t *)(hb + 1);
        plat_mutex_unlock_shared(&copy_lock);
        return bytes;
    }
    if (pf && (pf->deferred & COPY_COLD_BIT)) {   // p265: thawed under the exclusive lock (below)
        plat_mutex_unlock_shared(&copy_lock);
        plat_mutex_lock(&copy_lock);
        pf = copy_find(handle);
        if (!pf) pf = grave_resurrect_locked(handle, now, what);
        if (pf) {
            copy_prefix *hb = copy_body_locked(pf);
            __atomic_store_n(&pf->used_at, now, __ATOMIC_RELAXED);
            __atomic_store_n(&hb->used_at, now, __ATOMIC_RELAXED);
            bytes = pf->bytes;
            if (body) *body = (const uint8_t *)(hb + 1);
        }
        plat_mutex_unlock(&copy_lock);
        if (!pf) rt_fatal("nvn: %s: command handle %#llx is not a live recording (released or never recorded)", what,
                          (unsigned long long)handle);
        return bytes;
    }
    if (body) *body = (const uint8_t *)(uintptr_t)handle;
    if (pf) cm_use(pf, now);   // p267 probe
    if (pf) {
        // p247: how long a copy waits before it is used (again): the safe age for retiring copies the game abandoned
        first_use_note(pf, now);   // p276
        uint64_t prev = __atomic_load_n(&pf->used_at, __ATOMIC_RELAXED), gap = now - (prev ? prev : pf->made_at);
        if (gap >= 6000) __atomic_add_fetch(&copy_gap_n[gap >= 600000 ? 3 : gap >= 60000 ? 2 : gap >= 20000 ? 1 : 0], 1, __ATOMIC_RELAXED);
        for (uint64_t m = __atomic_load_n(&copy_gap_max, __ATOMIC_RELAXED); gap > m;)
            if (__atomic_compare_exchange_n(&copy_gap_max, &m, gap, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
        __atomic_store_n(&pf->used_at, now, __ATOMIC_RELAXED), bytes = pf->bytes;
    }
    plat_mutex_unlock_shared(&copy_lock);
    if (!pf) {   // p252: a handle the sweep buried comes back
        plat_mutex_lock(&copy_lock);
        pf = grave_resurrect_locked(handle, now, what);
        if (pf) {
            copy_prefix *hb = copy_body_locked(pf);   // p265: a buried copy may be cold
            __atomic_store_n(&hb->used_at, now, __ATOMIC_RELAXED);
            bytes = pf->bytes;
            if (body) *body = (const uint8_t *)(hb + 1);
        }
        plat_mutex_unlock(&copy_lock);
    }
    if (!pf) rt_fatal("nvn: %s: command handle %#llx is not a live recording (released or never recorded)", what,
                      (unsigned long long)handle);
    return bytes;
}

// The recording [p, p + n), OP_BEGIN to OP_END (the recording buffer is one block: recording emits no OP_JUMP), copied
// into one host block of its exact size. One allocation and one copy: growing the copy record by record cost the
// game's main thread about 1 ms a frame in reallocations and small copies (1.4.3, field).
static uint8_t *flatten_recording(const uint8_t *p, size_t n) {
    uint8_t *out = copy_mem_alloc(sizeof(copy_prefix) + n);
    if (!out) rt_fatal("nvn: command copy allocation");
    memcpy(out + sizeof(copy_prefix), p, n);
    for (size_t at = 0;;) {   // the records stay checked: a corrupt one stops here, not in the replay
        op_hdr h;
        memcpy(&h, p + at, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_ || h.op == OP_JUMP || h.op == OP_CALL || at + h.size > n ||
            (!at && h.op != OP_BEGIN))
            rt_fatal("nvn: corrupt recording at %p (op %u size %u)", (const void *)(p + at), h.op, h.size);
        at += h.size;
        if (h.op == OP_END) {
            if (at != n) rt_fatal("nvn: recording at %p ends at %zu of %zu bytes", (const void *)p, at, n);
            break;
        }
    }
    *(copy_prefix *)out = (copy_prefix){COPY_MAGIC, n, 0, 0};
    if (cold_on() > 0 || byaddr_on() > 0) {   // p266: a stub (the handle) and the body apart (copy_body_locked)
        copy_prefix *stub = malloc(sizeof *stub + sizeof(cold_ref));
        if (!stub) rt_fatal("nvn: command copy allocation");
        *stub = (copy_prefix){COPY_MAGIC, n, 0, 0, COPY_COLD_BIT};
        ((copy_prefix *)out)->magic = COPY_HOT_MAGIC;
        *(cold_ref *)(stub + 1) = (cold_ref){NULL, (copy_prefix *)out, 0, 0};
        return (uint8_t *)(stub + 1);
    }
    return out + sizeof(copy_prefix);
}

// (fase 4, p248) Copies whose control memory the game reused for something else. On the console a recording's handle
// is a descriptor the driver writes in the control memory the recording took, so once the game writes other data over
// that memory the handle is dead there too. MKW frees its control memory and asks for new memory instead of adding the
// old again (p246: 1.305 -> 2.982 pages holding live copies in 18 min; p247: 159.691 copies, 51,6 MiB at 30 min), so
// AddControlMemory alone never lets those copies go. EndRecording writes a mark where the descriptor would be (a magic
// and the handle); every COPY_SWEEP_EVERY recordings the marks are read back and the copies whose mark is gone are
// released like AddControlMemory releases them (zombies while a queued submission still reads them). An age rule
// would not do: p247 saw copies used again after 407.776 idle submissions. The idea is hookshot's (GPL-3; facts only,
// no code taken). PW_COPY_SWEEP=0: no marks, no sweep (the behaviour before p248).
#define COPY_MARK 0x4b52414d59504f43ull   // "COPYMARK"
#define COPY_SWEEP_EVERY 25000u
static uint64_t sweep_n, sweep_released, sweep_unreadable, sweep_last_us, sweep_max_us;

static int copy_sweep_on(void) {
    static int on = -1;
    if (on < 0) {
        // off by default since p254: p251 and the 60-min GP of p252 closed on a handle the sweep had let go (marks
        // overwritten, recording called 7+ min later): in MKW a lost mark does not mean a dead handle.
        const char *e = cfg_get("PW_COPY_SWEEP");
        on = e && *e && atoi(e) != 0;
        rt_log("nvn: copies of recordings whose control memory the game reused are let go %s (PW_COPY_SWEEP, fase 4)",
               on ? "on" : "off");
    }
    return on;
}
static void retire_copy_locked(cmd_copy *k, uint64_t replayed);   // below
// p249: the sweep runs on a thread of its own (p248 swept on the recording thread under the exclusive lock: 128 ms at
// 30 min, the tirones doubled), reads marks only in resident pages (plat_mem_live: a parked or packed unit is not woken
// to read a mark; its copies wait for a later pass) and holds the shared lock a few buckets at a time. What it found is
// retired after, under the exclusive lock, each copy looked up again (it may have gone meanwhile).
typedef struct { uintptr_t lo; uint8_t *copy; uint64_t seen[2]; } sweep_cand;
static sweep_cand *cands;
#define COLD_CANDS 4096u
static uint64_t cold_cands[COLD_CANDS];   // p265: handles of copies that may go cold (sweep thread)
static uint32_t ncold;
static size_t ncands, cap_cands;
static uint64_t sweep_skipped_pages, sweep_lock_us_max, sweep_zero_pages, sweep_peek_pages, sweep_peek_gone;
// p264: every SWEEP_PEEK_EVERY-th pass also reads the marks on parked and packed pages, through a copy of the page
// (plat_mem_peek_unit), without bringing them back: a copy of a page in that state is not read again by the game
#define SWEEP_PEEK_EVERY 8
static uint8_t *sweep_peek_buf;
// The grave's entries past GRAVE_SUBMITS go (copy_lock held exclusively). Called by the sweep and, with the
// by-address copies (no sweep), every BYADDR_EXPIRE_EVERY recordings.
static void grave_expire_locked(uint64_t replayed) {
        // map's entries, so the handles are taken first
        uint64_t now = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), *old = NULL;
        size_t nold = 0, cold = 0;
        for (uint32_t i = 0; i < grave.cap; i++) {
            const grave_ent *g = grave.vals[i];
            if (!g || now - g->at < GRAVE_SUBMITS) continue;
            if (nold == cold) {
                uint64_t *o = realloc(old, (cold = cold ? cold * 2 : 1024) * sizeof *o);
                if (!o) break;
                old = o;
            }
            memcpy(&old[nold++], grave.keys + (size_t)i * grave.klen, sizeof(uint64_t));
        }
        for (size_t i = 0; i < nold; i++) {
            grave_ent *g = nvn_hm_del(&grave, &old[i]);
            if (!g) continue;
            grave_n--, grave_bytes -= g->pf->bytes, grave_freed++;
            cold_release_locked(g->pf, replayed);   // p265
            g->pf->magic = 0;
            if (g->pf->used_at > replayed) zombie_add(g->pf);
            else copy_mem_free(g->pf);
            free(g);
        }
        free(old);
}
// ---- (fase 4, p270; fable.md P1 27/11) Copies by their place in the game's command memory. On the console a
// handle runs what lies at its recording's place in command memory, and a recording made over that place ends it.
// MKW gives fresh control memory for every recording, so tying copies to control memory (release_copies, the marks'
// sweep) let them pile up (p242-p268: 150-215 k live at 60 min). Here a recording is keyed by where the console's
// driver would have written it, [cmd_base + hw_start, cmd_base + hw_used) (the game places recordings from
// GetCommandMemoryUsed, which is hw_used, so its map and ours agree): a new recording at the same start keeps the same
// handle and gives it the new commands (as the console would run them); one that covers another's start sends that
// one to the grave (brought back if used again; freed after GRAVE_SUBMITS). The handle is a stub, its body apart (the
// split layout of p266, which every reader already follows). Only with the asynchronous replay and without the copy
// store; no control-memory marks and no sweep. PW_COPY_BYADDR=1.
#define BYADDR_PAGE_SHIFT 12
#define BYADDR_EXPIRE_EVERY 4096u
typedef struct { copy_prefix **v; uint32_t n, cap; } byaddr_bucket;
static nvn_hmap byaddr_pages = {.klen = 8};   // 4 KiB page of command memory -> the stubs starting in it
static uint64_t byaddr_recs, byaddr_new, byaddr_same, byaddr_over, byaddr_live;
static int byaddr_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("PW_COPY_BYADDR");
        on = e && *e && atoi(e) != 0 && gfx_replay_async() && !cs_on();
        rt_log("nvn: recording copies by their place in command memory %s (PW_COPY_BYADDR, fase 4)", on ? "on" : "off");
    }
    return on;
}
static void byaddr_retire_locked(copy_prefix *t) {   // written over: out of the live set, into the grave
    uint64_t handle = (uintptr_t)(t + 1);
    grave_ent *g = malloc(sizeof *g);
    if (!g) return;   // stays live
    *g = (grave_ent){t, (uintptr_t)t->ba_lo, __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), {0, 0}};
    nvn_hm_del(&copy_live, &handle);
    nvn_hm_put(&grave, &handle, g);
    ncopies--, copy_bytes -= t->bytes, grave_n++, grave_bytes += t->bytes, byaddr_live--;
}
// EndRecording's copy (a fresh split stub) placed by address; returns the handle the game gets.
static uint64_t byaddr_put(const cmd_t *o, uint8_t *copy) {
    copy_prefix *pf = (copy_prefix *)copy - 1;
    uint64_t lo = o->cmd_base + o->hw_start, hi = o->cmd_base + o->hw_used;
    if (!o->cmd_base) {   // no command memory given: a place of its own that nothing else takes (never written over)
        static uint64_t nowhere;
        lo = (1ull << 62) + (__atomic_fetch_add(&nowhere, 1, __ATOMIC_RELAXED) << 20), hi = lo + 1;
    }
    if (o->cmd_base && hi > o->cmd_base + o->game_size) hi = o->cmd_base + o->game_size;   // p272: as cm_record
    if (hi <= lo) hi = lo + 1;
    uint64_t replayed = gfx_replayed_submits(), handle;
    plat_mutex_lock(&copy_lock);
    if (nzombies) zombie_sweep(replayed);
    byaddr_recs++;
    copy_prefix *same = NULL;
    for (uint64_t pg = lo >> BYADDR_PAGE_SHIFT; pg <= (hi - 1) >> BYADDR_PAGE_SHIFT; pg++) {
        byaddr_bucket *b = nvn_hm_get(&byaddr_pages, &pg);
        if (!b) continue;
        for (uint32_t i = 0; i < b->n;) {
            copy_prefix *t = b->v[i];
            if (t->ba_lo < lo || t->ba_lo >= hi) { i++; continue; }
            if (t->ba_lo == lo && !same) { same = t; i++; continue; }
            b->v[i] = b->v[--b->n];
            byaddr_retire_locked(t);
            byaddr_over++;
        }
        if (!b->n) {
            nvn_hm_del(&byaddr_pages, &pg);
            free(b->v);
            free(b);
        }
    }
    if (same) {   // recorded again in place: the same handle, the new commands
        cold_ref *rs = (cold_ref *)(same + 1), *rn = (cold_ref *)(pf + 1);
        copy_prefix *old = rs->hot;
        if (rs->blk) {   // (packed: its bytes go)
            if (!--rs->blk->refs) cold_z -= rs->blk->zlen, cold_raw -= rs->blk->raw, cold_blocks--, free(rs->blk);
            rs->blk = NULL, cold_n--;
        }
        if (old) {   // a reader may be on it (a queued replay, or a call copying it right now): freed after the next
            old->magic = 0;   // submission is replayed at the earliest
            uint64_t ns = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED) + 1;
            if (old->used_at < ns) old->used_at = ns;
            zombie_add(old);
            cold_hot--;
        }
        copy_bytes += pf->bytes, copy_bytes -= same->bytes;
        rs->hot = rn->hot, rs->off = 0;
        same->bytes = pf->bytes, same->made_at = nsubmits, same->ba_len = hi - lo;
        same->deferred = COPY_COLD_BIT;   // (what the new body holds is not known yet: the body's own field says)
        cold_hot++;
        free(pf);   // the stub that was never handed out
        handle = (uintptr_t)(same + 1), byaddr_same++;
    } else {
        pf->ba_lo = lo, pf->ba_len = hi - lo, pf->made_at = nsubmits;
        handle = (uintptr_t)copy;
        nvn_hm_put(&copy_live, &handle, pf);
        ncopies++, copy_bytes += pf->bytes, cold_hot++, byaddr_live++, byaddr_new++;
        uint64_t pg = lo >> BYADDR_PAGE_SHIFT;
        byaddr_bucket *b = nvn_hm_get(&byaddr_pages, &pg);
        if (!b) {
            b = calloc(1, sizeof *b);
            if (!b) rt_fatal("nvn: command copy index");
            nvn_hm_put(&byaddr_pages, &pg, b);
        }
        if (b->n == b->cap) {
            b->cap = b->cap ? b->cap * 2 : 4;
            b->v = realloc(b->v, b->cap * sizeof *b->v);
            if (!b->v) rt_fatal("nvn: command copy index");
        }
        b->v[b->n++] = pf;
    }
    if (++copies_made % BYADDR_EXPIRE_EVERY == 0) grave_expire_locked(replayed);
    plat_mutex_unlock(&copy_lock);
    return handle;
}
void nvn_byaddr_stats(uint64_t out[6]) {
    plat_mutex_lock_shared(&copy_lock);
    out[0] = byaddr_recs, out[1] = byaddr_new, out[2] = byaddr_same, out[3] = byaddr_over, out[4] = byaddr_live;
    out[5] = byaddr_on() > 0;
    plat_mutex_unlock_shared(&copy_lock);
}
static void sweep_pass(void) {
    uint64_t t0 = plat_now_ns();
    ncands = 0;
    // the page copy comes from the heap once (64 KiB, matches COPY_PAGE_SHIFT)
    _Static_assert(COPY_PAGE_SHIFT == 16, "the peek copies one 64 KiB unit");
    if (!sweep_peek_buf) sweep_peek_buf = malloc(1u << COPY_PAGE_SHIFT);
    int peek_pass = sweep_peek_buf && sweep_n % SWEEP_PEEK_EVERY == SWEEP_PEEK_EVERY - 1;
    ncold = 0;
    uint64_t cold_now = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), cold_replayed = gfx_replayed_submits();
    // p276: PW_COPY_NEVER_AGE=<submissions> (0 = off): a copy never used that many submissions after it was made goes
    // to the grave as one whose mark went (brought back if used; freed after GRAVE_SUBMITS). Set it above the longest
    // first use measured (mem: copies first used) with margin.
    static int64_t never_age = -1;
    if (never_age < 0) {
        const char *e = cfg_get("PW_COPY_NEVER_AGE");
        never_age = e && *e ? atoll(e) : 0;
        if (never_age < 0) never_age = 0;
        rt_log("nvn: copies never used after %lld submissions go to the grave (PW_COPY_NEVER_AGE, 0 = off)", (long long)never_age);
    }
    int cold = cold_on() > 0;
    for (uint32_t i = 0;;) {
        uint64_t l0 = plat_now_ns();
        plat_mutex_lock_shared(&copy_lock);
        if (i >= copy_pages.cap) { plat_mutex_unlock_shared(&copy_lock); break; }
        for (uint32_t end = i + (peek_pass ? 8 : 64); i < end && i < copy_pages.cap; i++) {   // p264: shorter holds when peeking
            const copy_bucket *bk = copy_pages.vals[i];
            if (!bk) continue;
            uintptr_t page;
            memcpy(&page, copy_pages.keys + (size_t)i * copy_pages.klen, sizeof page);
            for (uint32_t j = 0; cold && j < bk->n && ncold < COLD_CANDS; j++) {   // p265: wherever the page is
                const copy_prefix *pf = (const copy_prefix *)bk->v[j].copy - 1;
                if ((pf->deferred & COPY_COLD_BIT) && !((const cold_ref *)(pf + 1))->hot) continue;
                if (cold_idle(pf, cold_now, cold_replayed)) cold_cands[ncold++] = (uintptr_t)bk->v[j].copy;
            }
            for (uint32_t j = 0; never_age && j < bk->n; j++) {   // p276: never used and old
                const cmd_copy *k = &bk->v[j];
                const copy_prefix *pf = (const copy_prefix *)k->copy - 1;
                if (__atomic_load_n(&pf->used_at, __ATOMIC_RELAXED) || cold_now - pf->made_at < (uint64_t)never_age) continue;
                if (ncands == cap_cands) {
                    size_t cap = cap_cands ? cap_cands * 2 : 4096;
                    sweep_cand *c = realloc(cands, cap * sizeof *c);
                    if (!c) break;
                    cands = c, cap_cands = cap;
                }
                cands[ncands++] = (sweep_cand){k->lo, k->copy, {0, 0}};
                sweep_never++;
            }
            int zero_page = 0;
            const uint8_t *peeked = NULL;
            uint64_t base = (uint64_t)page << COPY_PAGE_SHIFT;
            if (!plat_mem_live(base)) {
                // p264: on a peek pass the page is read through a copy of it (parked, packed or zero, as it is)
                if (peek_pass && plat_mem_peek_unit(base, sweep_peek_buf)) peeked = sweep_peek_buf, sweep_peek_pages++;
                // p263: a 64 KiB page reclaimed as zeros holds no mark any more: its copies are dead (read nothing)
                else if (plat_mem_zero(base)) zero_page = 1, sweep_zero_pages++;
                else { sweep_skipped_pages++; continue; }
            }
            for (uint32_t j = 0; j < bk->n; j++) {
                const cmd_copy *k = &bk->v[j];
                uint64_t mark[2];
                if (!k->marked) continue;
                if (zero_page) mark[0] = mark[1] = 0;
                else if (peeked) {
                    uint64_t off = (uint64_t)k->lo - base;
                    if (off + sizeof mark > (1ull << COPY_PAGE_SHIFT)) { sweep_unreadable++; continue; }
                    memcpy(mark, peeked + off, sizeof mark);
                } else {
                    if (!plat_mem_readable(k->lo, sizeof mark)) { sweep_unreadable++; continue; }
                    memcpy(mark, (const void *)k->lo, sizeof mark);
                }
                if (mark[0] == COPY_MARK && mark[1] == (uint64_t)(uintptr_t)k->copy) continue;
                if (ncands == cap_cands) {
                    size_t cap = cap_cands ? cap_cands * 2 : 4096;
                    sweep_cand *c = realloc(cands, cap * sizeof *c);
                    if (!c) break;   // the rest waits for the next pass
                    cands = c, cap_cands = cap;
                }
                cands[ncands++] = (sweep_cand){k->lo, k->copy, {mark[0], mark[1]}};
                if (peeked) sweep_peek_gone++;
            }
        }
        plat_mutex_unlock_shared(&copy_lock);
        uint64_t held = (plat_now_ns() - l0) / 1000;
        if (held > sweep_lock_us_max) sweep_lock_us_max = held;
    }
    uint64_t released = 0, l0 = plat_now_ns();
    plat_mutex_lock(&copy_lock);
    uint64_t replayed = gfx_replayed_submits();
    if (nzombies) zombie_sweep(replayed);
    grave_expire_locked(replayed);   // (factored out for the by-address copies, p270)
    for (size_t c = 0; c < ncands; c++) {
        uint64_t handle = (uintptr_t)cands[c].copy;
        if (!copy_find(handle)) continue;
        uintptr_t page = cands[c].lo >> COPY_PAGE_SHIFT;
        copy_bucket *b = nvn_hm_get(&copy_pages, &page);
        if (!b) continue;
        for (uint32_t j = 0; j < b->n; j++)
            if (b->v[j].copy == cands[c].copy) {
                grave_ent *g = malloc(sizeof *g);
                if (!g) break;   // stays live; the next pass tries again
                copy_prefix *pf = (copy_prefix *)cands[c].copy - 1;
                *g = (grave_ent){pf, cands[c].lo, __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), {cands[c].seen[0], cands[c].seen[1]}};
                nvn_hm_del(&copy_live, &handle);
                nvn_hm_put(&grave, &handle, g);
                ncopies--, copy_bytes -= pf->bytes, grave_n++, grave_bytes += pf->bytes;
                b->v[j] = b->v[--b->n];
                released++;
                break;
            }
        if (!b->n) {
            nvn_hm_del(&copy_pages, &page);
            free(b->v);
            free(b);
        }
    }
    if (ncold) cold_freeze_locked(cold_cands, ncold, __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), replayed);   // p265
    plat_mutex_unlock(&copy_lock);
    uint64_t held = (plat_now_ns() - l0) / 1000, us = (plat_now_ns() - t0) / 1000;
    if (held > sweep_lock_us_max) sweep_lock_us_max = held;
    sweep_n++, sweep_released += released, sweep_last_us = us;
    if (us > sweep_max_us) sweep_max_us = us;
}
static void sweep_main(void *arg) {
    (void)arg;
    uint64_t last = 0;
    for (;;) {
        plat_sleep_ms(2000);
        uint64_t made = __atomic_load_n(&copies_made, __ATOMIC_RELAXED);
        if (made - last < COPY_SWEEP_EVERY) continue;
        last = made;
        sweep_pass();
    }
}
static int sweep_started;   // copy_lock held when set

// (fase 4) for the heap profile's line: live copies, their bytes, released copies a queued submission still reads, made
// p246: [4..8] live copies by submissions since last use (never used, < 600, < 6.000, < 60.000, older), [9] MiB-bytes of
// those unused for 6.000 or more, [10] distinct 64 KiB control-memory pages that hold live copies; p247: [11] never used
// and made >= 6.000 ago, [12..15] uses after >= 6.000/20.000/60.000/600.000 submissions idle, [16] the longest such gap.
void nvn_copy_stats(uint64_t out[32]) {
    plat_mutex_lock_shared(&copy_lock);
    out[0] = ncopies, out[1] = copy_bytes, out[2] = nzombies, out[3] = copies_made;
    for (int i = 4; i < 32; i++) out[i] = 0;
    uint64_t now = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < copy_live.cap; i++) {
        const copy_prefix *pf = copy_live.vals[i];
        if (!pf) continue;
        uint64_t used = __atomic_load_n(&pf->used_at, __ATOMIC_RELAXED);
        uint64_t age = now - (used ? used : pf->made_at);
        out[!used ? 4 : age < 600 ? 5 : age < 6000 ? 6 : age < 60000 ? 7 : 8]++;
        if (!used && age >= 6000) out[11]++;   // p247: never used and made 6.000 or more submissions ago
        if (age >= 6000) out[9] += pf->bytes;
    }
    out[10] = copy_pages.n;
    for (int i = 0; i < 4; i++) out[12 + i] = __atomic_load_n(&copy_gap_n[i], __ATOMIC_RELAXED);
    out[16] = __atomic_load_n(&copy_gap_max, __ATOMIC_RELAXED);
    out[17] = sweep_n, out[18] = sweep_released, out[19] = sweep_last_us, out[20] = sweep_max_us;   // p248
    out[21] = sweep_lock_us_max, out[22] = sweep_skipped_pages;   // p249
    out[31] = sweep_zero_pages;   // p263
    out[23] = grave_n, out[24] = grave_bytes, out[25] = grave_freed, out[26] = resurrected;   // p252
    cs_lock();   // p259: the store's slabs and the bytes its live cells take
    out[29] = cs_slab_bytes;
    for (int c = 0; c < CS_N; c++) out[30] += cs_cells_live[c] * cs_size[c];
    cs_unlock();
    out[27] = sweep_peek_pages, out[28] = sweep_peek_gone;   // p264 (p256's dedupe count, answered and gone)

    plat_mutex_unlock_shared(&copy_lock);
}
static void copy_add(uintptr_t lo, uintptr_t hi, uint8_t *copy, int marked) {
    copy_prefix *pf = (copy_prefix *)copy - 1;
    uint64_t handle = (uintptr_t)copy;
    uintptr_t page = lo >> COPY_PAGE_SHIFT;
    plat_mutex_lock(&copy_lock);
    pf->made_at = nsubmits;
    copy_bucket *b = nvn_hm_get(&copy_pages, &page);
    if (!b) {
        b = calloc(1, sizeof *b);
        if (!b) rt_fatal("nvn: command copy index");
        nvn_hm_put(&copy_pages, &page, b);
    }
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8;
        b->v = realloc(b->v, b->cap * sizeof *b->v);
        if (!b->v) rt_fatal("nvn: command copy index");
    }
    b->v[b->n++] = (cmd_copy){lo, hi, copy, marked};
    nvn_hm_put(&copy_live, &handle, pf);
    if (pf->deferred & COPY_COLD_BIT) cold_hot++;   // p266: born split, its body apart
    ncopies++;
    copy_bytes += pf->bytes;
    if (marked && !sweep_started) {
        sweep_started = 1;
        if (!plat_thread_new(sweep_main, NULL, "nvn copy sweep")) rt_log("nvn: copy sweep thread did not start");
    }
    if (++copies_made % 20000 == 0)
        NVN_LOG("recording copies: %llu made, %llu live, %.1f MiB, submit %llu", (unsigned long long)copies_made,
                (unsigned long long)ncopies, copy_bytes / 1048576.0, (unsigned long long)nsubmits);
    plat_mutex_unlock(&copy_lock);
}

// One copy out of the live set (copy_lock held exclusively); the caller takes it out of its page's bucket.
static void retire_copy_locked(cmd_copy *k, uint64_t replayed) {
    uint64_t handle = (uintptr_t)k->copy;
    copy_prefix *pf = (copy_prefix *)k->copy - 1;
    nvn_hm_del(&copy_live, &handle);
    ncopies--;
    copy_bytes -= pf->bytes;
    cold_release_locked(pf, replayed);   // p265
    pf->magic = 0;
    if (pf->used_at > replayed) zombie_add(pf);   // a queued submission still reads it
    else copy_mem_free(pf);
}

// Adding control memory again retires every recording copy made in it (the driver's handle lived there).
static void release_copies(uintptr_t lo, uintptr_t hi) {
    if (hi <= lo) return;
    uint64_t replayed = gfx_replayed_submits();
    plat_mutex_lock(&copy_lock);
    if (nzombies) zombie_sweep(replayed);
    for (uintptr_t pg = lo >> COPY_PAGE_SHIFT; pg <= (hi - 1) >> COPY_PAGE_SHIFT; pg++) {
        copy_bucket *b = nvn_hm_get(&copy_pages, &pg);
        if (!b) continue;
        for (uint32_t i = 0; i < b->n;) {
            cmd_copy *k = &b->v[i];
            if (!(k->lo < hi && lo < k->hi)) { i++; continue; }
            retire_copy_locked(k, replayed);
            b->v[i] = b->v[--b->n];
        }
        if (!b->n) {
            nvn_hm_del(&copy_pages, &pg);
            free(b->v);
            free(b);
        }
    }
    plat_mutex_unlock(&copy_lock);
}

// ---------- CommandBuffer: object and memory
// NVNboolean nvnCommandBufferInitialize(NVNcommandBuffer *cmd, NVNdevice *device): the inline fast-path fields are kept
// at ~0 / 0 so NVN 55 inline code never finds room and calls the API (nvn_obj.h cmd_t)
NVN_API(nvnCommandBufferInitialize) {
    cmd_t *o = cmd_of(c);
    memset(o, 0, sizeof *o);
    o->magic = CMD_MAGIC;
    o->dev = arg_p(c, 1);
    o->inline_cur = ~0ull;
    o->inline_end = 0;
    cb_set_disabled(o, CB_NO_COMMAND | CB_NO_CONTROL, 0);
    ret_x(c, 1);
}
// void nvnCommandBufferFinalize(NVNcommandBuffer *cmd): handles outlive their recorder
NVN_API(nvnCommandBufferFinalize) {
    cmd_t *o = cmd_of(c);
    free(o->seg);
    o->seg = o->cur = o->end = NULL;
    o->magic = 0;
    cb_set_disabled(o, CB_NO_COMMAND | CB_NO_CONTROL, 0);
}
// void nvnCommandBufferSetMemoryCallback(NVNcommandBuffer *cmd, PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC callback)
NVN_API(nvnCommandBufferSetMemoryCallback) { cmd_of(c)->cb = arg_p(c, 1); }
// void nvnCommandBufferSetMemoryCallbackData(NVNcommandBuffer *cmd, void *data)
NVN_API(nvnCommandBufferSetMemoryCallbackData) { cmd_of(c)->cb_data = arg_p(c, 1); }
// PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC nvnCommandBufferGetMemoryCallback(const NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferGetMemoryCallback) { ret_x(c, (uintptr_t)cmd_of(c)->cb); }
// void *nvnCommandBufferGetMemoryCallbackData(const NVNcommandBuffer *cmd) (nvn.h declares it void)
NVN_API(nvnCommandBufferGetMemoryCallbackData) { ret_x(c, (uintptr_t)cmd_of(c)->cb_data); }
// void nvnCommandBufferSetCommandMemoryCallbackEnabled / SetControlMemoryCallbackEnabled(NVNcommandBuffer *cmd,
// NVNboolean enabled) (NVN 55, no prototype in nvn.h)
NVN_API(nvnCommandBufferSetCommandMemoryCallbackEnabled) { cb_set_disabled(cmd_of(c), CB_NO_COMMAND, !nvn_arg_bool(c, 1)); }
NVN_API(nvnCommandBufferSetControlMemoryCallbackEnabled) { cb_set_disabled(cmd_of(c), CB_NO_CONTROL, !nvn_arg_bool(c, 1)); }
// void nvnCommandBufferAddCommandMemory(NVNcommandBuffer *cmd, const NVNmemoryPool *pool, ptrdiff_t offset, size_t size):
// accounting only; command memory can be shared by independent recordings with distinct control memory
NVN_API(nvnCommandBufferAddCommandMemory) {
    cmd_t *o = cmd_of(c);
    const pool_t *p = arg_p(c, 1);
    o->cmd_base = (uintptr_t)(p ? p->mem : NULL) + (uintptr_t)arg_x(c, 2);
    o->game_size = arg_x(c, 3);
    cm_add(p ? o->cmd_base : 0, o->game_size);   // p267 probe
    o->cmd_used = 0;
    o->hw_used = 0;
}
// void nvnCommandBufferAddControlMemory(NVNcommandBuffer *cmd, void *memory, size_t size): the SDK encodes handles in
// control memory (sdk+0x444530), so reusing that storage retires the copies recorded there
NVN_API(nvnCommandBufferAddControlMemory) {
    cmd_t *o = cmd_of(c);
    void *m = arg_p(c, 1);
    size_t n = arg_x(c, 2);
    release_copies((uintptr_t)m, (uintptr_t)m + n);
    o->ctl = m;
    o->ctl_size = n;
    o->ctl_used = 0;
}
// size_t nvnCommandBufferGet{Control,Command}Memory{Size,Used,Free}(const NVNcommandBuffer *cmd): usage is bounded by
// the memory the game gave, so the game never sees more used than it provided
static size_t min_size(size_t a, size_t b) { return a < b ? a : b; }
NVN_API(nvnCommandBufferGetControlMemorySize) { ret_x(c, cmd_of(c)->ctl_size); }
NVN_API(nvnCommandBufferGetControlMemoryUsed) { const cmd_t *o = cmd_of(c); ret_x(c, min_size(o->ctl_used, o->ctl_size)); }
NVN_API(nvnCommandBufferGetControlMemoryFree) { const cmd_t *o = cmd_of(c); ret_x(c, o->ctl_size - min_size(o->ctl_used, o->ctl_size)); }
NVN_API(nvnCommandBufferGetCommandMemorySize) { ret_x(c, cmd_of(c)->game_size); }
NVN_API(nvnCommandBufferGetCommandMemoryUsed) { const cmd_t *o = cmd_of(c); ret_x(c, min_size(o->hw_used, o->game_size)); }
NVN_API(nvnCommandBufferGetCommandMemoryFree) { const cmd_t *o = cmd_of(c); ret_x(c, o->game_size - min_size(o->hw_used, o->game_size)); }

// ---------- CommandBuffer: recording
// void nvnCommandBufferBeginRecording(NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferBeginRecording) {
    cmd_t *o = cmd_of(c);
    if (o->recording) rt_log("nvn: BeginRecording on command buffer %p while it records", (void *)o);
    o->recording = 1;
    o->cur = o->seg;   // the previous recording was copied at EndRecording
    o->rec_start = o->cmd_used;
    put_hdr(cmd_alloc(o, 8), OP_BEGIN, 8);
    o->hw_used -= 8;   // BEGIN and END have no hardware equivalent
    o->hw_start = o->hw_used;
    if (!o->game_size) memory_event(c, o, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY, MIN_COMMAND_SIZE);
}
// NVNcommandHandle nvnCommandBufferEndRecording(NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferEndRecording) {
    cmd_t *o = cmd_of(c);
    if (!o->recording || !o->seg) rt_fatal("nvn: EndRecording on command buffer %p, which does not record", (void *)o);
    if (!o->ctl_size) memory_event(c, o, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_CONTROL_MEMORY, MIN_CONTROL_SIZE);
    put_hdr(cmd_alloc(o, 8), OP_END, 8);
    o->hw_used -= 8;
    o->recording = 0;
    uint8_t *copy = flatten_recording(o->seg, (size_t)(o->cur - o->seg));
    if ((size_t)(o->end - o->seg) > (2ull << 20)) {
        free(o->seg);
        o->seg = o->cur = o->end = NULL;
    }
    // Finalizing the recorder does not retire its handle; only reusing the control memory it was recorded in does.
    uintptr_t lo = (uintptr_t)o->ctl + (o->ctl_used < o->ctl_size ? o->ctl_used : 0);
    uintptr_t hi = o->ctl ? lo + 1 : 0;
    int marked = 0;
    if (byaddr_on() > 0) {   // p270: by its place in command memory (no marks, no control-memory index)
        o->ctl_used += CTL_PER_RECORDING;
        ret_x(c, byaddr_put(o, copy));
        return;
    }
    if (o->ctl && o->ctl_used + 16 <= o->ctl_size && copy_sweep_on()) {   // the mark in the descriptor's place (p248)
        const uint64_t mark[2] = {COPY_MARK, (uint64_t)(uintptr_t)copy};
        memcpy((void *)lo, mark, sizeof mark);
        marked = 1;
    }
    o->ctl_used += CTL_PER_RECORDING;
    copy_add(lo, hi, copy, marked);
    cm_record((copy_prefix *)copy - 1, o);   // p267 probe
    ret_x(c, (uintptr_t)copy);
}
// NVNboolean nvnCommandBufferIsRecording(const NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferIsRecording) { ret_x(c, cmd_of(c)->recording != 0); }

// The called recording is copied into the caller at the call position: the game recycles command memory in small steps,
// so a handle may be gone by the time the caller is submitted. Deferred binds stay deferred. A copy is OP_BEGIN, its
// records and OP_END (flatten_recording checked them), so the records go over as one block; usage grows by the same
// bytes as record by record.
static void inline_recording(cmd_t *o, uint64_t handle, const char *what) {
    if (!handle) rt_fatal("nvn: %s with a null handle", what);
    const uint8_t *src = NULL;
    uint64_t bytes = copy_touch(handle, __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), what, &src);
    if (bytes <= 16) return;
    size_t body = (size_t)bytes - 16;
    cmd_reserve(o, body);
    memcpy(o->cur, src + 8, body);
    o->cur += body;
    o->cmd_used += body;
    o->hw_used += body;
    o->last_rec = 0;
}
// void nvnCommandBuffer{Call,Copy}Commands(NVNcommandBuffer *cmd, int n, const NVNcommandHandle *handles)
NVN_API(nvnCommandBufferCallCommands) {
    cmd_t *o = cmd_of(c);
    int n = (int)arg_x(c, 1);
    const uint64_t *h = arg_p(c, 2);
    for (int i = 0; i < n; i++) inline_recording(o, h[i], "CallCommands");
}
NVN_API(nvnCommandBufferCopyCommands) {
    cmd_t *o = cmd_of(c);
    int n = (int)arg_x(c, 1);
    const uint64_t *h = arg_p(c, 2);
    for (int i = 0; i < n; i++) inline_recording(o, h[i], "CopyCommands");
}

// ---------- CommandBuffer: commands with CPU-visible results (performed by the back end in GPU order)
// void nvnCommandBufferSignalEvent(NVNcommandBuffer *cmd, const NVNevent *event, NVNeventSignalMode mode,
// NVNeventSignalLocation location, int flags, uint32_t value)
NVN_API(nvnCommandBufferSignalEvent) {
    const ev_t *e = arg_p(c, 1);
    *REC(cmd_of(c), OP_SIGNAL_EVENT, p_signal_event) = (p_signal_event){e->val, (uint32_t)arg_x(c, 2), (uint32_t)arg_x(c, 5)};
}
// void nvnCommandBufferResetCounter(NVNcommandBuffer *cmd, NVNcounterType type)
NVN_API(nvnCommandBufferResetCounter) { REC(cmd_of(c), OP_RESET_COUNTER, p_reset_counter)->type = (uint32_t)arg_x(c, 1); }
// void nvnCommandBufferReportCounter(NVNcommandBuffer *cmd, NVNcounterType type, NVNbufferAddress address)
NVN_API(nvnCommandBufferReportCounter) {
    *REC(cmd_of(c), OP_REPORT_COUNTER, p_report_counter) = (p_report_counter){(uint32_t)arg_x(c, 1), arg_x(c, 2)};
}
// void nvnCommandBufferCopyBufferToBuffer(NVNcommandBuffer *cmd, NVNbufferAddress src, NVNbufferAddress dst,
// size_t size, int flags)
NVN_API(nvnCommandBufferCopyBufferToBuffer) {
    *REC(cmd_of(c), OP_COPY_B2B, p_copy_b2b) = (p_copy_b2b){arg_x(c, 1), arg_x(c, 2), arg_x(c, 3)};
}
// void nvnCommandBufferUpdateUniformBuffer(NVNcommandBuffer *cmd, NVNbufferAddress buffer, size_t buffer_size,
// ptrdiff_t offset, size_t size, const void *data): the data is copied at record time (the caller may change it
// afterwards) and written into the buffer at replay
NVN_API(nvnCommandBufferUpdateUniformBuffer) {
    uint64_t dst = arg_x(c, 1) + arg_x(c, 3), n = arg_x(c, 4);
    const void *data = arg_p(c, 5);
    if (n > (16u << 20)) rt_fatal("nvn: UpdateUniformBuffer of %#llx bytes", (unsigned long long)n);
    p_update_ub *r = cmd_rec(cmd_of(c), OP_UPDATE_UB, offsetof(p_update_ub, data) + n);
    r->dst = dst;
    r->size = n;
    memcpy(r->data, data, n);
}

// void nvnCommandBufferPush{Graphics,Compute}Constants[Deferred](NVNcommandBuffer *cmd, int stage, ptrdiff_t offset,
// size_t size, const void *data): the driver writes the data into its own constant bank, which GLSLC-compiled shaders
// read as c24 (5 of the 11 565 programs of 1.8.0; they read zeros before this op). Stage and size are clamped as the
// driver clamps them (sdk+0x5d34b0: stage & 7, size to 256 bytes). The data is copied at record time, for the
// Deferred forms too; MKW only calls the plain graphics form (stage 0 offset 0 size 16, title and race runs of
// 15/11/2026), so a Deferred caller changing the data after the call would need a submit-time read like the
// deferred binds above.
// Compute's constants are kept as stage 5 (NVN_STAGE_CS, vk_draw_internal.h) whatever stage the game passes: MKW's
// photo mode pushes them with stage 0 (ph8, 16/11/2026: "PushComputeConstants stage 0 offset 0 size 32"), which as
// the vertex stage reached no compute program. The replay puts them in the dispatch's c0 (vk_exec_bind.c c0_info).
// A graphics push reaches every graphics stage in the replay (vk_exec_ops.c OP_PUSH_CONST): MKW's SMAA passes push with
// stage 0 and read the bank in their fragment shaders too.
#define PUSH_STAGE_CS 5
static void push_const(Cpu *c, int compute) {
    uint64_t off = arg_x(c, 2), n = arg_x(c, 3);
    if (off >= NVN_C24_BYTES) return;
    if (n > NVN_C24_BYTES - off) n = NVN_C24_BYTES - off;
    p_push_const *r = cmd_rec(cmd_of(c), OP_PUSH_CONST, offsetof(p_push_const, data) + n);
    r->stage = compute ? PUSH_STAGE_CS : (int32_t)(arg_x(c, 1) & 7);
    r->offset = (int32_t)off;
    r->size = (int32_t)n;
    r->pad_ = 0;
    memcpy(r->data, arg_p(c, 4), n);
}
NVN_API(nvnCommandBufferPushGraphicsConstants) { push_const(c, 0); }
NVN_API(nvnCommandBufferPushGraphicsConstantsDeferred) { push_const(c, 0); }
NVN_API(nvnCommandBufferPushComputeConstants) { push_const(c, 1); }
NVN_API(nvnCommandBufferPushComputeConstantsDeferred) { push_const(c, 1); }

// ---------- submit
// What the console reads at the submit call is read here, on the game thread: every handle must be a live recording,
// and deferred binds take the handles the game's arrays hold now (the game fills its tables for the next frame as soon
// as the submit returns). The result is written into the recording copy. Indirect draws without a count take a copy of
// their arguments too (p_draw_idx_ind.snap): the console's GPU reads them right after the submit, the replay later.
static uint64_t def_reads, def_changed, n_clones;
// What the submission being prepared holds (game thread, under the front end's submit lock): samples-passed counter
// reports, other reports and event signals, for PW_SUBMIT_CATCHUP=report and its census (nvn_api_core.c).
uint32_t nvn_sub_sp_reports, nvn_sub_reports, nvn_sub_events, nvn_sub_waits;

// PW_REPORT_AT_SUBMIT (default 1; "ab"): counter reports other than samples passed (timestamps) are written
// at the submit, on the game thread, and not again at the fence. Ours went in at the fence with the host time, about a
// frame late and with every report of a submission at nearly the same time; a game that times the GPU with them reads
// old or equal ones (hypothesis for the dark trees, 06/11/2026: the CPU picks another instance set for one frame).
// ts1: two thirds fewer dark trees (17 in the first 1,000 race frames, 43-58 without). =2 (a measurement): the reports
// of a burst 1 us apart, a GPU never over budget: 57 (ts2), so the game decides what it draws from these values.
// 0: written at the fence with the host time, as before.
int nvn_report_at_submit(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("PW_REPORT_AT_SUBMIT");
        on = e && !strcmp(e, "2") ? 2 : rt_knob("REPORT_AT_SUBMIT", "1");
        rt_log("nvn: timestamp reports written %s (PW_REPORT_AT_SUBMIT=%d)", on ? "at the submit" : "at the fence", on);
    }
    return on;
}
volatile uint32_t *nvn_sub_event_val[64];   // the first 64 events the submission signals

// PW_EARLY_READ (core/memory/memory_early.c): what this submit's GPU work writes in CPU-visible memory, listed by the walk
// below and watched from the submit (nvnQueueSubmitCommands) with its fence. Under the submit lock.
NvnEarlyDst nvn_sub_dst[NVN_EARLY_MAX];
int nvn_sub_ndst;
static int early_watch;

static void early_note(uint64_t a, uint64_t n, int kind) {
    if (!a || !n || nvn_sub_ndst == NVN_EARLY_MAX || nvn_gpu_only(a)) return;
    nvn_sub_dst[nvn_sub_ndst++] = (NvnEarlyDst){a, n, kind};
}

static void early_op(uint32_t op, const uint8_t *a) {
    switch (op) {
    case OP_REPORT_COUNTER: {
        const p_report_counter *r = (const p_report_counter *)a;
        if (r->type == NVN_COUNTER_TYPE_SAMPLES_PASSED || !nvn_report_at_submit()) early_note(r->addr, 16, 0);
        break;
    }
    case OP_COPY_B2B: early_note(((const p_copy_b2b *)a)->dst, ((const p_copy_b2b *)a)->size, 1); break;
    case OP_COPY_T2B: {   // src holds the destination buffer; 16 bytes a texel at most
        const p_copy_b2t *t = (const p_copy_b2t *)a;
        uint64_t n = (uint64_t)t->r.width * (uint64_t)t->r.height * (uint64_t)(t->r.depth > 0 ? t->r.depth : 1) * 16;
        early_note(t->src, n < (4u << 20) ? n : (4u << 20), 2);
        break;
    }
    case OP_CLEAR_BUF: early_note(((const p_clear_buf *)a)->addr, ((const p_clear_buf *)a)->size, 3); break;
    case OP_BIND_SSBO: {   // the shader may only read it: told apart by what the game touches
        const p_bind_buf *b = (const p_bind_buf *)a;
        early_note(b->addr, b->size < (64u << 10) ? b->size : (64u << 10), 4);
        break;
    }
    case OP_UPDATE_UB: early_note(((const p_update_ub *)a)->dst, ((const p_update_ub *)a)->size, 5); break;
    default: break;
    }
}

static int resolve_deferred(const uint8_t *p, int depth) {   // returns the deferred binds and snapped draws
    int nd = 0;
    for (;;) {
        op_hdr h;
        memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_)
            rt_fatal("nvn: corrupt recording at %p while resolving deferred binds (op %u size %u)", (const void *)p,
                     h.op, h.size);
        if (h.op == OP_END) return nd;
        if (early_watch) early_op(h.op, p + 8);
        if (h.op == OP_JUMP) {
            memcpy(&p, p + 8, 8);
            continue;
        }
        if (h.op == OP_CALL) {
            uint64_t t;
            memcpy(&t, p + 8, 8);
            if (depth >= 16) rt_fatal("nvn: deferred bind resolution: call depth over 16");
            nd += resolve_deferred((const uint8_t *)(uintptr_t)t, depth + 1);
        } else if (h.op == OP_REPORT_COUNTER) {
            const p_report_counter *r = (const p_report_counter *)(uintptr_t)(p + 8);
            if (r->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) nvn_sub_sp_reports++;
            else {
                nvn_sub_reports++;
                if (nvn_report_at_submit() && !nvn_gpu_only(r->addr)) {   // {counter 0, timestamp}
                    // =2: 1 us after the previous report, back to the real time after 8 ms without one (a new frame)
                    static uint64_t fast, last;   // game thread, the front end's submit lock
                    uint64_t now = rt_ticks();   // the game's clock (GetSystemTick, turbo included)
                    fast = last && now - last < 8000000 / RT_TICK_NS ? fast + 1000 / RT_TICK_NS : now;
                    last = now;
                    uint64_t rec[2] = {0, nvn_report_at_submit() == 2 ? fast : now};
                    memcpy((void *)(uintptr_t)r->addr, rec, sizeof rec);
                    nvn_guest_written(r->addr, sizeof rec);
                }
            }
        } else if (h.op == OP_SIGNAL_EVENT) {
            if (nvn_sub_events < 64) nvn_sub_event_val[nvn_sub_events] = ((const p_signal_event *)(uintptr_t)(p + 8))->val;
            nvn_sub_events++;
        } else if (h.op == OP_WAIT_EVENT) {
            nvn_sub_waits++;
        } else if (h.op == OP_DRAW_IDX_IND) {   // the arguments, read when the console's GPU would
            p_draw_idx_ind *d = (p_draw_idx_ind *)(uintptr_t)(p + 8);
            if (!d->count && d->ind && !(d->ind & 3) && !nvn_gpu_only(d->ind)) {
                nd++;
                memcpy(d->snap, (const void *)(uintptr_t)d->ind, d->itype >= 0 ? 20 : 16);
                d->snapped = 1;
            }
        } else if (h.op == OP_BIND_TEX || h.op == OP_BIND_IMG || h.op == OP_BIND_SAMP) {
            p_bind_handles *b = (p_bind_handles *)(uintptr_t)(p + 8);
            if (b->src && b->n > 0 && b->n <= 32) {
                nd++;
                uint64_t cur[32];
                memcpy(cur, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n);
                __atomic_fetch_add(&def_reads, 1, __ATOMIC_RELAXED);
                if (memcmp(cur, b->h, 8 * (size_t)b->n)) {
                    if (__atomic_fetch_add(&def_changed, 1, __ATOMIC_RELAXED) < 6)
                        NVN_LOG("deferred bind read new handles at submit: stage %d slot %d, %#llx at record -> %#llx",
                                b->stage, b->first, (unsigned long long)b->h[0], (unsigned long long)cur[0]);
                    memcpy(b->h, cur, 8 * (size_t)b->n);
                }
            }
        }
        p += h.size;
    }
}

static void pin_sweep(uint64_t replayed) {
    // Step 1: find earliest created_at among retired pins already past replayed (shared lock only).
    uint64_t min_created = UINT64_MAX;
    plat_mutex_lock_shared(&pin_lock);
    for (uint32_t i = 0; i < n_pin_retired; i++) {
        pin_t *p = pin_retired[i];
        if (replayed >= p->retired_at + 128u && p->created_at < min_created) min_created = p->created_at;
    }
    plat_mutex_unlock_shared(&pin_lock);
    if (min_created == UINT64_MAX) return;

    // Step 2: snapshot DISTINCT live recording made_at timestamps inside [min_created, replayed] under copy_lock
    // (shared). Static boot recordings (< min_created) and brand-new recordings (> replayed) cannot overlap any ready
    // pin's [created_at, retired_at + 128]. If >512 distinct timestamps exist, track max_ovf so any pin with
    // created_at > max_ovf is still freed cleanly.
    uint64_t live_made[512];
    int nlive = 0, overflow = 0;
    uint64_t max_ovf = 0;
    plat_mutex_lock_shared(&copy_lock);
    for (uint32_t i = 0; i < copy_live.cap; i++) {
        copy_prefix *pf = copy_live.vals ? (copy_prefix *)copy_live.vals[i] : NULL;
        if (!pf) continue;
        uint64_t m = pf->made_at;
        if (m < min_created || m > replayed) continue;
        int seen = 0;
        for (int j = 0; j < nlive; j++) {
            if (live_made[j] == m) { seen = 1; break; }
        }
        if (seen) continue;
        if (nlive < 512) live_made[nlive++] = m;
        else { overflow = 1; if (m > max_ovf) max_ovf = m; }
    }
    plat_mutex_unlock_shared(&copy_lock);

    // Step 3: sweep ready retired pins under pin_lock (exclusive) and free outside all locks.
    pin_t *to_free[4096];
    int nfree = 0;
    plat_mutex_lock(&pin_lock);
    for (uint32_t i = 0; i < n_pin_retired && nfree < 4096;) {
        pin_t *p = pin_retired[i];
        uint64_t safe_hi = p->retired_at + 128u;
        int ready = replayed >= safe_hi;
        if (ready && overflow && p->created_at <= max_ovf) ready = 0;
        if (ready) {
            for (int j = 0; j < nlive; j++) {
                if (live_made[j] >= p->created_at && live_made[j] <= safe_hi) { ready = 0; break; }
            }
        }
        if (ready) {
            to_free[nfree++] = p;
            pin_retired[i] = pin_retired[--n_pin_retired];
            n_pins_freed++;
        } else {
            i++;
        }
    }
    plat_mutex_unlock(&pin_lock);
    for (int k = 0; k < nfree; k++) free(to_free[k]);
}

void nvn_submit_prepare(const uint64_t *handles, int n) {
    nvn_sub_sp_reports = nvn_sub_reports = nvn_sub_events = nvn_sub_waits = 0;
    nvn_sub_ndst = 0, early_watch = mem_early_on();
    uint64_t now = __atomic_add_fetch(&nsubmits, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++) copy_touch(handles[i], now, "QueueSubmitCommands", NULL);
    for (int i = 0; i < n; i++) resolve_deferred((const uint8_t *)(uintptr_t)handles[i], 0);
    if ((now & 63u) == 0 && __atomic_load_n(&n_pin_retired, __ATOMIC_RELAXED)) pin_sweep(now);
}

// Asynchronous replay. A copy a queued submission still reads keeps that submission's deferred binds: when it holds
// deferred binds (or is not known to hold none), this submission gets a clone, resolved here and freed after its replay.
void nvn_submit_prepare_async(const uint64_t *handles, uint64_t *out, int n) {
    nvn_sub_sp_reports = nvn_sub_reports = nvn_sub_events = nvn_sub_waits = 0;
    nvn_sub_ndst = 0, early_watch = mem_early_on();
    uint64_t now = __atomic_add_fetch(&nsubmits, 1, __ATOMIC_RELAXED);
    uint64_t replayed = gfx_replayed_submits();
    plat_mutex_lock(&copy_lock);
    if (nzombies) zombie_sweep(replayed);
    for (int i = 0; i < n; i++) {
        copy_prefix *pf = copy_find(handles[i]);
        if (!pf) pf = grave_resurrect_locked(handles[i], now, "QueueSubmitCommands");
        if (!pf) {
            plat_mutex_unlock(&copy_lock);
            rt_fatal("nvn: QueueSubmitCommands: command handle %#llx is not a live recording (released or never recorded)",
                     (unsigned long long)handles[i]);
        }
        out[i] = handles[i];
        first_use_note(pf, now);   // p276
        cm_use(pf, now);   // p267 probe
        if (pf->deferred & COPY_COLD_BIT) {   // p265: the replay reads the thawed body; the handle's block is a stub
            pf->used_at = now;
            pf = copy_body_locked(pf);
            out[i] = (uintptr_t)(pf + 1);
        }
        if (pf->used_at > replayed && pf->used_at != now && pf->deferred != 1) {
            size_t sz = sizeof *pf + pf->bytes;
            copy_prefix *cl = copy_mem_alloc(sz);
            if (!cl) rt_fatal("nvn: out of memory (recording clone, %zu bytes)", sz);
            memcpy(cl, pf, sz);
            cl->magic = 0;   // not a live handle: the game never sees it
            cl->used_at = now;
            zombie_add(cl);
            out[i] = (uintptr_t)(cl + 1);
            __atomic_fetch_add(&n_clones, 1, __ATOMIC_RELAXED);
        } else {
            pf->used_at = now;
        }
    }
    plat_mutex_unlock(&copy_lock);
    for (int i = 0; i < n; i++) {
        int nd = resolve_deferred((const uint8_t *)(uintptr_t)out[i], 0);
        copy_prefix *op = (copy_prefix *)(uintptr_t)out[i] - 1;
        if (out[i] == handles[i] || op->magic == COPY_HOT_MAGIC) op->deferred = nd ? 2 : 1;
    }
    if ((now & 63u) == 0 && __atomic_load_n(&n_pin_retired, __ATOMIC_RELAXED)) pin_sweep(replayed);
    if (now % 7200 == 0) {
        plat_mutex_lock_shared(&copy_lock);
        uint32_t clive = copy_live.n;
        plat_mutex_unlock_shared(&copy_lock);
        plat_mutex_lock_shared(&pin_lock);
        uint32_t plive = pins.n, pcap = pins.cap, pret = n_pin_retired, pshared = pin_dedup.n;
        uint64_t preused = n_pin_reused;
        uint64_t pfreed = n_pins_freed;
        plat_mutex_unlock_shared(&pin_lock);
        rt_log("nvn: asynchronous replay at submit %llu: %llu recording clones so far, %u copies waiting (clive %u); "
               "pins %u live (cap %u), %u retired waiting, %llu freed; shared %u, reused %llu (S1)",
               (unsigned long long)now, (unsigned long long)__atomic_load_n(&n_clones, __ATOMIC_RELAXED), nzombies,
               clive, plive, pcap, pret, (unsigned long long)pfreed, pshared, (unsigned long long)preused);
    }
}

uint64_t nvn_submit_count(void) { return __atomic_load_n(&nsubmits, __ATOMIC_RELAXED); }

// A recording made of ops [ops, ops + n) (no OP_BEGIN or OP_END among them) for the replay alone (nvn_qorder.c's
// streams): freed once the replay reached the newest submission, as the clones are.
uint64_t nvn_stream_handle(const uint8_t *ops, size_t n) {
    // p262: from the copy store, like every copy the zombie list frees: p259 and p261 closed (heap corrupted, then a
    // garbage read or mspace_free) because these blocks came from malloc and went back as store cells of their size
    // class, which are larger than the block.
    copy_prefix *pf = copy_mem_alloc(sizeof *pf + n + 16);
    if (!pf) {
        cmd_relieve(sizeof *pf + n + 16, "qorder_handle");
        pf = copy_mem_alloc(sizeof *pf + n + 16);
    }
    if (!pf) rt_fatal("nvn: out of memory (queue order stream, %zu bytes)", n);
    uint8_t *p = (uint8_t *)(pf + 1);
    put_hdr(p, OP_BEGIN, 8);
    memcpy(p + 8, ops, n);
    put_hdr(p + 8 + n, OP_END, 8);
    plat_mutex_lock(&copy_lock);
    *pf = (copy_prefix){0, n + 16, nsubmits, nsubmits, 1};
    zombie_add(pf);
    plat_mutex_unlock(&copy_lock);
    return (uintptr_t)p;
}

const char *nvn_op_name(uint32_t op) {
    static const char *const names[] = {
        "END", "JUMP", "BEGIN", "CALL", "SIGNAL_EVENT", "REPORT_COUNTER", "COPY_B2B", "UPDATE_UB", "SET_RT",
        "CLEAR_COLOR", "CLEAR_DS", "VIEWPORTS", "SCISSOR", "DEPTH_RANGE", "BIND_PROGRAM", "BIND_STATE", "BIND_VATTR",
        "BIND_VSTREAM", "BIND_VBUF", "BIND_UBO", "BIND_SSBO", "BIND_TEX", "BIND_SAMP", "STENCIL", "POLY_OFFSET", "DRAW",
        "DRAW_IDX", "DISPATCH", "BARRIER", "SET_TEX_POOL", "SET_SAMP_POOL", "COPY_B2T", "COPY_STRIDE", "BLEND_COLOR",
        "COPY_T2B", "BIND_IMG", "COPY_T2T", "RESET_COUNTER", "CLEAR_TEX", "DEPTH_CLAMP", "RENDER_ENABLE",
        "RASTER_DISCARD", "RENDER_COND", "PRIM_RESTART", "DRAW_IDX_IND", "DISPATCH_IND", "CLEAR_BUF", "DRAW_MESH", "ALPHA_REF",
        "WAIT_EVENT", "QUEUE", "PUSH_CONST",
    };
    _Static_assert(sizeof names / sizeof *names == OP_COUNT_, "one name per op");
    return op < OP_COUNT_ ? names[op] : "?";
}
