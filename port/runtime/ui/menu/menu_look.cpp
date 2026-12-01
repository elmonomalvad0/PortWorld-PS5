// The look the in-game menu (ui/menu/menu.cpp) and the start screen (ui/launcher/launcher.cpp) share, split from menu.cpp. The colours
// are Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors. Copyright (c) 2026 Peiikai. MIT License.
#include <stdlib.h>
#include <string.h>

#include "ui/menu/menu_look.h"

extern "C" {
#include "platform/platform.h"
#include "ui_text.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

// Roboto Medium (Apache-2.0, ui/fonts/LICENSE-Roboto.txt) with Latin and Cyrillic glyphs.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"   // #embed in C++
// The path is relative to this file: #embed does not search the -I directories, and "ui/fonts/..." embedded nothing
// after the move to ui/menu/ (23c2d01): the button icons parsed an empty font and every run fell at the title.
static const unsigned char roboto_ttf[] = {
#if defined(__has_embed)
#embed "../fonts/Roboto-Medium.ttf"
#else   // (ps5) clang 18 has no #embed: tools/build/build.py writes the bytes into roboto_ttf.inc
#include "roboto_ttf.inc"
#endif
};
#pragma clang diagnostic pop
static_assert(sizeof roboto_ttf > 100000, "Roboto-Medium.ttf not embedded");

extern "C" const unsigned char *menu_look_font_data(void) { return roboto_ttf; }   // ui/glyphs/glyphs.c

float menu_look_scale(uint32_t h) { return (h >= 720 ? h : 720) / 1080.0f; }

// Port World's own look (18/11/2026: original, orange, in the spirit of a console menu but not a copy of
// one nor recognisable as an earlier port's): deep slate panels, orange accents, pill tabs, round corners.
void menu_look_style(ImGuiStyle &s) {
    ImGui::StyleColorsDark(&s);
    // flat, like a console's system settings (the maintainer's example, 18/11/2026): small corners, see-through panel
    s.WindowRounding = 10; s.FrameRounding = 6; s.GrabRounding = 6; s.TabRounding = 6; s.ChildRounding = 6;
    s.WindowPadding = ImVec2(32, 22); s.FramePadding = ImVec2(16, 9); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 1; s.ScrollbarSize = 14; s.ScrollbarRounding = 10; s.TabBarBorderSize = 0;
    ImVec4 *c = s.Colors;
    const ImVec4 orange(PW_ORANGE_R, PW_ORANGE_G, PW_ORANGE_B, 1), orange_dim(0.55f, 0.27f, 0.08f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.085f, 0.085f, 0.095f, 0.80f);   // see-through: the game shows behind
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.09f, 0.095f, 0.11f, 0.98f);
    c[ImGuiCol_Text] = ImVec4(0.97f, 0.95f, 0.92f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.60f, 0.60f, 0.64f, 1);
    c[ImGuiCol_FrameBg] = ImVec4(0.13f, 0.135f, 0.155f, 1);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.15f, 0.12f, 1);
    c[ImGuiCol_FrameBgActive] = orange_dim;
    c[ImGuiCol_Button] = ImVec4(0.16f, 0.165f, 0.19f, 1);
    c[ImGuiCol_ButtonHovered] = orange_dim;
    c[ImGuiCol_ButtonActive] = orange;
    c[ImGuiCol_Header] = ImVec4(0.20f, 0.15f, 0.12f, 1);
    c[ImGuiCol_HeaderHovered] = orange_dim;
    c[ImGuiCol_HeaderActive] = orange;
    c[ImGuiCol_CheckMark] = orange;
    c[ImGuiCol_SliderGrab] = orange;
    c[ImGuiCol_SliderGrabActive] = ImVec4(1.0f, 0.66f, 0.35f, 1);
    c[ImGuiCol_Tab] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabHovered] = orange_dim;
    c[ImGuiCol_TabSelected] = orange;
    c[ImGuiCol_TabSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabDimmedSelected] = orange_dim;
    c[ImGuiCol_NavCursor] = orange;
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.08f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_ScrollbarGrabHovered] = orange_dim;
    c[ImGuiCol_ScrollbarGrabActive] = orange;
}

