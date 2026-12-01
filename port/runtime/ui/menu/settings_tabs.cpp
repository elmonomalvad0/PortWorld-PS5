// The settings pages: the tab bar (L / R or Q / E switch tabs) and the rows of each tab over the cfg settings (core/base/cfg.h),
// shared by the in-game menu (ui/menu/menu.cpp) and the start screen (ui/launcher/launcher.cpp). Split from menu.cpp, whose look
// is Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors (MIT License); the rows are option_rows.cpp's.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "imgui.h"
#include "imgui_internal.h"   // SetNavID: the rows lose the cursor when the column takes it
#include "ui/menu/binds_page.h"
#include "ui/menu/option_rows.h"
#include "ui/glyphs/glyphs.h"
#include "ui/menu/settings_tabs.h"

extern "C" {
#include "cfg.h"
#include "fs.h"
#include "input.h"
#include "input_map.h"
#include "platform/platform.h"
#include "sysinfo.h"
#include "ui/menu/menu.h"
#include "ui_text.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

// ---- the lists the Screen and General tabs build
enum { MAX_GPUS = 8 };
static char g_gpu_names[MAX_GPUS][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static int g_gpu_n = -1;   // -1: not listed yet
static uint32_t g_gpu_vram_mb[MAX_GPUS];   // the largest device-local heap, for Auto-set
static bool g_gpu_discrete[MAX_GPUS];

// The Vulkan devices in vkEnumeratePhysicalDevices order, which PW_GPU_INDEX counts in (vk_device.c pick_device).
void settings_list_gpus(VkInstance inst) {
    if (g_gpu_n >= 0) return;
    VkPhysicalDevice pd[MAX_GPUS];
    uint32_t n = MAX_GPUS;
    if (vkEnumeratePhysicalDevices(inst, &n, pd) < 0) n = 0;   // VK_INCOMPLETE keeps the first MAX_GPUS
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        snprintf(g_gpu_names[i], sizeof g_gpu_names[i], "%s", p.deviceName);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(pd[i], &mp);
        uint64_t vram = 0;
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
            if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && mp.memoryHeaps[h].size > vram)
                vram = mp.memoryHeaps[h].size;
        g_gpu_vram_mb[i] = (uint32_t)(vram >> 20);
        g_gpu_discrete[i] = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    }
    g_gpu_n = (int)n;
}

// The game language: one entry per language MKW ships (romfs/Mals: a Switch code that names it), each under its
// own name.
static void row_game_lang(void) {
    static const struct { const char *code; UiTextId name; } langs[] = {
        {"en-US", UI_MENU_LANGNAME_EN}, {"ja", UI_MENU_LANGNAME_JA}, {"fr", UI_MENU_LANGNAME_FR},
        {"de", UI_MENU_LANGNAME_DE}, {"it", UI_MENU_LANGNAME_IT}, {"es", UI_MENU_LANGNAME_ES},
        {"nl", UI_MENU_LANGNAME_NL}, {"pt", UI_MENU_LANGNAME_PT}, {"pt-BR", UI_MENU_LANGNAME_PT_BR},
        {"ru", UI_MENU_LANGNAME_RU},
        {"zh-CN", UI_MENU_LANGNAME_ZH_HANS}, {"zh-TW", UI_MENU_LANGNAME_ZH_HANT}, {"ko", UI_MENU_LANGNAME_KO},
        // ours, rebuilt over the game's Spanish and British English (tools/i18n/game_texts.py)
        {"ca", UI_MENU_LANGNAME_CA}, {"gl", UI_MENU_LANGNAME_GL}, {"eu", UI_MENU_LANGNAME_EU},
        {"tr", UI_MENU_LANGNAME_TR},
        // added by updates (Polish 1.5.0, Thai 1.7.0): listed only when this copy of the game ships them
        {"pl", UI_MENU_LANGNAME_PL}, {"th", UI_MENU_LANGNAME_TH},
    };
    int n_langs = 0;
    for (const auto &l : langs)
        if ((strcmp(l.code, "pl") && strcmp(l.code, "th")) || romfs_has_language(l.code)) n_langs++;
    const int N = n_langs + 1;
    const char *vals[sizeof langs / sizeof *langs + 1], *names[sizeof langs / sizeof *langs + 1];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GAME_LANG_AUTO);
    const char *now = cfg_value("PW_LANG");
    int cur = *now ? -1 : 0;
    // Prefer a dedicated row over a shared UI catalog. Aliases such as en-GB still show their language.
    int i = 1;
    for (const auto &l : langs) {
        if ((!strcmp(l.code, "pl") || !strcmp(l.code, "th")) && !romfs_has_language(l.code)) continue;
        vals[i] = l.code;
        names[i] = menu_text(l.name);
        if (!strcmp(now, vals[i])) cur = i;
        else if (cur < 0 && !strcmp(ui_text_lang(now), ui_text_lang(vals[i]))) cur = i;
        i++;
    }
    opt_choice_list("PW_LANG", UI_MENU_GAME_LANG, vals, names, N, UI_MENU_GAME_LANG_DESC, cur);
}

// The menu's name of a PW_VK_PRESENT mode (gfx_window_present_mode); NULL for another.
const char *settings_present_name(const char *mode) {
    static const struct { const char *mode; UiTextId name; } names[] = {
        {"mailbox", UI_MENU_PRESENT_MAILBOX}, {"fifo", UI_MENU_PRESENT_VSYNC}, {"immediate", UI_MENU_PRESENT_IMMEDIATE},
    };
    for (const auto &n : names)
        if (!strcmp(n.mode, mode)) return menu_text(n.name);
    return nullptr;
}

