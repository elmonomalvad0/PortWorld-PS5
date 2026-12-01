// PW_FLIGHT=1 flight recorder: a ring of the last PW_FLIGHT_FRAMES (600) presents, one record each (interval,
// render-thread blocked time per perf kind, event counts) and a 320x180 thumbnail each (gfx_present.c, blitted on the
// GPU by the present thread). A dump goes to <dir>/<YYYYMMDD-HHMMSS>-f<frame>/: frames.tsv and f<frame>.png per
// thumbnail, written by a background thread. Triggers: F8 while the game window has focus, a frame interval over
// PW_FLIGHT_SPIKE_MS (100; 0 off; at most one dump per 10 s), and PW_FLIGHT_AT=<frame>[,<frame>...]. A dump holds
// the frames up to FLIGHT_POST presents after the trigger, so the aftermath is in it too. tools/flight_view.py reads it.
//
// Records come from perf_present (prof_win.c) on the render thread; the counts are differences of the PW_TRACE=perf
// running totals and of vk_exec_frame. Off, the only cost is the flight_on branch in perf_present and vk_backend.c.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "gfx.h"
#include "host.h"
#include "input.h"
#include "vk.h"
#include "vk_exec.h"
#include "platform/platform.h"

#define FLIGHT_POST 30                 // presents recorded after the trigger before the dump starts
#define FLIGHT_SPIKE_GAP_NS 10000000000ull

// Record columns after frame, time and interval: blocked time per PERF_* kind (us), then the counts.
enum { C_SUBMITS, C_PASSES, C_DRAWS, C_DRAWS_SEEN, C_CLEARS, C_COPIES, C_DISPATCHES, C_SHADERS, C_PERF0, C_N = C_PERF0 + PERF_CNT_N };
static const char *const blocked_names[PERF_N] = {"pace_ms", "fence_ms", "drain_ms", "pipe_ms", "tex_ms", "astc_ms"};
static const char *const count_names[C_N] = {
    "submits", "passes", "draws", "draws_seen", "clears", "copies", "dispatches", "shaders_loaded",
    // PERF_CNT_* order (host.h)
    "pipe_bg_used", "draws_skip_pipe", "tex_up", "tex_reup", "pipe_waited", "oneshot_waited",
    "pipe_built", "tex_new", "tex_alias", "wb_done", "wb_skip"};
_Static_assert(PERF_CNT_N == 11, "count_names follows the PERF_CNT_* list");

typedef struct {
    uint64_t frame, t_ns;
    uint32_t interval_us, blocked_us[PERF_N], n[C_N];
} Rec;

typedef struct {
    int n;                      // records, oldest first
    uint64_t trig_frame, trig_interval_us;
    const char *why;
    char dir[PLAT_PATH_MAX];
    Rec r[];
} DumpJob;

int flight_on;
static int ring_n, thumbs_on;
static Rec *ring;
static uint64_t recorded;          // records written so far
static uint64_t spike_ns, t0_ns;
static uint64_t dump_at, trig_frame, trig_interval_us, last_spike_ns;
static const char *trig_why;
static uint64_t at_frames[16];
static int n_at;
static int ctl_req;                // flight_request: dump at the next present
static char base_dir[PLAT_PATH_MAX];
static uint64_t prev_cnt[PERF_CNT_N], prev_shaders;
static VkExecFrame prev_exec;
static volatile uint64_t cost_ns, cost_max_ns;   // render-thread time in flight_frame, for the dump log line

static unsigned env_u(const char *name, unsigned def) {
    const char *e = cfg_get(name);
    return e && *e ? (unsigned)strtoul(e, NULL, 10) : def;
}

static void flicker_start(void);   // PW_FLIGHT_FLICKER, below

