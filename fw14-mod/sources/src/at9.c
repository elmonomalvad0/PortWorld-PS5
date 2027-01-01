// SPDX-License-Identifier: GPL-3.0-or-later
// BWAV (DSP-ADPCM) -> ATRAC9 48 kHz stereo 168 kbps per la musica della home. Tabelle da LibAtrac9 (Alex Barney, MIT).
// Ogni gruppo di 4 fotogrammi riempie esattamente 448 byte: il decodificatore della PS5 non tollera avanzi.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "aspetto.h"
#include "huff.h"
enum { N = 256, H = 128, UN = 24, BANDE = 14, FB = 112, START = 22 };
static const int COUNT[UN] = {2,2,2,2,2,2,2,2,4,4,4,4,8,8,8,8,8,8,8,8,16,16,16,16};
static const int CBI[UN] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,2,2,2,2,3,3,3,3};
static const int CURVA[48] = {1,1,1,1,2,2,2,2,3,3,3,4,4,5,5,6,7,8,9,10,11,12,13,15,16,18,19,20,21,22,23,24,25,26,26,27,27,28,28,28,29,29,29,29,30,30,30,30};
static const int PESI[8][UN] = {
 {0,0,0,1,1,2,2,2,2,2,2,3,2,3,3,4,4,4,4,4,4,5,5,6},{3,2,2,1,1,1,1,1,0,1,1,1,0,0,0,1,0,1,1,1,1,1,1,2},
 {0,2,4,5,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,7},{0,1,1,2,2,2,3,3,3,3,3,4,4,4,5,5,5,6,6,6,6,7,8,8},
 {0,2,2,3,3,4,4,5,4,5,5,5,5,6,7,8,8,8,8,9,9,9,10,10},{1,1,0,0,0,0,1,0,0,1,1,1,1,1,2,2,2,2,2,3,3,3,4,4},
 {0,5,8,10,11,11,12,12,12,13,13,13,13,13,13,13,13,13,13,13,13,13,13,13},{0,2,3,4,5,6,6,7,7,8,8,8,9,9,10,10,10,11,11,11,11,11,11,12}};