// ---- the tabs
#ifndef __PROSPERO__
// The window and the picture's shape on it.
static void tab_screen(float scale) {
    opt_begin("##screen", scale);
    // Port World (18/11/2026): no window settings (full screen, window size, graphics card, presentation);
    // the console has one full screen, one GPU and its own presentation
    opt_group(UI_MENU_GRAPHICS);
    // Port World: no "Picture fit" (bars or stretched when a window's shape differs; the console's output is 16:9)
    {   // the cameras' aspect and the output's width (core/boot/patches.c, set aspect), read at start
        static const char *const vals[] = {"16:9", "window", "21:9", "32:9", "48:9"};   // 48:9: three screens, #264
        const char *names[5] = {"16:9", menu_text(UI_MENU_ASPECT_WINDOW), "21:9", "32:9", "48:9"};
        opt_choice_list("PW_ASPECT", UI_MENU_ASPECT, vals, names, 5, UI_MENU_ASPECT_DESC);
    }
    {   // the game's own HDR picture on an HDR display (gfx/nvn/host/gfx_hdr.c), live
        static const char *const vals[] = {"auto", "off"};
        const char *names[2] = {menu_text(UI_MENU_FPS_AUTO), menu_text(UI_MENU_PERF_OFF)};
        opt_choice_list("PW_HDR", UI_MENU_HDR, vals, names, 2, UI_MENU_HDR_DESC);
    }
    opt_end();
}
#endif

// The Quality presets: the values each one gives the four rows below it, in the order
// of kQualityKeys. Console is every row's default. The others are a first guess until each row's cost is measured on
// the Radeon 660M and the GTX 1050 Ti (its PLAN).
static const char *const kQualityKeys[] = {"PW_ANISO", "PW_TEX_QUALITY", "PW_DETAIL_DISTANCE", "PW_SHADOW_SIZE"};
static const struct { const char *name; const char *v[4]; } kPresets[] = {
    {"low", {"game", "quarter", "1", "1024"}},     {"medium", {"game", "half", "1.5", "2048"}},
    {"console", {"game", "full", "2", "console"}}, {"high", {"8", "full", "3", "4096"}},
    {"ultra", {"16", "full", "4", "4096"}},
};
enum { NPRESETS = sizeof kPresets / sizeof *kPresets };

// The preset whose values the four rows hold now; NPRESETS (Custom) when none.
static int quality_now(void) {
    for (int p = 0; p < NPRESETS; p++) {
        int k = 0;
        while (k < 4 && !strcmp(cfg_value(kQualityKeys[k]), kPresets[p].v[k])) k++;
        if (k == 4) return p;
    }
    return NPRESETS;
}

static void row_quality(void) {
    const char *vals[NPRESETS + 1], *names[NPRESETS + 1];
    static const UiTextId shown[] = {UI_MENU_DETAIL_LOW, UI_MENU_DETAIL_MEDIUM, UI_MENU_DETAIL_CONSOLE,
                                     UI_MENU_DETAIL_HIGH, UI_MENU_DETAIL_ULTRA};
    for (int p = 0; p < NPRESETS; p++) vals[p] = kPresets[p].name, names[p] = menu_text(shown[p]);
    vals[NPRESETS] = "custom", names[NPRESETS] = menu_text(UI_MENU_QUALITY_CUSTOM);
    if (!opt_choice_list("PW_QUALITY", UI_MENU_QUALITY, vals, names, NPRESETS + 1, UI_MENU_QUALITY_DESC,
                         quality_now()))
        return;
    const char *picked = cfg_value("PW_QUALITY");
    for (int p = 0; p < NPRESETS; p++)
        if (!strcmp(picked, kPresets[p].name))
            for (int k = 0; k < 4; k++) cfg_set(kQualityKeys[k], kPresets[p].v[k]);
}

