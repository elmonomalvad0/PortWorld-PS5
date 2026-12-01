// The PS5 platform layer (runtime/platform/ps5*.c, sdl_ps5.c) run on Linux x86-64 against an imitation of the console
// (ps5_fake.c): the layer's own logic (locks, threads, fibers, the memory model, the Vulkan jumps, the pads and the
// sound) without a console. What the console does itself (its kernel, scePad, sceAudioOut, RADV) is not tested here.
//   t_ps5_layer <test>      tests: sync threads fibers mem vk vk-stub pad audio
// Each prints "ok <test>" and exits 0, or names the failed check and exits 1 (vk-stub: the stub's fatal, exit 70).
// SPDX-License-Identifier: GPL-3.0-or-later
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#include <vulkan/vulkan.h>

#include "platform.h"
#include "ps5_fake.h"
#include "ps5_int.h"   // ps5_lazy_alloc/free: the threads test checks the reaper gave the stacks back

static int failed;
#define CHECK(cond, what)                                                                                              \
    do {                                                                                                               \
        if (!(cond)) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, what), failed = 1;                       \
    } while (0)

// ---- sync: the futex lock under contention, readers with a writer, condition signal and timeout
static PlatMutex mx = PLAT_MUTEX_INIT;
static PlatCond cv = {0};
static volatile uint64_t counter;
static volatile int flag;

static void bump(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        plat_mutex_lock(&mx);
        counter++;
        plat_mutex_unlock(&mx);
    }
}

static void reader(void *arg) {
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        plat_mutex_lock_shared(&mx);
        uint64_t a = counter;
        sched_yield();
        CHECK(a == counter, "a writer changed the counter while a reader held the lock");
        plat_mutex_unlock_shared(&mx);
    }
}

static void signaller(void *arg) {
    (void)arg;
    plat_sleep_ms(30);
    plat_mutex_lock(&mx);
    flag = 1;
    plat_cond_signal(&cv);
    plat_mutex_unlock(&mx);
}

static void test_sync(void) {
    PlatThread *t[8];
    for (int i = 0; i < 8; i++) t[i] = plat_thread_new(bump, NULL, "bump");
    for (int i = 0; i < 8; i++) plat_thread_join(t[i]);
    CHECK(counter == 800000, "8 threads x 100000 increments under the lock");

    for (int i = 0; i < 4; i++) t[i] = plat_thread_new(reader, NULL, "reader");
    for (int i = 4; i < 6; i++) t[i] = plat_thread_new(bump, NULL, "writer");
    for (int i = 0; i < 6; i++) plat_thread_join(t[i]);
    CHECK(counter == 1000000, "writers among readers");

    uint64_t t0 = plat_now_ns();
    plat_mutex_lock(&mx);
    int r = plat_cond_wait_ns(&cv, &mx, 50000000);   // nobody signals: a timeout after ~50 ms
    plat_mutex_unlock(&mx);
    uint64_t waited = plat_now_ns() - t0;
    CHECK(r == 0, "plat_cond_wait_ns reports the timeout");
    CHECK(waited >= 45000000 && waited < 500000000, "the timeout lasts about 50 ms");

    PlatThread *s = plat_thread_new(signaller, NULL, "signal");
    plat_mutex_lock(&mx);
    while (!flag) CHECK(plat_cond_wait_ns(&cv, &mx, 2000000000) || flag, "a signal within 2 s");
    plat_mutex_unlock(&mx);
    plat_thread_join(s);

    t0 = plat_now_ns();
    plat_sleep_ns(3000000);
    waited = plat_now_ns() - t0;
    CHECK(waited >= 3000000 && waited < 20000000, "plat_sleep_ns(3 ms)");
}

// ---- threads: names, a timed join, the processor count
static void sleeper(void *arg) { plat_sleep_ms((uint32_t)(uintptr_t)arg); }

// Guest threads' stacks (ps5.c plat_thread_new_ex): 256 MiB reserved, backed as touched. 300 detached threads, more
// than the 256 lazy slots, each 2 MiB deep: they all run, and the reaper frees their stacks (slots free again after).
static void deep(int n, volatile char *sink);
static volatile int deep_done;
static void deep_thread(void *arg) {
    volatile char sink = 0;
    deep((int)(uintptr_t)arg, &sink);
    __atomic_fetch_add(&deep_done, 1, __ATOMIC_RELEASE);
}

