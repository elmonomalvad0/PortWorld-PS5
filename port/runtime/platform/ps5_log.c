// PS5: the log has to outlive a hang (2026-11-18: "the log matters a lot, it must leave a lot of information before a
// hang"). The runtime already writes every log line straight to logs/mkw.log with write() (core/boot/main.c rt_log_raw, no
// stdio buffer), so a dead process loses nothing; a frozen console can still lose what sat in the kernel's cache. Three
// additions, PS5 only:
//   1. a thread fsyncs the append files (the log) every 200 ms when something was written, and title_exit fsyncs them last;
//   2. a heartbeat line every second: uptime, frames presented, flexible memory free. A log whose heartbeat goes on while
//      the game is silent is a game deadlock; one where everything stops at once is a console or GPU hang;
//   3. every log line also goes out as a UDP datagram to the Mac named in <data folder>/log_udp ("IP:port", written by
//      ps5/toolchain/ftp_install.sh; ps5/toolchain/udp_log.py receives), so the last lines leave the console the moment
//      they are written, whatever reaches the drive. Datagrams are sent without waiting and may drop; the file stays the record.
// SPDX-License-Identifier: MIT
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/shm.h>

#include "ps5_int.h"

void rt_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // core/base/host.h
uint64_t frame_now(void);
extern volatile uint64_t rt_hitch[3];   // vk_backend.c: presents after a gap of > 33.4 / 50 / 100 ms
void rt_log_raw(const char *p, size_t n);   // core/boot/main.c
uint64_t plat_now_ns(void);                // platform.h
void ps5_log_mirror(const char *p, size_t n);
uint32_t ps5_big_blocks(void);
void kern_threads_log(const char *why);                                      // core/kernel/kernel_dump.c                                              // ps5_mem.c: guest memory in 2 MiB blocks                                                   // gfx/vk/diag/vk_dump.c: frames presented + 1
int32_t sceKernelAvailableFlexibleMemorySize(size_t *available);   // ps5platform/kernel.h
int sceKernelUsleep(unsigned microseconds);

// ---- 1. the append files, flushed to the drive
enum { SYNC_FDS = 8 };
static int g_sync_fd[SYNC_FDS];
static int g_sync_n;
static uint64_t g_sync_writes, g_sync_done;

void ps5_log_track(int fd) {   // ps5_fs.c plat_append_open
    int i = __atomic_fetch_add(&g_sync_n, 1, __ATOMIC_RELAXED);
    if (i < SYNC_FDS) __atomic_store_n(&g_sync_fd[i], fd + 1, __ATOMIC_RELEASE);
}

void ps5_log_wrote(void) { __atomic_fetch_add(&g_sync_writes, 1, __ATOMIC_RELAXED); }   // ps5_fs.c plat_append_write

void ps5_log_sync(void) {
    int n = __atomic_load_n(&g_sync_n, __ATOMIC_RELAXED);
    for (int i = 0; i < n && i < SYNC_FDS; i++) {
        int fd = __atomic_load_n(&g_sync_fd[i], __ATOMIC_ACQUIRE) - 1;
        if (fd >= 0) fsync(fd);   // a closed descriptor fails with EBADF, harmlessly
    }
}

// ---- 3. UDP copy of every line
static int g_udp = -1;
static struct sockaddr_in g_udp_to;

void ps5_log_mirror(const char *p, size_t n) {   // core/boot/main.c rt_log_raw
    int s = __atomic_load_n(&g_udp, __ATOMIC_ACQUIRE);
    if (s >= 0 && n) sendto(s, p, n, MSG_DONTWAIT, (const struct sockaddr *)&g_udp_to, sizeof g_udp_to);
}

static void udp_open(const char *root) {
    int rt_player_mode(void);
    if (rt_player_mode()) return;   // player mode: no UDP copy
    char path[96], line[64] = {0};
    snprintf(path, sizeof path, "%s/log_udp", root);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char *ok = fgets(line, sizeof line, f);
    fclose(f);
    char *colon = ok ? strchr(line, ':') : NULL;
    if (!colon) return;
    *colon = 0;
    int port = atoi(colon + 1);
    memset(&g_udp_to, 0, sizeof g_udp_to);
    g_udp_to.sin_family = AF_INET;
    g_udp_to.sin_port = htons((uint16_t)port);
    if (port <= 0 || port > 65535 || inet_pton(AF_INET, line, &g_udp_to.sin_addr) != 1) {
        rt_logf("ps5: log_udp: bad address in %s\n", path);
        return;
    }
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        rt_logf("ps5: log_udp: socket failed (%d)\n", errno);
        return;
    }
    __atomic_store_n(&g_udp, s, __ATOMIC_RELEASE);
    char hello[128];
    int k = snprintf(hello, sizeof hello, "[ps5] log over UDP to %s:%d\n", line, port);
    ps5_log_mirror(hello, (size_t)k);
}

