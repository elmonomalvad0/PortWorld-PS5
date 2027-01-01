// SPDX-License-Identifier: GPL-3.0-or-later
// 1) avvia discos.elf originale (dischi visti dal compilatore); 2) prepara /data/PWtitulo2, che il compilatore usa al posto di kit/titulo.
#include <dirent.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include "ps5.h"
#include "aspetto.h"
#ifndef RADICE
#define RADICE "/data"
#endif
// Ogni versione pubblicata del PKG usa un nome suo (lo stesso scritto da eboot_11.py): cosi' non eredita mai la cartella di un'altra.
#define DEST RADICE "/PWtitulo2"
#define SEGNO DEST ".txt"
#define DDS (148 + 3840 * 2160)
extern const unsigned char discos_elf[]; extern const size_t discos_elf_len;
#include "memoria.h"
int sceKernelSendNotificationRequest(int, void *, size_t, int);
static void avviso(const char *t) { static struct { char vuoto[45], testo[3075]; } r; memset(&r, 0, sizeof r); snprintf(r.testo, sizeof r.testo, "%s", t); sceKernelSendNotificationRequest(0, &r, sizeof r, 0); }
static int voci;
// Prima i file della cartella, poi le sottocartelle: le cartelle di lavoro del compilatore contengono migliaia di voci.
static int cerca(const char *dir, int giu, char *out, size_t n) {
    int ok = 0; struct dirent *e; struct stat s; char p[1024];
    for (int giro = 0; giro < (giu ? 2 : 1) && !ok; giro++) { DIR *d = opendir(dir); if (!d) return 0;
        while (!ok && (e = readdir(d)) && voci++ < 20000) { size_t l = strlen(e->d_name); int nup = l > 4 && !strcasecmp(e->d_name + l - 4, ".nup"); if (e->d_name[0] == '.' || nup == giro || (size_t)snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= sizeof p || stat(p, &s)) continue;
            if (nup && S_ISREG(s.st_mode) && aspetto_e_mkw(p)) { snprintf(out, n, "%s", p); ok = 1; } else if (!nup && S_ISDIR(s.st_mode)) ok = cerca(p, giu - 1, out, n); }
        closedir(d); }
    return ok;
}
static int trova(const char *dir, int giu, char *out, size_t n) { voci = 0; return cerca(dir, giu, out, n); }
// Cancella una cartella (o un file) di lavoro nostra, qualunque cosa contenga. Non segue i collegamenti.
static void togli(const char *d, int giu) {
    struct stat s; char p[600]; if (lstat(d, &s)) return; if (!S_ISDIR(s.st_mode)) { unlink(d); return; }
    for (int giro = 0; giro < 4 && rmdir(d) && giu; giro++) { DIR *x = opendir(d); if (!x) return; struct dirent *e;
        while ((e = readdir(x))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && (size_t)snprintf(p, sizeof p, "%s/%s", d, e->d_name) < sizeof p) togli(p, giu - 1);
        closedir(x); }
}
static long pezzetti(const char *d, const char *n, unsigned char *t, unsigned char *c) {      // lunghezza, primi 12 e ultimi 12 byte
    char p[600]; snprintf(p, sizeof p, "%s/%s", d, n); FILE *f = fopen(p, "rb"); if (!f) return -1; long z = -1;
    if (fread(t, 1, 12, f) == 12 && !fseek(f, -12, SEEK_END) && fread(c, 1, 12, f) == 12) z = ftell(f); fclose(f); return z;
}
static int breve(const char *d, const char *n, char *b, size_t cap) { char p[600]; snprintf(p, sizeof p, "%s/%s", d, n); FILE *f = fopen(p, "rb"); if (!f) return -1; size_t k = fread(b, 1, cap, f); fclose(f); return (int)k; }
static int uguale(const char *kit, const char *d, const char *n) { static char a[16384], b[16384]; int x = breve(kit, n, a, sizeof a), y = breve(d, n, b, sizeof b); return x > 0 && x == y && !memcmp(a, b, (size_t)x); }
// Tutti e sette i file, non solo la presenza: un file rovinato fermerebbe la compilazione dopo venti minuti.
static int valida(const char *kit, const char *d) {
    static const char *const IMG[] = {"sce_sys/icon0.png", "assets/intro/presentacion.png"}, *const SF[] = {"sce_sys/pic0.dds", "sce_sys/pic1.dds"}; unsigned char t[12], c[12];
    if (!uguale(kit, d, "sce_sys/param.json") || !uguale(kit, d, "portworld.ini")) return 0;
    for (int i = 0; i < 2; i++) if (pezzetti(d, IMG[i], t, c) < 100 || memcmp(t, "\x89PNG\r\n\x1a\n", 8) || memcmp(c + 4, "IEND", 4)) return 0;
    for (int i = 0; i < 2; i++) if (pezzetti(d, SF[i], t, c) != DDS || memcmp(t, "DDS ", 4)) return 0;
    long z = pezzetti(d, "sce_sys/snd0.at9", t, c); return z > 1000 && !memcmp(t, "RIFF", 4) && !memcmp(t + 8, "WAVE", 4) && (unsigned long)(t[4] | t[5] << 8 | t[6] << 16 | (unsigned long)t[7] << 24) + 8 == (unsigned long)z;
}
static int segna(int bit, int prove) { FILE *f = fopen(SEGNO ".new", "wb"); if (!f) return 0; int ok = fprintf(f, "%d %d %lld\n", bit, prove, (long long)time(0)) > 0; ok = !fflush(f) && !fsync(fileno(f)) && ok; ok = !fclose(f) && ok; if (!ok) unlink(SEGNO ".new"); return ok; }
static int conferma(void) {
#ifdef _WIN32
    unlink(SEGNO);
#endif
    return !rename(SEGNO ".new", SEGNO); }