void flight_init(void) {
    if (strcmp(cfg_value("PW_FLIGHT"), "1")) return;
    ring_n = (int)env_u("PW_FLIGHT_FRAMES", 600);
    if (ring_n < 64) ring_n = 64;
    if (ring_n > 7200) ring_n = 7200;
    if (!(ring = calloc((size_t)ring_n, sizeof *ring))) { rt_log("flight: no memory for %d records, off", ring_n); return; }
    spike_ns = (uint64_t)cfg_int("PW_FLIGHT_SPIKE_MS") * 1000000ull;
    for (const char *p = cfg_get("PW_FLIGHT_AT"); p && *p && n_at < 16;) {
        char *end;
        unsigned long long f = strtoull(p, &end, 10);
        if (end == p) break;
        at_frames[n_at++] = f;
        p = *end == ',' ? end + 1 : end;
    }
    const char *d = cfg_get("PW_FLIGHT_DIR");
    char tmp[PLAT_PATH_MAX];
    if (d && *d) snprintf(tmp, sizeof tmp, "%s", d);
    else {   // <exe dir>/../flight: build/flight for build/v121*/mkw
        char *slash = plat_exe_path(tmp, sizeof tmp) ? plat_last_sep(tmp) : NULL;
        if (slash) snprintf(slash, sizeof tmp - (size_t)(slash - tmp), "/../flight");
        else snprintf(tmp, sizeof tmp, "flight");
    }
    if (!plat_full_path(tmp, base_dir, sizeof base_dir)) snprintf(base_dir, sizeof base_dir, "%s", tmp);
    thumbs_on = env_u("PW_FLIGHT_THUMBS", 1) != 0;
    if (thumbs_on) vk_thumbs_enable(ring_n);
    flight_on = 1;
    rt_log("flight: on: last %d frames, %s; dump on F8, on a frame over %llu ms (one per 10 s)%s, to %s", ring_n,
           thumbs_on ? "thumbnails 320x180" : "no thumbnails", (unsigned long long)(spike_ns / 1000000),
           spike_ns ? "" : " (spike trigger off)", base_dir);
    if (thumbs_on)
        rt_log("flight: memory: records %llu KB, thumbnail ring %llu MB (host-visible)",
               (unsigned long long)((size_t)ring_n * sizeof *ring >> 10),
               (unsigned long long)((uint64_t)ring_n * FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4 >> 20));
    flicker_start();
}

// ---------------------------------------------------------------- PNG (RGB, Paeth rows, fixed-Huffman deflate)
typedef struct { uint8_t *p; size_t n; uint64_t bits; int nb; } Bits;

static void put(Bits *b, uint32_t v, int n) {
    b->bits |= (uint64_t)v << b->nb;
    b->nb += n;
    while (b->nb >= 8) b->p[b->n++] = (uint8_t)b->bits, b->bits >>= 8, b->nb -= 8;
}

static uint32_t rev(uint32_t v, int n) {
    uint32_t r = 0;
    while (n--) r = r << 1 | (v & 1), v >>= 1;
    return r;
}

static void put_sym(Bits *b, int v) {   // RFC 1951 3.2.6 fixed literal/length code
    if (v < 144) put(b, rev(0x30u + (uint32_t)v, 8), 8);
    else if (v < 256) put(b, rev(0x190u + (uint32_t)v - 144, 9), 9);
    else if (v < 280) put(b, rev((uint32_t)v - 256, 7), 7);
    else put(b, rev(0xC0u + (uint32_t)v - 280, 8), 8);
}

static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
                                   131, 163, 195, 227, 258};
static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025,
                                   1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