static void deep_threads(void) {
    int started = 0;
    for (int i = 0; i < 300; i++) {
        started += plat_thread_spawn(deep_thread, (void *)(uintptr_t)512, "deep", 256ull << 20);
        while (__atomic_load_n(&deep_done, __ATOMIC_ACQUIRE) < i + 1 - 8) plat_sleep_ms(1);   // at most 8 at once
    }
    uint64_t t0 = plat_now_ns();
    while (__atomic_load_n(&deep_done, __ATOMIC_ACQUIRE) < started && plat_now_ns() - t0 < 10000000000ull) plat_sleep_ms(1);
    CHECK(started == 300 && deep_done == 300, "300 detached threads with 256 MiB lazy stacks, 2 MiB deep each");
    plat_sleep_ms(300);   // the reaper's joins
    void *p[200];
    int got = 0;
    for (int i = 0; i < 200; i++) got += (p[i] = ps5_lazy_alloc(1 << 20, 1)) != NULL;
    for (int i = 0; i < 200; i++)
        if (p[i]) ps5_lazy_free(p[i]);
    CHECK(got == 200, "the reaper freed the threads' stacks: 200 lazy slots free afterwards");
    PlatThread *t = plat_thread_new_ex(deep_thread, (void *)(uintptr_t)4096, "deep-joined", 256ull << 20);
    CHECK(t && plat_thread_join_ns(t, 5000000000ull) == 1, "a joined thread 16 MiB deep on its lazy stack");
}

static void test_threads(void) {
    PlatThread *t = plat_thread_new(sleeper, (void *)(uintptr_t)200, "sleeper-with-a-long-name");
    CHECK(t != NULL, "a thread starts");
    CHECK(plat_thread_join_ns(t, 20000000) == 0, "a join of 20 ms times out on a 200 ms thread");
    CHECK(plat_thread_join_ns(t, 2000000000) == 1, "then joins within 2 s");
    CHECK(plat_cpu_count() >= 1, "at least one processor");
    uint64_t all = 0, first = 0;
    int cores = plat_cpu_cores(&all, &first);
    CHECK(cores >= 1 && first && (first & ~all) == 0, "cores: each core's first processor is one of the title's");
    deep_threads();
}

// ---- fibers: switches back and forth, a deep stack backed on touch (the lazy commit through the fault handler)
static PlatFiber *main_fiber, *other;
static volatile int steps;

static void deep(int n, volatile char *sink) {
    volatile char page[4096];
    page[0] = (char)n;
    *sink += page[0];
    if (n) deep(n - 1, sink);
}

static void fiber_main(void *arg) {
    (void)arg;
    volatile char sink = 0;
    for (;;) {
        steps++;
        deep(200, &sink);   // ~800 KiB of stack, units backed as they are touched
        plat_fiber_switch(main_fiber);
    }
}

static void test_fibers(void) {
    main_fiber = plat_fiber_self();
    other = plat_fiber_new(1 << 20, fiber_main, NULL);
    CHECK(other != NULL, "a fiber with 1 MiB of stack");
    for (int i = 0; i < 1000; i++) plat_fiber_switch(other);
    CHECK(steps == 1000, "1000 switches into the fiber and back");
}

// ---- memory: reservations, commits, the 16 KiB protection rule, the fault hook, memory backed on touch
#define BASE 0x1000000000ull   // where memory.c searches on the console (LOW_SEARCH_FROM)
static volatile uint64_t hook_addr;

static int fault_hook(uint64_t a) {   // as memory.c's thaw: the frozen page back to read-write
    hook_addr = a;
    return plat_mem_protect(a & ~16383ull, 16384, PLAT_PROT_RW);
}

static void toucher(void *arg) {
    volatile uint8_t *p = arg;
    for (int i = 0; i < 64; i++) p[i * 65536 + 100] = (uint8_t)i;
}