// What the graphics card draws and how much, each row the console's by default: the preset first with the four rows it
// sets hanging under it, then the resolution, then how fast frames come.
static void tab_graphics(float scale) {
    opt_begin("##graphics", scale);
    // Port World: no Auto-set (it picks from a PC's graphics card and screen)
    row_quality();
    opt_indent(true);
    {   // a floor on anisotropic filtering (gfx/vk/tex/vk_tex_slots.c make_sampler)
        static const char *const vals[] = {"game", "2", "4", "8", "16"};
        const char *names[5] = {menu_text(UI_MENU_ANISO_GAME), "2x", "4x", "8x", "16x"};
        opt_choice_list("PW_ANISO", UI_MENU_ANISO, vals, names, 5, UI_MENU_ANISO_DESC);
    }
    static const UiTextId texq[] = {UI_MENU_TEX_QUALITY_FULL, UI_MENU_TEX_QUALITY_HALF, UI_MENU_TEX_QUALITY_QUARTER};
    opt_choice("PW_TEX_QUALITY", UI_MENU_TEX_QUALITY, texq, 3, UI_MENU_TEX_QUALITY_DESC);
    {   // the game's LODDistanceRatio (sdk/fs/romfs_res.c), 2 on the console
        static const char *const vals[] = {"1", "1.5", "2", "3", "4"};
        const char *names[5] = {menu_text(UI_MENU_DETAIL_LOW), menu_text(UI_MENU_DETAIL_MEDIUM),
                                menu_text(UI_MENU_DETAIL_CONSOLE), menu_text(UI_MENU_DETAIL_HIGH),
                                menu_text(UI_MENU_DETAIL_ULTRA)};
        opt_choice_list("PW_DETAIL_DISTANCE", UI_MENU_DETAIL, vals, names, 5, UI_MENU_DETAIL_DESC);
    }
    {   // the cascaded shadow map size (core/boot/patches.c, set shadow)
        static const char *const vals[] = {"console", "1024", "2048", "3072", "4096"};
        const char *names[5] = {menu_text(UI_MENU_DETAIL_CONSOLE), "1024", "2048", "3072", "4096"};
        opt_choice_list("PW_SHADOW_SIZE", UI_MENU_SHADOW, vals, names, 5, UI_MENU_SHADOW_DESC);
    }
    opt_indent(false);
    opt_group(UI_MENU_GROUP_RESOLUTION);
    {   // the game's internal render resolution (sdk/fs/romfs_res.c), read at start
#ifdef __PROSPERO__
        // (Port World, 2026-11-19) the console's three: 720p and 1440p are the Switch 2's own, handheld and
        // docked, named beside the value
        static char hand[96], dock[96];
        snprintf(hand, sizeof hand, "720p   %s", menu_text(UI_MENU_RESOLUTION_HANDHELD_NOTE));
        snprintf(dock, sizeof dock, "1440p   %s", menu_text(UI_MENU_RESOLUTION_DOCKED_NOTE));
        static const char *const vals[] = {"720", "1080", "1440"};
        const char *names[3] = {hand, "1080p", dock};
        opt_choice_list("PW_RESOLUTION", UI_MENU_RESOLUTION, vals, names, 3, UI_MENU_RESOLUTION_DESC);
#else
        static const char *const vals[] = {"original", "540", "720", "900", "1080", "1440", "2160"};   // 2160: issue #55
        const char *names[7] = {menu_text(UI_MENU_RESOLUTION_ORIGINAL), "540p", "720p", "900p", "1080p", "1440p", "2160p"};
        opt_choice_list("PW_RESOLUTION", UI_MENU_RESOLUTION, vals, names, 7, UI_MENU_RESOLUTION_DESC);
#endif
    }
    static const UiTextId up[] = {UI_MENU_UPSCALER_FSR, UI_MENU_UPSCALER_BILINEAR};
#ifdef __PROSPERO__   // (2026-11-19) the console has a screen, not a window
    opt_choice("PW_UPSCALER", UI_MENU_UPSCALER_PS5, up, 2, UI_MENU_UPSCALER_DESC_PS5);
#else
    opt_choice("PW_UPSCALER", UI_MENU_UPSCALER, up, 2, UI_MENU_UPSCALER_DESC);
#endif
    if (strcmp(cfg_value("PW_UPSCALER"), "fsr")) opt_disable_next(UI_MENU_SHARPNESS_FSR_ONLY);   // FSR's own pass
    opt_slider("PW_SHARPNESS", UI_MENU_SHARPNESS, 0, 100, UI_MENU_SHARPNESS_DESC, 5, "%.0f %%");
    static const UiTextId mode[] = {UI_MENU_MODE_DOCKED, UI_MENU_MODE_HANDHELD};
    opt_choice("PW_OPERATION_MODE", UI_MENU_OPERATION_MODE, mode, 2, UI_MENU_OPERATION_MODE_DESC);
#if defined(__PROSPERO__) && defined(PW_PS5_HDR)   // hidden until the console's HDR output exists (gfx_window_ps5.c)
    {   // (Port World, 2026-11-19) HDR here, the Screen page gone: the game's own HDR picture (gfx_hdr.c), live
        static const char *const vals[] = {"auto", "off"};
        const char *names[2] = {menu_text(UI_MENU_FPS_AUTO), menu_text(UI_MENU_PERF_OFF)};
        opt_choice_list("PW_HDR", UI_MENU_HDR, vals, names, 2, UI_MENU_HDR_DESC);
    }
#endif
    opt_group(UI_MENU_GROUP_PERFORMANCE);
    {   // the game's present interval (core/boot/game.c), live; "game" (its own 1-2 choice) is for A/B only
        static const char *const vals[] = {"auto", "60", "30", "20", "15"};
        const char *names[5] = {menu_text(UI_MENU_FPS_AUTO), "60", "30", "20", "15"};
        opt_choice_list("PW_FPS", UI_MENU_FPS, vals, names, 5, UI_MENU_FPS_DESC);
    }
    {   // frames made between the game's (gfx/vk/device/vk_framegen.c), live
        static const char *const vals[] = {"off", "auto", "2", "3", "4", "120"};
        const char *names[6] = {menu_text(UI_MENU_PERF_OFF), menu_text(UI_MENU_FPS_AUTO), "2x", "3x", "4x", "120 fps"};
        opt_choice_list("PW_FRAMEGEN", UI_MENU_FRAMEGEN, vals, names, 6, UI_MENU_FRAMEGEN_DESC);
        if (vk_fg_uneven()) opt_text(UI_MENU_FRAMEGEN_UNEVEN, true);   // a fixed factor that judders on this screen
    }
#if !defined(__PROSPERO__) || defined(PW_PS5_VRR)   // (Port World) hidden on the PS5 until its VRR output exists
    opt_toggle("PW_VRR", UI_MENU_VRR, UI_MENU_VRR_DESC);   // gfx/vk/device/vk_framegen.c fits, live
#endif
    opt_toggle("PW_LOW_LATENCY", UI_MENU_LOW_LATENCY, UI_MENU_LOW_LATENCY_DESC);   // core/boot/frame_jit.c, live
    static const UiTextId perf[] = {UI_MENU_PERF_OFF, UI_MENU_PERF_FPS, UI_MENU_PERF_FULL};
    opt_choice("PW_PERF_OVERLAY", UI_MENU_PERF_OVERLAY, perf, 3, UI_MENU_PERF_OVERLAY_DESC);
    opt_end();
}