typedef struct { double x[2][N]; int sf[2][UN], set[2][UN], cost[2][UN][16], modo[2], wi[2], L[2], fisso, tot[32], min; } Fot;
static int INDICE[UN + 1];
static double DCT[N][N], IW[N], norma;
static void prepara_dct(void) {
    double *t = calloc(N * N, sizeof *t);      // colonna per colonna, come imdct.c del decodificatore
    for (int col = 0; t && col < N; col++) {
        double v[N], z[N] = {0}; z[col] = 1;
        for (int i = 0; i < H; i++) { double w = M_PI * (4 * i + 1) / (4 * N), s = sin(w), c = cos(w), a = z[i * 2], b = z[N - 1 - i * 2]; v[i * 2] = a * c + b * s; v[i * 2 + 1] = a * s - b * c; }
        for (int st = 0; st < 7; st++) {
            int half = 1 << (6 - st), size = half * 2;
            for (int bl = 0; bl < 1 << st; bl++) for (int i = 0; i < half; i++) {
                double w = M_PI * (4 * i + 1) / (4 * half), s = sin(w), c = cos(w); int f = (bl * size + i) * 2, k = f + size;
                double a = v[f] - v[k], b = v[f + 1] - v[k + 1]; v[f] += v[k]; v[f + 1] += v[k + 1]; v[k] = a * c + b * s; v[k + 1] = a * s - b * c;
            }
        }
        for (int i = 0; i < N; i++) { int g = i ^ (i / 2), r = 0; for (int b = 0; b < 8; b++) r |= (g >> b & 1) << (7 - b); DCT[i][col] = v[r]; }
    }
    free(t);
    norma = 0; for (int j = 0; j < N; j++) norma += DCT[0][j] * DCT[0][j];
    for (int i = 0; i < N; i++) { double w = (sin(((i + .5) / N - .5) * M_PI) + 1) * .5, u = (sin(((N - 1 - i + .5) / N - .5) * M_PI) + 1) * .5; IW[i] = w / (u * u + w * w); }
}
static int16_t *bwav(const uint8_t *b, size_t len, int c, uint32_t *n) {
    int chans = b[14] | b[15] << 8; if (c >= chans) c = 0;
    size_t e = 0x10 + (size_t)c * 0x4C; if (len < e + 0x4C) return NULL;
    uint32_t rate, off; int16_t co[16]; memcpy(&rate, b + e + 4, 4); memcpy(n, b + e + 12, 4); memcpy(co, b + e + 16, 32); memcpy(&off, b + e + 0x34, 4);
    if ((b[e] | b[e + 1] << 8) != 1 || rate != 48000 || !*n || *n > 48000u * 600 || off + ((uint64_t)*n + 13) / 14 * 8 > len) return NULL;
    int16_t *o = malloc(((size_t)*n + 14) * 2); int h1 = 0, h2 = 0; const uint8_t *p = b + off;
    for (uint32_t i = 0; o && i < *n; p += 8) { int c1 = co[(p[0] >> 4 & 7) * 2], c2 = co[(p[0] >> 4 & 7) * 2 + 1], sc = 1 << (p[0] & 15);
        for (int k = 2; k < 16; k++) { int q = k & 1 ? p[k / 2] & 15 : p[k / 2] >> 4; if (q > 7) q -= 16;
            int64_t s = ((int64_t)q * sc * 2048 + 1024 + (int64_t)c1 * h1 + (int64_t)c2 * h2) >> 11; s = s > 32767 ? 32767 : s < -32768 ? -32768 : s; o[i++] = (int16_t)s; h2 = h1; h1 = (int)s; } }
    return o;
}
static double camp(const int16_t *p, uint32_t n, int64_t i) { i -= N; return i < 0 || i >= n ? 0 : p[i]; }
static int quant(double y, int p) { double v = y * ((1 << (p + 1)) - 1) / 2; int q = (int)floor(fabs(v) + .5), m = (1 << p) - 1; if (q > m) q = m; return v < 0 ? -q : q; }
static int simboli(const double *y, int p, int u, int *s) {      // p gia' in bit
    int per = p == 2 && CBI[u] ? 4 : p <= 4 ? 2 : 1, n = 0;
    for (int i = 0; i < COUNT[u]; i += per) { int g = 0; for (int j = 0; j < per; j++) g |= (quant(y[i + j], p - 1) & ((1 << p) - 1)) << (p * j); s[n++] = g; }
    return n;
}
static void riscala(const Fot *f, int c, int u, double *y) { double k = ldexp(1, 15 - f->sf[c][u]); for (int i = 0; i < COUNT[u]; i++) y[i] = f->x[c][INDICE[u] + i] * k; }
static int gradiente(int sv, int start, int u) { return sv < 31 && u >= start ? sv + 1 + (int)(CURVA[(u - start) * 48 / (31 - start)] * ((30 - sv) / 31.0)) : sv; }
static void precisioni(const int *sf, int sv, int start, int *p) {
    for (int u = 0; u < UN; u++) { int m = 0, d;
        if (u && (d = sf[u] - sf[u - 1]) > 1) m += d - 1 < 5 ? d - 1 : 5;
        if (u < UN - 1 && (d = sf[u + 1] - sf[u]) < -1) m += -d - 1 < 5 ? -d - 1 : 5;
        int x = sf[u] + m - gradiente(sv, start, u); p[u] = x < 8 ? 1 : x >> 2; }
}
static int misura(const Fot *f, int s, int sv, int b) { int n = f->fisso, p[UN]; for (int c = 0; c < 2; c++) { precisioni(f->sf[c], sv, s, p); for (int u = 0; u < UN; u++) n += f->cost[c][u][p[u] + (u < b)]; } return n; }
static void lontananza(const int *d, int modo, int *best, int *m, int *L) {
    for (int l = 2; l <= 5; l++) { int n = 4, ok = 1; for (int u = 0; u < UN; u++) { if (abs(d[u]) > (1 << (l - 1)) - 1) { ok = 0; break; } n += SF_Bits[1][l][d[u] & ((1 << l) - 1)]; } if (ok && n < *best) *best = n, *m = modo, *L = l; }
}
static void analizza(Fot *f, const Fot *prec, int16_t *const pcm[2], uint32_t tot, int64_t t, int primo) {
    for (int c = 0; c < 2; c++) { double d[N]; int *sf = f->sf[c];
        for (int i = 0; i < H; i++) { double k = IW[i], s = IW[N - 1 - i], q = k * k + s * s;
            d[H + i] = (k * camp(pcm[c], tot, t * N + i) - s * camp(pcm[c], tot, t * N + N - 1 - i)) / q;
            d[H - 1 - i] = -(s * camp(pcm[c], tot, t * N + N + i) + k * camp(pcm[c], tot, t * N + 2 * N - 1 - i)) / q; }
        for (int k = 0; k < N; k++) f->x[c][k] = 0;
        for (int j = 0; j < N; j++) for (int k = 0; k < N; k++) f->x[c][k] += d[j] * DCT[j][k];
        for (int k = 0; k < N; k++) f->x[c][k] /= norma;
        for (int u = 0; u < UN; u++) { double *x = f->x[c] + INDICE[u], pk = 0; for (int i = 0; i < COUNT[u]; i++) if (fabs(x[i]) > pk) pk = fabs(x[i]);
            if (u < 12 && pk < .51 / 32768) { x[0] = .75 / 32768; pk = 0; for (int i = 0; i < COUNT[u]; i++) if (fabs(x[i]) > pk) pk = fabs(x[i]); }
            pk *= 1.0001; int s = (int)ceil(log2(pk > 1e-9 ? pk : 1e-9)) + 15; sf[u] = s < 0 ? 0 : s > 31 ? 31 : s; }
        int med = 6; for (int u = 0; u < 12; u++) med += sf[u]; med /= 12;
        for (int u = 0; u < UN; u++) { int nx = u < UN - 1 ? sf[u + 1] : sf[u], r = 0;
            if (u >= 8) { int lo = sf[u - 1] < nx ? sf[u - 1] : nx; r = sf[u] - lo >= 3 || 2 * sf[u] - sf[u - 1] - nx >= 3; if (u >= 12 && sf[u] - lo >= 2 && sf[u] >= med - (COUNT[u] == 16)) r = 1; }
            f->set[c][u] = r; double y[16]; int sy[16]; riscala(f, c, u, y);
            for (int p = 1; p < 16; p++) { int n = 0; if (p < 7) { const uint16_t *bt = SP_Bits[r][p + 1][CBI[u]]; int k = simboli(y, p + 1, u, sy); while (k--) n += bt[sy[k]]; } else n = COUNT[u] * (p + 1); f->cost[c][u][p] = n; } }
    }
    f->fisso = (primo ? 11 : 2) + 19;
    for (int c = 0; c < 2; c++) { int best = 1000000, *sf = f->sf[c], d[UN]; f->modo[c] = 0;
        for (int w = 0; w < 8; w++) { int v[UN], mn = 31, mx = 0; for (int u = 0; u < UN; u++) { v[u] = sf[u] + PESI[w][u]; if (v[u] < mn) mn = v[u]; if (v[u] > mx) mx = v[u]; }
            for (int l = 3; l <= 5; l++) if (mx - mn < 1 << l) { int n = 12 + l; for (int u = 1; u < UN; u++) n += SF_Bits[0][l][(v[u] - v[u - 1]) & ((1 << l) - 1)]; if (n < best) best = n, f->wi[c] = w, f->L[c] = l; } }
        if (!primo) { for (int u = 0; u < UN; u++) d[u] = sf[u] - prec->sf[c][u]; lontananza(d, c ? 3 : 2, &best, &f->modo[c], &f->L[c]); }
        if (c) { for (int u = 0; u < UN; u++) d[u] = sf[u] - f->sf[0][u]; lontananza(d, 1, &best, &f->modo[c], &f->L[c]); }
        f->fisso += best; }
    f->min = 1 << 30; for (int s = 0; s < 32; s++) { f->tot[s] = misura(f, START, s, 0); if (f->tot[s] < f->min) f->min = f->tot[s]; }
}
typedef struct { int s, sv, b; } Piano;
static int scegli(const Fot *f, int lim, Piano *p) { for (int s = 0; s < 32; s++) if (f->tot[s] <= lim) { p->s = START; p->sv = s; p->b = 0; for (int b = 15; b > 0; b--) if (misura(f, START, s, b) <= lim) { p->b = b; break; } return 1; } return 0; }
static int esatto(const Fot *f, int room, Piano *p) {
    static const int ST[7] = {22, 21, 23, 20, 24, 19, 18}; int a = 0; while (a < 32 && f->tot[a] > room * 8) a++; if (a == 32) return 0;
    for (int sv = a ? a - 1 : 0; sv < 32 && sv < a + 5; sv++) for (int k = 0; k < 7; k++) for (int b = 0; b < 16; b++) if ((misura(f, ST[k], sv, b) + 7) / 8 == room) { *p = (Piano){ST[k], sv, b}; return 1; }
    return 0;
}
static int pianifica(const Fot *g, Piano *pl) {      // 1 pieno, 0 con avanzo, -1 impossibile
    Piano ris[4]; int ha = 0;
    for (int meno = 0; meno < 12; meno++) { int room = FB * 4; Piano p[4];
        for (int k = 0; k < 3; k++) { int dopo = 0; for (int j = k + 1; j < 4; j++) dopo += (g[j].min + 7) / 8;
            int lim = (room / (4 - k) < room - dopo ? room / (4 - k) : room - dopo) * 8; if (g[k].min > lim) lim = (room - dopo) * 8;
            if (!scegli(&g[k], lim - (k == 2 ? 8 * meno : 0), &p[k]) && !scegli(&g[k], lim, &p[k])) return -1;
            room -= (misura(&g[k], p[k].s, p[k].sv, p[k].b) + 7) / 8; }
        if (!ha) { memcpy(ris, p, sizeof p); if (!scegli(&g[3], room * 8, &ris[3])) return -1; ha = 1; }
        if (esatto(&g[3], room, &p[3])) { memcpy(pl, p, sizeof p); return 1; } }
    memcpy(pl, ris, sizeof ris); return 0;
}
typedef struct { uint8_t *p; int n; } Bit;
static void metti(Bit *b, int v, int k) { while (k--) { if (v >> k & 1) b->p[b->n >> 3] |= 128 >> (b->n & 7); b->n++; } }
static void scrivi(Bit *o, const Fot *f, const Fot *prec, int k, const Piano *p) {
    metti(o, k > 0, 1); metti(o, k > 0, 1); if (!k) metti(o, BANDE - 3, 4), metti(o, BANDE - 3, 4), metti(o, 0, 1);
    metti(o, 3, 2); metti(o, p->s, 5); metti(o, p->sv, 5); metti(o, p->b, 4); metti(o, 0, 3);
    for (int c = 0; c < 2; c++) { const int *sf = f->sf[c]; int L = f->L[c], m = (1 << L) - 1, pr[UN]; metti(o, f->modo[c], 2);
        if (!f->modo[c]) { int v[UN], mn = 31; for (int u = 0; u < UN; u++) { v[u] = sf[u] + PESI[f->wi[c]][u]; if (v[u] < mn) mn = v[u]; }
            metti(o, f->wi[c], 3); metti(o, mn, 5); metti(o, L - 3, 2); metti(o, v[0] - mn, L);
            for (int u = 1; u < UN; u++) { int d = (v[u] - v[u - 1]) & m; metti(o, SF_Codes[0][L][d], SF_Bits[0][L][d]); }
        } else { const int *da = f->modo[c] == 1 ? f->sf[0] : prec->sf[c]; metti(o, L - 2, 2); for (int u = 0; u < UN; u++) { int d = (sf[u] - da[u]) & m; metti(o, SF_Codes[1][L][d], SF_Bits[1][L][d]); } }
        precisioni(sf, p->sv, p->s, pr);
        for (int u = 0; u < UN; u++) { double y[16]; int sy[16], q = pr[u] + (u < p->b); riscala(f, c, u, y);
            if (q < 7) { int n = simboli(y, q + 1, u, sy), r = f->set[c][u]; for (int i = 0; i < n; i++) metti(o, SP_Codes[r][q + 1][CBI[u]][sy[i]], SP_Bits[r][q + 1][CBI[u]][sy[i]]); }
            else for (int i = 0; i < COUNT[u]; i++) metti(o, quant(y[i], q), q + 1); } }
    o->n = (o->n + 7) & ~7;
}
static void w32(uint8_t **p, uint32_t v) { memcpy(*p, &v, 4); *p += 4; }
uint8_t *musica_at9(const uint8_t *b, size_t len, size_t *out_len, int *avanzi) {
    uint32_t n = 0, n2 = 0; int16_t *pcm[2] = {0}; Fot *g = NULL, *prec = NULL; uint8_t *out = NULL; *avanzi = 0;
    if (len < 0x60 || memcmp(b, "BWAV", 4)) return NULL;
    pcm[0] = bwav(b, len, 0, &n); pcm[1] = bwav(b, len, 1, &n2); g = calloc(4, sizeof *g); prec = calloc(1, sizeof *prec);
    if (!pcm[0] || !pcm[1] || n != n2 || !g || !prec) goto fine;
    for (int u = 0; u < UN; u++) INDICE[u + 1] = INDICE[u] + COUNT[u];
    prepara_dct();
    uint32_t sg = (n + N + 4 * N - 1) / (4 * N); size_t dati = (size_t)sg * FB * 4, tot = 8 + 4 + 8 + 52 + 8 + 12 + 8 + 60 + 8 + dati; out = calloc(1, tot + 64); if (!out) goto fine;
    static const uint8_t GUID[16] = {0xd2,0x42,0xe1,0x47,0xba,0x36,0x8d,0x4d,0x88,0xfc,0x61,0x65,0x4f,0x8c,0x83,0x6c};
    uint8_t *p = out; memcpy(p, "RIFF", 4); p += 4; w32(&p, (uint32_t)tot - 8); memcpy(p, "WAVEfmt ", 8); p += 8; w32(&p, 52); w32(&p, 0x2FFFE); w32(&p, 48000); w32(&p, 21000); w32(&p, 448); w32(&p, 34 | 1024 << 16); w32(&p, 3); memcpy(p, GUID, 16); p += 16; w32(&p, 1); w32(&p, 0xf00d74fe); w32(&p, 0);
    memcpy(p, "fact", 4); p += 4; w32(&p, 12); w32(&p, n); w32(&p, 256); w32(&p, 256);
    uint32_t sm[15] = {0,0,20833,60,0,0,0,1,24,0,0,256,256 + n - 1,0,0}; memcpy(p, "smpl", 4); p += 4; w32(&p, 60); memcpy(p, sm, 60); p += 60; memcpy(p, "data", 4); p += 4; w32(&p, (uint32_t)dati);
    for (uint32_t s = 0; s < sg; s++, p += FB * 4) { Piano pl[4];
        for (int k = 0; k < 4; k++) analizza(&g[k], k ? &g[k - 1] : prec, pcm, n, (int64_t)s * 4 + k, !k);
        int e = pianifica(g, pl); if (e < 0) { free(out); out = NULL; goto fine; } *avanzi += !e;
        Bit o = {p, 0}; for (int k = 0; k < 4; k++) { int da = o.n; scrivi(&o, &g[k], k ? &g[k - 1] : prec, k, &pl[k]); if (o.n - da != ((misura(&g[k], pl[k].s, pl[k].sv, pl[k].b) + 7) & ~7)) { free(out); out = NULL; goto fine; } }
        *prec = g[3]; }
    *out_len = tot;
fine:
    free(pcm[0]); free(pcm[1]); free(g); free(prec); return out;
}