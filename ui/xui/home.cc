//
// Home screen: drop a disc image on the window to play it.
//
// Shown whenever no disc is in the drive. A dropped (or picked) disc image
// is identified by its title ID, its box art and disc art are fetched from
// the xemu title database (and kept), the box and disc are shown while the
// disc is put in the drive, and the machine is reset to boot it.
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
#include "common.hh"
#include "home.hh"
#include "disc-info.hh"
#include "actions.hh"
#include "font-manager.hh"
#include "main-menu.hh"
#include "misc.hh"
#include "scene-manager.hh"
#include "viewport-manager.hh"
#include "welcome.hh"
#include "snapshot-manager.hh"
#include "xemu-hud.h"
#include "../xemu-input.h"
#include "../xemu-korys.h"
#include "../xemu-notifications.h"
#include "../xemu-os-utils.h"
#include "../xemu-snapshots.h"
#include "xemu-version.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <thread>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
using json = nlohmann::json;

HomeScreen g_home;

static constexpr char kAppName[] = "Xbox";
static constexpr size_t kMaxGames = 24; // kept in library.json
static constexpr size_t kMaxTiles = 12; // shown under PLAYED RECENTLY
static constexpr char kArtBaseUrl[] =
    "https://raw.githubusercontent.com/xemu-project/xdb/master/titles/";

// ---- the look: common/DESIGN.md (Xbox row) and common/qt-home/KonsoleHome.cpp
static const ImU32 kInk = IM_COL32(0x09, 0x0E, 0x0A, 255);
// the black jungleLauncher leaves on the screen when it hands a game over
static const ImU32 kLauncherBlack = IM_COL32(3, 4, 4, 255);
static const ImU32 kPanel = IM_COL32(0x12, 0x1A, 0x13, 255);
static const ImU32 kAccent = IM_COL32(0x96, 0xEB, 0x32, 255);
static const ImU32 kAccent2 = IM_COL32(0x4F, 0xA8, 0x2A, 255);
static const ImU32 kText = IM_COL32(0xF2, 0xF4, 0xF7, 255);
static const ImU32 kDim = IM_COL32(0x8A, 0x8F, 0x9C, 255);
static const ImU32 kAlert = IM_COL32(0xFF, 0x5A, 0x5F, 255);
static const ImU32 kWhite = IM_COL32(255, 255, 255, 255);
static constexpr char kHint[] = ".iso (.xiso / full disc)";

static constexpr float kLaunchTime = 1.4f; // the game starts this long after a drop
static constexpr float kRevealTime = 0.3f; // the ink lifts off the game

enum { kFont13, kFont16, kFont30, kFont34 }; // g_font_mgr.m_home_font

// Bumped by the download thread whenever new artwork lands on disk
static std::atomic<int> s_art_generation{ 0 };

// ---- the Mac menu bar (ui/xemu-mac-menu.m) talks to the UI loop through
// these: its clicks are queued, and what it shows is copied here each frame
static std::mutex s_menu_mu;
static std::vector<int> s_menu_queue;  // under s_menu_mu
static std::string s_players;          // under s_menu_mu
static std::string s_settings_dir;     // set once, before the menu exists
static std::atomic<bool> s_playing{ false }, s_paused{ false },
    s_has_state{ false }, s_rumble{ true };

extern "C" {
void korys_menu_post(int action)
{
    std::lock_guard<std::mutex> lock(s_menu_mu);
    s_menu_queue.push_back(action);
}
bool korys_menu_playing(void) { return s_playing; }
bool korys_menu_paused(void) { return s_paused; }
bool korys_menu_has_state(void) { return s_has_state; }
bool korys_menu_rumble(void) { return s_rumble; }
char *korys_menu_players(void)
{
    std::lock_guard<std::mutex> lock(s_menu_mu);
    return strdup(s_players.c_str());
}
const char *korys_app_name(void) { return "Xbox"; }
const char *korys_settings_dir(void) { return s_settings_dir.c_str(); }
}

// ---------------------------------------------------------------- helpers

// One line in the play log (stderr; the Mac app keeps it in a file)
static void G_GNUC_PRINTF(1, 2) Log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("[xbox] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

static ImU32 Fade(ImU32 col, float alpha)
{
    float a = (float)((col >> IM_COL32_A_SHIFT) & 0xff) *
              ImClamp(alpha, 0.0f, 1.0f);
    return (col & ~IM_COL32_A_MASK) | ((ImU32)(a + 0.5f) << IM_COL32_A_SHIFT);
}

static float EaseOutBack(float t)
{
    const float c1 = 1.70158f, c3 = c1 + 1;
    t = ImClamp(t, 0.0f, 1.0f);
    return 1 + c3 * powf(t - 1, 3) + c1 * powf(t - 1, 2);
}

// Moves v toward target at a steady pace: the whole way in `seconds`
static float Toward(float v, float target, float seconds)
{
    float step = ImGui::GetIO().DeltaTime / seconds;
    return v < target ? ImMin(target, v + step) : ImMax(target, v - step);
}

static bool FileExists(const std::string &path)
{
    return !path.empty() && qemu_access(path.c_str(), R_OK) == 0;
}

static std::string BasePath(const char *name)
{
    return std::string(xemu_settings_get_base_path()) + name;
}

static std::string ArtPath(uint32_t title_id, const char *kind)
{
    return BasePath("covers") + G_DIR_SEPARATOR_S +
           string_format("%08x_%s.jpg", title_id, kind);
}

// ---- text: sizes and weights as in the other apps (bold = drawn twice,
// a hair apart, since the system font comes in one weight here)

static ImFont *HomeFont(int which)
{
    ImFont *f = g_font_mgr.m_home_font[which];
    return f ? f : g_font_mgr.m_default_font;
}

static float Snap(float v)
{
    float d = g_viewport_mgr.m_pixel_density;
    return floorf(v * d + 0.5f) / d;
}

static ImVec2 TextSize(int which, const char *text, const char *end = nullptr)
{
    ImFont *f = HomeFont(which);
    return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, text, end);
}

static void DrawText(ImDrawList *dl, int which, ImVec2 pos, ImU32 col,
                     const char *text, const char *end = nullptr,
                     float bold = 0)
{
    ImFont *f = HomeFont(which);
    pos = ImVec2(Snap(pos.x), Snap(pos.y));
    dl->AddText(f, f->FontSize, pos, col, text, end);
    // stems widen by `bold`, bars by a third of it
    int passes = (int)ceilf(bold / 0.5f);
    for (int k = 0; k <= passes && bold > 0; k++) {
        for (int j = 0; j < 2; j++) {
            if (k || j) {
                dl->AddText(f, f->FontSize,
                            ImVec2(pos.x + bold * k / passes,
                                   pos.y + bold * 0.35f * j),
                            col, text, end);
            }
        }
    }
}