static int scambia(void) { togli(DEST ".old", 4); rename(DEST, DEST ".old"); if (rename(DEST ".tmp", DEST)) { rename(DEST ".old", DEST); return 0; } togli(DEST ".old", 4); return 1; }
// Solo al primo avvio di questa versione: un PKG del gioco gia' presente viene da un compilatore precedente e verrebbe proposto come pronto.
// Si rinomina, non si cancella. Il segno si scrive PRIMA: cosi' il PKG fatto da questa versione non viene mai toccato.
static void residui(void) {
    struct stat s; char p[128], q[140]; int n = 0; if (!lstat(DEST ".ok", &s)) return;
    FILE *f = fopen(DEST ".ok", "wb"); if (!f) return; int ok = fwrite("1.1\n", 1, 4, f) == 4; ok = !fclose(f) && ok; if (!ok) { unlink(DEST ".ok"); return; }
    for (int i = -1; i < 12; i++) { if (i < 0) snprintf(p, sizeof p, RADICE "/PortWorld/PortWorld-PPSA99180.pkg"); else snprintf(p, sizeof p, i < 8 ? "/mnt/usb%d/PortWorld/PortWorld-PPSA99180.pkg" : "/mnt/ext%d/PortWorld/PortWorld-PPSA99180.pkg", i < 8 ? i : i - 8);
        if (lstat(p, &s) || !S_ISREG(s.st_mode)) continue;
        for (int k = 0; k < 10; k++) { snprintf(q, sizeof q, k ? "%s.old%d" : "%s.old", p, k); if (!lstat(q, &s)) continue; if (!rename(p, q)) { n++; DILLO("PKG precedente rinominato: %s\n", q); } else DILLO("PKG precedente non rinominato: %d\n", errno); break; } }
    if (n) avviso("PortWorld 1.1: an older game PKG was renamed to .old. CLOSE AND REOPEN PortWorld, then create the new one");
    if (!lstat(RADICE "/homebrew/backports/PPSA99181", &s) || !lstat(RADICE "/homebrew/backports/PPSA99180", &s)) avviso("PortWorld 1.1: old patches found in homebrew/backports (PPSA99180/PPSA99181): delete them and open PortWorld again");
}
int main(void) {
    if (!al_caricatore(discos_elf, discos_elf_len)) DILLO("discos.elf non avviato: %d\n", errno);
    int lk = open(DEST ".lock", O_CREAT | O_RDWR, 0666); if (lk < 0 || flock(lk, LOCK_EX | LOCK_NB)) return 0;      // un altro sta gia' lavorando
    char kit[200], nup[1024] = ""; struct stat s; FILE *f; if (!trova_kit(kit, sizeof kit)) return 1;
    static const char *const VECCHI[] = {"", ".tmp", ".old", ".txt", ".lock"}; for (int i = 0; i < 5; i++) { char v[64]; snprintf(v, sizeof v, RADICE "/PWtitulo%s", VECCHI[i]); togli(v, 4); }      // versione di prova precedente
    residui();
    int bit = 0, prove = 0; long long quando = 0; if ((f = fopen(SEGNO, "rb"))) { if (fscanf(f, "%d %d %lld", &bit, &prove, &quando) != 3 || bit < 0 || bit > 7 || prove < 0) bit = prove = 0, quando = 0; fclose(f); }
    if (!valida(kit, DEST)) {
        if (!uguale(kit, kit, "sce_sys/param.json") || !uguale(kit, kit, "portworld.ini")) return 1;      // kit illeggibile (app che si chiude): non si giudica
        // Prima si toglie di mezzo quella sbagliata: se poi la copia non riesce il compilatore usa la sua, che e' buona.
        bit = prove = 0; quando = 0; unlink(SEGNO); togli(DEST ".old", 4); if (!lstat(DEST, &s)) { DILLO("cartella non valida: la rifaccio\n"); if (rename(DEST, DEST ".old")) togli(DEST, 4); togli(DEST ".old", 4); }
        togli(DEST ".tmp", 4); if (!aspetto_copia_base(kit, DEST ".tmp") || !valida(kit, DEST ".tmp") || !scambia()) { DILLO("copia di base non riuscita: %d\n", errno); togli(DEST ".tmp", 4); return 1; } DILLO("aspetto di base pronto\n"); }
    if (bit == 7) return 0;      // completa: non si tocca piu', nemmeno se cambiano dischi o .nup durante una compilazione
    long long fa = (long long)time(0) - quando; if (prove >= 3 && fa >= 0 && fa < 600) return 0;      // dopo tre prove, una ogni dieci minuti
    int ok = trova(RADICE "/PortWorld", 2, nup, sizeof nup) || trova(RADICE, 0, nup, sizeof nup); for (int i = 0; i < 12 && !ok; i++) { char d[20]; snprintf(d, sizeof d, i < 8 ? "/mnt/usb%d" : "/mnt/ext%d", i < 8 ? i : i - 8); ok = trova(d, 3, nup, sizeof nup); }
    DILLO("ricerca: %s (%d voci, %d)\n", ok ? nup : "nessun .nup del gioco", voci, errno); if (!ok) return 0; if (stat(nup, &s)) return 1; long long eta = (long long)time(0) - (long long)s.st_mtime; if (eta >= 0 && eta < 30) { DILLO("file appena scritto (%lld s), aspetto\n", eta); return 0; }      // forse e' ancora in copia: si riprova al prossimo minuto
    DILLO("leggo %s\n", nup); togli(DEST ".tmp", 4); int e = aspetto_copia_base(kit, DEST ".tmp") ? aspetto_prepara(nup, kit, DEST ".tmp") : 0; if (e < 0) e = 0; DILLO("esito %d (7 = copertina, sfondo, musica)\n", e);
    // Si cambia solo se e' meglio di prima, se tutti i file sono interi e se il segno si riesce a scrivere (disco pieno: resta quella di prima).
    int meglio = (e & bit) == bit && e != bit && valida(kit, DEST ".tmp"); if (!segna(meglio ? e : bit, prove + 1)) { DILLO("spazio insufficiente: %d\n", errno); togli(DEST ".tmp", 4); return 1; }
    if (meglio && !scambia()) { DILLO("scambio non riuscito: %d\n", errno); unlink(SEGNO ".new"); togli(DEST ".tmp", 4); return 1; } conferma(); togli(DEST ".tmp", 4);
    if (meglio && e == 7) avviso("PortWorld 1.1: cover, background and music ready"); else if (prove == 2) avviso("PortWorld 1.1: some artwork was not found, the original one is used"); return 0;
}
