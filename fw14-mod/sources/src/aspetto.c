// SPDX-License-Identifier: GPL-3.0-or-later
// Prepara l'aspetto del gioco (copertina, sfondo, schermata iniziale, musica) dal .nup dell'utente. Nessuna rete, nessun file di gioco incluso.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "aspetto.h"
#include "tex.h"
#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"
#ifdef _WIN32
#include <direct.h>
#define fseeko _fseeki64
#define ftello _ftelli64
#define mkdir(p, m) _mkdir(p)
#define fsync(d) 0
#else
#include <unistd.h>
#endif
void bc7_init(void); void bc7_blocco(void *out, const void *rgba);
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint8_t *pezzo(FILE *f, uint64_t off, size_t n) {
    uint8_t *b = malloc(n + 1); if (b && (fseeko(f, (int64_t)off, SEEK_SET) || fread(b, 1, n, f) != n)) free(b), b = NULL; return b;
}
static int salva(const char *d, const char *n, const void *a, size_t na, const void *b, size_t nb) {
    // Prima un file provvisorio, poi il nome vero: se il disco si riempie resta intero quello che c'era.
    char p[1200], q[1210]; snprintf(p, sizeof p, "%s/%s", d, n); snprintf(q, sizeof q, "%s.new", p); FILE *f = fopen(q, "wb"); if (!f) return 0;
    int ok = fwrite(a, 1, na, f) == na && (!nb || fwrite(b, 1, nb, f) == nb); ok = !fflush(f) && !fsync(fileno(f)) && ok; ok = !fclose(f) && ok;
#ifdef _WIN32
    if (ok) remove(p);
#endif
    if (!ok || rename(q, p)) { remove(q); return 0; } return 1;
}
static uint8_t *leggi(const char *d, const char *n, size_t *len) {
    char p[1200]; snprintf(p, sizeof p, "%s/%s", d, n); FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseeko(f, 0, SEEK_END); int64_t z = ftello(f); uint8_t *b = z >= 0 && z < 64 << 20 ? pezzo(f, 0, (size_t)z) : NULL; fclose(f); if (b) *len = (size_t)z; return b;
}
int aspetto_copia_base(const char *kit, const char *dest) {
    static const char *const F[][2] = {{"portworld.ini","portworld.ini"},{"assets/intro/presentacion.png","assets/intro/presentacion.png"},{"sce_sys/icon0.png","sce_sys/icon0.png"},{"sce_sys/param.json","sce_sys/param.json"},
        {"sce_sys/pic0.dds","sce_sys/pic0.dds"},{"sce_sys/pic0.dds","sce_sys/pic1.dds"},{"sce_sys/snd0.at9","sce_sys/snd0.at9"}};   // pic1 era una copia di pic0
    static const char *const D[] = {"", "/assets", "/assets/intro", "/sce_sys"}; char p[1200];
    for (int i = 0; i < 4; i++) { snprintf(p, sizeof p, "%s%s", dest, D[i]); mkdir(p, 0777); }
    for (int i = 0; i < 7; i++) { size_t n; uint8_t *b = leggi(kit, F[i][0], &n); int ok = b && salva(dest, F[i][1], b, n, NULL, 0); free(b); if (!ok) return 0; }
    return 1;
}
// ---- .nup: formato descritto in PortWorld 0.78, runtime/sdk/fs/nup.c
typedef struct { FILE *f; uint8_t *t; uint64_t nd, nf, dirs, files, child, pool, size, flen; } Nup;
static void nup_chiudi(Nup *n) { if (n->f) fclose(n->f); free(n->t); }
static int nup_apri(Nup *n, const char *path) {
    uint8_t h[0x70]; memset(n, 0, sizeof *n); if (!(n->f = fopen(path, "rb"))) return 0;
    fseeko(n->f, 0, SEEK_END); n->flen = (uint64_t)ftello(n->f); fseeko(n->f, 0, SEEK_SET);
    if (fread(h, 1, 12, n->f) != 12 || memcmp(h, "NUP\x01", 4)) goto no;
    uint64_t toc = u32(h + 8); if (fseeko(n->f, (int64_t)toc, SEEK_SET) || fread(h, 1, 0x70, n->f) != 0x70 || memcmp(h, "TOC\x01", 4)) goto no;
    uint64_t nt = u32(h + 4), pool = u64(h + 24), ps = u64(h + 32); n->nd = u64(h + 8); n->nf = u64(h + 16);
    if (nt != 1 || u64(h + 0x30) != 0x0400c3f00006e000ull || n->nd > 1u << 24 || n->nf > 1u << 24 || pool > 1u << 28 || ps > 1u << 28) goto no;
    n->dirs = 0x70; n->files = n->dirs + n->nd * 24; n->child = n->files + n->nf * 80; n->pool = pool; n->size = pool + ps;
    if (n->child > pool || toc + n->size > n->flen || !(n->t = pezzo(n->f, toc, (size_t)n->size))) goto no;
    return 1;
no: nup_chiudi(n); return 0;
}
int aspetto_e_mkw(const char *p) {      // solo l'intestazione: usato mentre si cercano i file
    uint8_t h[0x38]; FILE *f = fopen(p, "rb"); if (!f) return 0; int ok = fread(h, 1, 12, f) == 12 && !memcmp(h, "NUP\x01", 4) && !fseeko(f, u32(h + 8), SEEK_SET) && fread(h, 1, 0x38, f) == 0x38 && !memcmp(h, "TOC\x01", 4) && u64(h + 0x30) == 0x0400c3f00006e000ull; fclose(f); return ok;
}
static const uint8_t *nup_cerca(const Nup *n, const char *path) {
    uint64_t d = u32(n->t + 0x38);
    for (;;) { const char *s = strchr(path, '/'); size_t l = s ? (size_t)(s - path) : strlen(path); if (d >= n->nd) return NULL;
        const uint8_t *r = n->t + n->dirs + d * 24, *trov = NULL; uint64_t a = u32(r + 8), c = u32(r + 12); int dir = 0; if (n->child + (a + c) * 4 > n->pool) return NULL;
        for (uint64_t k = a; k < a + c && !trov; k++) { uint64_t x = u32(n->t + n->child + k * 4); dir = x < n->nd; if (!dir && x - n->nd >= n->nf) return NULL;
            const uint8_t *e = dir ? n->t + n->dirs + x * 24 : n->t + n->files + (x - n->nd) * 80; uint64_t o = u32(e), z = u32(e + 4);
            if (z == l && n->pool + o + z <= n->size && !memcmp(n->t + n->pool + o, path, l) && dir == (s != NULL)) trov = e, d = x; }
        if (!trov) return NULL; if (!s) return trov; path = s + 1; }
}
static uint8_t *sgonfia(uint8_t *b, size_t *n) {       // toglie gli strati zstd e libera l'ingresso
    while (b && *n > 4 && u32(b) == 0xFD2FB528) { unsigned long long z = ZSTD_getFrameContentSize(b, *n); uint8_t *o = NULL; size_t r = 0;
        if (z == ZSTD_CONTENTSIZE_UNKNOWN) z = 32u << 20;
        if (z != ZSTD_CONTENTSIZE_ERROR && z <= 64u << 20 && (o = malloc((size_t)z + 1))) { ZSTD_DCtx *c = ZSTD_createDCtx(); if (c) ZSTD_DCtx_setParameter(c, ZSTD_d_windowLogMax, 31); r = c ? ZSTD_decompressDCtx(c, o, (size_t)z, b, *n) : (size_t)-1; ZSTD_freeDCtx(c); if (ZSTD_isError(r)) free(o), o = NULL; }
        free(b); b = o; *n = r; }
    return b;
}
static uint8_t *nup_file(const Nup *n, const char *path, size_t *len) {
    const uint8_t *e = nup_cerca(n, path); if (!e) return NULL; uint64_t off = u64(e + 16), st = u64(e + 24); if (st > 64u << 20 || off + st > n->flen) return NULL; *len = (size_t)st; return sgonfia(pezzo(n->f, off, (size_t)st), len);
}
// ---- immagini
typedef struct { int w, h; uint8_t *p; } Img;           // RGBA
static double lanczos(double x) { x = fabs(x); if (x < 1e-8) return 1; if (x >= 3) return 0; x *= M_PI; return 3 * sin(x) * sin(x / 3) / (x * x); }
typedef struct { int a, n; float w[40]; } Peso;
static Peso *pesi(int da, int a, double org, double lung) { Peso *q = calloc((size_t)a, sizeof *q); double k = lung / a, s = k > 1 ? k : 1;
    for (int i = 0; q && i < a; i++) { double c = org + (i + .5) * k, t = 0; int x = (int)ceil(c - .5 - 3 * s), y = (int)floor(c - .5 + 3 * s); if (x < 0) x = 0; if (y > da - 1) y = da - 1; if (y - x > 39) y = x + 39; q[i].a = x; q[i].n = y - x + 1; for (int j = x; j <= y; j++) t += lanczos((j + .5 - c) / s); for (int j = x; j <= y; j++) q[i].w[j - x] = (float)(lanczos((j + .5 - c) / s) / t); }
    return q; }