// One line centred in [x, x + w], cut short with an ellipsis if too long
static void DrawTextLine(ImDrawList *dl, int which, float x, float w, float y,
                         ImU32 col, const std::string &text, float bold = 0)
{
    std::string s = text;
    if (TextSize(which, s.c_str()).x > w) {
        while (!s.empty() &&
               TextSize(which, (s + "\xe2\x80\xa6").c_str()).x > w) {
            s.pop_back();
            while (!s.empty() && ((unsigned char)s.back() & 0xC0) == 0x80) {
                s.pop_back(); // a whole UTF-8 character at a time
            }
        }
        s += "\xe2\x80\xa6";
    }
    float tw = TextSize(which, s.c_str()).x;
    DrawText(dl, which, ImVec2(x + (w - tw) / 2, y), col, s.c_str(), nullptr,
             bold);
}

// Word-wrapped within [x, x + w], each line centred; at most max_lines
static void DrawTextWrapped(ImDrawList *dl, int which, float x, float w,
                            float y, ImU32 col, const char *text,
                            int max_lines, float bold = 0)
{
    ImFont *f = HomeFont(which);
    const char *end = text + strlen(text);
    const char *line = text;
    for (int n = 0; n < max_lines && line < end; n++) {
        const char *brk = f->CalcWordWrapPositionA(1.0f, line, end, w);
        if (brk == line) {
            brk = line + 1; // A single glyph wider than the box
        }
        float tw = TextSize(which, line, brk).x;
        DrawText(dl, which, ImVec2(x + (w - tw) / 2, y + n * f->FontSize),
                 col, line, brk, bold);
        line = brk;
        while (line < end && (*line == ' ' || *line == '\n')) {
            line++;
        }
    }
}

// ---- shapes

// A rounded rectangle's outline, clockwise, `seg` points per corner
static std::vector<ImVec2> RoundRect(ImVec2 a, ImVec2 b, float r, int seg = 12)
{
    float w = b.x - a.x, h = b.y - a.y;
    r = ImClamp(r, 0.0f, ImMin(w, h) / 2);
    std::vector<ImVec2> pts;
    pts.reserve(4 * (seg + 1));
    const float cx[4] = { b.x - r, b.x - r, a.x + r, a.x + r };
    const float cy[4] = { a.y + r, b.y - r, b.y - r, a.y + r };
    for (int c = 0; c < 4; c++) {
        float a0 = -IM_PI / 2 + c * IM_PI / 2;
        for (int i = 0; i <= seg; i++) {
            float an = a0 + (IM_PI / 2) * i / seg;
            pts.push_back(ImVec2(cx[c] + r * cosf(an), cy[c] + r * sinf(an)));
        }
    }
    return pts;
}

// The drop panel's dashed outline: 10 on, 8 off
static void Dashed(ImDrawList *dl, const std::vector<ImVec2> &pts, float width,
                   ImU32 col, float on, float off)
{
    float phase = 0;
    bool drawing = true;
    for (size_t i = 0; i < pts.size(); i++) {
        ImVec2 a = pts[i];
        const ImVec2 b = pts[(i + 1) % pts.size()];
        if (drawing) {
            dl->PathLineTo(a);
        }
        for (;;) {
            ImVec2 d = b - a;
            float len = sqrtf(d.x * d.x + d.y * d.y);
            float left = (drawing ? on : off) - phase;
            if (len <= left) {
                phase += len;
                break;
            }
            ImVec2 c = a + d * (left / len);
            if (drawing) {
                dl->PathLineTo(c);
                dl->PathStroke(col, 0, width);
            } else {
                dl->PathLineTo(c);
            }
            drawing = !drawing;
            phase = 0;
            a = c;
        }
    }
    if (drawing) {
        dl->PathLineTo(pts[0]);
        dl->PathStroke(col, 0, width);
    }
    dl->PathClear();
}

// A band between the rounded box grown by o1 and by o2, coloured c1 -> c2
// (the launch glow is a few of these)
static void Band(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, float o1,
                 float o2, ImU32 c1, ImU32 c2)
{
    std::vector<ImVec2> in =
        RoundRect(a - ImVec2(o1, o1), b + ImVec2(o1, o1), r + o1, 16);
    std::vector<ImVec2> out =
        RoundRect(a - ImVec2(o2, o2), b + ImVec2(o2, o2), r + o2, 16);
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int n = (int)in.size();
    dl->PrimReserve(n * 6, n * 2);
    unsigned int base = dl->_VtxCurrentIdx;
    for (int i = 0; i < n; i++) {
        dl->PrimWriteVtx(in[i], uv, c1);
        dl->PrimWriteVtx(out[i], uv, c2);
    }
    for (int i = 0; i < n; i++) {
        unsigned int j = (i + 1) % n;
        dl->PrimWriteIdx((ImDrawIdx)(base + 2 * i));
        dl->PrimWriteIdx((ImDrawIdx)(base + 2 * j));
        dl->PrimWriteIdx((ImDrawIdx)(base + 2 * j + 1));
        dl->PrimWriteIdx((ImDrawIdx)(base + 2 * i));
        dl->PrimWriteIdx((ImDrawIdx)(base + 2 * j + 1));
        dl->PrimWriteIdx((ImDrawIdx)(base + 2 * i + 1));
    }
}

// The Xbox glyph: a disc with its hub (KonsoleHome.cpp, Glyph::Disc)
static void Glyph(ImDrawList *dl, ImVec2 c, float s, float alpha)
{
    float w = s * 0.12f;
    dl->AddCircle(c, s / 2 - w / 2, Fade(kAccent, alpha), 64, w);
    dl->AddCircle(c, s * 0.18f, Fade(kAccent2, alpha), 40, w * 0.7f);
    dl->AddCircleFilled(c, s * 0.07f, Fade(kAccent, alpha), 20);
}

// ---------------------------------------------------------------- artwork

static size_t WriteToFile(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    return fwrite(ptr, size, nmemb, (FILE *)userdata);
}

