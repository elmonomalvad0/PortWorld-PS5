// (ps5) What the parts of the PS5 platform layer share (ps5.c, ps5_sync.c, ps5_fs.c, ps5_mem.c, ps5_sys.c).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

void alt_stack(void);   // ps5.c: a signal stack for the calling thread (the fault handler in ps5_mem.c runs on it)
// ps5_mem.c: n bytes of address space backed a 64 KiB unit at a time on first access, above `guard` bytes that stay
// inaccessible (an overflow faults); zero; NULL on failure. ps5_lazy_free gives back the whole reservation.
void *ps5_lazy_alloc(size_t n, size_t guard);
void ps5_lazy_free(void *p);
void ps5_lazy_name(void *p, const char *name);   // names a lazy region for the crash report (a thread's stack)
void ps5_ww_prepare(uint64_t addr, uint64_t n);   // before a kernel write into guest memory (pread, recv)
void ps5_ww_note(uint64_t addr, uint64_t n);      // guest memory written by the runtime or the kernel (soft write watch)
int ps5_lazy_back(void *p, size_t off, size_t n);
extern char ps5_lazy_why[96];   // why the last ps5_lazy_alloc/ps5_lazy_back failed (for the log)
int ps5_lazy_slots(void);       // lazy regions in use   // back [p+off, p+off+n) now: 1 when all of it is backed
// ps5_sys.c: the executable's code as the console maps it, [*lo, *hi); 0, 0 when unknown. Not from a signal handler.
void ps5_exe_code(uintptr_t *lo, uintptr_t *hi);
// The machine context of a signal: the console's FreeBSD layout (ps5platform/context.h puts uc_mcontext where its kernel
// does). The layer's host test (port/tests/c/t_ps5_layer.c, on Linux x86-64) defines its own before this header.
#ifndef PS5_UC_PC
#define PS5_UC_PC(u) ((u)->uc_mcontext.mc_rip)
#define PS5_UC_SP(u) ((u)->uc_mcontext.mc_rsp)
#define PS5_UC_ERR(u) ((u)->uc_mcontext.mc_err)   // x86's page-fault code: 2 a write, 16 an instruction fetch
#endif

void rt_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // core/base/host.h: stderr + logs/mkw.log

// ps5_log.c: the log outlives a hang (periodic fsync, heartbeat, UDP copy)
void ps5_log_track(int fd);              // an append file to fsync
void ps5_log_wrote(void);                // something was appended
void ps5_log_sync(void);                 // fsync the append files now
void ps5_log_start(const char *root);
void ps5_vrange_pregrow(void);          // ps5_sys.c: grow libps5platform's unit table before the game needs it    // heartbeat + flusher thread; UDP copy when <root>/log_udp names a Mac
void ps5_mem_ensure_resident(uint64_t addr, uint64_t n);   // ps5_mem.c: restore parked/zero/packed units before syscall/GPU
void ps5_mem_gpu_pin(uint64_t addr, uint64_t n, int delta); // ps5_mem.c: pin/unpin GPU-imported ranges (delta +1 / -1)
void ps5_reclaim_start(void);                              // ps5_mem.c: start background cold-unit park/zero/zstd thread
void ps5_heap_stats_cached(uint64_t *in_use_mib, uint64_t *mapped_mib, uint32_t *segs); // ps5_sys.c: cached heap stats