static Img ridimensiona(const Img *s, double cx, double cy, double cw, double ch, int w, int h) {
    Img o = {w, h, malloc((size_t)w * h * 4)}; Peso *px = pesi(s->w, w, cx, cw), *py = pesi(s->h, h, cy, ch); float *t = malloc((size_t)w * s->h * 3 * sizeof *t);
    if (!o.p || !px || !py || !t) { free(o.p); o.p = NULL; goto fine; }
    for (int y = 0; y < s->h; y++) for (int x = 0; x < w; x++) { float c[3] = {0}; const uint8_t *q = s->p + ((size_t)y * s->w + px[x].a) * 4; for (int j = 0; j < px[x].n; j++, q += 4) for (int k = 0; k < 3; k++) c[k] += q[k] * px[x].w[j]; memcpy(t + ((size_t)y * w + x) * 3, c, sizeof c); }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { float c[3] = {0}; for (int j = 0; j < py[y].n; j++) { const float *q = t + ((size_t)(py[y].a + j) * w + x) * 3; for (int k = 0; k < 3; k++) c[k] += q[k] * py[y].w[j]; }
        uint8_t *d = o.p + ((size_t)y * w + x) * 4; for (int k = 0; k < 3; k++) d[k] = c[k] <= 0 ? 0 : c[k] >= 255 ? 255 : (uint8_t)(c[k] + .5f); d[3] = 255; }
fine: free(px); free(py); free(t); return o;
}
typedef struct { uint8_t *p; size_t n, cap; } Buf;
static void png_giu(void *c, void *d, int n) { Buf *b = c; if (b->n + (size_t)n > b->cap) { size_t z = (b->n + (size_t)n) * 2; uint8_t *q = realloc(b->p, z); if (!q) return; b->p = q; b->cap = z; } memcpy(b->p + b->n, d, (size_t)n); b->n += (size_t)n; }
static int salva_png(const char *d, const char *n, const Img *i) { Buf b = {0}; int ok = stbi_write_png_to_func(png_giu, &b, i->w, i->h, 4, i->p, i->w * 4) && b.n && salva(d, n, b.p, b.n, NULL, 0); free(b.p); return ok; }
static int copertina(const Nup *n, const char *dest) {
    static const char *const L[] = {"control/icon_AmericanEnglish.dat", "control/icon_BritishEnglish.dat", "control/icon_Japanese.dat"}; size_t z = 0; uint8_t *b = NULL; for (int i = 0; i < 3 && !b; i++) b = nup_file(n, L[i], &z);
    Img s = {0}, o = {0}; int c, ok = 0; if (b) s.p = stbi_load_from_memory(b, (int)z, &s.w, &s.h, &c, 4);
    if (s.p) { o = ridimensiona(&s, 0, 0, s.w, s.h, 512, 512); ok = o.p && salva_png(dest, "sce_sys/icon0.png", &o); } free(b); free(s.p); free(o.p); return ok;
}
static Img bntx(const uint8_t *b, size_t len) {        // ASTC 4x4, disposizione a blocchi della Switch 2
    Img o = {0}; size_t br = 0; if (len < 0x400 || memcmp(b, "BNTX", 4)) return o; while (br + 0x80 < len && br < 0x4000 && memcmp(b + br, "BRTI", 4)) br += 8; if (br + 0x80 >= len || br >= 0x4000) return o;
    uint32_t f = u32(b + br + 0x1c), w = u32(b + br + 0x24), h = u32(b + br + 0x28), bh = 1u << (u32(b + br + 0x34) & 7); uint64_t q = u64(b + br + 0x70); if (f >> 8 != 0x2d || !w || !h || w > 8192 || h > 8192 || bh > 32 || q > len - 8) return o;
    uint64_t base = u64(b + q); uint32_t X = (w + 3) / 4, Y = (h + 3) / 4, pit = (X + 3) / 4; static const int SEG[4] = {0, 64, 256, 320}; if (base > len || base + (uint64_t)((Y + 8 * bh - 1) / (8 * bh)) * pit * bh * 512 > len) return o;
    uint8_t *l = malloc((size_t)X * Y * 16); o.p = malloc((size_t)w * h * 4); if (!l || !o.p) { free(l); free(o.p); o.p = NULL; return o; }
    for (uint32_t y = 0; y < Y; y++) for (uint32_t x = 0; x < X; x++) memcpy(l + ((size_t)y * X + x) * 16, b + base + (uint64_t)(y / (8 * bh)) * pit * bh * 512 + (uint64_t)(x / 4) * bh * 512 + y % (8 * bh) / 8 * 512 + y % 8 / 4 * 128 + y % 4 / 2 * 32 + y % 2 * 16 + SEG[x % 4], 16);
    for (uint32_t y = 0; y < Y; y++) for (uint32_t x = 0; x < X; x++) { uint8_t t[64]; astc_decode_block(l + ((size_t)y * X + x) * 16, 4, 4, true, t); for (uint32_t j = 0; j < 4 && y * 4 + j < h; j++) for (uint32_t i = 0; i < 4 && x * 4 + i < w; i++) memcpy(o.p + ((size_t)(y * 4 + j) * w + x * 4 + i) * 4, t + (j * 4 + i) * 4, 4); }
    free(l); o.w = (int)w; o.h = (int)h; return o;
}
static int sfondo(const Nup *n, const char *kit, const char *dest) {
    size_t z = 0, zk = 0; int ok = 0; uint8_t *b = nup_file(n, "romfs/Layout/ManualRule00_00.Nin_Ounce_NVN2.bntx.zs", &z), *k = NULL, *bc = NULL; Img s = {0}, g = {0}, p = {0}; if (b) s = bntx(b, z); free(b); if (!s.p) return 0;
    double cw = s.h * 16.0 / 9, cx = (s.w - cw) / 2; if (cw > s.w) goto fine;
    p = ridimensiona(&s, cx, 0, cw, s.h, 1920, 1080); g = ridimensiona(&s, cx, 0, cw, s.h, 3840, 2160); k = leggi(kit, "sce_sys/pic0.dds", &zk); bc = malloc(3840 * 2160);
    if (!p.p || !g.p || !bc || !k || zk != 148 + 3840 * 2160) goto fine;
    bc7_init(); for (int y = 0; y < 540; y++) for (int x = 0; x < 960; x++) { uint8_t t[64]; for (int j = 0; j < 4; j++) memcpy(t + j * 16, g.p + ((size_t)(y * 4 + j) * 3840 + x * 4) * 4, 16); bc7_blocco(bc + ((size_t)y * 960 + x) * 16, t); }
    ok = salva(dest, "sce_sys/pic0.dds", k, 148, bc, 3840 * 2160) && salva(dest, "sce_sys/pic1.dds", k, 148, bc, 3840 * 2160) && salva_png(dest, "assets/intro/presentacion.png", &p);
fine: free(s.p); free(g.p); free(p.p); free(k); free(bc); return ok;
}
static int musica(const Nup *n, const char *dest) { size_t z = 0, m = 0; int av; uint8_t *b = nup_file(n, "romfs/Sound/Resource/Stream/BGM_Seq_Title.bwav", &z), *o = b ? musica_at9(b, z, &m, &av) : NULL; int ok = o && salva(dest, "sce_sys/snd0.at9", o, m, NULL, 0); free(b); free(o); return ok; }
int aspetto_prepara(const char *nup, const char *kit, const char *dest) { Nup n; if (!nup_apri(&n, nup)) return -1; int r = copertina(&n, dest) | sfondo(&n, kit, dest) << 1 | musica(&n, dest) << 2; nup_chiudi(&n); return r; }