#define HBITS 15
// zlib stream of src: one fixed-Huffman block, greedy matches through a hash of the last position of each 3-byte key.
static size_t deflate_fixed(const uint8_t *src, size_t n, uint8_t *out, int32_t *head) {
    Bits b = {out, 0, 0, 0};
    b.p[b.n++] = 0x78, b.p[b.n++] = 0x01;
    put(&b, 1, 1), put(&b, 1, 2);
    for (int i = 0; i < 1 << HBITS; i++) head[i] = -1;
    size_t i = 0;
    while (i < n) {
        size_t len = 0, dist = 0;
        if (i + 3 <= n) {
            uint32_t h = ((uint32_t)src[i] << 16 | (uint32_t)src[i + 1] << 8 | src[i + 2]) * 2654435761u >> (32 - HBITS);
            int32_t c = head[h];
            head[h] = (int32_t)i;
            if (c >= 0 && i - (size_t)c <= 32768) {
                size_t m = 0, lim = n - i < 258 ? n - i : 258;
                while (m < lim && src[(size_t)c + m] == src[i + m]) m++;
                if (m >= 3) len = m, dist = i - (size_t)c;
            }
        }
        if (!len) {
            put_sym(&b, src[i++]);
            continue;
        }
        int k = 28;
        while (lbase[k] > len) k--;
        put_sym(&b, 257 + k);
        if (lext[k]) put(&b, (uint32_t)(len - lbase[k]), lext[k]);
        int j = 29;
        while (dbase[j] > dist) j--;
        put(&b, rev((uint32_t)j, 5), 5);
        if (dext[j]) put(&b, (uint32_t)(dist - dbase[j]), dext[j]);
        for (size_t s = i + 1; s < i + len && s + 3 <= n; s++)
            head[((uint32_t)src[s] << 16 | (uint32_t)src[s + 1] << 8 | src[s + 2]) * 2654435761u >> (32 - HBITS)] = (int32_t)s;
        i += len;
    }
    put_sym(&b, 256);
    if (b.nb) put(&b, 0, 8 - b.nb);
    uint32_t a = 1, s2 = 0;
    for (size_t k = 0; k < n; k++) a = (a + src[k]) % 65521, s2 = (s2 + a) % 65521;
    uint32_t ad = s2 << 16 | a;
    b.p[b.n++] = (uint8_t)(ad >> 24), b.p[b.n++] = (uint8_t)(ad >> 16), b.p[b.n++] = (uint8_t)(ad >> 8), b.p[b.n++] = (uint8_t)ad;
    return b.n;
}

static uint32_t crc_table[256];

static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}

