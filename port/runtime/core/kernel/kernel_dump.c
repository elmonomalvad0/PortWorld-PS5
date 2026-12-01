// The guest threads now: for a hang with no fatal, where every thread is and what it waits on (PS5 console runs
// 21-24, 2026-11-18: the game stopped before its first frame, the process alive and no line saying why).
// kern_threads_log() writes one line a thread; it reads without the kernel lock (a snapshot for a stuck process,
// where taking G could hang the report too).
#include <stdio.h>

#include "kernel_int.h"

void kern_threads_log(const char *why) {
    char a[96], b[96];
    rt_logf("kernel: threads (%s):\n", why);
    int n = 0;
    for (RtThread *t = __atomic_load_n(&g_all, __ATOMIC_ACQUIRE); t && n < 256; t = t->all, n++) {
        const Cpu *c = t->cur ? t->cur : t->cpu;
        rt_logf("  thread %#x id %llu prio %d core %d%s: wait kind %d on %#llx (addr %#llx), host depth %d, last svc %#x, "
                "pc %s, lr %s\n", t->handle, (unsigned long long)t->id, t->prio, t->cur_core, t->exited ? " exited" : "",
                t->wkind, (unsigned long long)t->wobj, (unsigned long long)t->waddr, t->host_depth, t->dg_svc,
                c ? ldr_describe(c->pc, a, sizeof a) : "?", c ? ldr_describe(c->x[30], b, sizeof b) : "?");
        // a thread that holds a core: where its host code is, sampled 4 times, and the code words on its stack
        // (mkw+offset for llvm-addr2line on mkw.elf). c->pc only moves at calls, so it cannot say where a loop is.
        if (t->hthr && t->cur_core >= 0) {
            uint64_t exe = plat_exe_base();
            for (int k = 0; k < 4; k++) {
                uint64_t rip = 0, rsp = 0;
                if (!plat_intr_stop(t->hthr, &rip, &rsp)) {
                    rt_logf("    sample %d: did not stop (blocked in the system)\n", k);
                    continue;
                }
                char line[600];
                int m = snprintf(line, sizeof line, "    sample %d: rip mkw+%#llx; stack code:", k,
                                 (unsigned long long)(rip - exe));
                const uint64_t *w = (const uint64_t *)(uintptr_t)rsp;
                for (int i = 0, got = 0; i < 2048 && got < 16 && m < (int)sizeof line - 24; i++) {
                    if (!plat_mem_readable((uint64_t)(uintptr_t)(w + i), 8)) break;
                    if (w[i] > exe && w[i] - exe < 0xd000000ull)
                        m += snprintf(line + m, sizeof line - m, " %#llx", (unsigned long long)(w[i] - exe)), got++;
                }
                plat_intr_resume(t->hthr, 0);
                rt_logf("%s\n", line);
                plat_sleep_ms(20);
            }
        }
    }
}
