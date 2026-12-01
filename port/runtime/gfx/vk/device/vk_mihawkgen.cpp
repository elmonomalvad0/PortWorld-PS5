// Port World: PS5_MihawkGen's neural frame generation behind a C interface for vk_framegen.c (whose made frames it
// makes instead of the block-matching flow when its network is loaded). The library is third_party/mihawkgen
// (GPL-3.0-or-later, Copyright (C) 2026 Mihawk), built into the PS5 title. Why: the flow made from 16x16 blocks warped the ground round
// the kart ("quicksand") and lost the distant karts at 15-20 game frames a second (18/11/2026).
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "framegen.h"

extern "C" {
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint8_t *plat_file_read(const char *path, uint64_t *size);
}

static fg_context *g_ctx;
static uint32_t g_w, g_h;
static uint8_t *g_net;        // the network's weights, read once
static uint64_t g_net_size;
static int g_net_tried, g_failed_w, g_failed_h;
static uint32_t g_slot;

enum { MG_SLOTS = 8 };        // descriptor sets per frame in flight: the present thread has at most a few in flight

// A context for a w x h picture with the network loaded; 1 when there is one. A new size makes a new context; a size
// that failed is not tried again until the size changes.
extern "C" int mg_prepare(VkDevice dev, VkPhysicalDevice pd, uint32_t w, uint32_t h, const char *net_path) {
    if (g_ctx && g_w == w && g_h == h) return 1;
    if ((int)w == g_failed_w && (int)h == g_failed_h) return 0;
    if (!g_net_tried) {
        g_net_tried = 1;
        g_net = net_path ? plat_file_read(net_path, &g_net_size) : NULL;
        rt_log("vk: MihawkGen network %s: %s (%llu bytes)", net_path ? net_path : "(none)", g_net ? "read" : "missing",
               (unsigned long long)g_net_size);
    }
    if (!g_net) return 0;
    if (g_ctx) fg_context_destroy(g_ctx), g_ctx = NULL;   // the caller waited for the GPU before a size change
    fg_create_info ci = {};
    ci.device = dev, ci.physical_device = pd, ci.width = w, ci.height = h, ci.slots = MG_SLOTS;
    ci.output_format = VK_FORMAT_R8G8B8A8_UNORM;
    char err[256] = "";
    const char *bad = fg_check_create_info(&ci);
    VkResult r = bad ? VK_ERROR_INITIALIZATION_FAILED : fg_context_create(&ci, &g_ctx, err, sizeof err);
    if (r == VK_SUCCESS) r = fg_context_load_network(g_ctx, g_net, (size_t)g_net_size, err, sizeof err);
    if (r != VK_SUCCESS || !fg_method_available(g_ctx, FG_METHOD_NEURAL)) {
        rt_log("vk: MihawkGen at %ux%u failed (%d): %s; the block-matching flow makes the frames", w, h, (int)r,
               bad ? bad : err);
        if (g_ctx) fg_context_destroy(g_ctx), g_ctx = NULL;
        g_failed_w = (int)w, g_failed_h = (int)h;
        return 0;
    }
    g_w = w, g_h = h;
    rt_log("vk: MihawkGen neural frame generation at %ux%u (%u passes)", w, h, fg_neural_pass_count(g_ctx));
    return 1;
}

// Records the frame at t between prev and next into out (a storage view, VK_IMAGE_LAYOUT_GENERAL). prev and next are in
// VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL with their writes visible to compute; the caller makes out's writes visible
// to its readers. Each call takes the next slot: two made frames of one game frame (3x) must not share descriptor sets
// in one command buffer, and a slot comes round again only after MG_SLOTS calls (two or three game frames at 3x).
extern "C" void mg_generate(VkCommandBuffer cb, VkImageView prev, VkImageView next, float t, VkImageView out) {
    if (!g_ctx) return;
    g_slot = (g_slot + 1) % MG_SLOTS;
    fg_frame_pair pair = {};
    pair.prev_color = prev, pair.next_color = next, pair.t = t;
    fg_record_generate(g_ctx, cb, g_slot, FG_METHOD_NEURAL, &pair, out);
}

extern "C" void mg_release(void) {
    if (g_ctx) fg_context_destroy(g_ctx), g_ctx = NULL;
    g_w = g_h = 0;
}
