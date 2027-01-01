// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
int sceKernelDebugOutText(int, const char *);
#define DILLO(...) do { char m_[600]; snprintf(m_, sizeof m_, "[aspetto] " __VA_ARGS__); sceKernelDebugOutText(0, m_); } while (0)
// Cartella del kit del compilatore, vista da fuori della sua sandbox.
static inline int trova_kit(char *p, size_t n) {
    struct stat s;
#ifdef KIT_PROVA      // solo per le prove senza aprire il compilatore
    if (!stat(KIT_PROVA "/portworld.ini", &s)) { snprintf(p, n, "%s", KIT_PROVA); return 1; }
#endif
    for (int i = 0; i < 100; i++) { char q[256]; snprintf(q, sizeof q, "/mnt/sandbox/PPSA99181_%03d/app0/kit/titulo/portworld.ini", i); if (!stat(q, &s)) { snprintf(p, n, "/mnt/sandbox/PPSA99181_%03d/app0/kit/titulo", i); return 1; } } if (!stat("/mnt/sandbox/pfsmnt/PPSA99181-app0/kit/titulo/portworld.ini", &s)) { snprintf(p, n, "/mnt/sandbox/pfsmnt/PPSA99181-app0/kit/titulo"); return 1; } return 0;
}
static inline int al_caricatore(const unsigned char *b, size_t n) {
    int s = socket(AF_INET, SOCK_STREAM, 0); if (s < 0) return 0; struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_len = sizeof a; a.sin_family = AF_INET; a.sin_port = htons(9021); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int si = 1; setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &si, sizeof si); struct timeval tv = {10, 0}; setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv); int ok = !connect(s, (struct sockaddr *)&a, sizeof a); size_t k = 0; while (ok && k < n) { ssize_t w = send(s, b + k, n - k, 0); if (w <= 0) ok = 0; else k += (size_t)w; }
    if (ok) shutdown(s, SHUT_WR); close(s); return ok;
}