static bool Download(const std::string &url, const std::string &path)
{
    std::string tmp = path + ".part";
    FILE *f = qemu_fopen(tmp.c_str(), "wb");
    if (!f) {
        return false;
    }
    bool ok = false;
    CURL *curl = curl_easy_init();
    if (curl) {
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "xemu");
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteToFile);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
        ok = curl_easy_perform(curl) == CURLE_OK;
        curl_easy_cleanup(curl);
    }
    long size = ftell(f);
    fclose(f);

    // Only keep it if it really is a JPEG
    if (ok && size > 1024) {
        unsigned char magic[2] = { 0, 0 };
        FILE *check = qemu_fopen(tmp.c_str(), "rb");
        if (check) {
            ok = fread(magic, 1, 2, check) == 2 && magic[0] == 0xFF &&
                 magic[1] == 0xD8;
            fclose(check);
        }
    } else {
        ok = false;
    }

    if (ok) {
        std::error_code ec;
        std::filesystem::rename(std::filesystem::path(tmp),
                                std::filesystem::path(path), ec);
        ok = !ec;
    }
    if (!ok) {
        qemu_unlink(tmp.c_str());
    }
    return ok;
}

static void FetchArtThread(uint32_t title_id)
{
    // Title 0x4C410015 is filed under titles/LA/021/
    char pub[3] = { (char)(title_id >> 24), (char)(title_id >> 16), 0 };
    if (!g_ascii_isalnum(pub[0]) || !g_ascii_isalnum(pub[1])) {
        return;
    }
    std::string base =
        std::string(kArtBaseUrl) + pub +
        string_format("/%03u/", (unsigned)(title_id & 0xffff));

    static const struct {
        const char *kind, *file;
    } wanted[] = { { "front", "cover_front.jpg" }, { "disc", "media.jpg" } };
    for (const auto &w : wanted) {
        std::string path = ArtPath(title_id, w.kind);
        if (!FileExists(path) && Download(base + w.file, path)) {
            s_art_generation++;
        }
    }
}

void HomeScreen::RequestArt(uint32_t title_id)
{
    if (!title_id || m_art_requested.count(title_id)) {
        return;
    }
    m_art_requested.insert(title_id);
    if (FileExists(ArtPath(title_id, "front")) &&
        FileExists(ArtPath(title_id, "disc"))) {
        return;
    }
    g_mkdir_with_parents(BasePath("covers").c_str(), 0755);
    std::thread(FetchArtThread, title_id).detach();
}

HomeScreen::Art *HomeScreen::GetArt(uint32_t title_id, const char *kind)
{
    if (!title_id) {
        return nullptr;
    }
    Art &art = m_art[string_format("%08x_%s", title_id, kind)];
    if (art.tex) {
        return &art;
    }
    if (art.tried) {
        return nullptr;
    }
    art.tried = true;

    FILE *f = qemu_fopen(ArtPath(title_id, kind).c_str(), "rb");
    if (!f) {
        return nullptr;
    }
    int w, h, channels;
    stbi_set_flip_vertically_on_load(0);
    unsigned char *data = stbi_load_from_file(f, &w, &h, &channels, 4);
    fclose(f);
    if (!data) {
        return nullptr;
    }

    GLint align = 4, row_length = 0, bound = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    glGenTextures(1, &art.tex);
    glBindTexture(GL_TEXTURE_2D, art.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 data);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glBindTexture(GL_TEXTURE_2D, bound);
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
    stbi_image_free(data);

    art.w = w;
    art.h = h;
    return &art;
}

// ---------------------------------------------------------------- library

void HomeScreen::LoadLibrary()
{
    m_games.clear();
    gchar *text = nullptr;
    if (!g_file_get_contents(BasePath("library.json").c_str(), &text, nullptr,
                             nullptr)) {
        return;
    }
    json doc = json::parse(text, nullptr, false);
    g_free(text);
    if (doc.is_discarded() || !doc.is_object() || !doc["games"].is_array()) {
        return;
    }
    for (const auto &j : doc["games"]) {
        if (!j.is_object()) {
            continue;
        }
        Game g;
        g.path = j.value("path", "");
        g.title = j.value("title", "");
        g.title_id = j.value("title_id", (uint32_t)0);
        g.last_played = j.value("last_played", (int64_t)0);
        if (!g.path.empty() && m_games.size() < kMaxGames) {
            m_games.push_back(g);
        }
    }
}

void HomeScreen::SaveLibrary()
{
    json games = json::array();
    for (const auto &g : m_games) {
        games.push_back({ { "path", g.path },
                          { "title", g.title },
                          { "title_id", g.title_id },
                          { "last_played", g.last_played } });
    }
    json doc = { { "games", games } };
    std::string text =
        doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
    g_file_set_contents(BasePath("library.json").c_str(), text.c_str(),
                        text.size(), nullptr);
}

void HomeScreen::Remember(const Game &game)
{
    Game g = game;
    g.last_played = g_get_real_time() / G_USEC_PER_SEC;
    g.hover = 0;
    g.missing = false;
    for (auto it = m_games.begin(); it != m_games.end();) {
        it = it->path == g.path ? m_games.erase(it) : it + 1;
    }
    m_games.insert(m_games.begin(), g);
    if (m_games.size() > kMaxGames) {
        m_games.resize(kMaxGames);
    }
    SaveLibrary();
}

// ---------------------------------------------------------------- flow

static HomeScreen *s_home_for_exit;
static bool s_from_launcher; // started by jungleLauncher with KONSOLE_PLAY
// While this is on the home screen stays plain dark: the launcher's customer
// sees the launch picture and the game, never this app's own home. A message
// about a game that will not open brings the home back.
static bool s_bare;

void HomeScreen::LogStop()
{
    if (m_game_t0 <= 0)
        return;
    Log("stop title=\"%s\" played_s=%d", m_launch.title.c_str(),
        (int)(ImGui::GetTime() - m_game_t0 + 0.5));
    m_game_t0 = 0;
}

// A controller joined or left a player slot (ui/xemu-input.c)
extern "C" void korys_controller_event(int player, const char *name,
                                       bool connected)
{
    std::string n = name && name[0] ? name : "Controller";
    Log("controller player=%d name=\"%s\" event=%s", player, n.c_str(),
        connected ? "connected" : "disconnected");
    g_home.ShowStatus(connected ? string_format("Player %d: %s", player,
                                                n.c_str()) :
                                  n + " disconnected",
                      false);
}

void HomeScreen::Init()
{
    m_initialized = true;
    s_settings_dir = xemu_settings_get_base_path();
    s_home_for_exit = this;
    atexit([] {
        if (s_home_for_exit)
            s_home_for_exit->LogStop();
    });
    curl_global_init(CURL_GLOBAL_DEFAULT);
    LoadLibrary();
    Log("start app=Xbox version=%s commit=%.7s scale=%dx vsync=%d games=%d "
        "rumble=%d",
        xemu_version, xemu_commit, nv2a_get_surface_scale_factor(),
        (int)g_config.display.window.vsync, (int)m_games.size(),
        (int)xemu_input_rumble_all());
#ifdef __APPLE__
    xemu_mac_menu_install();
#endif
}

