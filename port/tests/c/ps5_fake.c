// The console, imitated on Linux x86-64, for the PS5 layer's host test (t_ps5_layer.c). Each call the layer makes to
// the console (ps5platform, libkernel, scePad, sceAudioOut, RADV's vk_icdGetInstanceProcAddr) does here what the
// console's documentation says, on Linux calls; the checks a wrong caller would fail on the console are kept:
// sceKernelMprotect refuses anything but whole 16 KiB pages, ps5_vrange_reserve_at anything but a 64 KiB multiple.
// What the tests script (pads, users) and what they read back (audio grains, Vulkan calls, refusals) is fake_*.
// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

#include "pthread_np.h"
#include "ps5_fake.h"
#include "ps5platform/kernel.h"
#include "ps5platform/shm.h"
#include "sys/umtx.h"

#define CPG 16384ul
#define UNIT 65536ul

// ---- logging (core/base and cpu/dispatch's, which the layer calls)
void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("[host] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void rt_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("FATAL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    fflush(stderr);
    _exit(70);
}

int gfx_window_shape(int *w, int *h) {   // gfx_window_ps5.c's, for sdl_ps5.c
    *w = 1920, *h = 1080;
    return 1;
}

// ---- libkernel: the futex, thread ids and names, affinity
int _umtx_op(void *obj, int op, unsigned long val, void *uaddr, void *uaddr2) {
    if (op == UMTX_OP_WAKE_PRIVATE)
        return syscall(SYS_futex, obj, FUTEX_WAKE_PRIVATE, val > INT_MAX ? INT_MAX : (int)val, NULL, NULL, 0) < 0 ? -1 : 0;
    if (op != UMTX_OP_WAIT_UINT_PRIVATE) return errno = EINVAL, -1;
    // a relative timeout: a struct timespec in uaddr2, its size in uaddr (FreeBSD's _umtx_time convention)
    if (uaddr && (uintptr_t)uaddr != sizeof(struct timespec)) return errno = EINVAL, -1;
    long r = syscall(SYS_futex, obj, FUTEX_WAIT_PRIVATE, (uint32_t)val, uaddr ? uaddr2 : NULL, NULL, 0);
    if (r < 0 && errno == EAGAIN) return 0;   // FreeBSD returns at once when the word differs
    return r < 0 ? -1 : 0;
}

int pthread_getthreadid_np(void) { return (int)syscall(SYS_gettid); }
void pthread_set_name_np(pthread_t thread, const char *name) {
    char n[16];
    snprintf(n, sizeof n, "%s", name);
    pthread_setname_np(thread, n);
}

int32_t scePthreadGetaffinity(pthread_t thread, uint64_t *mask) {
    cpu_set_t set;
    if (pthread_getaffinity_np(thread, sizeof set, &set)) return -1;
    *mask = 0;
    for (int i = 0; i < 64; i++)
        if (CPU_ISSET(i, &set)) *mask |= 1ull << i;
    return 0;
}

int32_t scePthreadSetaffinity(pthread_t thread, uint64_t mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64; i++)
        if (mask >> i & 1) CPU_SET(i, &set);
    return pthread_setaffinity_np(thread, sizeof set, &set) ? -1 : 0;
}

// ---- memory: reserved ranges (PROT_NONE), committed in 16 KiB pages, given back in 64 KiB units
volatile int fake_mprotect_refused;   // calls the console would refuse (not whole 16 KiB pages)

static int linux_prot(int ps5) {
    return (ps5 & PS5_SHM_READ ? PROT_READ : 0) | (ps5 & PS5_SHM_WRITE ? PROT_WRITE : 0);
}