#ifndef __PROSPERO__   // (Port World, 2026-11-19) no Sound page on the PS5: the console and the TV set the volume
static void tab_sound(float scale) {
    opt_begin("##sound", scale);
    opt_slider("PW_VOLUME", UI_MENU_VOLUME, 0, 100, UI_MENU_VOLUME_DESC, 5, "%.0f %%");
#if !defined(__PROSPERO__) || defined(PW_PS5_SPEAKERS)   // (Port World) hidden until checked on the console (at the end)
    {   // the game's 5.1 mix on a 6-channel output (audio/audio_mixer.c audio_output_channels), at the next start
        static const char *const vals[] = {"auto", "2", "6"};
        const char *names[3] = {menu_text(UI_MENU_FPS_AUTO), menu_text(UI_MENU_SPEAKERS_STEREO),
                                menu_text(UI_MENU_SPEAKERS_51)};
        opt_choice_list("PW_AUDIO_CHANNELS", UI_MENU_SPEAKERS, vals, names, 3, UI_MENU_SPEAKERS_DESC);
    }
#endif
    opt_end();
}
#endif

// "in use: Xbox" under the layout when it is Automatic and a gamepad is connected; NULL otherwise.
static const char *pad_layout_note(void) {
    int got = input_pad_layout();
    if (got < 0 || strcmp(cfg_value("PW_PAD_LAYOUT"), "auto")) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PAD_LAYOUT_IN_USE),
             menu_text(got == PAD_LAYOUT_XBOX ? UI_MENU_PAD_LAYOUT_XBOX : UI_MENU_PAD_LAYOUT_NINTENDO));
    return note;
}

// "in use: Xbox" under the icons when they are Automatic; NULL otherwise.
static const char *button_icons_note(void) {
    if (strcmp(cfg_value("PW_BUTTON_ICONS"), "auto")) return nullptr;
    static const UiTextId names[] = {UI_MENU_ICONS_NINTENDO, UI_MENU_ICONS_XBOX, UI_MENU_ICONS_PLAYSTATION,
                                     UI_MENU_ICONS_KEYBOARD};
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_ICONS_IN_USE), menu_text(names[glyphs_kind()]));
    return note;
}

// Each player's controller and its battery (input/input_power.c), over the settings (discussion #516).
static void pad_rows(void) {
    if (!input_gamepads_running()) return;   // the start screen shows them on its main page (launcher.cpp pad_row)
    opt_group(UI_MENU_PADS);
    int shown = 0;
    for (int p = 0; p < INPUT_MAX_PLAYERS; p++) {
        InputPower w;
        if (input_pad_power(p, &w) == INPUT_POWER_NONE) continue;
        char id[16], label[128], value[64];
        snprintf(id, sizeof id, "##pad%d", p + 1);
        snprintf(label, sizeof label, menu_text(UI_MENU_PAD_PLAYER), p + 1, w.name);
        opt_info(id, label, input_power_text(&w, value, sizeof value), UI_MENU_PAD_BATTERY_DESC);
        shown++;
    }
    if (!shown) opt_text(UI_MENU_PADS_NONE);
}

// Under the Menu shortcut description while Guide is picked: Steam's overlay opens on it too (as does the
// Xbox Game Bar on Windows), so the game may never see it.
static const char *shortcut_guide_note(void) {
    if (strcmp(cfg_value("PW_MENU_SHORTCUT"), "guide")) return nullptr;
    return menu_text(UI_MENU_SHORTCUT_STEAM_NOTE);
}

static void tab_controls(float scale) {
    opt_begin("##controls", scale);
#if !defined(__PROSPERO__) || defined(PW_PS5_PADS)   // (Port World) hidden until checked on the console (at the end)
    pad_rows();
#endif
    static const UiTextId layout[] = {UI_MENU_PAD_LAYOUT_AUTO, UI_MENU_PAD_LAYOUT_NINTENDO, UI_MENU_PAD_LAYOUT_XBOX};
    opt_choice("PW_PAD_LAYOUT", UI_MENU_PAD_LAYOUT, layout, 3, UI_MENU_PAD_LAYOUT_DESC, pad_layout_note());
    static const UiTextId icons[] = {UI_MENU_AUTO, UI_MENU_ICONS_NINTENDO, UI_MENU_ICONS_XBOX, UI_MENU_ICONS_PLAYSTATION,
                                     UI_MENU_ICONS_KEYBOARD};
    opt_choice("PW_BUTTON_ICONS", UI_MENU_BUTTON_ICONS, icons, 5, UI_MENU_BUTTON_ICONS_DESC, button_icons_note());
#ifndef __PROSPERO__   // (Port World, 2026-11-19) removed on the PS5: the touch pad opens the menu, PS is the system's
    static const UiTextId shortcut[] = {UI_MENU_SHORTCUT_MINUS_PLUS, UI_MENU_SHORTCUT_GUIDE};
    opt_choice("PW_MENU_SHORTCUT", UI_MENU_MENU_SHORTCUT, shortcut, 2, UI_MENU_MENU_SHORTCUT_DESC, nullptr,
               shortcut_guide_note());
#endif
#if !defined(__PROSPERO__) || defined(PW_PS5_MOTION)   // (Port World) hidden until the DualSense's sensors are read
    opt_toggle("PW_MOTION", UI_MENU_MOTION, UI_MENU_MOTION_DESC);
#endif
    opt_slider("PW_RUMBLE_STRENGTH", UI_MENU_RUMBLE_STRENGTH, 0, 300, UI_MENU_RUMBLE_STRENGTH_DESC, 10, "%.0f %%");
    opt_slider("PW_RUMBLE_CURVE", UI_MENU_RUMBLE_CURVE, 0.2f, 1.5f, UI_MENU_RUMBLE_CURVE_DESC, 0.05f, "%.2f");
#ifndef __PROSPERO__   // (Port World) removed on the PS5: an Xbox pad's trigger motors (the DualSense's are adaptive triggers)
    opt_toggle("PW_RUMBLE_TRIGGERS", UI_MENU_RUMBLE_TRIGGERS, UI_MENU_RUMBLE_TRIGGERS_DESC);
#endif
    opt_slider("PW_STICK_DEADZONE", UI_MENU_STICK_DEADZONE, 0, 40, UI_MENU_STICK_DEADZONE_DESC, 1, "%.0f %%");   // input.c
    binds_rows(scale);
    opt_end();
    binds_after_page();
}

