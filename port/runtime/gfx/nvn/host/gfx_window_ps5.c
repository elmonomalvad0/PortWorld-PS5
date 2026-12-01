// (ps5) The window back end (gfx_wsys.h) on the console: its one display through RADV's VK_KHR_display, as a PS5
// Vulkan title makes it. There is no window
// system: the picture fills the display mode, which never resizes, minimises or loses the focus, and nothing closes it
// but the title's own exit. The swapchain and the present stay gfx_present.c's, as on the desktop.
//
// PW_PS5_DISPLAY=<width>x<height> (portworld.ini or the environment): the display mode, 1920x1080 by default (2560x1440 and
// 3840x2160 where the TV offers them); its 59.94 Hz mode is taken, the 119.88 Hz one with PW_PS5_HZ=120 (frame
// generation past 60 a second). The game's output lines follow it (gfx_window_lines, patches.c).
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx_wsys.h"
#include "gfx.h"
#include "ui/menu/menu.h"
#include "platform/platform.h"

static int mode_w = 1920, mode_h = 1080, mode_mhz = 59940;

static void mode_wanted(void) {
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    const char *e = cfg_get("PW_PS5_DISPLAY");
    int w = 0, h = 0;
    if (e && sscanf(e, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) mode_w = w, mode_h = h;
}

static int fast_wanted(void) {
    const char *e = cfg_get("PW_PS5_HZ");
    return e && atoi(e) > 61;
}

// ---- the Vulkan instance and device
int gfx_window_vk_extensions(const char **out, int max) {
    static const char *const ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    int k = 0;
    for (int i = 0; i < 2 && k < max; i++) out[k++] = ext[i];
    return k;
}

// A display plane takes what the graphics queue presents (RADV: every queue family that can present to a display).
int gfx_window_vk_presentable(VkInstance inst, VkPhysicalDevice pd, uint32_t family) {
    return (void)inst, (void)pd, (void)family, 1;
}

// ---- size and shape
int gfx_window_shape(int *w, int *h) {
    mode_wanted();
    *w = mode_w, *h = mode_h;
    return 1;
}

int gfx_window_lines(void) {
    mode_wanted();
    return mode_h;
}

int gfx_window_monitor_size(int *w, int *h) { return gfx_window_shape(w, h); }

void gfx_window_apply_settings(void) {}   // PW_FULLSCREEN and PW_WINDOW_SIZE mean nothing on one display

void gfx_window_request_close(void) { gfx_window_closed(); }   // the menu's Exit: saves, then the process ends

// ---- gfx_wsys.h
int wsys_open(void) {
    mode_wanted();
    gfx_window_set_refresh(mode_mhz / 1000.0);
    gfx_window_focus_changed(1);   // the title is in front while it runs
    return 1;
}

// The plane surface of the display mode of the wanted size; of its modes (largest first, each size's fastest first) the
// 59.94 Hz one, or the fastest with PW_PS5_HZ=120; the largest mode when none has that size.
VkSurfaceKHR wsys_surface(VkInstance inst) {
    mode_wanted();
#define GET(name) PFN_##name name = (PFN_##name)vkGetInstanceProcAddr(inst, #name)
    GET(vkGetPhysicalDeviceDisplayPropertiesKHR);
    GET(vkGetDisplayModePropertiesKHR);
    GET(vkCreateDisplayPlaneSurfaceKHR);
#undef GET
    if (!vkGetPhysicalDeviceDisplayPropertiesKHR || !vkGetDisplayModePropertiesKHR || !vkCreateDisplayPlaneSurfaceKHR) {
        rt_log("gfx: the instance has no VK_KHR_display");
        return VK_NULL_HANDLE;
    }
    uint32_t n = 1;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    if (vkEnumeratePhysicalDevices(inst, &n, &gpu) < 0 || !n) return VK_NULL_HANDLE;
    VkDisplayPropertiesKHR display;
    n = 1;
    if (vkGetPhysicalDeviceDisplayPropertiesKHR(gpu, &n, &display) < 0 || !n) {
        rt_log("gfx: no display");
        return VK_NULL_HANDLE;
    }
    VkDisplayModePropertiesKHR modes[16];
    n = 16;
    if (vkGetDisplayModePropertiesKHR(gpu, display.display, &n, modes) < 0 || !n) return VK_NULL_HANDLE;
    int pick = -1, fast = fast_wanted();
    for (uint32_t i = 0; i < n; i++) {
        const VkDisplayModeParametersKHR *p = &modes[i].parameters;
        rt_log("gfx: display mode %ux%u at %u mHz", p->visibleRegion.width, p->visibleRegion.height, p->refreshRate);
        if ((int)p->visibleRegion.width != mode_w || (int)p->visibleRegion.height != mode_h) continue;
        int is_fast = p->refreshRate >= 61000, has_fast = pick >= 0 && modes[pick].parameters.refreshRate >= 61000;
        if (pick < 0 || (fast ? is_fast && !has_fast : !is_fast && has_fast)) pick = (int)i;
    }
    if (pick < 0) {
        rt_log("gfx: no %dx%d display mode: the largest instead", mode_w, mode_h);
        pick = 0;
    }
    const VkDisplayModeParametersKHR *p = &modes[pick].parameters;
    mode_w = (int)p->visibleRegion.width, mode_h = (int)p->visibleRegion.height, mode_mhz = (int)p->refreshRate;
    VkDisplaySurfaceCreateInfoKHR ci = {VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
    ci.displayMode = modes[pick].displayMode;
    ci.planeIndex = 0;
    ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    ci.globalAlpha = 1.0f;
    ci.imageExtent = p->visibleRegion;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkResult r = vkCreateDisplayPlaneSurfaceKHR(inst, &ci, NULL, &surface);
    rt_log("gfx: display %dx%d at %d mHz: plane surface %d", mode_w, mode_h, mode_mhz, (int)r);
    gfx_window_set_refresh(mode_mhz / 1000.0);
    return r == VK_SUCCESS ? surface : VK_NULL_HANDLE;
}

void wsys_client_size(int *w, int *h) { *w = mode_w, *h = mode_h; }
int wsys_minimized(void) { return 0; }
void wsys_resize(int w, int h) { (void)w, (void)h; }   // the display mode is chosen once, at the first surface

int wsys_hdr(float *sdr_white, float *headroom) {   // SDR until the console's HDR is read (sceVideoOut): a later step
    *sdr_white = *headroom = 0;
    return 0;
}

// --probe-window: no window system to send synthetic events to
void wsys_probe_focus(int in) { (void)in; }
void wsys_probe_escape(void) {}
int wsys_probe_click(int where) { return (void)where, 0; }