static void test_mem(void) {
    CHECK(plat_mem_reserve(BASE, 1ull << 30, 1), "1 GiB reserved at 0x10_0000_0000");
    CHECK(!plat_mem_reserve(BASE + 4096, 1ull << 20, 0), "a reservation off a 64 KiB boundary is refused");
    uint64_t end;
    CHECK(plat_mem_state(BASE, BASE + 65536, &end) == PLAT_MEM_RESERVED && end == BASE + 65536, "reserved state");

    uint64_t a = BASE + 0x5000;   // one guest page inside a console page
    CHECK(plat_mem_commit(a, 4096), "4 KiB committed");
    CHECK(plat_mem_state(a, a + 4096, &end) == PLAT_PROT_RW, "the page reads committed read-write");
    CHECK(plat_mem_state(a + 4096, a + 8192, &end) == PLAT_MEM_RESERVED, "its neighbour still reads reserved");
    memset((void *)(uintptr_t)a, 0x5a, 4096);
    CHECK(plat_mem_readable(a, 4096) && !plat_mem_readable(BASE + (512ull << 20), 1), "readable: committed yes, reserved no");

    int refused = fake_mprotect_refused;
    CHECK(!plat_mem_protect(a, 4096, PLAT_PROT_READ), "closing a 4 KiB page alone is refused");
    CHECK(plat_mem_state(a, a + 4096, &end) == PLAT_PROT_RW, "and leaves it read-write");
    CHECK(plat_mem_protect(a, 4096, PLAT_PROT_RW), "opening one rounds out to its console page");
    CHECK(fake_mprotect_refused == refused, "no call the console would refuse");

    uint64_t f = BASE + 0x20000;   // a whole console page, frozen and written: the fault hook thaws it
    CHECK(plat_mem_commit(f, 16384), "16 KiB committed");
    plat_mem_fault_hook(fault_hook);
    CHECK(plat_mem_protect(f, 16384, PLAT_PROT_READ), "a whole console page closes");
    CHECK(plat_mem_state(f, f + 16384, &end) == PLAT_PROT_READ, "and reads read-only");
    *(volatile uint32_t *)(uintptr_t)(f + 100) = 7;
    CHECK(hook_addr == f + 100, "the write reached the fault hook with its address");
    CHECK(*(volatile uint32_t *)(uintptr_t)(f + 100) == 7, "and was retried");

    CHECK(plat_mem_decommit(a & ~65535ull, 65536), "a unit decommitted");
    CHECK(plat_mem_commit(a, 4096) && *(volatile uint8_t *)(uintptr_t)a == 0, "committed again it reads zero");

    CHECK(plat_mem_written(BASE, 1 << 20, (uint64_t[4]){0}, 4, 1) == UINT64_MAX, "write watch version 1: untracked");

    uint8_t *lazy = plat_mem_alloc(64ull << 20);   // backed on touch, by several threads at once
    CHECK(lazy != NULL, "64 MiB allocated");
    PlatThread *t[8];
    for (int i = 0; i < 8; i++) t[i] = plat_thread_new(toucher, lazy, "toucher");
    for (int i = 0; i < 8; i++) plat_thread_join(t[i]);
    int ok = 1;
    for (int i = 0; i < 64; i++) ok &= lazy[i * 65536 + 100] == (uint8_t)i && lazy[i * 65536 + 101] == 0;
    CHECK(ok, "the lazily backed units hold what was written, zero elsewhere");

    // 2 MiB blocks (ps5_mem.c big_back): whole blocks of a commit backed at once; a partial decommit zeroes, a whole
    // one gives the block back; ranges off the blocks go through the vrange path as before
    uint64_t g = BASE + (256ull << 20);   // 2 MiB aligned, inside the reservation, untouched so far
    CHECK(plat_mem_commit(g, 4ull << 20), "two whole 2 MiB blocks committed");
    const uint8_t *g0 = (const uint8_t *)(uintptr_t)g;
    CHECK(g0[0] == 0 && g0[(2u << 20) + 77] == 0 && g0[(4u << 20) - 1] == 0, "fresh blocks read zero (direct memory is dirty)");
    memset((void *)(uintptr_t)g, 0xab, 4ull << 20);
    CHECK(plat_mem_decommit(g + 65536, 65536), "64 KiB inside a block decommitted");
    CHECK(plat_mem_state(g + 65536, g + 131072, &end) == PLAT_MEM_RESERVED, "it reads reserved");
    CHECK(plat_mem_commit(g + 65536, 65536), "and committed again");
    const uint8_t *gp = (const uint8_t *)(uintptr_t)g;
    CHECK(gp[65536] == 0 && gp[131071] == 0 && gp[65535] == 0xab && gp[131072] == 0xab && gp[(4u << 20) - 1] == 0xab,
          "the decommitted part is zero, the rest kept");
    CHECK(plat_mem_decommit(g, 4ull << 20) && plat_mem_commit(g, 4ull << 20), "both blocks given back and taken again");
    CHECK(gp[0] == 0 && gp[(2u << 20) + 5] == 0 && gp[(4u << 20) - 1] == 0, "a block given back comes back zero");
    uint64_t h = g + (8ull << 20) + 0x19000;   // off the blocks: 300 KiB through the vrange path
    CHECK(plat_mem_commit(h, 300u << 10), "an unaligned 300 KiB committed");
    memset((void *)(uintptr_t)h, 0x11, 300u << 10);
    CHECK(((const uint8_t *)(uintptr_t)h)[(300u << 10) - 1] == 0x11, "and written");
    // a first, partial commit makes the block ours closed: what it asked is open, the rest closed until committed
    // (console run 30: a page left closed read open in our states, and a store faulted for ever)
    uint64_t far = h + (300u << 10) + (64u << 10);   // two console pages past the committed range, same block
    CHECK(plat_mem_state(far, far + 4096, &end) == PLAT_MEM_RESERVED && !plat_mem_readable(far, 1),
          "the rest of the block stays reserved and closed");
    CHECK(plat_mem_commit(far, 4096) && plat_mem_readable(far, 4096), "a later commit there opens it");
    CHECK(((const uint8_t *)(uintptr_t)far)[0] == 0, "and it reads zero");
}