// The languages, LAN play and the update check: the Game and Menu tabs of before, two rows each.
static void tab_general(float scale) {
    opt_begin("##general", scale);
    row_game_lang();
    // the order of cfg.c's MENU_LANG values, after Automatic
    static const UiTextId langs[] = {
        UI_MENU_MENU_LANG_AUTO, UI_MENU_LANGNAME_EN, UI_MENU_LANGNAME_JA, UI_MENU_LANGNAME_FR,
        UI_MENU_LANGNAME_DE, UI_MENU_LANGNAME_IT, UI_MENU_LANGNAME_ES, UI_MENU_LANGNAME_NL,
        UI_MENU_LANGNAME_PT, UI_MENU_LANGNAME_PT_BR, UI_MENU_LANGNAME_RU, UI_MENU_LANGNAME_ZH_HANS,
        UI_MENU_LANGNAME_ZH_HANT, UI_MENU_LANGNAME_KO, UI_MENU_LANGNAME_ES_419, UI_MENU_LANGNAME_CA,
        UI_MENU_LANGNAME_GL, UI_MENU_LANGNAME_EU, UI_MENU_LANGNAME_PL, UI_MENU_LANGNAME_TR, UI_MENU_LANGNAME_UK,
        UI_MENU_LANGNAME_TH,
    };
    opt_choice("PW_MENU_LANG", UI_MENU_MENU_LANG, langs, sizeof langs / sizeof *langs, UI_MENU_MENU_LANG_DESC);
#ifndef __PROSPERO__   // (Port World) removed on the PS5: LAN play with PCs; network play is phase 8 (docs/HOJA_DE_RUTA.md)
    opt_toggle("PW_LAN", UI_MENU_LAN, UI_MENU_LAN_DESC);   // sdk/ov/ov_socket.c, the lan set of recomp/patches-mkw.txt
#endif
    opt_end();
}

// ---- Advanced: the testing and troubleshooting keys, the bug report helpers and the reset of every setting
static bool g_modal;   // the reset confirmation is open: B and Esc close it, not the menu; L / R stay on the page

// A free-text key shown as Off (unset) / On (value set): On writes on_value, any set value reads as On.
static void row_set_or_not(const char *key, UiTextId label, UiTextId desc, const char *on_value) {
    const char *vals[] = {"", on_value}, *names[] = {menu_text(UI_MENU_OFF), menu_text(UI_MENU_ON)};
    opt_choice_list(key, label, vals, names, 2, desc, *cfg_value(key) ? 1 : 0);
}

static bool validation_layer_present(void) {
    static int have = -1;
    if (have < 0) {
        uint32_t n = 0;
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        VkLayerProperties *l = (VkLayerProperties *)calloc(n ? n : 1, sizeof *l);
        if (l && vkEnumerateInstanceLayerProperties(&n, l) >= 0)
            for (uint32_t i = 0; i < n && have <= 0; i++) have = !strcmp(l[i].layerName, "VK_LAYER_KHRONOS_validation");
        free(l);
        if (have < 0) have = 0;
    }
    return have != 0;
}

// Every setting the menu shows back to its default (the environment's keys stay), written to portworld.ini. The Mods page's
// keys have rows too but are the player's choices, not settings: a reset left every mod disabled.
static void reset_all(void) {
    static const char *const keep[] = {"MODS", "MODS_ACK", "MODS_PLAYED"};
    const char *keys[128];
    int n = 0;
    for (int i = 0; n < 128 && cfg_meta_at(i); i++) {
        const char *k = cfg_meta_at(i)->key;
        bool kept = false;
        for (const char *x : keep) kept |= !strcmp(k, x);
        if (!kept) keys[n++] = k;
    }
    int done = cfg_reset(keys, n);
    opt_save_soon();
    rt_log("menu: reset %d settings to their defaults", done);
}

