// SPDX-License-Identifier: GPL-3.0-or-later
// PortWorld-PS5, correzione per il firmware 14.x: la tabella di dispatch e' riservata a richiesta (ps5_lazy_alloc),
// e la protezione in sola lettura fallisce se alcune sue pagine non sono ancora presenti. Qui si rendono presenti
// prima di proteggerla. La protezione resta attiva e un suo fallimento continua a fermare il gioco.
typedef __SIZE_TYPE__ size_t;
#define HID __attribute__((visibility("hidden")))
HID int ps5_lazy_back(void *p, size_t off, size_t n);
HID int plat_mem_protect(void *p, size_t n, int prot);
HID int pw_dispatch_prot(void *p, size_t n, int prot) {
    ps5_lazy_back(p, 0, n);
    return plat_mem_protect(p, n, prot);
}