// Every 10 seconds of play: how fast the game is drawing and how hot the
// machine is. This is what tells a smooth game from a struggling one.
void HomeScreen::LogPerformance(bool playing)
{
    double now = ImGui::GetTime();
    if (!playing) {
        m_perf_last = now;
        m_ui_frames = 0;
        m_fps_sum = m_fps_n = m_fps_min = m_fps_max = 0;
        return;
    }
    m_ui_frames++;
    if (now >= m_perf_sample_next) {
        m_perf_sample_next = now + 1;
        unsigned int fps = g_nv2a_stats.increment_fps;
        m_fps_sum += fps;
        m_fps_min = m_fps_n ? ImMin(m_fps_min, fps) : fps;
        m_fps_max = ImMax(m_fps_max, fps);
        m_fps_n++;
    }
    if (now - m_perf_last >= 10 && m_fps_n) {
        Log("perf t=%d fps=%.1f min=%u max=%u screen_fps=%.1f scale=%dx "
            "heat=%d running=%d",
            (int)(now - m_game_t0), (double)m_fps_sum / m_fps_n, m_fps_min,
            m_fps_max, m_ui_frames / (now - m_perf_last),
            nv2a_get_surface_scale_factor(), xemu_get_thermal_state(),
            (int)runstate_is_running());
        m_perf_last = now;
        m_ui_frames = 0;
        m_fps_sum = m_fps_n = m_fps_min = m_fps_max = 0;
    }
}

void HomeScreen::HandleEvent(const SDL_Event *event)
{
    switch (event->type) {
    case SDL_EVENT_DROP_BEGIN:
    case SDL_EVENT_DROP_POSITION:
        m_drag_hover = true;
        m_state_drag_seen = ImGui::GetTime();
        break;
    case SDL_EVENT_DROP_FILE:
        if (event->drop.data && m_pending_path.empty()) {
            m_pending_path = event->drop.data;
            m_drop_pos = ImVec2(event->drop.x, event->drop.y);
        }
        m_drag_hover = false;
        break;
    case SDL_EVENT_DROP_COMPLETE:
        m_drag_hover = false;
        break;
    default:
        break;
    }
}

void HomeScreen::Play(const char *path)
{
    if (!m_initialized) {
        Init();
    }
    if (m_state == State::Launching) {
        return;
    }

    DiscInfo info;
    if (!ReadDiscInfo(path, &info)) {
        std::filesystem::path p(path);
        std::string name = p.filename().string();
        std::string ext = p.extension().string();
        for (auto &c : ext) {
            c = g_ascii_tolower(c);
        }
        if (!FileExists(path)) {
            ShowStatus("Couldn\u2019t open \u201c" + name + "\u201d.", true);
        } else if (ext != ".iso" && ext != ".xiso") {
            ShowStatus("\u201c" + name + "\u201d isn\u2019t an Xbox game. "
                       "Xbox games end in " + kHint + ".", true);
        } else {
            ShowStatus("Couldn\u2019t read \u201c" + name +
                       "\u201d as an Xbox game. It may be damaged.", true);
        }
        Log("rejected file=\"%s\"", name.c_str());
        return;
    }

    m_launch = Game();
    m_launch.path = path;
    m_launch.title = info.title;
    m_launch.title_id = info.title_id;
    m_launch.offset = info.offset;
    RequestArt(info.title_id);

    // Quiet whatever is running while the new disc goes in
    if (runstate_is_running()) {
        vm_stop(RUN_STATE_PAUSED);
    }
    m_status.clear();
    m_state = State::Launching;
    m_state_t0 = ImGui::GetTime();
}

void HomeScreen::ShowStatus(const std::string &text, bool error)
{
    m_status = text;
    m_status_error = error;
    m_status_t0 = ImGui::GetTime();
    if (error && !text.empty()) {
        s_bare = false; // show the home, so the message has its place
    }
}

void HomeScreen::FinishLaunch()
{
    Error *err = NULL;
    xemu_load_disc_at(m_launch.path.c_str(), m_launch.offset, &err);
    if (err) {
        ShowStatus(std::string("Couldn\u2019t start ") + m_launch.title +
                       ": " + error_get_pretty(err),
                   true);
        Log("load failed title=\"%s\": %s", m_launch.title.c_str(),
            error_get_pretty(err));
        error_free(err);
        EnterHome();
        return;
    }

    Log("play title=\"%s\" id=%08x file=\"%s\" offset=0x%" PRIx64
        " cover=%d disc=%d",
        m_launch.title.c_str(), m_launch.title_id,
        std::filesystem::path(m_launch.path).filename().string().c_str(),
        m_launch.offset, (int)FileExists(ArtPath(m_launch.title_id, "front")),
        (int)FileExists(ArtPath(m_launch.title_id, "disc")));
    m_game_t0 = ImGui::GetTime();

    Remember(m_launch);
    const char *games_dir = g_config.general.games_dir;
    if (!games_dir || !games_dir[0]) {
        std::string dir = std::filesystem::path(m_launch.path)
                              .parent_path()
                              .string();
        xemu_settings_set_string(&g_config.general.games_dir, dir.c_str());
    }

    std::string title = std::string(kAppName) + " - " + m_launch.title;
    SDL_SetWindowTitle(xemu_get_window(), title.c_str());
    s_has_state = HasState(StateName());
    if (!runstate_is_running()) {
        vm_start();
    }
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);

    m_state = State::Revealing;
    m_state_t0 = ImGui::GetTime();
}

void HomeScreen::EnterHome()
{
    m_state = State::Home;
    m_state_t0 = ImGui::GetTime();
    LogStop();
    if (s_from_launcher && !(m_status_error && !m_status.empty())) {
        // the game came from the launcher: putting it away closes the app
        // (a game that would not open shows its message first: see Draw)
        Log("back to launcher");
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
        return;
    }
    Log("home");
    for (auto &g : m_games) {
        g.missing = !FileExists(g.path);
        g.hover = 0;
        RequestArt(g.title_id);
    }
    SDL_SetWindowTitle(xemu_get_window(), kAppName);
}

bool HomeScreen::CoversFramebuffer()
{
    return m_state == State::Home || m_state == State::Launching;
}

bool HomeScreen::IsHome()
{
    return m_state == State::Home || m_state == State::Launching;
}

// ---------------------------------------------------------------- drawing
//
// Sizes are the other apps' points (common/DESIGN.md), times the UI scale.