static void tab_advanced(float scale) {
    opt_begin("##advanced", scale);
    opt_text(UI_MENU_ADV_WARNING, true);

    opt_group(UI_MENU_GROUP_SCHED);
    static const UiTextId preempt[] = {UI_MENU_PREEMPT_OFF, UI_MENU_PREEMPT_ON, UI_MENU_PREEMPT_INHERIT};   // 0|1|2
    opt_choice("PW_ASYNC_PREEMPT", UI_MENU_ASYNC_PREEMPT, preempt, 3, UI_MENU_ASYNC_PREEMPT_DESC);
    opt_toggle("PW_REPLAY_ASYNC", UI_MENU_REPLAY_ASYNC, UI_MENU_REPLAY_ASYNC_DESC);

    opt_group(UI_MENU_GROUP_SHADERS);
    static const UiTextId wait[] = {UI_MENU_PIPE_WAIT_DEFAULT, UI_MENU_PIPE_WAIT_DRAW};
    opt_choice("PW_PIPE_WAIT", UI_MENU_PIPE_WAIT, wait, 2, UI_MENU_PIPE_WAIT_DESC);
    static const UiTextId skip[] = {UI_MENU_PIPE_SKIP_STRICT, UI_MENU_PIPE_SKIP_ANY, UI_MENU_PIPE_SKIP_FULLSCREEN};
    opt_choice("PW_PIPE_SKIP", UI_MENU_PIPE_SKIP, skip, 3, UI_MENU_PIPE_SKIP_DESC);
    opt_toggle("PW_PIPE_PREBUILD", UI_MENU_PIPE_PREBUILD, UI_MENU_PIPE_PREBUILD_DESC);
    opt_toggle("PW_GPL", UI_MENU_GPL, UI_MENU_GPL_DESC);

    opt_group(UI_MENU_GROUP_TEXMEM);
    static const UiTextId astc[] = {UI_MENU_ASTC_AUTO, UI_MENU_ASTC_GPU, UI_MENU_ASTC_NATIVE, UI_MENU_ASTC_CPU};
    opt_choice("PW_ASTC", UI_MENU_ASTC, astc, 4, UI_MENU_ASTC_DESC);
    static const UiTextId mem[] = {UI_MENU_MEMORY_AUTO, UI_MENU_MEMORY_IMPORT, UI_MENU_MEMORY_MIRROR,
                                   UI_MENU_MEMORY_VERIFY};
    opt_choice("PW_MEMORY", UI_MENU_MEMORY, mem, 4, UI_MENU_MEMORY_DESC);
    opt_toggle("PW_TEX_ALIAS", UI_MENU_TEX_ALIAS, UI_MENU_TEX_ALIAS_DESC);

    opt_group(UI_MENU_GROUP_FIXES);
    opt_toggle("PW_FIX_C0", UI_MENU_FIX_C0, UI_MENU_FIX_C0_DESC);
    opt_toggle("PW_FIX_ZERO", UI_MENU_FIX_ZERO, UI_MENU_FIX_ZERO_DESC);
    opt_toggle("PW_BIND_SKIP", UI_MENU_BIND_SKIP, UI_MENU_BIND_SKIP_DESC);
    opt_toggle("PW_SHADER_MEMO", UI_MENU_SHADER_MEMO, UI_MENU_SHADER_MEMO_DESC);
    opt_toggle("PW_PIPE_MEMO", UI_MENU_PIPE_MEMO, UI_MENU_PIPE_MEMO_DESC);
    opt_toggle("PW_TEX_MEMO", UI_MENU_TEX_MEMO, UI_MENU_TEX_MEMO_DESC);
    opt_toggle("PW_DESC_TEMPLATE", UI_MENU_DESC_TEMPLATE, UI_MENU_DESC_TEMPLATE_DESC);
    opt_toggle("PW_PUSH_SKIP", UI_MENU_PUSH_SKIP, UI_MENU_PUSH_SKIP_DESC);
    opt_slider("PW_SPLIT_DRAWS", UI_MENU_SPLIT_DRAWS, 0, 1000, UI_MENU_SPLIT_DRAWS_DESC, 8, "%.0f");

    opt_group(UI_MENU_GROUP_VULKAN);
    if (!validation_layer_present() && !cfg_bool("PW_VK_VALIDATION")) opt_disable_next(UI_MENU_VK_VALIDATION_MISSING);
    opt_toggle("PW_VK_VALIDATION", UI_MENU_VK_VALIDATION, UI_MENU_VK_VALIDATION_DESC);
    static const UiTextId dyn[] = {UI_MENU_AUTO, UI_MENU_OFF, UI_MENU_ON};   // unset, 0, 1
    opt_choice("PW_VK_DYN_VERTEX", UI_MENU_VK_DYN_VERTEX, dyn, 3, UI_MENU_VK_DYN_VERTEX_DESC);
    opt_toggle("PW_VK_SUBGROUP_PIN", UI_MENU_VK_SUBGROUP_PIN, UI_MENU_VK_SUBGROUP_PIN_DESC);

    opt_group(UI_MENU_GROUP_DIAG);
    row_set_or_not("PW_TRACE", UI_MENU_TRACE, UI_MENU_TRACE_DESC, "perf");
    opt_toggle("PW_FLIGHT", UI_MENU_FLIGHT, UI_MENU_FLIGHT_DESC);
    opt_slider("PW_FLIGHT_SPIKE_MS", UI_MENU_FLIGHT_SPIKE_MS, 20, 1000, UI_MENU_FLIGHT_SPIKE_MS_DESC, 10, "%.0f");
    static char rec_path[PLAT_PATH_MAX * 3 + 32];   // the recording goes beside the log
    if (!rec_path[0]) {
        char dir[PLAT_PATH_MAX * 3];
        snprintf(rec_path, sizeof rec_path, "%s/input-record.txt", sysinfo_log_folder(dir, sizeof dir) ? dir : ".");
    }
    row_set_or_not("PW_INPUT_RECORD", UI_MENU_INPUT_RECORD, UI_MENU_INPUT_RECORD_DESC, rec_path);
    // Port World: no "Open log folder" nor "Copy system info" (a desktop's folder and clipboard)
    bool ask = opt_button("##reset", UI_MENU_RESET, UI_MENU_RESET_DESC);
    opt_end();
    if (ask) ImGui::OpenPopup("##reset_confirm");   // at the level BeginPopupModal looks it up

    // the confirmation, over the menu; Cancel has the cursor first
    g_modal = false;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##reset_confirm", nullptr,
                               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        g_modal = true;
        ImGui::TextUnformatted(menu_text(UI_MENU_RESET_CONFIRM));
        ImGui::Spacing();
        const char *yes = menu_text(UI_MENU_RESET_YES), *no = menu_text(UI_MENU_RESET_NO);
        const ImGuiStyle &st = ImGui::GetStyle();
        float bw = fmaxf(ImGui::CalcTextSize(yes).x, ImGui::CalcTextSize(no).x) + st.FramePadding.x * 4;
        bool close = false;
        if (ImGui::Button(no, ImVec2(bw, 0))) close = true;
        if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button(yes, ImVec2(bw, 0))) {
            reset_all();
            close = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            close = true;
        if (close) {
            ImGui::CloseCurrentPopup();
            opt_focus_key("##reset");   // back on the row it came from
        }
        ImGui::EndPopup();
    }
}

