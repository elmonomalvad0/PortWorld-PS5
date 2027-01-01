#include <stdio.h>
#include <stdlib.h>
size_t scrivi_finto(const void *p, size_t a, size_t n, FILE *f) { static long long s = -2; if (s == -2) { const char *e = getenv("SPAZIO"); s = e ? atoll(e) : -1; } if (s < 0) return fwrite(p, a, n, f); size_t k = a * n > (size_t)s ? (size_t)s : a * n; s -= (long long)k; return fwrite(p, 1, k, f) / a; }
int sceKernelSendNotificationRequest(int a, void *r, size_t n, int b) { printf("AVVISO %s\n", (char *)r + 45); return 0; }
const unsigned char discos_elf[1] = {0}; const size_t discos_elf_len = 1;