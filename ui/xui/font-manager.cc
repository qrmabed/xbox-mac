//
// xemu User Interface
//
// Copyright (C) 2020-2022 Matt Borgerson
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
#include "font-manager.hh"
#include "viewport-manager.hh"

#include "data/Roboto-Medium.ttf.h"
#include "data/RobotoCondensed-Regular.ttf.h"
#include "data/font_awesome_6_1_1_solid.min.otf.h"
#include "data/abxy.ttf.h"

#include <cstring>
#include <glib.h>
#include <string>

FontManager g_font_mgr;

// A plain TrueType font that ImGui's rasterizer can read (no CFF outlines,
// no collection). Gives the font's line height per em, so a size can be asked
// for the way the Mac (and Qt) mean it: the em, not ascent-to-descent.
static bool ReadableTrueType(const unsigned char *d, size_t n,
                             float *height_per_em)
{
    auto u16 = [&](size_t o) -> uint32_t {
        return o + 2 <= n ? (uint32_t)(d[o] << 8 | d[o + 1]) : 0;
    };
    auto u32 = [&](size_t o) -> uint32_t { return u16(o) << 16 | u16(o + 2); };
    uint32_t version = u32(0);
    if (version != 0x00010000 && version != 0x74727565 /* 'true' */) {
        return false;
    }
    size_t head = 0, hhea = 0;
    int needed = 0;
    for (uint32_t i = 0, count = u16(4); i < count; i++) {
        size_t rec = 12 + 16 * (size_t)i;
        size_t off = u32(rec + 8);
        if (rec + 16 > n || off >= n) {
            return false;
        }
        const char *tag = (const char *)d + rec;
        if (!memcmp(tag, "head", 4)) {
            head = off;
        } else if (!memcmp(tag, "hhea", 4)) {
            hhea = off;
        } else if (!memcmp(tag, "glyf", 4) || !memcmp(tag, "loca", 4) ||
                   !memcmp(tag, "cmap", 4) || !memcmp(tag, "hmtx", 4)) {
            needed++;
        }
    }
    uint32_t upem = head ? u16(head + 18) : 0;
    if (needed != 4 || !hhea || !upem) {
        return false;
    }
    int ascent = (int16_t)u16(hhea + 4), descent = (int16_t)u16(hhea + 6);
    *height_per_em = (float)(ascent - descent) / (float)upem;
    return *height_per_em > 0.5f && *height_per_em < 3.0f;
}

// The home screen's type, as in the family's other apps: the Mac's own system
// font (SF Pro) when it can be read, else the Roboto that comes with xemu.
static void AddHomeFonts(ImFont **out, float scale, float pixel_density)
{
    static std::string system_font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const char *path = getenv("XBOX_HOME_FONT"); // test aid
#ifdef __APPLE__
        if (!path) {
            path = "/System/Library/Fonts/SFNS.ttf";
        }
#endif
        gchar *data = nullptr;
        gsize len = 0;
        float ratio;
        if (path && g_file_get_contents(path, &data, &len, nullptr) &&
            ReadableTrueType((const unsigned char *)data, len, &ratio)) {
            system_font.assign(data, len);
        }
        g_free(data);
    }

    const void *data = Roboto_Medium_data;
    size_t size = Roboto_Medium_size;
    if (!system_font.empty()) {
        data = system_font.data();
        size = system_font.size();
    }
    float ratio = 1.17f;
    ReadableTrueType((const unsigned char *)data, size, &ratio);

    static const ImWchar ranges[] = { 0x0020, 0x00FF, 0x2010, 0x2027, 0 };
    static const float px[4] = { 13, 16, 30, 34 };
    for (int i = 0; i < 4; i++) {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.RasterizerDensity = pixel_density;
        out[i] = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
            (void *)data, (int)size, px[i] * ratio * scale, &config, ranges);
    }
}

FontManager::FontManager()
{
    m_last_viewport_scale = 1;
    m_last_pixel_density = 1;
}

void FontManager::Rebuild()
{
    ImGuiIO &io = ImGui::GetIO();

    io.Fonts->Clear();

    float scale = g_viewport_mgr.m_scale;
    float pixel_density = g_viewport_mgr.m_pixel_density;

    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.RasterizerDensity = pixel_density;
        m_default_font = io.Fonts->AddFontFromMemoryTTF(
            (void *)Roboto_Medium_data, Roboto_Medium_size,
            16.0f * scale, &config);
        m_menu_font_small = io.Fonts->AddFontFromMemoryTTF(
            (void *)RobotoCondensed_Regular_data, RobotoCondensed_Regular_size,
            22.0f * scale, &config);
    }
    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.RasterizerDensity = pixel_density;
        config.MergeMode = true;
        config.GlyphOffset =
            ImVec2(0, 13 * scale);
        config.GlyphMaxAdvanceX = 24.0f * scale;
        static const ImWchar icon_ranges[] = { 0xf900, 0xf903, 0 };
        io.Fonts->AddFontFromMemoryTTF((void *)abxy_data, abxy_size,
                                       40.0f * scale,
                                       &config, icon_ranges);
    }
    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.RasterizerDensity = pixel_density;
        m_menu_font_medium = io.Fonts->AddFontFromMemoryTTF(
            (void *)RobotoCondensed_Regular_data, RobotoCondensed_Regular_size,
            26.0f * scale, &config);
        m_menu_font = io.Fonts->AddFontFromMemoryTTF(
            (void *)RobotoCondensed_Regular_data, RobotoCondensed_Regular_size,
            34.0f * scale, &config);
    }
    {
        ImFontConfig config;
        config.FontDataOwnedByAtlas = false;
        config.RasterizerDensity = pixel_density;
        config.MergeMode = true;
        config.GlyphOffset =
            ImVec2(0, -3 * scale);
        config.GlyphMinAdvanceX = 32.0f * scale;
        static const ImWchar icon_ranges[] = { ICON_MIN_FA, ICON_MAX_FA, 0 };
        io.Fonts->AddFontFromMemoryTTF((void *)font_awesome_6_1_1_solid_min_data,
                                       font_awesome_6_1_1_solid_min_size,
                                       18.0f * scale,
                                       &config, icon_ranges);
    }
    {
        ImFontConfig config = ImFontConfig();
        config.OversampleH = config.OversampleV = 1;
        config.PixelSnapH = true;
        config.RasterizerDensity = pixel_density;
        config.SizePixels = 13.0f * scale;
        m_fixed_width_font = io.Fonts->AddFontDefault(&config);
    }

    AddHomeFonts(m_home_font, scale, pixel_density);

    ImGui_ImplOpenGL3_DestroyFontsTexture();
    ImGui_ImplOpenGL3_CreateFontsTexture();
}

void FontManager::Update()
{
    if (g_viewport_mgr.m_scale != m_last_viewport_scale ||
        g_viewport_mgr.m_pixel_density != m_last_pixel_density) {
        Rebuild();
        m_last_viewport_scale = g_viewport_mgr.m_scale;
        m_last_pixel_density = g_viewport_mgr.m_pixel_density;
    }
}
