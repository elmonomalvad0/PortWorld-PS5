#pragma once
#include <stddef.h>
#include <stdint.h>
uint8_t *musica_at9(const uint8_t *bwav, size_t len, size_t *out_len, int *avanzi);
int aspetto_prepara(const char *nup, const char *kit, const char *dest);   // bit: 1 copertina, 2 sfondo, 4 musica; -1 errore
int aspetto_copia_base(const char *kit, const char *dest);
int aspetto_e_mkw(const char *nup);