// ---- the Vulkan jumps: arguments in registers and on the stack reach RADV's functions unchanged
static void test_vk(void) {
    uint32_t n = 0;
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &n, NULL) == VK_SUCCESS && n == 3, "a global command before any instance");
    CHECK(vkEnumerateInstanceLayerProperties(&n, NULL) == VK_SUCCESS && n == 0, "no layers without a loader");
    VkInstance inst = VK_NULL_HANDLE;
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    CHECK(vkCreateInstance(&ci, NULL, &inst) == VK_SUCCESS && inst, "vkCreateInstance");
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)0xcb;
    vkCmdDraw(cb, 11, 22, 33, 44);
    CHECK(fake_draw[0] == 0xcb && fake_draw[1] == 11 && fake_draw[2] == 22 && fake_draw[3] == 33 && fake_draw[4] == 44,
          "vkCmdDraw's five arguments");
    VkMemoryBarrier mb;
    VkImageMemoryBarrier ib;
    vkCmdPipelineBarrier(cb, 1, 2, 4, 1, &mb, 0, NULL, 1, &ib);   // ten arguments: four on the stack
    CHECK(fake_barrier[0] == 0xcb && fake_barrier[1] == 1 && fake_barrier[2] == 2 && fake_barrier[3] == 4 &&
              fake_barrier[4] == 1 && fake_barrier[5] == (uintptr_t)&mb && fake_barrier[6] == 0 &&
              fake_barrier[7] == 0 && fake_barrier[8] == 1 && fake_barrier[9] == (uintptr_t)&ib,
          "vkCmdPipelineBarrier's ten arguments");
    CHECK(vkGetInstanceProcAddr(inst, "vkCmdDraw") != NULL, "vkGetInstanceProcAddr reaches RADV's");
}

static void test_vk_stub(void) {   // a command RADV never gave: its stub ends the process naming it
    vkCmdDraw((VkCommandBuffer)(uintptr_t)1, 1, 1, 0, 0);
    fprintf(stderr, "FAIL: the stub returned\n");
    exit(1);
}

