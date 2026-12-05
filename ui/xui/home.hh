//
// Home screen: drop a disc image on the window to play it.
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
#pragma once
#include "common.hh"
#include <map>
#include <set>
#include <string>
#include <vector>

class HomeScreen
{
public:
    // Drag-and-drop events from the window
    void HandleEvent(const SDL_Event *event);

    // Start a game from a disc image, with the insert animation
    void Play(const char *path);

    // True while the game picture is fully hidden behind this screen
    bool CoversFramebuffer();

    // True while the home screen (not a game) owns the window
    bool IsHome();

    void Draw();

    // A tile was right-clicked this frame (xemu's own popup menu stays shut)
    bool OwnsRightClick();

    // The line under the drop panel (accent, or alert for errors)
    void ShowStatus(const std::string &text, bool error);

    // The Mac's file picker, for Xbox games (click on the panel, File > Open)
    void PickFile();

protected:
    enum class State { Hidden, Home, Launching, Revealing };

    struct Game {
        std::string path;
        std::string title;
        uint32_t title_id = 0;
        uint64_t offset = 0;
        int64_t last_played = 0;
        bool missing = false;
        float hover = 0;
    };

    struct Art {
        GLuint tex = 0;
        int w = 0, h = 0;
        bool tried = false;
        bool late = false; // arrived while the app was open
        double shown_at = -1;
    };

    State m_state = State::Hidden;
    bool m_initialized = false;
    bool m_drag_hover = false;
    double m_state_t0 = 0;
    double m_state_drag_seen = 0;
    float m_drag_anim = 0;
    std::string m_pending_path;

    // The status line under the drop panel
    std::string m_status;
    bool m_status_error = false;
    double m_status_t0 = 0;

    // Play log: what was played and how well it ran
    double m_perf_last = 0;
    double m_perf_sample_next = 0;
    double m_game_t0 = 0;
    unsigned int m_fps_sum = 0, m_fps_n = 0, m_fps_min = 0, m_fps_max = 0;
    int m_ui_frames = 0;

    // Where the last file was dropped (window coordinates)
    ImVec2 m_drop_pos = ImVec2(-1, -1);

    // PLAYED RECENTLY as last drawn, and the tile whose menu is open
    std::vector<std::pair<ImVec4, std::string>> m_tile_rects; // rect, path
    std::string m_menu_path;
    int m_right_click_frame = -1;
    bool m_menu_open = false;

    Game m_launch;
    std::vector<Game> m_games;
    std::map<std::string, Art> m_art;
    std::set<uint32_t> m_art_requested;
    int m_art_generation = 0;

    void Init();
    void LoadLibrary();
    void SaveLibrary();
    void Remember(const Game &game);
    void EnterHome();
    void LogStop();  // the play log's "stop" line, once per game (home again, or quitting mid-game)
    void FinishLaunch();
    void LogPerformance(bool playing);
    bool Playing();
    void DoMenuAction(int action);
    std::string StateName();
    bool HasState(const std::string &name);
    void SaveState();
    void LoadState();
    bool RejectMod(const std::string &path);
    void Forget(const std::string &path);
    void DrawTileMenu();

    void RequestArt(uint32_t title_id);
    Art *GetArt(uint32_t title_id, const char *kind);

    void DrawHome(ImDrawList *dl);
    void DrawLaunch(ImDrawList *dl, float t);
    void DrawArt(ImDrawList *dl, const Game &game, ImVec2 a, ImVec2 b,
                 float radius, float glyph, float alpha);
};

extern HomeScreen g_home;