// ---- 2. heartbeat, and the flusher of 1
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void *log_thread(void *arg) {
    (void)arg;
    double t0 = now_s(), beat = t0, moved = t0;
    uint64_t last_frames = 0;
    int dumped = 0;
    for (;;) {
        sceKernelUsleep(200000);
        double t = now_s();
        int rt_player_mode(void);
        if (t - beat >= 1.0) {
            if (rt_player_mode()) {   // player mode: only what the game needs from this tick; no beat, reports or probes
                beat = t;
                static int pm_reclaim;
                if (!pm_reclaim && frame_now() > 120) pm_reclaim = 1, ps5_reclaim_start();
                void ps5_zero_scan(double at_s);   // its own switch, PW_PS5_ZERO_SCAN (off by default)
                static double pm_scan = 60.0;
                if (t - t0 >= pm_scan) pm_scan += 60.0, ps5_zero_scan(t - t0);
                goto beat_done;
            }
            beat = t;
            size_t flex = 0;
            sceKernelAvailableFlexibleMemorySize(&flex);
            struct ps5_shm_stats st;
            void ps5_shm_live_cached(struct ps5_shm_stats *out);   // ps5_sys.c: P26, at most every 30 s
            ps5_shm_live_cached(&st);
            // the beat goes straight to the Mac first, and to the file only while no log write is stuck (a stuck one
            // holds stderr's lock: the beat would wait behind it and the Mac would hear nothing)
            extern volatile uint64_t rt_log_write_since, rt_log_write_tid;   // core/boot/main.c
            // since the last beat: 64 KiB units of game memory backed (count, ms, longest us), dropped, and big_lock waits
            // (ps5_mem.c ps5_unit_stats), after the hitches so the tools that read the beat read it as before
            void ps5_unit_stats(uint64_t s[6]);
            uint64_t ps5_largest_free_mib(void);
            static uint64_t us_prev[6];
            uint64_t us[6];
            ps5_unit_stats(us);
            char beat_line[384];
            int bn = snprintf(beat_line, sizeof beat_line,
                              "[ps5] alive %.1f s, frames %llu, flexible free %zu MiB, committed %llu MiB + %u blocks of 2 MiB; "
                              "hitches >33/50/100 ms %llu/%llu/%llu; units +%llu in %.2f ms (max %llu us), dropped +%llu, "
                              "big_lock waits +%llu (%.2f ms); largest free block %llu MiB\n",
                              t - t0, (unsigned long long)(frame_now() - 1), flex >> 20,
                              (unsigned long long)(st.committed_bytes >> 20), ps5_big_blocks(),
                              (unsigned long long)rt_hitch[0], (unsigned long long)rt_hitch[1],
                              (unsigned long long)rt_hitch[2], (unsigned long long)(us[0] - us_prev[0]),
                              (us[1] - us_prev[1]) / 1e6, (unsigned long long)(us[2] / 1000),
                              (unsigned long long)(us[3] - us_prev[3]), (unsigned long long)(us[4] - us_prev[4]),
                              (us[5] - us_prev[5]) / 1e6, (unsigned long long)ps5_largest_free_mib());
            memcpy(us_prev, us, sizeof us);
            {   // (Port World) M1: the direct memory's fragmentation, once a minute (the beat comes every second)
                uint64_t ps5_direct_free_mib(uint64_t *pieces, uint64_t *guest_low_mib, uint64_t *guest_mib);
                void ps5_mem_probe_log(void);
                void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
                static int m1_tick, probe_done;
                if (++m1_tick % 60 == 1) {
                    uint64_t pieces = 0, low = 0, gm = 0, fr = ps5_direct_free_mib(&pieces, &low, &gm);
                    rt_log("ps5: M1 memoria directa libre %llu MiB en %llu trozos (mayor %llu MiB); bloques del juego %u MiB "
                           "desde %llu MiB", (unsigned long long)fr, (unsigned long long)pieces,
                           (unsigned long long)ps5_largest_free_mib(), (unsigned)gm, (unsigned long long)low);
                }
                if (!probe_done && t - t0 >= 140.0) {
                    probe_done = 1;
                    ps5_mem_probe_log();
                }
                static int reclaim_started;
                if (!reclaim_started && frame_now() > 120) {
                    reclaim_started = 1;
                    ps5_reclaim_start();
                }
            }
            {   // (Port World) P27 visible: RADV's own stderr never reaches this log; its counters, every 10 s when they
                // move (radv_ps5_pieces_stats exists only in the RADV built with the P27 patch: weak, absent = no line)
                extern void radv_ps5_pieces_stats(uint64_t out[11]) __attribute__((weak));
                void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // core/base/host.h
                static uint64_t p27_prev[11];
                static int p27_tick;
                if (radv_ps5_pieces_stats && ++p27_tick % 10 == 0) {
                    uint64_t p[11];
                    radv_ps5_pieces_stats(p);
                    if (p27_tick == 10 || memcmp(p, p27_prev, sizeof p)) {
                        static const char *const ub[3] = {"sin leer", "APAGADO", "encendido"};
                        rt_log("ps5: P27 (RADV en piezas, %s): reservas contiguas rechazadas %llu (con P27 apagado %llu, "
                               "ventana 32 bits %llu); piezas fallidas: sin granulos virtuales %llu, sin rango %llu, "
                               "sin memoria fisica %llu, sin mapear %llu; reservas hechas en piezas %llu, vivas %llu piezas "
                               "%llu MiB",
                               ub[p[10] < 3 ? p[10] : 0], (unsigned long long)p[0], (unsigned long long)p[1],
                               (unsigned long long)p[2], (unsigned long long)p[3], (unsigned long long)p[4],
                               (unsigned long long)p[5], (unsigned long long)p[6], (unsigned long long)p[7],
                               (unsigned long long)p[8], (unsigned long long)p[9]);
                        memcpy(p27_prev, p, sizeof p);
                    }
                }
            }
            uint64_t ws = __atomic_load_n(&rt_log_write_since, __ATOMIC_RELAXED), now_ns = plat_now_ns();
            if (ws && now_ns - ws > 2000000000ull) {
                char stuck[160];
                int sn = snprintf(stuck, sizeof stuck, "[ps5] a log write stuck for %.1f s on thread %llu: beat not written to the file\n",
                                  (now_ns - ws) / 1e9, (unsigned long long)rt_log_write_tid);
                ps5_log_mirror(beat_line, (size_t)bn);
                ps5_log_mirror(stuck, (size_t)sn);
            } else {
                rt_log_raw(beat_line, (size_t)bn);
            }
            { void ps5_zero_scan(double at_s);   // ps5_mem.c, PW_PS5_ZERO_SCAN=1: once a minute
              static double next_scan = 60.0;
              if (t - t0 >= next_scan) next_scan += 60.0, ps5_zero_scan(t - t0); }
            { void ps5_threads_report(double at_s);   // ps5.c: the busiest threads every 30 s
              static double next_rep = 30.0;
              if (t - t0 >= next_rep) next_rep += 30.0, ps5_threads_report(t - t0); }
            // the guest threads, once, when no frame has come for 20 s: a hang with no fatal says where it is
            uint64_t f = frame_now() - 1;
            if (f != last_frames) last_frames = f, moved = t;
            else if (!dumped && t - moved >= 20.0) {
                dumped = 1;
                kern_threads_log(f ? "no new frame for 20 s" : "no frame yet after 20 s");
                {   // (fase 2) the runtime's side of a hang: who holds the texture lock, and the present queue
                    void vk_tex_lock_owner(uint32_t *, uint32_t *) __attribute__((weak));
                    void vk_present_state(int *, int *) __attribute__((weak));
                    const char *ps5_thread_name(uint32_t tid, char *out, size_t n);
                    uint32_t own = 0, dep = 0;
                    int pp = -1, pb = -1;
                    char nm[32];
                    if (vk_tex_lock_owner) vk_tex_lock_owner(&own, &dep);
                    if (vk_present_state) vk_present_state(&pp, &pb);
                    rt_logf("hang: tex_lock owner %u (%s) depth %u; present pending %d busy %d\n", own,
                            own ? ps5_thread_name(own, nm, sizeof nm) : "free", dep, pp, pb);
                }
                ps5_log_sync();
            }
        beat_done:;
        }
        // PW_PS5_LOG_FSYNC_MS (default 200): how often the log is forced to the drive while lines come; 0 never (only at
        // the end and before a crash report). The drive also holds the game's data: a test of whether the periodic
        // fsync makes the regular frames over 33 ms (p92, 2026-11-19: 3.5 % of frames, ~2 a second, in every circuit).
        static double sync_every = -1, synced;
        if (sync_every < 0) {
            const char *cfg_get(const char *name);
            const char *e = cfg_get("PW_PS5_LOG_FSYNC_MS");
            sync_every = e && *e ? atof(e) / 1000.0 : 0.2;
            rt_logf("ps5: log fsync %s (PW_PS5_LOG_FSYNC_MS)\n", sync_every > 0 ? "periodic" : "only at the end");
        }
        uint64_t w = __atomic_load_n(&g_sync_writes, __ATOMIC_RELAXED);
        if (w != g_sync_done && sync_every > 0 && t - synced >= sync_every) {
            g_sync_done = w, synced = t;
            ps5_log_sync();
        }
    }
    return NULL;
}

void ps5_log_start(const char *root) {   // ps5_sys.c ps5_boot, once the data folder is known
    udp_open(root);
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64 << 10);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int e = pthread_create(&th, &a, log_thread, NULL);
    pthread_attr_destroy(&a);
    if (e) rt_logf("ps5: log thread failed (%d): no heartbeat, no periodic fsync\n", e);
}