// Shortcuts the console does not have (core/hacks/): all off by default, marked experimental.
static void tab_hacks(float scale) {
    opt_begin("##hacks", scale);
    opt_text(UI_MENU_HACKS_WARNING, true);
    // the first four values; "until" is the run scripts' (core/hacks/turbo.c)
#ifdef __PROSPERO__   // (2026-11-19) hold and toggle are the F2 key's: off and on only, no key named
    {
        static const char *const vals[] = {"off", "on"};
        const char *names[2] = {menu_text(UI_MENU_OFF), menu_text(UI_MENU_ON)};
        opt_choice_list("PW_TURBO", UI_MENU_TURBO, vals, names, 2, UI_MENU_TURBO_DESC_PS5);
    }
#else
    static const UiTextId turbo[] = {UI_MENU_OFF, UI_MENU_TURBO_HOLD, UI_MENU_TURBO_TOGGLE, UI_MENU_ON};
    opt_choice("PW_TURBO", UI_MENU_TURBO, turbo, 4, UI_MENU_TURBO_DESC);
#endif
    opt_slider("PW_TURBO_SPEED", UI_MENU_TURBO_SPEED, 2, 8, UI_MENU_TURBO_SPEED_DESC, 1, "x%.0f");
    opt_toggle("PW_SKIP_MOVIES", UI_MENU_SKIP_MOVIES, UI_MENU_SKIP_MOVIES_DESC);
    row_set_or_not("PW_SEED", UI_MENU_SEED, UI_MENU_SEED_DESC, "1");
    opt_toggle("PW_UNLOCK_ALL", UI_MENU_UNLOCK_ALL, UI_MENU_UNLOCK_ALL_DESC);
    static const UiTextId quick[] = {UI_MENU_OFF, UI_MENU_QUICK_RACE_TT, UI_MENU_QUICK_RACE_GP, UI_MENU_QUICK_RACE_FREE};
    opt_choice("PW_QUICK_RACE", UI_MENU_QUICK_RACE, quick, 4, UI_MENU_QUICK_RACE_DESC);
#ifndef __PROSPERO__   // (Port World) removed on the PS5: F3 / F4 of a keyboard
    opt_toggle("PW_FREEZE_KEYS", UI_MENU_FREEZE_KEYS, UI_MENU_FREEZE_KEYS_DESC);
#endif
    opt_toggle("PW_CLASSIC_GP", UI_MENU_CLASSIC_GP, UI_MENU_CLASSIC_GP_DESC);
    opt_toggle("PW_CLASSIC_VS", UI_MENU_CLASSIC_VS, UI_MENU_CLASSIC_VS_DESC);
    opt_end();
}

#ifdef __PROSPERO__
#define PW_TAB_DIM TAB_HACKS      // the pages drawn dimmer, from Hacks on (no Advanced page here)
#else
#define PW_TAB_DIM TAB_ADVANCED
#endif
static const UiTextId kTabNames[TAB_COUNT] = {
#ifndef __PROSPERO__
    UI_MENU_TAB_SCREEN,
#endif
    UI_MENU_TAB_GRAPHICS,
#ifndef __PROSPERO__
    UI_MENU_TAB_SOUND,
#endif
    UI_MENU_TAB_CONTROLS, UI_MENU_TAB_GENERAL,
#ifndef __PROSPERO__   // (Port World, 2026-11-19) the developer settings: in the test inis on the console, not in its menu
    UI_MENU_TAB_ADVANCED,
#endif
    UI_MENU_TAB_HACKS};
static int g_tab;               // the tab shown
static int g_tab_request = -1;  // select this tab at the next layout; -1 none
static int g_focus_page = -1;   // this tab's first row takes the cursor once it is shown; -1 none

void settings_select(int tab) { g_tab_request = tab; }

// The cursor as a console's system settings (18/11/2026: no L1 / R1): it starts in the column of categories,
// where up and down pick one (its page shows at once) and A (Cross) enters it; in the page up and down go through the
// rows, left and right change them, B (Circle) goes back to the column; B there closes the menu. Below the last
// category the cursor reaches "Continue" and "Quit game" (menu.cpp draws them; settings_side_button).
static bool g_in_page;          // the cursor is in the page's rows
static int g_side;              // the column's cursor: a category, then TAB_COUNT "Continue", TAB_COUNT + 1 "Quit game"
static bool g_back_used;        // B this frame went from a page back to the column (not a close)
static int g_fire;              // a button the column's cursor pressed this frame: 1 "Continue", 2 "Quit game"

void settings_opened(void) {
    if (g_tab_request >= 0) g_tab = g_tab_request;
    g_side = g_tab;
    g_in_page = false;
    g_focus_page = -1;
    g_modal = false;
}

bool settings_back_used(void) { return g_back_used; }
bool settings_in_page(void) { return g_in_page; }
int settings_side_button(void) { return g_in_page || g_side < TAB_COUNT ? 0 : g_side - TAB_COUNT + 1; }
int settings_side_fire(void) { int f = g_fire; g_fire = 0; return f; }
// The in-game menu opened: Port World's cursor starts in the category column
// (settings_opened), where no stray D-pad move can retune a setting.
void settings_opened_menu(void) { settings_opened(); }