static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t h[8] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    memcpy(h + 4, type, 4);
    uint32_t c = crc(crc(~0u, h + 4, 4), data, n) ^ ~0u;
    uint8_t t[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
    fwrite(h, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    fwrite(t, 1, 4, f);
}

static uint8_t paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

typedef struct { uint8_t *raw, *z; int32_t *head; } PngBufs;

static int write_png(const char *path, const uint8_t *rgba, PngBufs *pb) {
    const uint32_t w = FLIGHT_THUMB_W, h = FLIGHT_THUMB_H, row = 1 + 3 * w;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *o = pb->raw + (size_t)y * row;
        o[0] = 4;   // Paeth
        for (uint32_t x = 0; x < w; x++)
            for (int c = 0; c < 3; c++) {
                int v = rgba[4 * ((size_t)y * w + x) + (size_t)c];
                int a = x ? rgba[4 * ((size_t)y * w + x - 1) + (size_t)c] : 0;
                int up = y ? rgba[4 * ((size_t)(y - 1) * w + x) + (size_t)c] : 0;
                int ul = x && y ? rgba[4 * ((size_t)(y - 1) * w + x - 1) + (size_t)c] : 0;
                o[1 + 3 * x + (uint32_t)c] = (uint8_t)(v - paeth(a, up, ul));
            }
    }
    size_t zn = deflate_fixed(pb->raw, (size_t)row * h, pb->z, pb->head);
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    uint8_t ihdr[13] = {0, 0, (uint8_t)(w >> 8), (uint8_t)w, 0, 0, (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
    fwrite(sig, 1, 8, f);
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", pb->z, (uint32_t)zn);
    chunk(f, "IEND", NULL, 0);
    return fclose(f) == 0;
}

// ---------------------------------------------------------------- dump thread
static void dump_main(void *arg) {
    DumpJob *j = arg;
    uint64_t t_start = plat_now_ms();
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    plat_file_mkdir_p(j->dir);
    if (!plat_dir_exists(j->dir)) {
        rt_log("flight: cannot create %s", j->dir);
        free(j);
        return;
    }
    uint8_t *have = calloc((size_t)j->n, 1);
    int n_thumbs = 0;
    if (thumbs_on && have) {
        if (!crc_table[1])
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = i;
                for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                crc_table[i] = c;
            }
        size_t raw_n = (size_t)(1 + 3 * FLIGHT_THUMB_W) * FLIGHT_THUMB_H;
        PngBufs pb = {malloc(raw_n), malloc(raw_n * 9 / 8 + 64), malloc(sizeof(int32_t) << HBITS)};
        uint8_t *px = malloc((size_t)FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4);
        // (Port World, 22/11/2026) The frames around the trigger first, copied out at once: on the PS5 each PNG takes
        // ~20 ms to the USB disk, and writing 600 oldest first let the presents overwrite the trigger's slots before
        // they were reached (p177: no thumbnails at f4934, f6131, f33256). Up to FL_NEAR frames each side, in memory.
        enum { FL_NEAR = 12 };
        size_t tb = (size_t)FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4;
        uint8_t *near = malloc(tb * (2 * FL_NEAR + 1));
        int near_i[2 * FL_NEAR + 1], n_near = 0;
        for (int i = 0; near && i < j->n && n_near < 2 * FL_NEAR + 1; i++) {
            uint64_t fr = j->r[i].frame;
            if (fr + FL_NEAR < j->trig_frame || fr > j->trig_frame + FL_NEAR) continue;
            if (vk_thumbs_read(fr, near + tb * (size_t)n_near)) near_i[n_near++] = i;
        }
        for (int k = 0; k < n_near && pb.raw && pb.z && pb.head; k++) {
            char path[PLAT_PATH_MAX + 32];
            snprintf(path, sizeof path, "%s/f%06llu.png", j->dir, (unsigned long long)j->r[near_i[k]].frame);
            if (write_png(path, near + tb * (size_t)k, &pb)) have[near_i[k]] = 1, n_thumbs++;
        }
        free(near);
        // Then the rest, oldest first: each slot is copied out long before the presents that go on meanwhile reach it again. The newest
        // few complete only when their present fence has been waited for, so they get a second try.
        for (int pass = 0; pass < 2 && pb.raw && pb.z && pb.head && px; pass++) {
            if (pass) plat_sleep_ms(200);
            for (int i = pass ? (j->n > 8 ? j->n - 8 : 0) : 0; i < j->n; i++) {
                if (have[i] || !vk_thumbs_read(j->r[i].frame, px)) continue;
                char path[PLAT_PATH_MAX + 32];
                snprintf(path, sizeof path, "%s/f%06llu.png", j->dir, (unsigned long long)j->r[i].frame);
                if (write_png(path, px, &pb)) have[i] = 1, n_thumbs++;
            }
        }
        free(px), free(pb.raw), free(pb.z), free(pb.head);
    }
    char path[PLAT_PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/frames.tsv", j->dir);
    FILE *f = fopen(path, "w");
    if (!f) {
        rt_log("flight: cannot write %s", path);
        free(have), free(j);
        return;
    }
    fprintf(f, "# mkw flight dump: %s at frame %llu, interval %.1f ms\n", j->why, (unsigned long long)j->trig_frame,
            j->trig_interval_us / 1000.0);
    fprintf(f, "frame\tt_ms\tinterval_ms");
    for (int k = 0; k < PERF_N; k++) fprintf(f, "\t%s", blocked_names[k]);
    for (int k = 0; k < C_N; k++) fprintf(f, "\t%s", count_names[k]);
    fprintf(f, "\tthumb\n");
    for (int i = 0; i < j->n; i++) {
        const Rec *r = &j->r[i];
        fprintf(f, "%llu\t%.1f\t%.2f", (unsigned long long)r->frame, r->t_ns / 1e6, r->interval_us / 1000.0);
        for (int k = 0; k < PERF_N; k++) fprintf(f, "\t%.2f", r->blocked_us[k] / 1000.0);
        for (int k = 0; k < C_N; k++) fprintf(f, "\t%u", r->n[k]);
        fprintf(f, "\t%d\n", have ? have[i] : 0);
    }
    fclose(f);
    rt_log("flight: dump %s: %s at frame %llu (%.1f ms), frames %llu-%llu, %d thumbnails, written in %llu ms; "
           "recorder %.1f us per frame (max %.0f us)", j->dir,
           j->why, (unsigned long long)j->trig_frame, j->trig_interval_us / 1000.0, (unsigned long long)j->r[0].frame,
           (unsigned long long)j->r[j->n - 1].frame, n_thumbs, (unsigned long long)(plat_now_ms() - t_start),
           recorded ? cost_ns / 1e3 / (double)recorded : 0.0, cost_max_ns / 1e3);
    free(have);
    free(j);
    return;
}

static void start_dump(void) {
    int n = recorded < (uint64_t)ring_n ? (int)recorded : ring_n;
    DumpJob *j = n ? malloc(sizeof *j + sizeof(Rec) * (size_t)n) : NULL;
    if (!j) return;
    j->n = n;
    j->trig_frame = trig_frame;
    j->trig_interval_us = trig_interval_us;
    j->why = trig_why;
    for (int i = 0; i < n; i++) j->r[i] = ring[(recorded - (uint64_t)n + (uint64_t)i) % (uint64_t)ring_n];
    struct tm st;
    plat_local_time(&st);
    snprintf(j->dir, sizeof j->dir, "%s/%04d%02d%02d-%02d%02d%02d-f%llu", base_dir, st.tm_year + 1900, st.tm_mon + 1,
             st.tm_mday, st.tm_hour, st.tm_min, st.tm_sec, (unsigned long long)trig_frame);
    if (!plat_thread_spawn(dump_main, j, "flight dump", 0)) rt_log("flight: cannot start the dump thread"), free(j);
}

static void trigger(uint64_t frame, uint64_t interval_ns, const char *why) {
    if (dump_at) return;   // one dump pending at a time; its window covers this frame
    trig_frame = frame;
    trig_interval_us = interval_ns / 1000;
    trig_why = why;
    dump_at = frame + (FLIGHT_POST < ring_n / 4 ? FLIGHT_POST : (uint64_t)ring_n / 4);
}

void flight_request(void) { __atomic_store_n(&ctl_req, 1, __ATOMIC_RELEASE); }

// ---------------------------------------------------------------- PW_FLIGHT_FLICKER=<score> (Port World, 20/11/2026)
// A one-frame flicker found without anyone watching: a background thread reads every presented frame's thumbnail,
// averages it to 80x45 and scores each of 8x6 zones as video p122 was scanned (the frame that differs from both its
// neighbours while they match each other: min(|B-A|, |B-C|) - |C-A|, mean over the zone, 0-255 per channel). A score
// over the threshold is logged (frame, zone, score) and asks for a dump of the thumbnails around it (at most one per
// 5 s, PW_FLIGHT_FLICKER_DUMPS of them, default 10); a line a minute counts the events, the number to compare builds
// with. p122's terrain flickers scored 9 and 12 on the video's 192x108 frames. Off: no thread.
#define FL_W 80
#define FL_H 45
#define FL_ZX 8
#define FL_ZY 6
static volatile uint64_t last_frame;    // the newest frame flight_frame recorded (render thread)
static volatile uint64_t flicker_req;   // a frame the detector asks a dump for (0 none)

static int flicker_small(uint64_t frame, uint8_t *rgba, int16_t out[FL_H][FL_W][3]) {
    if (!vk_thumbs_read(frame, rgba)) return 0;
    for (int y = 0; y < FL_H; y++)
        for (int x = 0; x < FL_W; x++)
            for (int c = 0; c < 3; c++) {
                int s = 0;
                for (int dy = 0; dy < 4; dy++)
                    for (int dx = 0; dx < 4; dx++) s += rgba[((size_t)(y * 4 + dy) * FLIGHT_THUMB_W + x * 4 + dx) * 4 + c];
                out[y][x][c] = (int16_t)(s / 16);
            }
    return 1;
}

// (Port World, fase 1 de la auditoría 2026-11-21) PW_FLIGHT_FLICKER_V2 (default 1 when the detector is on; 0: the
// score as before): only the positive part of each pixel's score counts, the HUD's zones are skipped (PW_FLIGHT_HUD:
// "row,col;row,col..." of the 8x6 grid; default MKW's: the items top left, coins and laps bottom left, the map and the
// place on the right), a whole picture near black for over a second is logged, and each minute's line gives the score's
// p99 and p99.9 for the calibration.
#define FL_HIST 64
static uint64_t fl_hist[FL_HIST];
static int fl_v2 = 1;
static double fl_motion = 6;   // PW_FLIGHT_MOTION: a zone's mean |C-A| over which it is not scored
static uint64_t fl_read, fl_wait, fl_skip, fl_moving;   // thumbnails read, waits for one on its way, skipped; zones moving
static uint8_t fl_hud_mask[FL_ZY][FL_ZX];
static int fl_hud(int zy, int zx) { return fl_hud_mask[zy][zx]; }
static void fl_hud_parse(void) {
    const char *e = cfg_get("PW_FLIGHT_HUD");
    const char *def = "0,0;0,1;5,0;5,1;1,7;2,7;3,7;4,7;5,6;5,7";
    for (const char *p = e && *e ? e : def; *p;) {
        int r, c, k = 0;
        if (sscanf(p, "%d,%d%n", &r, &c, &k) != 2) break;
        if (r >= 0 && r < FL_ZY && c >= 0 && c < FL_ZX) fl_hud_mask[r][c] = 1;
        p += k;
        if (*p == ';') p++;
    }
}
static void flicker_main(void *arg) {
    double thr = *(double *)arg;
    unsigned max_dumps = env_u("PW_FLIGHT_FLICKER_DUMPS", 10), dumps = 0;
    plat_thread_background();
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    uint8_t *rgba = malloc((size_t)FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4);
    static int16_t f[3][FL_H][FL_W][3];
    if (!rgba) return;
    uint64_t next = 0, have = 0, minute_ns = kern_now_ns(), last_dump_ns = 0, events = 0, total = 0;
    double best = 0;
    for (;;) {
        plat_sleep_ms(8);
        uint64_t newest = __atomic_load_n(&last_frame, __ATOMIC_ACQUIRE);
        // (Port World, fase 1) a thumbnail is readable only once its present's fence is done, a few frames after the
        // frame was recorded: score up to FL_LAG behind the newest (asking for newer ones failed every time on Linux:
        // lg27-flk scored 0 frames)
        // A frame not readable yet is waited for (lg27-flk: skipping it scored 1-106 frames a minute), one gone from the
        // ring or never thumbnailed is skipped once it is FL_OLD behind the newest.
        enum { FL_LAG = 4, FL_OLD = 48 };
        if (newest <= FL_LAG) continue;
        newest -= FL_LAG;
        // fell behind: start again at the newest (next can be newest + 1 here: the unsigned difference wrapped and
        // restarted every pass, so three frames in a row were never scored: lg27-flk 0-122 frames a minute)
        if (!next || (next <= newest && newest - next > FL_OLD)) next = newest, have = 0;
        while (next <= newest) {
            if (!flicker_small(next, rgba, f[have < 3 ? have : 2])) {
                if (newest - next < FL_OLD / 2) { fl_wait++; break; }   // still on its way: try again at the next pass
                fl_skip++, have = 0, next++;
                continue;
            }
            fl_read++;
            if (have < 3) have++;
            if (have == 3) {   // f[0] = A, f[1] = B (the frame tested), f[2] = C
                double top = 0, lum = 0;
                int tz = 0;
                for (int zy = 0; zy < FL_ZY; zy++)
                    for (int zx = 0; zx < FL_ZX; zx++) {
                        double s = 0, mo = 0;
                        int n = 0;
                        for (int y = zy * FL_H / FL_ZY; y < (zy + 1) * FL_H / FL_ZY; y++)
                            for (int x = zx * FL_W / FL_ZX; x < (zx + 1) * FL_W / FL_ZX; x++)
                                for (int c = 0; c < 3; c++, n++) {
                                    int ab = abs(f[1][y][x][c] - f[0][y][x][c]), cb = abs(f[1][y][x][c] - f[2][y][x][c]);
                                    int d = (ab < cb ? ab : cb) - abs(f[2][y][x][c] - f[0][y][x][c]);
                                    // (Port World, fase 1) only what B adds beyond A..C counts: a smooth motion puts B
                                    // between them (d <= 0), and a negative pixel no longer cancels a local spike
                                    if (fl_v2) s += d > 0 ? d : 0;
                                    else s += d;
                                    mo += abs(f[2][y][x][c] - f[0][y][x][c]);
                                    lum += f[1][y][x][c];
                                }
                        s /= n;
                        if (fl_v2 && fl_hud(zy, zx)) continue;   // the HUD's own animations (items, coins, map, place)
                        // a flicker leaves A and C alike (the frame comes back): a zone where they differ is moving (a
                        // camera cut, something crossing the view: lg27-flk frame 2739, a cap sweeping past, scored 49)
                        if (fl_v2 && mo / n > fl_motion) { fl_moving++; continue; }
                        if (s > top) top = s, tz = zy * FL_ZX + zx;
                    }
                if (fl_v2) {   // a whole picture near black for longer than a fade: what the maintainer calls "pantalla en negro"
                    static uint64_t dark_from;
                    static int dark_said;
                    lum /= (double)FL_W * FL_H * 3;
                    if (lum < 6) {
                        if (!dark_from) dark_from = next - 1, dark_said = 0;
                        else if (!dark_said && next - 1 - dark_from >= 60)
                            dark_said = 1, rt_log("flight: pantalla negra desde el frame %llu (mas de 1 s)",
                                                  (unsigned long long)dark_from);
                    } else {
                        if (dark_said)
                            rt_log("flight: pantalla negra frames %llu-%llu (%.1f s)", (unsigned long long)dark_from,
                                   (unsigned long long)(next - 1), (next - 1 - dark_from) / 60.0);
                        dark_from = 0, dark_said = 0;
                    }
                    fl_hist[top >= FL_HIST ? FL_HIST - 1 : (int)top]++;
                }
                if (top > best) best = top;
                if (top > thr) {
                    events++, total++;
                    rt_log("flight: flicker at frame %llu, zone row %d col %d, score %.1f (%llu so far)",
                           (unsigned long long)(next - 1), tz / FL_ZX, tz % FL_ZX, top, (unsigned long long)total);
                    uint64_t now = kern_now_ns();
                    if (dumps < max_dumps && (!last_dump_ns || now - last_dump_ns >= 5000000000ull)) {
                        dumps++, last_dump_ns = now;
                        __atomic_store_n(&flicker_req, next - 1, __ATOMIC_RELEASE);
                    }
                }
                memmove(f[0], f[1], sizeof f[0] * 2);
                have = 2;
            }
            next++;
        }
        uint64_t now = kern_now_ns();
        if (now - minute_ns >= 60000000000ull) {
            if (fl_v2) {   // the minute's score distribution, for the calibration (Linux: no flicker, its tail is noise)
                uint64_t n = 0, acc = 0;
                int p99 = 0, p999 = 0;
                for (int i = 0; i < FL_HIST; i++) n += fl_hist[i];
                for (int i = 0; i < FL_HIST; i++) {
                    acc += fl_hist[i];
                    if (!p99 && acc * 100 >= n * 99) p99 = i + 1;
                    if (!p999 && acc * 1000 >= n * 999) p999 = i + 1;
                }
                rt_log("flight: flicker events in the last minute: %llu (highest score %.1f, threshold %.1f; %llu frames "
                       "scored, p99 < %d, p99.9 < %d; thumbnails read %llu, waits %llu, skipped %llu; zones moving %llu)",
                       (unsigned long long)events, best, thr, (unsigned long long)n, p99, p999, (unsigned long long)fl_read,
                       (unsigned long long)fl_wait, (unsigned long long)fl_skip, (unsigned long long)fl_moving);
                fl_read = fl_wait = fl_skip = fl_moving = 0;
                memset(fl_hist, 0, sizeof fl_hist);
            } else
                rt_log("flight: flicker events in the last minute: %llu (highest score %.1f, threshold %.1f)",
                       (unsigned long long)events, best, thr);
            events = 0, best = 0, minute_ns = now;
        }
    }
}

static void flicker_start(void) {
    static double thr;
    const char *e = cfg_get("PW_FLIGHT_FLICKER");
    if (!e || !*e || (thr = atof(e)) <= 0) return;
    if (!thumbs_on) { rt_log("flight: PW_FLIGHT_FLICKER needs the thumbnails (PW_FLIGHT_THUMBS)"); return; }
    const char *v2 = cfg_get("PW_FLIGHT_FLICKER_V2");
    fl_v2 = !v2 || !*v2 || atoi(v2) != 0;
    if (fl_v2) fl_hud_parse();
    const char *mo = cfg_get("PW_FLIGHT_MOTION");
    if (mo && *mo) fl_motion = atof(mo);
    if (plat_thread_spawn(flicker_main, &thr, "flight flicker", 0))
        rt_log("flight: flicker detector on: score over %.1f in a 8x6 zone of the 80x45 thumbnail (PW_FLIGHT_FLICKER)", thr);
    else rt_log("flight: cannot start the flicker detector");
}

// ---------------------------------------------------------------- per frame (render thread)
void flight_frame(uint64_t frame, uint64_t now_ns, uint64_t interval_ns, const uint64_t blocked_ns[],
                  const volatile int64_t counts[]) {
    uint64_t c0 = kern_now_ns();
    if (!t0_ns) t0_ns = now_ns;
    Rec *r = &ring[recorded % (uint64_t)ring_n];
    r->frame = frame;
    r->t_ns = now_ns - t0_ns;
    r->interval_us = (uint32_t)(interval_ns / 1000);
    for (int k = 0; k < PERF_N; k++) r->blocked_us[k] = (uint32_t)(blocked_ns[k] / 1000);
    // vk_exec_frame grows until vk_exec_frame_log resets it, which PW_TRACE=gfx does right after this call
    const VkExecFrame *x = &vk_exec_frame;
    int reset = (rt_trace & RT_TRACE_GFX) != 0;
    r->n[C_SUBMITS] = (uint32_t)(x->submits - (reset ? 0 : prev_exec.submits));
    r->n[C_PASSES] = (uint32_t)(x->passes - (reset ? 0 : prev_exec.passes));
    r->n[C_DRAWS] = (uint32_t)(x->draws - (reset ? 0 : prev_exec.draws));
    r->n[C_DRAWS_SEEN] = (uint32_t)(x->draws_seen - (reset ? 0 : prev_exec.draws_seen));
    r->n[C_CLEARS] = (uint32_t)(x->clears - (reset ? 0 : prev_exec.clears));
    r->n[C_COPIES] = (uint32_t)(x->copies - (reset ? 0 : prev_exec.copies));
    r->n[C_DISPATCHES] = (uint32_t)(x->dispatches - (reset ? 0 : prev_exec.dispatches));
    prev_exec = *x;
    uint64_t shaders = gfx_shader_count();
    r->n[C_SHADERS] = (uint32_t)(shaders - prev_shaders);
    prev_shaders = shaders;
    for (int k = 0; k < PERF_CNT_N; k++) {
        uint64_t v = (uint64_t)__atomic_load_n(&counts[k], __ATOMIC_RELAXED);
        r->n[C_PERF0 + k] = (uint32_t)(v - prev_cnt[k]);
        prev_cnt[k] = v;
    }
    recorded++;

    static int key_was;
    int key = input_flight_key();
    if (key && !key_was) trigger(frame, interval_ns, "F8");
    key_was = key;
    for (int i = 0; i < n_at; i++)
        if (at_frames[i] == frame) trigger(frame, interval_ns, "PW_FLIGHT_AT");
    if (__atomic_exchange_n(&ctl_req, 0, __ATOMIC_ACQ_REL)) trigger(frame, interval_ns, "PW_CTL");
    uint64_t fl = __atomic_exchange_n(&flicker_req, 0, __ATOMIC_ACQ_REL);
    if (fl) trigger(fl, interval_ns, "flicker");
    __atomic_store_n(&last_frame, frame, __ATOMIC_RELEASE);
    if (spike_ns && interval_ns > spike_ns && recorded > 30 && (!last_spike_ns || now_ns - last_spike_ns >= FLIGHT_SPIKE_GAP_NS)) {
        if (!dump_at) last_spike_ns = now_ns;
        trigger(frame, interval_ns, "spike");
    }
    if (dump_at && frame >= dump_at) {
        start_dump();
        dump_at = 0;
    }
    uint64_t c = kern_now_ns() - c0;
    cost_ns += c;
    if (c > cost_max_ns) cost_max_ns = c;
}