// The game's own art in a rounded box: near-square art fills it, box covers
// are shown whole (centred). The glyph stands in until the art is here.
void HomeScreen::DrawArt(ImDrawList *dl, const Game &game, ImVec2 a, ImVec2 b,
                         float radius, float glyph, float alpha)
{
    dl->AddRectFilled(a, b, Fade(kPanel, alpha), radius);
    Art *art = GetArt(game.title_id, "front");
    float fade = 0;
    if (art) {
        // art that was already here shows at once; art that just came
        // down from the internet fades in
        double now = ImGui::GetTime();
        if (art->shown_at < 0) {
            art->shown_at = art->late ? now : now - 1;
        }
        fade = ImClamp((float)(now - art->shown_at) / 0.3f, 0.0f, 1.0f);
    }
    if (fade < 1) {
        Glyph(dl, (a + b) * 0.5f, glyph, alpha * (1 - fade));
    }
    if (!art) {
        return;
    }
    float w = b.x - a.x, h = b.y - a.y;
    float ar = (float)art->w / ImMax(1, art->h);
    ImTextureID tex = (ImTextureID)(intptr_t)art->tex;
    ImU32 col = Fade(kWhite, alpha * fade);
    if (ar > 0.85f && ar < 1.18f) {
        ImVec2 uv0(0, 0), uv1(1, 1);
        if (ar > w / h) {
            uv0.x = (1 - (w / h) / ar) / 2;
            uv1.x = 1 - uv0.x;
        } else {
            uv0.y = (1 - ar / (w / h)) / 2;
            uv1.y = 1 - uv0.y;
        }
        dl->AddImageRounded(tex, a, b, uv0, uv1, col, radius);
    } else {
        float fw = w, fh = w / ar;
        if (fh > h) {
            fh = h;
            fw = h * ar;
        }
        ImVec2 c = (a + b) * 0.5f;
        dl->AddImage(tex, ImVec2(c.x - fw / 2, c.y - fh / 2),
                     ImVec2(c.x + fw / 2, c.y + fh / 2), ImVec2(0, 0),
                     ImVec2(1, 1), col);
    }
}

// The drop panel's place: the panel, the status line and the recent tiles
// are centred on screen as one block
static void PanelRect(int tiles, ImVec2 *a, ImVec2 *b)
{
    float s = g_viewport_mgr.m_scale;
    ImVec2 size = ImGui::GetIO().DisplaySize;
    float w = ImMin(760 * s, size.x - 96 * s), h = 300 * s;
    int per_row = ImMax(1, (int)((ImMin(1100 * s, size.x - 48 * s) + 24 * s) /
                                 (156 * s)));
    int rows = (tiles + per_row - 1) / per_row;
    float recent = rows ? (36 + 18 + 14 + rows * (132 + 8 + 18 + 24)) * s : 0;
    float top = ImMax(32 * s, (size.y - (h + 48 * s + recent)) / 2);
    *a = ImVec2((size.x - w) / 2, top);
    *b = ImVec2(a->x + w, top + h);
}

void HomeScreen::DrawHome(ImDrawList *dl)
{
    ImGuiIO &io = ImGui::GetIO();
    float s = g_viewport_mgr.m_scale;
    float W = io.DisplaySize.x;
    double now = ImGui::GetTime();
    bool launching = m_state == State::Launching;
    bool interactive = !launching && !io.WantCaptureMouse &&
                       !g_scene_mgr.IsDisplayingScene() &&
                       !first_boot_window.is_open;
    ImVec2 mouse = io.MousePos;
    bool clicked = interactive && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool want_hand = false;
    int tiles = (int)ImMin(m_games.size(), kMaxTiles);

    dl->AddRectFilled(ImVec2(0, 0), io.DisplaySize, kInk);

    // ---- the drop panel (grows to 103 % while a file is dragged over)
    ImVec2 pa, pb;
    PanelRect(tiles, &pa, &pb);
    bool over_panel = interactive && mouse.x >= pa.x && mouse.x < pb.x &&
                      mouse.y >= pa.y && mouse.y < pb.y;
    want_hand |= over_panel;
    m_drag_anim = Toward(m_drag_anim, m_drag_hover ? 1 : 0, 0.16f);
    float grow = 1 + 0.03f * m_drag_anim;
    ImVec2 pc = (pa + pb) * 0.5f, half = (pb - pa) * (0.5f * grow);
    ImVec2 a = pc - half, b = pc + half;
    dl->AddRectFilled(a, b, kPanel, 28 * s);
    Dashed(dl,
           RoundRect(a + ImVec2(6 * s, 6 * s), b - ImVec2(6 * s, 6 * s),
                     22 * s, 16),
           2 * s, m_drag_hover || over_panel ? kAccent : kDim, 10 * s, 8 * s);

    // glyph, title and hint: one centred block
    const char *title =
        m_drag_hover ? "Let go to play" : "Drop an Xbox game here";
    std::string hint = std::string(kHint) + "  \xc2\xb7  or click to pick one";
    float th = HomeFont(kFont34)->FontSize, hh = HomeFont(kFont16)->FontSize;
    float y = pc.y - (64 * s + 18 * s + th + 8 * s + hh) / 2;
    Glyph(dl, ImVec2(pc.x, y + 32 * s), 64 * s, 1);
    y += (64 + 18) * s;
    DrawTextLine(dl, kFont34, a.x + 24 * s, b.x - a.x - 48 * s, y, kText,
                 title, 2.2f * s);
    y += th + 8 * s;
    DrawTextLine(dl, kFont16, a.x + 24 * s, b.x - a.x - 48 * s, y, kDim, hint);

    if (over_panel && clicked) {
        PickFile();
    }

    // ---- the status line: fades in (250 ms), and out again after 6 s
    if (!m_status.empty()) {
        float t = (float)(now - m_status_t0);
        float sa = ImMin(t / 0.25f, 1.0f) *
                   ImClamp(1 - (t - 6) / 0.25f, 0.0f, 1.0f);
        if (sa <= 0 && t > 6) {
            m_status.clear();
        } else {
            float w = ImMin(700 * s, W - 48 * s);
            DrawTextWrapped(dl, kFont16, (W - w) / 2, w, pb.y + 16 * s,
                            Fade(m_status_error ? kAlert : kAccent, sa),
                            m_status.c_str(), 2);
        }
    }

    // ---- played recently
    if (tiles) {
        const char *label = "PLAYED RECENTLY";
        float spacing = 1.6f * s, lw = 0;
        for (const char *c = label; *c; c++) {
            lw += TextSize(kFont13, c, c + 1).x + spacing;
        }
        float lx = (W - lw) / 2;
        float ly = pb.y + (48 + 36) * s +
                   (18 * s - HomeFont(kFont13)->FontSize) / 2;
        for (const char *c = label; *c; c++) {
            DrawText(dl, kFont13, ImVec2(lx, ly), kDim, c, c + 1, 0.6f * s);
            lx += TextSize(kFont13, c, c + 1).x + spacing;
        }

        float row_w = ImMin(1100 * s, W - 48 * s);
        int per_row = ImMax(1, (int)((row_w + 24 * s) / (156 * s)));
        float ty = pb.y + (48 + 36 + 18 + 14) * s;
        std::string play_path;
        bool right_clicked =
            interactive && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
        m_tile_rects.clear();
        for (int i = 0; i < tiles; i += per_row) {
            int n = ImMin(tiles - i, per_row);
            float x = (W - (n * 132 + (n - 1) * 24) * s) / 2;
            for (int k = 0; k < n; k++, x += 156 * s) {
                Game &g = m_games[i + k];
                ImVec2 ta(x, ty), tb(x + 132 * s, ty + 132 * s);
                bool hovered = interactive && !m_drag_hover &&
                               mouse.x >= ta.x && mouse.x < tb.x &&
                               mouse.y >= ta.y && mouse.y < tb.y;
                m_tile_rects.push_back(
                    { ImVec4(ta.x, ta.y, tb.x, tb.y), g.path });
                if (hovered && right_clicked) {
                    m_menu_path = g.path;
                    m_right_click_frame = ImGui::GetFrameCount();
                    ImGui::OpenPopup("##korys-tile-menu");
                }
                want_hand |= hovered;
                g.hover = Toward(g.hover, hovered && !g.missing ? 1 : 0, 0.12f);
                float sc = 66 * s * (1 + 0.05f * g.hover);
                ImVec2 tc = (ta + tb) * 0.5f;
                float alpha = g.missing ? 0.35f : 1.0f;
                DrawArt(dl, g, tc - ImVec2(sc, sc), tc + ImVec2(sc, sc),
                        16 * s, 56 * s, alpha);
                DrawTextLine(dl, kFont13, ta.x, 132 * s, tb.y + 8 * s,
                             Fade(kText, alpha), g.title);
                if (hovered && clicked) {
                    if (g.missing) {
                        ShowStatus(g.title + " isn’t where it was (" +
                                       g.path + "). Is the drive plugged in?",
                                   true);
                    } else {
                        play_path = g.path;
                    }
                }
            }
            ty += (132 + 8 + 18 + 24) * s;
        }
        if (!play_path.empty()) {
            m_pending_path = play_path;
        }
    }

    if (!tiles) {
        m_tile_rects.clear();
    }

    if (want_hand) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
}

