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
#include "xemu-hud.h"
#include "../xemu-notifications.h"
#include "../xemu-os-utils.h"
#include "xemu-version.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <thread>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
using json = nlohmann::json;

HomeScreen g_home;

static constexpr char kAppName[] = "Xbox";
static constexpr float kLaunchTime = 2.7f; // Box + disc on screen
static constexpr float kLaunchOut = 0.5f; // ...of which, the fade to black
static constexpr float kRevealTime = 0.7f; // Black fades away over the game
static constexpr size_t kMaxGames = 24;
static constexpr char kArtBaseUrl[] =
    "https://raw.githubusercontent.com/xemu-project/xdb/master/titles/";

static const ImU32 kAccent = IM_COL32(150, 235, 50, 255);
static const ImU32 kWhite = IM_COL32(255, 255, 255, 255);

// Bumped by the download thread whenever new artwork lands on disk
static std::atomic<int> s_art_generation{ 0 };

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

static float EaseOutCubic(float t)
{
    float u = 1 - ImClamp(t, 0.0f, 1.0f);
    return 1 - u * u * u;
}

static float EaseInCubic(float t)
{
    t = ImClamp(t, 0.0f, 1.0f);
    return t * t * t;
}

static float EaseInOut(float t)
{
    t = ImClamp(t, 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

static float Approach(float v, float target, float speed = 12)
{
    float k = ImMin(1.0f, ImGui::GetIO().DeltaTime * speed);
    return v + (target - v) * k;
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

// A soft round glow: opaque-ish in the middle, nothing at the rim
static void RadialGlow(ImDrawList *dl, ImVec2 c, float radius, ImU32 inner)
{
    const int n = 48;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const ImU32 outer = inner & ~IM_COL32_A_MASK;
    dl->PrimReserve(n * 3, n + 1);
    unsigned int base = dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(c, uv, inner);
    for (int i = 0; i < n; i++) {
        float a = (float)i / n * 2 * IM_PI;
        dl->PrimWriteVtx(ImVec2(c.x + cosf(a) * radius, c.y + sinf(a) * radius),
                         uv, outer);
    }
    for (int i = 0; i < n; i++) {
        dl->PrimWriteIdx((ImDrawIdx)base);
        dl->PrimWriteIdx((ImDrawIdx)(base + 1 + i));
        dl->PrimWriteIdx((ImDrawIdx)(base + 1 + (i + 1) % n));
    }
}

// A picture of a disc, cut to a circle and turned by `rot` radians
static void DiscImage(ImDrawList *dl, GLuint tex, int tw, int th, ImVec2 c,
                      float radius, float rot, float alpha)
{
    const int n = 72;
    float m = (float)ImMin(tw, th);
    float ru = 0.494f * m / tw, rv = 0.494f * m / th;
    ImU32 col = Fade(kWhite, alpha);
    dl->PushTextureID((ImTextureID)(intptr_t)tex);
    dl->PrimReserve(n * 3, n + 1);
    unsigned int base = dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(c, ImVec2(0.5f, 0.5f), col);
    for (int i = 0; i < n; i++) {
        float a = (float)i / n * 2 * IM_PI;
        dl->PrimWriteVtx(
            ImVec2(c.x + cosf(a) * radius, c.y + sinf(a) * radius),
            ImVec2(0.5f + cosf(a - rot) * ru, 0.5f + sinf(a - rot) * rv), col);
    }
    for (int i = 0; i < n; i++) {
        dl->PrimWriteIdx((ImDrawIdx)base);
        dl->PrimWriteIdx((ImDrawIdx)(base + 1 + i));
        dl->PrimWriteIdx((ImDrawIdx)(base + 1 + (i + 1) % n));
    }
    dl->PopTextureID();
    dl->AddCircle(c, radius, Fade(IM_COL32(255, 255, 255, 70), alpha), n,
                  ImMax(1.0f, radius * 0.008f));
    dl->AddCircleFilled(c, radius * 0.125f, Fade(IM_COL32(6, 8, 6, 255), alpha),
                        32);
    dl->AddCircle(c, radius * 0.125f, Fade(IM_COL32(255, 255, 255, 60), alpha),
                  32, ImMax(1.0f, radius * 0.008f));
}

// A drawn disc, for when there is no picture of one
static void DiscIcon(ImDrawList *dl, ImVec2 c, float r, ImU32 col, float rot)
{
    float th = ImMax(1.5f, r * 0.075f);
    dl->AddCircle(c, r, col, 64, th);
    dl->AddCircle(c, r * 0.36f, Fade(col, 0.55f), 40, th * 0.8f);
    dl->AddCircleFilled(c, r * 0.13f, col, 24);
    // Two glints, opposite each other, that turn with the disc
    for (int i = 0; i < 2; i++) {
        float a = rot + i * IM_PI;
        dl->PathArcTo(c, r * 0.68f, a - 0.42f, a + 0.42f, 20);
        dl->PathStroke(Fade(col, 0.5f), 0, th);
        dl->PathArcTo(c, r * 0.52f, a - 0.30f, a + 0.30f, 16);
        dl->PathStroke(Fade(col, 0.28f), 0, th * 0.8f);
    }
}

static void DashedRoundedRect(ImDrawList *dl, ImVec2 a, ImVec2 b,
                              float rounding, ImU32 col, float thickness,
                              float dash, float gap, float phase)
{
    dl->PathRect(a, b, rounding);
    std::vector<ImVec2> pts(dl->_Path.begin(), dl->_Path.end());
    dl->PathClear();
    if (pts.size() < 2) {
        return;
    }
    pts.push_back(pts[0]);

    std::vector<float> len(pts.size(), 0);
    for (size_t i = 1; i < pts.size(); i++) {
        ImVec2 d = pts[i] - pts[i - 1];
        len[i] = len[i - 1] + sqrtf(d.x * d.x + d.y * d.y);
    }
    float total = len.back();
    if (total <= 0) {
        return;
    }
    int count = ImMax(1, (int)(total / (dash + gap) + 0.5f));
    float period = total / count;
    float dash_len = period * dash / (dash + gap);

    auto point_at = [&](float d) {
        d = fmodf(d, total);
        if (d < 0) {
            d += total;
        }
        size_t i = std::upper_bound(len.begin(), len.end(), d) - len.begin();
        i = ImClamp(i, (size_t)1, pts.size() - 1);
        float seg = len[i] - len[i - 1];
        float t = seg > 0 ? (d - len[i - 1]) / seg : 0;
        return pts[i - 1] + (pts[i] - pts[i - 1]) * t;
    };

    const float step = ImMax(2.0f, thickness * 1.5f);
    for (int k = 0; k < count; k++) {
        float start = k * period + phase;
        for (float d = 0; d < dash_len; d += step) {
            dl->PathLineTo(point_at(start + d));
        }
        dl->PathLineTo(point_at(start + dash_len));
        dl->PathStroke(col, 0, thickness);
    }
}

static void Shadow(ImDrawList *dl, ImVec2 a, ImVec2 b, float rounding,
                   float size, float alpha)
{
    const int n = 10;
    for (int i = 1; i <= n; i++) {
        float g = size * i / n;
        ImVec2 off(0, size * 0.35f);
        dl->AddRectFilled(a - ImVec2(g, g) + off, b + ImVec2(g, g) + off,
                          IM_COL32(0, 0, 0, (int)(alpha * 26)), rounding + g);
    }
}

static float TextCentered(ImDrawList *dl, ImFont *font, float size, float cx,
                          float y, ImU32 col, const char *text)
{
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, text);
    dl->AddText(font, size, ImVec2(floorf(cx - ts.x / 2), floorf(y)), col,
                text);
    return ts.y;
}

// Word-wrapped, each line centred. Returns the height used.
static float TextWrappedCentered(ImDrawList *dl, ImFont *font, float size,
                                 float cx, float y, float wrap, ImU32 col,
                                 const char *text, int max_lines)
{
    float scale = size / font->FontSize;
    const char *end = text + strlen(text);
    const char *line = text;
    float used = 0;
    for (int n = 0; n < max_lines && line < end; n++) {
        const char *brk = font->CalcWordWrapPositionA(scale, line, end, wrap);
        if (brk == line) {
            brk = line + 1; // A single glyph wider than the box
        }
        ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, line, brk);
        dl->AddText(font, size, ImVec2(floorf(cx - ts.x / 2), floorf(y + used)),
                    col, line, brk);
        used += size * 1.18f;
        line = brk;
        while (line < end && (*line == ' ' || *line == '\n')) {
            line++;
        }
    }
    return used;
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

void HomeScreen::Init()
{
    m_initialized = true;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    LoadLibrary();
    Log("start version=%s commit=%.7s scale=%dx vsync=%d games=%d",
        xemu_version, xemu_commit, nv2a_get_surface_scale_factor(),
        (int)g_config.display.window.vsync, (int)m_games.size());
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
        std::string name = std::filesystem::path(path).filename().string();
        std::string msg =
            FileExists(path) ?
                name + " is not an Xbox game disc image" :
                name + " could not be opened";
        xemu_queue_error_message(msg.c_str());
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
    m_state = State::Launching;
    m_state_t0 = ImGui::GetTime();
}

void HomeScreen::FinishLaunch()
{
    Error *err = NULL;
    xemu_load_disc_at(m_launch.path.c_str(), m_launch.offset, &err);
    if (err) {
        xemu_queue_error_message(error_get_pretty(err));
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

    SDL_SetWindowTitle(xemu_get_window(), m_launch.title.c_str());
    if (!runstate_is_running()) {
        vm_start();
    }
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);

    if (!xemu_is_fullscreen()) {
        xemu_toggle_fullscreen();
        m_entered_fullscreen = true;
    }
    m_state = State::Revealing;
    m_state_t0 = ImGui::GetTime();
}

void HomeScreen::EnterHome()
{
    m_state = State::Home;
    m_state_t0 = ImGui::GetTime();
    Log("home");
    for (auto &g : m_games) {
        g.missing = !FileExists(g.path);
        g.hover = 0;
        RequestArt(g.title_id);
    }
    SDL_SetWindowTitle(xemu_get_window(), kAppName);
    if (m_entered_fullscreen && xemu_is_fullscreen()) {
        xemu_toggle_fullscreen();
    }
    m_entered_fullscreen = false;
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

void HomeScreen::DrawBackground(ImDrawList *dl, float alpha)
{
    ImVec2 size = ImGui::GetIO().DisplaySize;
    float t = (float)ImGui::GetTime();
    float m = ImMax(size.x, size.y);

    ImU32 top = Fade(IM_COL32(10, 15, 11, 255), alpha);
    ImU32 bottom = Fade(IM_COL32(3, 4, 3, 255), alpha);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), size, top, top, bottom, bottom);

    RadialGlow(dl,
               ImVec2(size.x * (0.50f + 0.07f * sinf(t * 0.13f)),
                      size.y * (0.34f + 0.05f * cosf(t * 0.11f))),
               m * 0.62f, Fade(IM_COL32(58, 165, 30, 50), alpha));
    RadialGlow(dl,
               ImVec2(size.x * (0.12f + 0.05f * cosf(t * 0.09f)),
                      size.y * (0.95f + 0.04f * sinf(t * 0.07f))),
               m * 0.42f, Fade(IM_COL32(20, 130, 70, 34), alpha));
    RadialGlow(dl,
               ImVec2(size.x * (0.92f + 0.04f * sinf(t * 0.08f)),
                      size.y * (0.08f + 0.04f * cosf(t * 0.10f))),
               m * 0.30f, Fade(IM_COL32(160, 235, 40, 20), alpha));
}

void HomeScreen::DrawCover(ImDrawList *dl, const Game &game, ImVec2 a,
                           ImVec2 b, float alpha)
{
    float s = g_viewport_mgr.m_scale;
    float w = b.x - a.x, h = b.y - a.y;
    float rounding = ImMax(3.0f, w * 0.035f);
    double now = ImGui::GetTime();

    Art *art = GetArt(game.title_id, "front");
    float fade = 0;
    if (art) {
        if (art->shown_at < 0) {
            art->shown_at = now;
        }
        fade = ImClamp((float)(now - art->shown_at) / 0.3f, 0.0f, 1.0f);
    }

    if (fade < 1) {
        // No picture (yet): a plain game case with the title on it
        float pa = alpha * (1 - fade);
        dl->AddRectFilled(a, b, Fade(IM_COL32(20, 28, 21, 255), pa), rounding);
        dl->AddRectFilled(a, ImVec2(b.x, a.y + h * 0.105f),
                          Fade(IM_COL32(118, 196, 40, 255), pa), rounding,
                          ImDrawFlags_RoundCornersTop);
        dl->AddRect(a, b, Fade(IM_COL32(255, 255, 255, 26), pa), rounding, 0,
                    ImMax(1.0f, s));
        DiscIcon(dl, ImVec2(a.x + w / 2, a.y + h * 0.42f), w * 0.22f,
                 Fade(IM_COL32(150, 235, 50, 150), pa), 0.6f);
        ImFont *font = g_font_mgr.m_default_font;
        float size = ImClamp(w * 0.105f, 10 * s, 20 * s);
        TextWrappedCentered(dl, font, size, a.x + w / 2, a.y + h * 0.68f,
                            w * 0.86f, Fade(IM_COL32(235, 240, 235, 255), pa),
                            game.title.c_str(), 3);
    }

    if (art) {
        // Fill the frame, trimming whichever side overflows
        ImVec2 uv0(0, 0), uv1(1, 1);
        float tex_aspect = (float)art->w / art->h, box_aspect = w / h;
        if (tex_aspect > box_aspect) {
            float keep = box_aspect / tex_aspect;
            uv0.x = (1 - keep) / 2;
            uv1.x = 1 - uv0.x;
        } else {
            float keep = tex_aspect / box_aspect;
            uv0.y = (1 - keep) / 2;
            uv1.y = 1 - uv0.y;
        }
        dl->AddImageRounded((ImTextureID)(intptr_t)art->tex, a, b, uv0, uv1,
                            Fade(kWhite, alpha * fade), rounding);
        dl->AddRect(a, b, Fade(IM_COL32(255, 255, 255, 22), alpha * fade),
                    rounding, 0, ImMax(1.0f, s));
    }
}

void HomeScreen::DrawHome(ImDrawList *dl, float alpha)
{
    ImGuiIO &io = ImGui::GetIO();
    float s = g_viewport_mgr.m_scale;
    float W = io.DisplaySize.x, H = io.DisplaySize.y;
    float t = (float)ImGui::GetTime();
    bool has_games = !m_games.empty();
    bool interactive = !io.WantCaptureMouse &&
                       !g_scene_mgr.IsDisplayingScene() &&
                       !first_boot_window.is_open;
    ImVec2 mouse = io.MousePos;
    bool clicked = interactive && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool want_hand = false;

    // ---- drop zone
    float zw = ImMin(W * 0.62f, 640 * s), zh = ImMin(H * 0.40f, 270 * s);
    float zcy = has_games ? H * 0.36f : H * 0.48f;
    bool dragging = m_drag_hover;
    m_drag_anim = Approach(m_drag_anim, dragging ? 1 : 0, 10);
    float grow = 8 * s * m_drag_anim;
    ImVec2 za(W / 2 - zw / 2 - grow, zcy - zh / 2 - grow);
    ImVec2 zb(W / 2 + zw / 2 + grow, zcy + zh / 2 + grow);
    bool zone_hovered = interactive && mouse.x >= za.x && mouse.x < zb.x &&
                        mouse.y >= za.y && mouse.y < zb.y;
    m_zone_hover = Approach(m_zone_hover, zone_hovered ? 1 : 0);
    want_hand |= zone_hovered;

    float rounding = 24 * s;
    if (m_drag_anim > 0.01f) {
        RadialGlow(dl, ImVec2(W / 2, zcy), zw * 0.75f,
                   Fade(IM_COL32(120, 235, 50, 70), alpha * m_drag_anim));
    }
    dl->AddRectFilled(
        za, zb,
        Fade(IM_COL32(130, 235, 70, 255),
             alpha * (0.035f + 0.035f * m_zone_hover + 0.085f * m_drag_anim)),
        rounding);
    DashedRoundedRect(
        dl, za, zb, rounding,
        Fade(kAccent, alpha * (0.42f + 0.25f * m_zone_hover + 0.5f * m_drag_anim)),
        (1.6f + 0.9f * m_drag_anim) * s, 11 * s, 9 * s,
        t * (10 + 70 * m_drag_anim) * s);

    float icon_r = 34 * s * (1 + 0.14f * m_drag_anim + 0.05f * m_zone_hover);
    float icon_cy = zcy - zh * 0.17f;
    DiscIcon(dl, ImVec2(W / 2, icon_cy), icon_r,
             Fade(kAccent, alpha * (0.85f + 0.15f * m_drag_anim)),
             t * (0.5f + 4.0f * m_drag_anim));

    ImFont *big = g_font_mgr.m_menu_font;
    ImFont *small = g_font_mgr.m_default_font;
    float ty = icon_cy + icon_r + 22 * s;
    ty += TextCentered(dl, big, big->FontSize, W / 2, ty,
                       Fade(IM_COL32(240, 246, 240, 255), alpha),
                       dragging ? "Release to play" :
                                  "Drop an Xbox game here");
    ty += 8 * s;
    TextCentered(dl, small, small->FontSize, W / 2, ty,
                 Fade(IM_COL32(190, 205, 190, 150), alpha * (1 - m_drag_anim)),
                 "A disc image (.iso)  \xc2\xb7  or click to choose one");

    if (zone_hovered && clicked && !m_dialog_open) {
        static const SDL_DialogFileFilter filters[] = {
            { "Xbox disc images (*.iso, *.xiso)", "iso;xiso" },
            { "All files", "*" }
        };
        const char *dir = g_config.general.games_dir;
        ShowOpenFileDialog(filters, 2, dir && dir[0] ? dir : nullptr,
                           [](const char *path) {
                               g_home.m_pending_path = path;
                           });
    }

    // ---- recently played
    if (has_games) {
        float label_y = zb.y + 40 * s;
        float cards_y = label_y + 30 * s;
        float ch = ImClamp(H - cards_y - 64 * s, 80 * s, 236 * s);
        float cw = ch * 0.70f, gap = 20 * s;
        int n = ImMin((int)m_games.size(),
                      ImMax(1, (int)((W - 80 * s + gap) / (cw + gap))));
        float total = n * cw + (n - 1) * gap;
        float x0 = (W - total) / 2;

        dl->AddText(small, small->FontSize * 0.86f, ImVec2(x0, label_y),
                    Fade(IM_COL32(190, 205, 190, 130), alpha),
                    "RECENTLY PLAYED");

        std::string play_path;
        int forget = -1;
        for (int i = 0; i < n; i++) {
            Game &g = m_games[i];
            ImVec2 a(x0 + i * (cw + gap), cards_y), b(a.x + cw, a.y + ch);
            bool hovered = interactive && !dragging && mouse.x >= a.x &&
                           mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y;
            g.hover = Approach(g.hover, hovered ? 1 : 0, 14);
            want_hand |= hovered;

            float k = 0.045f * g.hover;
            ImVec2 grow_by(cw * k, ch * k);
            ImVec2 ga = a - grow_by, gb = b + grow_by;
            float card_alpha = alpha * (g.missing ? 0.35f : 1.0f);
            Shadow(dl, ga, gb, cw * 0.035f, (8 + 10 * g.hover) * s,
                   alpha * (0.55f + 0.45f * g.hover));
            DrawCover(dl, g, ga, gb, card_alpha);
            if (g.hover > 0.01f) {
                dl->AddRect(ga, gb, Fade(kAccent, alpha * g.hover * 0.9f),
                            ImMax(3.0f, (gb.x - ga.x) * 0.035f), 0, 2 * s);
                std::string label = g.missing ? g.title + " (file not found)" :
                                                g.title;
                TextCentered(dl, small, small->FontSize,
                             ImClamp((ga.x + gb.x) / 2, 120 * s, W - 120 * s),
                             gb.y + 12 * s,
                             Fade(IM_COL32(235, 242, 235, 255),
                                  alpha * g.hover),
                             label.c_str());
            }
            if (hovered && clicked) {
                if (g.missing) {
                    forget = i;
                } else {
                    play_path = g.path;
                }
            }
        }
        if (forget >= 0) {
            xemu_queue_notification(
                (m_games[forget].title + " was removed: its file is gone")
                    .c_str());
            m_games.erase(m_games.begin() + forget);
            SaveLibrary();
        }
        if (!play_path.empty()) {
            m_pending_path = play_path;
        }
    }

    // ---- settings button
    {
        ImVec2 c(W - 38 * s, 38 * s);
        float r = 20 * s;
        float dx = mouse.x - c.x, dy = mouse.y - c.y;
        bool hovered = interactive && dx * dx + dy * dy < r * r;
        m_gear_hover = Approach(m_gear_hover, hovered ? 1 : 0);
        want_hand |= hovered;
        dl->AddCircleFilled(
            c, r,
            Fade(IM_COL32(255, 255, 255, 255),
                 alpha * (0.05f + 0.09f * m_gear_hover)),
            32);
        ImFont *icons = g_font_mgr.m_menu_font;
        float isz = icons->FontSize * 0.62f;
        ImVec2 ts = icons->CalcTextSizeA(isz, FLT_MAX, 0, ICON_FA_SLIDERS);
        dl->AddText(icons, isz,
                    ImVec2(floorf(c.x - ts.x / 2), floorf(c.y - ts.y / 2)),
                    Fade(IM_COL32(220, 232, 220, 255),
                         alpha * (0.55f + 0.45f * m_gear_hover)),
                    ICON_FA_SLIDERS);
        if (hovered && clicked) {
            g_scene_mgr.PushScene(g_main_menu);
        }
    }

    if (want_hand) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
}

void HomeScreen::DrawLaunch(ImDrawList *dl, float t)
{
    ImGuiIO &io = ImGui::GetIO();
    float s = g_viewport_mgr.m_scale;
    float W = io.DisplaySize.x, H = io.DisplaySize.y;

    float in = EaseOutCubic(t / 0.55f);
    float out = EaseInCubic((t - (kLaunchTime - kLaunchOut)) / kLaunchOut);
    float vis = in * (1 - out);

    DrawBackground(dl, 1);
    dl->AddRectFilled(ImVec2(0, 0), io.DisplaySize,
                      IM_COL32(0, 0, 0, (int)(255 * (0.40f * in * (1 - out) + out))));

    Art *front = GetArt(m_launch.title_id, "front");
    Art *disc = GetArt(m_launch.title_id, "disc");

    float zoom = (0.88f + 0.12f * in) * (1 + 0.10f * out);
    float ch = ImMin(H * 0.56f, 540 * s) * zoom;
    float aspect = front ? ImClamp((float)front->w / front->h, 0.62f, 0.80f) :
                           0.70f;
    float cw = ch * aspect;

    // The disc starts hidden behind the box and slides out to the right
    float r = ImMin(ch * 0.33f, cw * 0.47f);
    float disc_fade = 0;
    if (disc) {
        if (disc->shown_at < 0) {
            disc->shown_at = ImGui::GetTime();
        }
        disc_fade = ImClamp((float)(ImGui::GetTime() - disc->shown_at) / 0.3f,
                            0.0f, 1.0f);
    }
    float slide = disc ? EaseInOut((t - 0.55f) / 0.9f) : 0;
    float travel = cw / 2 + r * 0.18f;
    float cx = W / 2 - slide * (travel + r - cw / 2) / 2;
    float cy = H * 0.44f + (1 - in) * 28 * s;
    ImVec2 a(cx - cw / 2, cy - ch / 2), b(cx + cw / 2, cy + ch / 2);

    RadialGlow(dl, ImVec2(W / 2, cy), ch * 0.95f,
               Fade(IM_COL32(95, 225, 50, 80), vis));

    if (disc) {
        ImVec2 dc(cx + (cw / 2 - r) + slide * (travel - (cw / 2 - r)), cy);
        Shadow(dl, dc - ImVec2(r, r), dc + ImVec2(r, r), r, 14 * s,
               vis * disc_fade * slide);
        DiscImage(dl, disc->tex, disc->w, disc->h, dc, r, t * t * 1.5f,
                  vis * disc_fade);
    }

    Shadow(dl, a, b, cw * 0.035f, 22 * s, vis);
    DrawCover(dl, m_launch, a, b, vis);

    ImFont *big = g_font_mgr.m_menu_font;
    ImFont *small = g_font_mgr.m_default_font;
    float ty = cy + ch / 2 + 30 * s;
    ty += TextCentered(dl, big, big->FontSize, W / 2, ty,
                       Fade(IM_COL32(244, 248, 244, 255), vis),
                       m_launch.title.c_str());
    static const char *const dots[] = { "Starting", "Starting .",
                                        "Starting . .", "Starting . . ." };
    TextCentered(dl, small, small->FontSize, W / 2, ty + 6 * s,
                 Fade(IM_COL32(170, 230, 120, 200), vis),
                 dots[(int)(t * 3.2f) % 4]);
}

void HomeScreen::Draw()
{
    if (!m_initialized) {
        Init();
    }

    double now = ImGui::GetTime();
    const char *dvd = g_config.sys.files.dvd_path;
    bool disc_in = dvd && dvd[0];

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
            }
        }
    }

    // Test aid: XBOX_TEST_PLAY=<disc image> acts as a drop 6 seconds in
    // (the 2 seconds before it show the "release to play" look)
    static const char *test_play = getenv("XBOX_TEST_PLAY");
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

    // Test aid: XBOX_TEST_EJECT=<seconds> takes the disc out at that time
    static const char *test_eject = getenv("XBOX_TEST_EJECT");
    if (test_eject && now >= atof(test_eject)) {
        test_eject = nullptr;
        ActionEjectDisc();
    }

    if (!m_pending_path.empty()) {
        std::string path;
        path.swap(m_pending_path);
        Play(path.c_str());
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

    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    switch (m_state) {
    case State::Home:
        // Nothing to play: let the machine rest instead of idling at speed
        if (runstate_is_running()) {
            vm_stop(RUN_STATE_PAUSED);
        }
        DrawBackground(dl, 1);
        DrawHome(dl, EaseOutCubic((float)(now - m_state_t0) / 0.35f));
        break;
    case State::Launching:
        DrawLaunch(dl, (float)(now - m_state_t0));
        break;
    case State::Revealing: {
        float k = 1 - EaseInOut((float)(now - m_state_t0) / kRevealTime);
        dl->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize,
                          IM_COL32(0, 0, 0, (int)(255 * k)));
        break;
    }
    case State::Hidden:
        break;
    }
}