// The backdrop behind the menu: the game dimmed under a slate veil that darkens downwards, with a warm orange glow from
// the top right corner (a blurred, lit backdrop, drawn here without a picture).
void menu_look_backdrop(ImDrawList *dl, float w, float h) {
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(w, h), IM_COL32(14, 15, 19, 110), IM_COL32(14, 15, 19, 110),
                                IM_COL32(8, 8, 11, 160), IM_COL32(8, 8, 11, 160));
    const float r = (w > h ? w : h) * 0.75f;
    for (int i = 18; i > 0; i--)   // concentric discs of low alpha: a soft glow
        dl->AddCircleFilled(ImVec2(w * 0.92f, h * 0.02f), r * i / 18.0f, IM_COL32(255, 122, 26, 5), 64);
}

// Roboto Medium (Latin with Latin Extended-A for Polish, Turkish and Catalan, Cyrillic, dashes and quotes) at 26 px
// per 1080 lines, with the glyphs of the Japanese, Korean and Chinese language names merged in from a system font when
// there is one (each language is named in its own script).
static const ImWchar kRanges[] = {0x0020, 0x017F, 0x0400, 0x052F, 0x2010, 0x2027, 0};
static const struct { const char *lang; UiTextId name; } kCjk[] = {
    {"ja", UI_MENU_LANGNAME_JA}, {"ko", UI_MENU_LANGNAME_KO}, {"zh-Hans", UI_MENU_LANGNAME_ZH_HANS},
    {"zh-Hant", UI_MENU_LANGNAME_ZH_HANT}, {"th", UI_MENU_LANGNAME_TH},
};

static const char *g_font_lang;                        // the menu language the atlas was built for
static ImVector<ImWchar> g_ranges[sizeof kCjk / sizeof *kCjk];   // read when the texture is built, after this returns

int menu_look_fonts_stale(void) { return g_font_lang != menu_lang(); }

// A CJK menu language takes the glyphs of its whole catalog from the system font; the other rows only the names of
// the CJK languages in the language lists. Without the system font the CJK menu shows boxes.
void menu_look_fonts(float scale) {
    enum { N = sizeof kCjk / sizeof *kCjk };
    g_font_lang = menu_lang();
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    fa->Clear();
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    fa->AddFontFromMemoryTTF((void *)roboto_ttf, (int)sizeof roboto_ttf, 26.0f * scale, &fc, kRanges);
    int merged = 0;
    for (int i = 0; i < N; i++) {
        char path[512];
        uint64_t size = 0;
        uint8_t *data;
        if (!plat_font_path(kCjk[i].lang, path, sizeof path) || !(data = plat_file_read(path, &size))) continue;
        merged++;
        ImFontGlyphRangesBuilder b;
        b.AddText(ui_text_in("en", kCjk[i].name));
        if (!strcmp(kCjk[i].lang, g_font_lang))
            for (int id = 0; id < UI_TEXT_COUNT; id++) b.AddText(ui_text_in(g_font_lang, (UiTextId)id));
        g_ranges[i].clear();
        b.BuildRanges(&g_ranges[i]);
        ImFontConfig mc;
        mc.MergeMode = true;   // the atlas frees data (IM_FREE is free by default)
        fa->AddFontFromMemoryTTF(data, (int)size, 26.0f * scale, &mc, g_ranges[i].Data);
    }
    rt_log("menu: font atlas at %.1f px for menu language %s, CJK glyphs from %d of %d system fonts", 26.0f * scale,
           g_font_lang, merged, (int)N);
}

// The launcher's other sizes: Roboto, with the system font of a CJK or Thai menu language merged in like the main
// font, or its titles and buttons show "?" for every glyph (discussion #193). Call after menu_look_fonts.
ImFont *menu_look_font_at(float px) {
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    ImFont *font = fa->AddFontFromMemoryTTF((void *)roboto_ttf, (int)sizeof roboto_ttf, px, &fc, kRanges);
    for (size_t i = 0; i < sizeof kCjk / sizeof *kCjk; i++) {
        char path[512];
        uint64_t size = 0;
        uint8_t *data;
        if (!g_font_lang || strcmp(kCjk[i].lang, g_font_lang) || g_ranges[i].empty() ||
            !plat_font_path(kCjk[i].lang, path, sizeof path) || !(data = plat_file_read(path, &size)))
            continue;
        ImFontConfig mc;
        mc.MergeMode = true;   // the atlas frees data
        fa->AddFontFromMemoryTTF(data, (int)size, px, &mc, g_ranges[i].Data);
    }
    return font;
}