bool settings_modal(void) { return g_modal || binds_modal(); }

void settings_tabs(float scale, float bottom) {
    g_back_used = false;
    if (!settings_modal()) {
        bool up = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, true) || ImGui::IsKeyPressed(ImGuiKey_UpArrow, true);
        bool down = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, true) || ImGui::IsKeyPressed(ImGuiKey_DownArrow, true);
        bool ok = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false);
        // right (D-pad, stick or arrow) enters a category too, as A does (18/11/2026); in a page it steps values
        bool right = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false) || ImGui::IsKeyPressed(ImGuiKey_RightArrow, false);
        bool back = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (!g_in_page) {
            if (up && g_side > 0) g_side--;
            if (down && g_side < TAB_COUNT + 1) g_side++;
            if (g_side < TAB_COUNT) g_tab = g_side;
            if (right && g_side < TAB_COUNT) g_in_page = true, g_focus_page = g_tab;
            else if (ok) {
                if (g_side < TAB_COUNT) g_in_page = true, g_focus_page = g_tab;   // the page's first row takes the cursor
                else g_fire = g_side - TAB_COUNT + 1;
            }
        } else if (back && opt_editing()) {
            g_back_used = true;   // B ends the row's editing (option_rows.cpp), the page stays
        } else if (back) {
            g_in_page = false, g_side = g_tab, g_back_used = true;
            ImGui::SetNavID(0, ImGuiNavLayer_Main, 0, ImRect());   // no row keeps the cursor (left / right would step it)
        }
    }
    if (g_tab_request >= 0) g_tab = g_side = g_tab_request, g_in_page = true, g_focus_page = g_tab_request;

    // The categories in a column on the left, as a console's system settings (the maintainer's example, 18/11/2026): the shown
    // one with an orange bar and orange text, the column's cursor an orange frame while it is there, the testing and
    // shortcut ones dim. A click enters one. The column takes no ImGui navigation: its cursor is ours (above).
    g_tab_request = -1;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float side_w = 250 * scale, side_h = avail.y - bottom;
    ImGui::BeginChild("##side", ImVec2(side_w, side_h), 0, ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
    for (int k = 0; k < TAB_COUNT; k++) {
        const char *name = menu_text(kTabNames[k]);
        float ih = ImGui::GetFontSize() + 18 * scale;
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushID(k);
        if (ImGui::InvisibleButton("##cat", ImVec2(side_w - 12 * scale, ih))) g_tab = g_side = k, g_in_page = true, g_focus_page = k;
        bool hot = ImGui::IsItemHovered();
        ImGui::PopID();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        bool on = k == g_tab;
        if (on || hot)
            dl->AddRectFilled(p, ImVec2(p.x + side_w - 12 * scale, p.y + ih), on ? IM_COL32(255, 122, 26, 34) : IM_COL32(255, 255, 255, 12),
                              4 * scale);
        if (on) dl->AddRectFilled(p, ImVec2(p.x + 4 * scale, p.y + ih), IM_COL32(255, 122, 26, 255), 2 * scale);
        if (!g_in_page && g_side == k)
            dl->AddRect(p, ImVec2(p.x + side_w - 12 * scale, p.y + ih), IM_COL32(255, 122, 26, 255), 4 * scale, 0, 2 * scale);
        ImU32 tc = on ? IM_COL32(255, 140, 50, 255)
                 : k >= PW_TAB_DIM ? ImGui::GetColorU32(ImGuiCol_TextDisabled) : ImGui::GetColorU32(ImGuiCol_Text);
        dl->AddText(ImVec2(p.x + 18 * scale, p.y + (ih - ImGui::GetFontSize()) * 0.5f), tc, name);
    }
    ImGui::EndChild();
    ImGui::SameLine(0, 0);
    {   // the line between the categories and the page
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + 8 * scale, p.y), ImVec2(p.x + 8 * scale, p.y + side_h),
                                            IM_COL32(255, 255, 255, 40), 1.0f);
        ImGui::SetCursorScreenPos(ImVec2(p.x + 28 * scale, p.y));
    }
    ImGui::BeginGroup();
    // in the column the page is shown but takes no cursor: its rows are out of ImGui's navigation until A enters it
    if (!g_in_page) ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    if (g_in_page && g_focus_page == g_tab) {
        opt_focus_first();
        g_focus_page = -1;
    }
    // the page's rows are a NavFlattened child of this window itself: ImGui clips the items of a direct child only, so
    // behind a second child level the rows scrolled out above would win D-pad moves from the buttons
    opt_reserve_bottom(bottom);
    switch (g_tab) {
#ifndef __PROSPERO__
    case TAB_SCREEN: tab_screen(scale); break;
#endif
    case TAB_GRAPHICS: tab_graphics(scale); break;
#ifndef __PROSPERO__
    case TAB_SOUND: tab_sound(scale); break;
#endif
    case TAB_CONTROLS: tab_controls(scale); break;
    case TAB_GENERAL: tab_general(scale); break;
#ifndef __PROSPERO__
    case TAB_ADVANCED: tab_advanced(scale); break;
#endif
    case TAB_HACKS: tab_hacks(scale); break;
    }
    if (!g_in_page) ImGui::PopItemFlag();
    ImGui::EndGroup();
    if (opt_left_back() && g_in_page && !settings_modal()) {   // left on a row not being edited: back to the categories
        g_in_page = false, g_side = g_tab;
        opt_edit_end();
        ImGui::SetNavID(0, ImGuiNavLayer_Main, 0, ImRect());
    }
}

void settings_tabs_done(void) {
#ifndef __PROSPERO__
    if (g_tab != TAB_ADVANCED) g_modal = false;
#endif
}