// Right-click a tile: a menu like the Mac's own (dark, rounded, the item
// lit in the system blue under the pointer). Xbox games take no mods, so
// it holds only "Remove from Played Recently" (common/DESIGN.md, "Mods").
void HomeScreen::DrawTileMenu()
{
    float s = g_viewport_mgr.m_scale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(5 * s, 5 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(0x2A, 0x2A, 0x2D, 0xF7));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0xFF, 0xFF, 0xFF, 0x24));
    m_menu_open = ImGui::BeginPopup("##korys-tile-menu",
                                    ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings);
    if (m_menu_open && m_state != State::Home) {
        ImGui::CloseCurrentPopup(); // the game is starting
        ImGui::EndPopup();
    } else if (m_menu_open) {
        static const char *items[] = { "Remove from Played Recently" };
        float pad = 10 * s, h = 22 * s, w = 0;
        for (const char *item : items) {
            w = ImMax(w, TextSize(kFont13, item).x + 2 * pad);
        }
        w = ImMax(w, 180 * s);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        for (size_t i = 0; i < IM_ARRAYSIZE(items); i++) {
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushID((int)i);
            bool pressed = ImGui::InvisibleButton("item", ImVec2(w, h));
            bool hot = ImGui::IsItemHovered();
            ImGui::PopID();
            if (hot) {
                dl->AddRectFilled(p, p + ImVec2(w, h),
                                  IM_COL32(0x1F, 0x64, 0xD8, 0xFF), 5 * s);
            }
            float th = HomeFont(kFont13)->FontSize;
            DrawText(dl, kFont13, p + ImVec2(pad, (h - th) / 2), kText,
                     items[i]);
            if (pressed) {
                Forget(m_menu_path);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
}

void HomeScreen::Forget(const std::string &path)
{
    for (auto it = m_games.begin(); it != m_games.end(); ++it) {
        if (it->path == path) {
            Log("forget title=\"%s\"", it->title.c_str());
            m_games.erase(it);
            SaveLibrary();
            return;
        }
    }
}

bool HomeScreen::OwnsRightClick()
{
    return m_right_click_frame == ImGui::GetFrameCount() || m_menu_open;
}

void HomeScreen::PickFile()
{
    static const SDL_DialogFileFilter filters[] = {
        { "Xbox games (*.iso, *.xiso)", "iso;xiso" },
    };
    const char *dir = g_config.general.games_dir;
    ShowOpenFileDialog(filters, 1, dir && dir[0] ? dir : nullptr,
                       [](const char *path) { g_home.m_pending_path = path; });
}

// Folders and archives are mods (or a game still packed up): Xbox games
// take none (common/DESIGN.md, "Mods")
bool HomeScreen::RejectMod(const std::string &path)
{
    std::filesystem::path p(path);
    std::string ext = p.extension().string();
    for (auto &c : ext) {
        c = g_ascii_tolower(c);
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(p, ec) && ext != ".zip" &&
        ext != ".7z" && ext != ".rar") {
        return false;
    }
    std::string game;
    for (const auto &t : m_tile_rects) {
        if (m_drop_pos.x >= t.first.x && m_drop_pos.x < t.first.z &&
            m_drop_pos.y >= t.first.y && m_drop_pos.y < t.first.w) {
            for (const auto &g : m_games) {
                if (g.path == t.second) {
                    game = g.title;
                }
            }
        }
    }
    std::string msg = std::string(kAppName) + " games don't take mods.";
    Log("mod file=\"%s\" game=\"%s\"", p.filename().string().c_str(),
        game.c_str());
    Log("mod result=\"%s\"", msg.c_str());
    ShowStatus(msg, true);
    return true;
}

// ---- the Game menu (common/DESIGN.md, "Menus")

bool HomeScreen::Playing()
{
    const char *dvd = g_config.sys.files.dvd_path;
    return dvd && dvd[0] &&
           (m_state == State::Hidden || m_state == State::Revealing) &&
           !first_boot_window.is_open;
}

// Save State / Load State: one xemu snapshot per game, "Quick Save - ‹game›"
std::string HomeScreen::StateName()
{
    const char *dvd = g_config.sys.files.dvd_path;
    std::string title = m_launch.title;
    if (title.empty() || !dvd || m_launch.path != dvd) {
        title = dvd ? std::filesystem::path(dvd).stem().string() : "";
    }
    return "Quick Save - " + title;
}

bool HomeScreen::HasState(const std::string &name)
{
    QEMUSnapshotInfo *info = nullptr;
    Error *err = NULL;
    int n = xemu_snapshots_list(&info, NULL, &err);
    if (err) {
        error_free(err);
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (name == info[i].name) {
            return true;
        }
    }
    return false;
}

void HomeScreen::SaveState()
{
    std::string name = StateName();
    Error *err = NULL;
    xemu_snapshots_save(name.c_str(), &err);
    if (err) {
        Log("state save failed name=\"%s\": %s", name.c_str(),
            error_get_pretty(err));
        xemu_queue_error_message(error_get_pretty(err));
        error_free(err);
        return;
    }
    s_has_state = true;
    Log("state saved name=\"%s\"", name.c_str());
}

void HomeScreen::LoadState()
{
    std::string name = StateName();
    if (!HasState(name)) {
        s_has_state = false;
        return;
    }
    Log("state loaded name=\"%s\"", name.c_str());
    ActionLoadSnapshotChecked(name.c_str());
}

void HomeScreen::DoMenuAction(int action)
{
    bool playing = Playing();
    switch (action) {
    case KORYS_MENU_SETTINGS:
        g_main_menu.ShowSettings();
        break;
    case KORYS_MENU_CONTROLLER_SETTINGS:
        g_main_menu.SetNextViewIndexWithFocus(1); // Input
        break;
    case KORYS_MENU_OPEN_GAME:
        PickFile();
        break;
    case KORYS_MENU_PAUSE:
        if (playing) {
            ActionTogglePause();
        }
        break;
    case KORYS_MENU_RESTART:
        if (playing) {
            Log("restart title=\"%s\"", m_launch.title.c_str());
            ActionReset();
        }
        break;
    case KORYS_MENU_SAVE_STATE:
        if (playing) {
            SaveState();
        }
        break;
    case KORYS_MENU_LOAD_STATE:
        if (playing) {
            LoadState();
        }
        break;
    case KORYS_MENU_HOME:
        if (playing) {
            ActionEjectDisc();
        }
        break;
    case KORYS_MENU_RUMBLE: {
        bool on = !xemu_input_rumble_all();
        xemu_input_set_rumble_all(on);
        Log("rumble on=%d", (int)on);
        break;
    }
    case KORYS_MENU_FULL_SCREEN:
        xemu_toggle_fullscreen();
        break;
    default:
        break;
    }
}

// Over the home screen: ink fades in (300 ms), the game's art pops in from
// 60 % with a back-ease (450 ms) in a soft accent glow, its name under it
void HomeScreen::DrawLaunch(ImDrawList *dl, float t)
{
    ImGuiIO &io = ImGui::GetIO();
    float s = g_viewport_mgr.m_scale;
    float W = io.DisplaySize.x, H = io.DisplaySize.y;
    float la = ImClamp(t / 0.3f, 0.0f, 1.0f);
    float pop = 0.6f + 0.4f * EaseOutBack(t / 0.45f);

    dl->AddRectFilled(ImVec2(0, 0), io.DisplaySize, Fade(kInk, la));

    float nh = HomeFont(kFont30)->FontSize;
    float block = (300 + 26) * s + nh;
    ImVec2 c(W / 2, (H - block) / 2 + 150 * s);
    float side = 300 * s * pop;
    ImVec2 a = c - ImVec2(side / 2, side / 2), b = c + ImVec2(side / 2, side / 2);

    // glow: 0 0 60 6, accent at 50 % (scaled with the pop)
    static const float steps[] = { 0, 6, 14, 24, 36, 50, 66 };
    static const float alphas[] = { 0.5f, 0.42f, 0.28f, 0.16f, 0.08f, 0.03f, 0 };
    for (int k = 0; k + 1 < 7; k++) {
        Band(dl, a, b, 26 * s * pop, steps[k] * s * pop,
             steps[k + 1] * s * pop, Fade(kAccent, alphas[k] * la),
             Fade(kAccent, alphas[k + 1] * la));
    }
    DrawArt(dl, m_launch, a, b, 26 * s * pop, side * 0.6f, la);

    float w = ImMin(700 * s, W - 48 * s);
    DrawTextWrapped(dl, kFont30, (W - w) / 2, w, (H - block) / 2 + 326 * s,
                    Fade(kText, la), m_launch.title.c_str(), 2, 1.9f * s);
}

void HomeScreen::Draw()
{
    if (!m_initialized) {
        Init();
    }

    double now = ImGui::GetTime();

    // The Mac menu bar's clicks, done here in xemu's own loop
    std::vector<int> actions;
    {
        std::lock_guard<std::mutex> lock(s_menu_mu);
        actions.swap(s_menu_queue);
    }
    for (int a : actions) {
        DoMenuAction(a);
    }

    const char *dvd = g_config.sys.files.dvd_path;
    bool disc_in = dvd && dvd[0];

    // ... and what it shows: the Game menu's state, the players
    s_playing = Playing();
    s_paused = !runstate_is_running();
    s_rumble = xemu_input_rumble_all();
    std::string players;
    for (int i = 0; i < 4; i++) {
        ControllerState *c = bound_controllers[i];
        if (c && c->type == INPUT_DEVICE_SDL_GAMEPAD) {
            players += string_format("Player %d: %s\n", i + 1,
                                     c->name ? c->name : "Controller");
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_menu_mu);
        if (players != s_players) {
            s_players.swap(players);
        }
    }

    // A drag that left the window without dropping never says goodbye
    if (m_drag_hover && now - m_state_drag_seen > 1.5) {
        m_drag_hover = false;
    }

    int generation = s_art_generation.load();
    if (generation != m_art_generation) {
        m_art_generation = generation;
        for (auto &kv : m_art) {
            if (!kv.second.tex) {
                kv.second.tried = false;
                kv.second.late = true;
            }
        }
    }

    // The launcher's entrance: KONSOLE_PLAY=<file> opens that game at once,
    // and the app closes when the game is put away (see EnterHome), so the
    // launcher gets the screen back. It wins over the test aid below.
    static const char *play_now = getenv("KONSOLE_PLAY");
    if (play_now && *play_now) {
        m_pending_path = play_now;
        s_from_launcher = true;
        s_bare = true;
        Log("from launcher");
    }
    play_now = nullptr;

    // Test aid: KONSOLE_TEST_PLAY (or XBOX_TEST_PLAY) =<file> acts as a drop
    // 6 seconds in (the 2 seconds before it show the "let go to play" look)
    static const char *test_play = getenv("KONSOLE_TEST_PLAY") ?
                                       getenv("KONSOLE_TEST_PLAY") :
                                       getenv("XBOX_TEST_PLAY");
    if (s_from_launcher) {
        test_play = nullptr;
    }
    if (test_play) {
        if (now > 4 && now < 6) {
            m_drag_hover = true;
            m_state_drag_seen = now;
        } else if (now >= 6) {
            m_drag_hover = false;
            m_pending_path = test_play;
            test_play = nullptr;
        }
    }

    // Test aid: KONSOLE_TEST_MOD=<path>|<tile index> drops a file on that
    // tile (-1: on the panel) 6 seconds in
    static const char *test_mod = getenv("KONSOLE_TEST_MOD");
    if (test_mod && now >= 6) {
        std::string spec = test_mod;
        test_mod = nullptr;
        size_t bar = spec.rfind('|');
        int tile = bar == std::string::npos ? -1 : atoi(spec.c_str() + bar + 1);
        m_pending_path = spec.substr(0, bar);
        m_drop_pos = ImVec2(-1, -1);
        if (tile >= 0 && tile < (int)m_tile_rects.size()) {
            const ImVec4 &r = m_tile_rects[tile].first;
            m_drop_pos = ImVec2((r.x + r.z) / 2, (r.y + r.w) / 2);
        }
    }

    // Test aid: XBOX_TEST_PAD=<from>:<to> plugs a pretend controller in
    // (SDL's virtual gamepad) for those seconds
    static const char *test_pad = getenv("XBOX_TEST_PAD");
    static SDL_JoystickID test_pad_id = 0;
    if (test_pad) {
        float from = atof(test_pad), to = 1e9f;
        if (strchr(test_pad, ':')) {
            to = atof(strchr(test_pad, ':') + 1);
        }
        if (!test_pad_id && now >= from && now < to) {
            SDL_VirtualJoystickDesc desc;
            SDL_INIT_INTERFACE(&desc);
            desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
            desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            desc.name = "Test Pad";
            test_pad_id = SDL_AttachVirtualJoystick(&desc);
        } else if (test_pad_id && now >= to) {
            SDL_DetachVirtualJoystick(test_pad_id);
            test_pad = nullptr;
        }
    }

    // Test aid: XBOX_TEST_MENU=<s>:<action>,... clicks the Mac menu bar's
    // items (enum KorysMenuAction) at those seconds
    static std::string test_menu =
        getenv("XBOX_TEST_MENU") ? getenv("XBOX_TEST_MENU") : "";
    if (!test_menu.empty() && now >= atof(test_menu.c_str())) {
        size_t colon = test_menu.find(':');
        korys_menu_post(atoi(test_menu.c_str() + colon + 1));
        size_t comma = test_menu.find(',');
        test_menu = comma == std::string::npos ? "" : test_menu.substr(comma + 1);
        char *lines = korys_menu_players();
        Log("test menu players=\"%s\" playing=%d paused=%d state=%d rumble=%d",
            lines, (int)s_playing, (int)s_paused, (int)s_has_state,
            (int)s_rumble);
        free(lines);
    }

    // Test aid: XBOX_TEST_EJECT=<seconds> takes the disc out at that time
    static const char *test_eject = getenv("XBOX_TEST_EJECT");
    if (test_eject && now >= atof(test_eject)) {
        test_eject = nullptr;
        ActionEjectDisc();
    }

    if (!m_pending_path.empty()) {
        std::string path;
        path.swap(m_pending_path);
        if (!RejectMod(path)) {
            Play(path.c_str());
        }
        m_drop_pos = ImVec2(-1, -1);
    }

    switch (m_state) {
    case State::Hidden:
        if (!disc_in && !first_boot_window.is_open) {
            EnterHome();
        }
        break;
    case State::Home:
        if (disc_in) {
            // A disc was put in some other way (e.g. a snapshot)
            m_state = State::Hidden;
            if (!runstate_is_running()) {
                vm_start();
            }
        }
        break;
    case State::Launching:
        if (now - m_state_t0 >= kLaunchTime) {
            FinishLaunch();
        }
        break;
    case State::Revealing:
        if (now - m_state_t0 >= kRevealTime) {
            m_state = State::Hidden;
        }
        break;
    }

    LogPerformance(disc_in && (m_state == State::Hidden ||
                               m_state == State::Revealing));

    // Leaving a game with the controller: the two small middle buttons held
    // for a second do what "Back to Home" in the Game menu does
    {
        static double held_since = -1; // -2 = done, waiting for let-go
        // Test aid: KONSOLE_TEST_COMBO=<from>:<for> (seconds) holds them
        static const std::string test =
            getenv("KONSOLE_TEST_COMBO") ? getenv("KONSOLE_TEST_COMBO") : "";
        bool held = xemu_mac_combo_held();
        double from = 0, len = 0;
        if (!test.empty() &&
            sscanf(test.c_str(), "%lf:%lf", &from, &len) == 2) {
            held = now >= from && now < from + len;
        }
        if (!(disc_in && m_state == State::Hidden) || !held) {
            held_since = -1;
        } else if (held_since == -1) {
            held_since = now;
        } else if (held_since >= 0 && now - held_since >= 1.0) {
            held_since = -2;
            Log("leave by=controller");
            korys_menu_post(KORYS_MENU_HOME);
        }
    }

    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    switch (m_state) {
    case State::Home:
        // Nothing to play: let the machine rest instead of idling at speed
        if (runstate_is_running()) {
            vm_stop(RUN_STATE_PAUSED);
        }
        if (s_bare) {
            dl->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize,
                              kLauncherBlack);
        } else {
            DrawHome(dl);
            static bool gave_back;
            if (s_from_launcher && !gave_back && now - m_status_t0 > 6.0) {
                // the game would not open, and the message has been up long
                // enough to read: the launcher gets the screen back
                gave_back = true;
                Log("back to launcher");
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            }
        }
        break;
    case State::Launching:
        if (s_bare) {
            // the launcher has shown the game being served: no second
            // picture of it, only the black it left on the screen
            dl->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize,
                              kLauncherBlack);
        } else {
            DrawHome(dl);
            DrawLaunch(dl, (float)(now - m_state_t0));
        }
        break;
    case State::Revealing: {
        float k = 1 - (float)(now - m_state_t0) / kRevealTime;
        dl->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize,
                          Fade(s_from_launcher ? kLauncherBlack : kInk, k));
        break;
    }
    case State::Hidden:
        break;
    }
    DrawTileMenu();
}