int ps5_vrange_reserve(size_t bytes, void *hint, size_t alignment, void **base) {
    (void)hint;
    if (alignment < UNIT) alignment = UNIT;
    char *p = mmap(NULL, bytes + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return PS5_SHM_NO_PLACE;
    uintptr_t a = ((uintptr_t)p + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (a > (uintptr_t)p) munmap(p, a - (uintptr_t)p);
    munmap((char *)a + bytes, (uintptr_t)p + bytes + alignment - a - bytes);
    *base = (void *)a;
    return 0;
}

int ps5_vrange_reserve_at(void *address, size_t bytes) {
    if ((uintptr_t)address % UNIT) return PS5_SHM_BAD_REQUEST;
    void *p = mmap(address, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return PS5_SHM_NO_PLACE;
    if (p != address) return munmap(p, bytes), PS5_SHM_NO_PLACE;
    return 0;
}

int ps5_vrange_release(void *base, size_t bytes) { return munmap(base, bytes) ? -1 : 0; }

int ps5_vrange_commit(void *address, size_t bytes, int protection) {
    uintptr_t lo = (uintptr_t)address & ~(CPG - 1), hi = ((uintptr_t)address + bytes + CPG - 1) & ~(CPG - 1);
    return mprotect((void *)lo, hi - lo, linux_prot(protection)) ? -1 : 0;
}

int ps5_vrange_decommit(void *address, size_t bytes) {
    uintptr_t a = (uintptr_t)address, e = a + bytes;
    uintptr_t ulo = (a + UNIT - 1) & ~(UNIT - 1), uhi = e & ~(UNIT - 1);
    if (ulo < uhi) {   // whole units: back to reserved, zero at their next commit
        madvise((void *)ulo, uhi - ulo, MADV_DONTNEED);
        mprotect((void *)ulo, uhi - ulo, PROT_NONE);
    } else ulo = uhi = a;
    // the parts of units only partly inside: zeroed, kept as they are (whole 4 KiB pages: the guest's)
    uintptr_t parts[2][2] = {{a, ulo < e ? ulo : e}, {uhi > a ? uhi : a, e}};
    for (int i = 0; i < 2; i++) {
        uintptr_t lo = (parts[i][0] + 4095) & ~4095ul, hi = parts[i][1] & ~4095ul;
        if (lo < hi) madvise((void *)lo, hi - lo, MADV_DONTNEED);
    }
    return 0;
}

int32_t sceKernelMprotect(const void *address, size_t length, int protection) {
    if ((uintptr_t)address % CPG || length % CPG) {
        __atomic_add_fetch(&fake_mprotect_refused, 1, __ATOMIC_RELAXED);
        return -1;
    }
    return mprotect((void *)address, length, (protection & 1 ? PROT_READ : 0) | (protection & 2 ? PROT_WRITE : 0)) ? -1 : 0;
}

// The mapping holding address, from /proc/self/maps (open, read, close: callable from the fault handler)
static int maps_find(uintptr_t address, uintptr_t *start, uintptr_t *end, char perms[5], int exe_only) {
    static char buf[1 << 16];
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    char self[256] = "";
    if (exe_only) {
        ssize_t k = readlink("/proc/self/exe", self, sizeof self - 1);
        self[k > 0 ? k : 0] = 0;
    }
    for (char *line = buf; *line;) {
        char *next = strchr(line, '\n');
        if (next) *next = 0;
        unsigned long s, e;
        char p[5];
        if (sscanf(line, "%lx-%lx %4s", &s, &e, p) == 3) {
            int hit = exe_only ? p[2] == 'x' && strstr(line, self) != NULL : address >= s && address < e;
            if (hit) {
                *start = s, *end = e;
                memcpy(perms, p, 5);
                return 1;
            }
        }
        if (!next) break;
        line = next + 1;
    }
    return 0;
}

int32_t sceKernelQueryMemoryProtection(void *address, void **start, void **end, uint32_t *protection) {
    uintptr_t s, e;
    char p[5];
    if (!maps_find((uintptr_t)address, &s, &e, p, 0)) return -1;
    *start = (void *)s, *end = (void *)e;
    *protection = (p[0] == 'r' ? 1 : 0) | (p[1] == 'w' ? 2 : 0) | (p[2] == 'x' ? 4 : 0);
    return 0;
}

extern char __ehdr_start[];
uintptr_t plat_exe_base(void) { return (uintptr_t)__ehdr_start; }   // ps5_sys.c's

void ps5_exe_code(uintptr_t *lo, uintptr_t *hi) {   // ps5_sys.c's: here, this executable's code mapping
    char p[5];
    if (!maps_find(0, lo, hi, p, 1)) *lo = *hi = 0;
}

// ---- users and pads: fake_users[] signed in (fake_initial_user the one who started the title), each user's pad
// reading fake_pad[user] (a sample of 120 bytes the tests fill), handles 100 + user
int32_t fake_initial_user = 1;
int32_t fake_users[4] = {1, -1, -1, -1};
FakePadSample fake_pad[8];
uint8_t fake_vibration[8][2];

int sceUserServiceInitialize(const void *params) { return (void)params, 0; }
int sceUserServiceGetInitialUser(int32_t *user) { return *user = fake_initial_user, 0; }
int sceUserServiceGetLoginUserIdList(int32_t *list) { return memcpy(list, fake_users, sizeof fake_users), 0; }
int scePadInit(void) { return 0; }
int scePadOpen(int32_t user, int32_t type, int32_t index, const void *params) {
    (void)type, (void)index, (void)params;
    return user >= 0 && user < 8 ? 100 + user : -1;
}
int scePadGetHandle(int32_t user, int32_t type, int32_t index) { return scePadOpen(user, type, index, NULL); }
int scePadClose(int32_t handle) { return (void)handle, 0; }
int scePadSetVibrationMode(int32_t handle, int32_t mode) { return (void)handle, (void)mode, 0; }
int scePadSetVibration(int32_t handle, const void *motors) {
    if (handle < 100 || handle >= 108) return -1;
    memcpy(fake_vibration[handle - 100], motors, 2);
    return 0;
}
int scePadRead(int32_t handle, void *samples, int32_t capacity) {
    if (handle < 100 || handle >= 108 || capacity < 1) return -1;
    memcpy(samples, &fake_pad[handle - 100], sizeof(FakePadSample));
    return 1;
}

// ---- sound: the port takes grains of 256 stereo 16-bit frames at 48 kHz, each blocking for its length
int16_t fake_grains[FAKE_GRAINS][512];
volatile int fake_grain_count, fake_audio_closed;

int sceAudioOutInit(void) { return 0; }
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t grain, uint32_t rate, uint32_t format) {
    return user == 0xff && type == 0 && index == 0 && grain == 256 && rate == 48000 && format == 1 ? 5 : -1;
}
int sceAudioOutOutput(int32_t port, const void *samples) {
    if (port != 5) return -1;
    if (!samples) return 0;
    int k = __atomic_load_n(&fake_grain_count, __ATOMIC_ACQUIRE);
    if (k < FAKE_GRAINS) memcpy(fake_grains[k], samples, sizeof fake_grains[0]);
    __atomic_store_n(&fake_grain_count, k + 1, __ATOMIC_RELEASE);
    usleep(5333);   // 256 frames at 48 kHz
    return 0;
}
int sceAudioOutClose(int32_t port) { return port == 5 ? (fake_audio_closed = 1, 0) : -1; }

// ---- RADV's ICD entry: the global commands with no instance; with one, two device commands whose arguments the
// tests read back (fake_draw, fake_barrier); the rest unknown (NULL)
static VkResult VKAPI_CALL fake_create_instance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a,
                                                VkInstance *out) {
    (void)ci, (void)a;
    *out = (VkInstance)(uintptr_t)0x1234;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fake_enum_ext(const char *layer, uint32_t *count, VkExtensionProperties *props) {
    (void)layer, (void)props;
    *count = 3;
    return VK_SUCCESS;
}
uint64_t fake_draw[5], fake_barrier[10];
static void VKAPI_CALL fake_cmd_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    fake_draw[0] = (uint64_t)(uintptr_t)cb, fake_draw[1] = vc, fake_draw[2] = ic, fake_draw[3] = fv, fake_draw[4] = fi;
}
static void VKAPI_CALL fake_cmd_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                        VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb,
                                        const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *i) {
    uint64_t v[10] = {(uint64_t)(uintptr_t)cb, src, dst, dep, nm, (uint64_t)(uintptr_t)m, nb, (uint64_t)(uintptr_t)b,
                      ni, (uint64_t)(uintptr_t)i};
    memcpy(fake_barrier, v, sizeof v);
}

PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)fake_create_instance;
    if (!strcmp(name, "vkEnumerateInstanceExtensionProperties")) return (PFN_vkVoidFunction)fake_enum_ext;
    if (!instance) return NULL;
    if (!strcmp(name, "vkCmdDraw")) return (PFN_vkVoidFunction)fake_cmd_draw;
    if (!strcmp(name, "vkCmdPipelineBarrier")) return (PFN_vkVoidFunction)fake_cmd_barrier;
    return NULL;
}

void ps5_shm_live(struct ps5_shm_stats *stats) { memset(stats, 0, sizeof *stats); }   // only read for the log

int32_t sceKernelVirtualQuery(const void *addr, int flags, void *info, size_t size) {   // only the fatal report walks it
    (void)addr, (void)flags, (void)info, (void)size;
    return -1;
}
// direct memory as the 2 MiB guest blocks use it (ps5_mem.c big_back): allocations are tokens, a fixed map is an
// anonymous read-write mapping at that address, a fixed reservation an inaccessible one
static int64_t fake_phys = 1ll << 30;
int64_t sceKernelGetDirectMemorySize(void) { return 16ll << 30; }
int32_t sceKernelAvailableDirectMemorySize(int64_t a, int64_t b, size_t c, int64_t *d, size_t *e) {
    (void)a, (void)b, (void)c;
    *d = 0, *e = 8ull << 30;
    return 0;
}
int32_t sceKernelAllocateDirectMemory(int64_t a, int64_t b, size_t len, size_t align, int type, int64_t *phys) {
    (void)a, (void)b, (void)type;
    fake_phys = (fake_phys + (int64_t)align - 1) & ~((int64_t)align - 1);
    *phys = fake_phys, fake_phys += (int64_t)len;
    return 0;
}
int32_t sceKernelMapDirectMemory(void **at, size_t len, int prot, int flags, int64_t phys, size_t align) {
    (void)phys, (void)align;
    void *p = mmap(*at, len, (prot & 1 ? PROT_READ : 0) | (prot & 2 ? PROT_WRITE : 0),
                   MAP_PRIVATE | MAP_ANONYMOUS | (flags & 0x10 ? MAP_FIXED : 0), -1, 0);
    if (p == MAP_FAILED) return -1;
    if (prot & 2) memset(p, 0x5c, len);   // as the console's: direct memory holds what an earlier owner left, not zeros
    *at = p;
    return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t a, size_t b) { (void)a, (void)b; return 0; }
int32_t sceKernelMunmap(void *a, size_t b) { return munmap(a, b) ? -1 : 0; }
int32_t sceKernelReserveVirtualRange(void **at, size_t len, int flags, size_t align) {
    (void)align;
    void *p = mmap(*at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (flags & 0x10 ? MAP_FIXED : 0), -1, 0);
    if (p == MAP_FAILED) return -1;
    *at = p;
    return 0;
}
int sceKernelUsleep(unsigned us) { return usleep(us); }
const char *cfg_get(const char *name) { return getenv(name); }   // the layer reads a few settings (ps5_mem.c)
