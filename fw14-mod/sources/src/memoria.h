// Memoria: blocchi grandi con mmap (restituiti subito), piccoli da un'arena unica.
static unsigned char *arena; static size_t usata; enum { ARENA = 96 << 20, GRANDE = 1 << 18 };
void *pw_malloc(size_t n) { n = (n + 31) & ~(size_t)15; if (n >= GRANDE) { size_t z = (n + 0x3fff) & ~(size_t)0x3fff; size_t *p = mmap(0, z, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); if (p == MAP_FAILED) return 0; p[0] = z; p[1] = 1; return p + 2; }
    if (!arena) { void *p = mmap(0, ARENA, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); if (p == MAP_FAILED) return 0; arena = p; } if (usata + n > ARENA) return 0; size_t *p = (size_t *)(arena + usata); usata += n; p[0] = n; p[1] = 0; return p + 2; }
void pw_free(void *q) { size_t *p = q; if (p && p[-1]) munmap(p - 2, p[-2]); }
void *pw_calloc(size_t a, size_t b) { void *p = b && a > (size_t)-1 / b ? 0 : pw_malloc(a * b); if (p) memset(p, 0, a * b); return p; }
void *pw_realloc(void *q, size_t n) { if (!q) return pw_malloc(n); size_t v = ((size_t *)q)[-2] - 16; if (n <= v) return q; void *p = pw_malloc(n); if (p) memcpy(p, q, v), pw_free(q); return p; }
