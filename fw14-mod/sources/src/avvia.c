// SPDX-License-Identifier: GPL-3.0-or-later
// Prende il posto di assets/discos.elf: passa al caricatore il programma vero, che nel PKG sta in kit/titulo/sce_sys/pic1.dds
// dopo l'immagine (posizione POS); la lunghezza si ricava dall'intestazione ELF.
#include <stdlib.h>
#include "ps5.h"
#define POS 0x200000
int main(void) {
    char p[300]; if (!trova_kit(p, 200)) { DILLO("kit non trovato\n"); return 1; } strcat(p, "/sce_sys/pic1.dds");
    unsigned char h[64]; int f = open(p, O_RDONLY); if (f < 0 || pread(f, h, 64, POS) != 64 || memcmp(h, "\177ELF", 4)) { DILLO("%s: %d\n", p, errno); return 1; }
    unsigned long long sh; memcpy(&sh, h + 40, 8); size_t n = (size_t)sh + (size_t)(h[58] | h[59] << 8) * (h[60] | h[61] << 8), k = 0; if (n < 64 || n > 6 << 20) { DILLO("programma non valido\n"); return 1; }
    unsigned char *b = malloc(n); while (b && k < n) { ssize_t q = pread(f, b + k, n - k, POS + (off_t)k); if (q <= 0) break; k += (size_t)q; } close(f);
    if (!b || k != n || !al_caricatore(b, n)) { DILLO("programma non avviato (%zu byte, %d)\n", k, errno); return 1; } return 0;
}