// ---- the pads: users, buttons, sticks, triggers, a sample the shell holds, a second user, rumble
static void test_pad(void) {
    fake_pad[1] = (FakePadSample){.buttons = 0x4000 | 0x400 | 0x10, .left_x = 255, .left_y = 0, .right_x = 128,
                                   .right_y = 128, .l2 = 255, .connected = 1};
    CHECK(SDL_InitSubSystem(SDL_INIT_GAMEPAD), "the gamepad subsystem");
    SDL_UpdateGamepads();
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    CHECK(n == 1 && ids && ids[0] == 1, "one gamepad: the starting user's");
    SDL_Gamepad *g = SDL_OpenGamepad(ids ? ids[0] : 0);
    SDL_free(ids);
    CHECK(g && SDL_GamepadConnected(g), "it opens, connected");
    CHECK(SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_SOUTH), "cross is SDL's south");
    CHECK(SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER), "L1 is the left shoulder");
    CHECK(SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_UP), "up on the pad");
    CHECK(!SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_EAST), "circle not held");
    CHECK(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX) >= 32700, "left stick full right");
    CHECK(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY) == -32768, "left stick full up (SDL: up negative)");
    CHECK(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX) == 0, "right stick at rest");
    CHECK(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) == 32767, "L2 fully pressed");
    CHECK(SDL_GetGamepadButtonLabel(g, SDL_GAMEPAD_BUTTON_SOUTH) == SDL_GAMEPAD_BUTTON_LABEL_CROSS, "cross's label");

    fake_pad[1].buttons = 0x80000000u | 0x2000;   // the home screen has the pad: not the title's input
    SDL_UpdateGamepads();
    CHECK(SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_SOUTH) && !SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_EAST),
          "a sample the shell holds is ignored");

    fake_users[1] = 3, fake_pad[3] = (FakePadSample){.left_x = 128, .left_y = 128, .right_x = 128, .right_y = 128,
                                                     .connected = 1};
    plat_sleep_ms(1100);   // the next scan of the signed-in users
    SDL_UpdateGamepads();
    ids = SDL_GetGamepads(&n);
    CHECK(n == 2 && ids && ids[1] == 2, "a second user's controller is player 2");
    SDL_free(ids);

    CHECK(SDL_RumbleGamepad(g, 0xffff, 0x8000, 100) && fake_vibration[1][0] == 255 && fake_vibration[1][1] == 128,
          "rumble: large and small motors");
}

// ---- the sound: the mixer's callback is asked for each grain, floats become 16-bit stereo in order, the stream stops
static int64_t produced;   // frames handed out by the callback

static void SDLCALL pull(void *user, SDL_AudioStream *s, int additional, int total) {
    (void)user, (void)total;
    float buf[2048];
    int frames = additional / 8;
    if (frames > 1024) frames = 1024;
    for (int i = 0; i < frames; i++, produced++) {   // left: a ramp, right: its negative, both inside -1..1
        float v = (float)(produced % 1000) / 1000.0f;
        buf[2 * i] = v, buf[2 * i + 1] = -v;
    }
    SDL_PutAudioStreamData(s, buf, frames * 8);
}

static void test_audio(void) {
    SDL_AudioSpec dev;
    CHECK(SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL) && dev.channels == 2 && dev.freq == 48000,
          "the device: 48 kHz stereo");
    SDL_AudioSpec bad = {SDL_AUDIO_F32, 2, 44100};
    CHECK(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &bad, pull, NULL) == NULL, "44.1 kHz refused");
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, 48000};
    SDL_AudioStream *s = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, pull, NULL);
    CHECK(s && SDL_ResumeAudioStreamDevice(s), "the stream opens and starts");
    for (int i = 0; i < 400 && fake_grain_count < FAKE_GRAINS; i++) plat_sleep_ms(5);
    CHECK(fake_grain_count >= FAKE_GRAINS, "grains reach the port");
    SDL_DestroyAudioStream(s);
    CHECK(fake_audio_closed, "the stream stops and closes its port");
    int ok = 1;
    for (int g = 0; g < FAKE_GRAINS; g++)
        for (int f = 0; f < 256; f++) {
            int64_t k = (int64_t)g * 256 + f;
            int l = (int)((float)(k % 1000) / 1000.0f * 32767.0f + 0.5f);
            ok &= abs(fake_grains[g][2 * f] - l) <= 1 && abs(fake_grains[g][2 * f + 1] + l) <= 1;
        }
    CHECK(ok, "every frame in order: left the ramp, right its negative, 16-bit");
}

int main(int argc, char **argv) {
    static const struct { const char *name; void (*fn)(void); } tests[] = {
        {"sync", test_sync}, {"threads", test_threads}, {"fibers", test_fibers}, {"mem", test_mem},
        {"vk", test_vk},     {"vk-stub", test_vk_stub}, {"pad", test_pad},       {"audio", test_audio},
    };
    if (argc != 2) return fprintf(stderr, "usage: %s <test>\n", argv[0]), 2;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
        if (!strcmp(argv[1], tests[i].name)) {
            tests[i].fn();
            if (!failed) printf("ok %s\n", tests[i].name);
            return failed;
        }
    return fprintf(stderr, "unknown test %s\n", argv[1]), 2;
}
