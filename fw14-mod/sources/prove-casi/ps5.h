// Sostituti per provare principale.c sul PC. La radice e' la cartella "data" di quella corrente.
#pragma once
#define RADICE "data"
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <direct.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define DILLO(...) printf("[aspetto] " __VA_ARGS__)
#define LOCK_EX 0
#define LOCK_NB 0
#define flock(a, b) 0
#define PROT_READ 0
#define PROT_WRITE 0
#define MAP_ANON 0
#define MAP_PRIVATE 0
#define MAP_FAILED ((void *)-1)
#define mmap(a, n, b, c, d, e) malloc(n)
#define munmap(p, n) free(p)
#define lstat stat
#define fsync(d) 0
#define fprintf(f, ...) (getenv("SEGNO_PIENO") ? -1 : fprintf(f, __VA_ARGS__))
static inline int trova_kit(char *p, size_t n) { struct stat s; snprintf(p, n, "%s", getenv("KIT")); char q[500]; snprintf(q, 500, "%s/portworld.ini", p); return !stat(q, &s); }
static inline int al_caricatore(const unsigned char *b, size_t n) { return 1; }