// ============================================================================
// CS2 Clean-Room Panorama Main Menu PoC + 3D Movement Sandbox
// - Responsive 1280x720 virtual Panorama canvas scaled to any window/fullscreen.
// - Live 3D DX11 background behind translucent CS2 glass Main Menu & Settings.
// - Reuses cs2::panorama (DOM/HitTest/EventQueue), CPlayerMovement, CViewRender.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "game/client/movement.h"
#include "game/client/subtick_prediction.h"
#include "game/client/viewmatrix.h"
#include "game/client/weapon_accuracy.h"
#include "game/client/damage_prediction.h"
#include "game/client/weapon_services.h"
#include "game/client/bone_setup.h"
#include "game/animationsystem/two_bone_ik.h"
#include "game/animationsystem/animgraph_blender.h"
#include "game/client/inventory_schema.h"
#include "game/engine2/cvar_engine.h"
#include "game/engine2/game_events.h"
#include "game/panorama/panorama_engine.h"
#include "game/server/bullet_penetration.h"
#include "game/server/hit_registration_damage.h"
#include "game/server/lagcompensation.h"
#include "game/rendersystemdx11/rendersystemdx11.hpp"
#include "game/vfx_dx11/vfx_dx11.hpp"
#include "game/scenesystem/scene_system.h"
#include "game/scenesystem/shadow_atlas.h"
#include "game/worldrenderer/worldrenderer.hpp"
#include "game/meshsystem/meshsystem.hpp"
#include "game/vphysics2/rubikon_collision.h"
#include "vpk_reader.hpp"
#include "panorama_d2d.hpp"
#include "viewmodel.hpp"
#include "sound_fx.hpp"
#include "particles.hpp"
#include "econ_skins.hpp"
#include "cs2_hud.hpp"
#include "game/shared/weapon_vdata.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace cs2::sandbox {

using cs2::client::CPlayerMovement;
using cs2::client::CViewRender;
using cs2::client::PlayerMoveData;
using cs2::client::PlayerMovementServices;
using cs2::client::QAngle;
using cs2::client::Vector3;
namespace fs = std::filesystem;

enum class ScreenMode {
    MainMenu = 0,
    InGameSandbox = 1
};

enum class MenuTab {
    Home = 0,
    Loadout = 1,
    Play = 2,
    Settings = 3,
    PanoramaDom = 4
};

enum class SettingsSubTab {
    Video = 0,
    Game = 1,
    KeyboardMouse = 2
};

struct SandboxSettings {
    int displayMode = 0; // 0 = Windowed, 1 = Borderless Fullscreen
    int resIndex = 0;    // 0 = 1280x720, 1 = 1600x900, 2 = 1920x1080
    float fov = 90.0f;
    float sensitivity = 2.0f;
    float crosshairGap = 4.0f;
    bool noSpread = false;
    bool debugHud = false;
    bool wireframe = false;
    bool engineTelemetry = false; // [F4] Extended Engine Telemetry Overlay
};

struct AABB {
    Vector3 min;
    Vector3 max;
    float r = 0.25f;
    float g = 0.28f;
    float b = 0.34f;
    bool isTarget = false;
};

struct Vertex {
    float x, y, z;
    float nx, ny, nz;
    float r, g, b, a;
};

struct ConstantBufferData {
    float mvp[16];
    float lightDir[4];
};

static constexpr float kPi = 3.14159265358979323846f;
static constexpr float kDeg2Rad = kPi / 180.0f;
static constexpr float kVirtualW = 1280.0f;
static constexpr float kVirtualH = 720.0f;
static constexpr float kPlayerHalfW = 16.0f;
static constexpr float kStandHeight = 72.0f;
static constexpr float kDuckHeight = 54.0f;
static constexpr float kStandEye = 64.0f;
static constexpr float kDuckEye = 46.0f;

// ============================================================================
// Panorama DOM State (Uses Reconstructed CReconstructedUIEngine & CUIPanel)
// ============================================================================
struct PanelMeta {
    std::string id;
    std::string label;
    COLORREF fill_col;
    COLORREF border_col;
    BYTE alpha{215};
    bool interactive{true};
    bool visible{true};
    int tab_mask{0x1F}; // Bitmask of MenuTab values where this panel is active
};

struct MapItem {
    std::string name;
    std::string full_path;
};

static std::vector<MapItem> DiscoverCs2Maps() {
    std::vector<MapItem> out;
    const char* drives = "CDEFGH";
    for (int i = 0; drives[i] != '\0'; ++i) {
        std::string candidates[2] = {
            std::string(1, drives[i]) + ":/SteamLibrary/steamapps/common/Counter-Strike Global Offensive/game/csgo/maps",
            std::string(1, drives[i]) + ":/Program Files (x86)/Steam/steamapps/common/Counter-Strike Global Offensive/game/csgo/maps"
        };
        for (const auto& dir : candidates) {
            std::error_code ec;
            if (!fs::is_directory(dir, ec)) continue;
            for (const auto& ent : fs::directory_iterator(dir, ec)) {
                if (ent.is_regular_file() && ent.path().extension() == ".vpk") {
                    std::string stem = ent.path().stem().string();
                    if (stem.find("_vanity") != std::string::npos) continue;
                    out.push_back({stem, ent.path().string()});
                }
            }
            if (!out.empty()) {
                std::sort(out.begin(), out.end(), [](const MapItem& a, const MapItem& b) { return a.name < b.name; });
                return out;
            }
        }
    }
    return out;
}

struct PanoramaMenuState {
    std::unique_ptr<cs2::panorama::CReconstructedUIEngine> ui_engine;
    cs2::panorama::CUIPanel* root{nullptr};
    std::deque<std::pair<cs2::panorama::CUIPanel*, PanelMeta>> metas;
    cs2::panorama::EventQueueManager event_queue;
    std::vector<MapItem> maps;
    MenuTab active_tab{MenuTab::Home};
    SettingsSubTab settings_tab{SettingsSubTab::Video};
    int selected_map_idx = 0;
    int selected_weapon_idx = 0;
    bool request_reload_preview = true;
    int map_scroll_offset = 0;
    VpkSummary active_vpk;
    std::string hovered_panel_id = "none";
    std::string last_event_log = "CS2 Panorama DOM Initialized";
    bool request_launch_sandbox = false;
    bool request_quit = false;
    bool request_apply_display = false;
    SandboxSettings settings;
    SandboxSettings pending_settings;

    PanelMeta* FindMeta(const cs2::panorama::CUIPanel* p) noexcept {
        for (auto& kv : metas) {
            if (kv.first == p) return &kv.second;
        }
        return nullptr;
    }
};

static cs2::panorama::CUIPanel* MakePanel(PanoramaMenuState& menu, cs2::panorama::CUIPanel* parent,
                                          std::string id, std::string label, float x, float y, float w, float h,
                                          COLORREF fill, COLORREF border, BYTE alpha, bool interactive, int tabMask) {
    menu.metas.push_back({nullptr, PanelMeta{std::move(id), std::move(label), fill, border, alpha, interactive, true, tabMask}});
    auto& meta = menu.metas.back().second;
    auto* p = menu.ui_engine->CreatePanel("Panel", meta.id.c_str(), parent);
    menu.metas.back().first = p;
    p->m_flActualX = x;
    p->m_flActualY = y;
    p->m_flActualWidth = w;
    p->m_flActualHeight = h;
    p->m_bVisibilityFlags = 0x01;
    p->m_nLayoutFlags = interactive
        ? (cs2::panorama::EPanelLayoutFlags::Visible | cs2::panorama::EPanelLayoutFlags::AcceptsInput)
        : cs2::panorama::EPanelLayoutFlags::Visible;
    return p;
}

static void SyncMenuVisibility(PanoramaMenuState& menu) {
    const int tabBit = 1 << static_cast<int>(menu.active_tab);
    for (auto& kv : menu.metas) {
        auto* p = kv.first;
        auto& m = kv.second;
        if (p == menu.root) continue;
        bool vis = (m.tab_mask & tabBit) != 0;
        if (m.id.rfind("MapRow_", 0) == 0 && vis) {
            int rowIdx = std::atoi(m.id.c_str() + 7);
            int idx = menu.map_scroll_offset + rowIdx;
            if (idx >= 0 && idx < static_cast<int>(menu.maps.size())) {
                m.label = menu.maps[idx].name + "  [3D PHYS]";
            } else {
                vis = false;
            }
        }
        if (m.id.rfind("SetRow_", 0) == 0 && vis) {
            if (menu.settings_tab == SettingsSubTab::Video) {
                vis = (m.id == "SetRow_DisplayMode" || m.id == "SetRow_Resolution" || m.id == "SetRow_FOV");
            } else if (menu.settings_tab == SettingsSubTab::Game) {
                vis = (m.id == "SetRow_Wireframe" || m.id == "SetRow_DebugHud" || m.id == "SetRow_CrosshairGap" || m.id == "SetRow_NoSpread");
            } else {
                vis = (m.id == "SetRow_Sensitivity");
            }
        }
        if (m.id == "TabHome")      m.border_col = (menu.active_tab == MenuTab::Home) ? RGB(230, 168, 50) : RGB(90, 130, 180);
        if (m.id == "TabLoadout")   m.border_col = (menu.active_tab == MenuTab::Loadout) ? RGB(230, 168, 50) : RGB(90, 130, 180);
        if (m.id == "TabPlay")      m.border_col = (menu.active_tab == MenuTab::Play) ? RGB(230, 168, 50) : RGB(90, 130, 180);
        if (m.id == "TabSettings")  m.border_col = (menu.active_tab == MenuTab::Settings) ? RGB(230, 168, 50) : RGB(90, 130, 180);
        if (m.id == "TabDom")       m.border_col = (menu.active_tab == MenuTab::PanoramaDom) ? RGB(230, 168, 50) : RGB(90, 130, 180);
        if (m.id == "SetSubVideo")  m.border_col = (menu.settings_tab == SettingsSubTab::Video) ? RGB(230, 168, 50) : RGB(100, 150, 210);
        if (m.id == "SetSubGame")   m.border_col = (menu.settings_tab == SettingsSubTab::Game) ? RGB(230, 168, 50) : RGB(100, 150, 210);
        if (m.id == "SetSubMouse")  m.border_col = (menu.settings_tab == SettingsSubTab::KeyboardMouse) ? RGB(230, 168, 50) : RGB(100, 150, 210);
        if (m.id.rfind("WepRow_", 0) == 0) {
            int wIdx = std::atoi(m.id.c_str() + 7);
            m.border_col = (wIdx == menu.selected_weapon_idx) ? RGB(230, 168, 50) : RGB(75, 100, 130);
        }
        m.visible = vis;
        p->m_bVisibilityFlags = vis ? 0x01 : 0x00;
        p->m_nLayoutFlags = vis
            ? (m.interactive ? (cs2::panorama::EPanelLayoutFlags::Visible | cs2::panorama::EPanelLayoutFlags::AcceptsInput)
                             : cs2::panorama::EPanelLayoutFlags::Visible)
            : cs2::panorama::EPanelLayoutFlags::None;
    }

    auto setLbl = [&](const char* id, std::string txt) {
        if (auto* p = cs2::panorama::DOMTreeTraversal::FindChildByID(menu.root, id)) {
            if (auto* m = menu.FindMeta(p)) m->label = std::move(txt);
        }
    };
    const auto& s = menu.pending_settings;
    const char* resNames[3] = {"1280 x 720 (16:9)", "1600 x 900 (16:9)", "1920 x 1080 (16:9)"};
    setLbl("SetRow_DisplayMode", std::string("Display Mode :   ") + (s.displayMode == 1 ? "BORDERLESS FULLSCREEN" : "WINDOWED"));
    setLbl("SetRow_Resolution", std::string("Resolution :   ") + resNames[std::clamp(s.resIndex, 0, 2)]);
    setLbl("SetRow_FOV", "Field of View (FOV) :   " + std::to_string(static_cast<int>(s.fov)));
    setLbl("SetRow_Wireframe", std::string("Wireframe Overlay (F3) :   ") + (s.wireframe ? "ENABLED" : "DISABLED"));
    setLbl("SetRow_DebugHud", std::string("Render Debug HUD (F2) :   ") + (s.debugHud ? "ENABLED" : "DISABLED"));
    char gapBuf[64];
    std::snprintf(gapBuf, sizeof(gapBuf), "Crosshair Gap :   %.1f", s.crosshairGap);
    setLbl("SetRow_CrosshairGap", gapBuf);
    setLbl("SetRow_NoSpread", std::string("Weapon No-Spread (sv_cheats) :   ") + (s.noSpread ? "ENABLED" : "DISABLED"));
    char sensBuf[64];
    std::snprintf(sensBuf, sizeof(sensBuf), "Mouse Sensitivity :   %.1f", s.sensitivity);
    setLbl("SetRow_Sensitivity", sensBuf);
}

static void BuildPanoramaMainMenu(PanoramaMenuState& menu) {
    menu.ui_engine = std::make_unique<cs2::panorama::CReconstructedUIEngine>();
    menu.maps = DiscoverCs2Maps();
    menu.root = MakePanel(menu, nullptr, "CSGOMainMenu", "", 0, 0, kVirtualW, kVirtualH, RGB(14, 18, 25), RGB(40, 50, 65), 0, false, 0x1F);

    // CS2 Top Glass Header Bar (All Tabs: 0x1F)
    MakePanel(menu, menu.root, "TopHeaderGlass", "", 0, 0, kVirtualW, 54, RGB(14, 18, 24), RGB(50, 62, 78), 195, false, 0x1F);
    MakePanel(menu, menu.root, "NavIconHome", "", 18, 9, 44, 36, RGB(28, 36, 48), RGB(80, 100, 125), 0, true, 0x1F);
    MakePanel(menu, menu.root, "NavIconSettings", "", 68, 9, 44, 36, RGB(28, 36, 48), RGB(80, 100, 125), 0, true, 0x1F);
    MakePanel(menu, menu.root, "NavIconQuit", "", 118, 9, 44, 36, RGB(70, 28, 32), RGB(160, 65, 70), 0, true, 0x1F);

    // Center CS2 Navigation Tabs (borderless typography matching CS2)
    MakePanel(menu, menu.root, "TabHome", "HOME", 344, 7, 106, 40, RGB(24, 32, 44), RGB(90, 130, 180), 0, true, 0x1F);
    MakePanel(menu, menu.root, "TabLoadout", "LOADOUT", 458, 7, 118, 40, RGB(24, 32, 44), RGB(90, 130, 180), 0, true, 0x1F);
    MakePanel(menu, menu.root, "TabPlay", "PLAY", 584, 7, 112, 40, RGB(24, 32, 44), RGB(90, 130, 180), 0, true, 0x1F);
    MakePanel(menu, menu.root, "TabSettings", "SETTINGS", 704, 7, 124, 40, RGB(24, 32, 44), RGB(90, 130, 180), 0, true, 0x1F);
    MakePanel(menu, menu.root, "TabDom", "DOM", 836, 7, 86, 40, RGB(24, 32, 44), RGB(90, 130, 180), 0, true, 0x1F);

    MakePanel(menu, menu.root, "BtnLaunchTop", "PLAY SANDBOX", 1020, 10, 186, 34, RGB(42, 138, 76), RGB(95, 225, 135), 230, true, 0x1F);

    // Right-Edge Friends Rail (CS2 Style, All Tabs: 0x1F)
    MakePanel(menu, menu.root, "FriendsRail", "", 1224, 54, 56, 666, RGB(12, 16, 22), RGB(40, 50, 64), 178, false, 0x1F);

    // HOME TAB (0x1) - Open 3D Agent + Bottom Player Card + Subtle Map Quick-Play
    MakePanel(menu, menu.root, "HomeNewsCard", "", 514, 512, 204, 118, RGB(14, 18, 24), RGB(75, 95, 125), 185, false, 0x1);
    MakePanel(menu, menu.root, "HomeQuickPlay", "LAUNCH MAP", 28, 606, 178, 38, RGB(42, 138, 76), RGB(100, 230, 140), 235, true, 0x1);
    MakePanel(menu, menu.root, "HomeOpenMaps", "CHANGE MAP", 214, 606, 144, 38, RGB(24, 32, 44), RGB(90, 120, 160), 205, true, 0x1);

    // LOADOUT TAB (0x2)
    MakePanel(menu, menu.root, "LoadoutBackdrop", "", 0, 54, 1224, 666, RGB(14, 18, 24), RGB(40, 52, 68), 215, false, 0x2);
    MakePanel(menu, menu.root, "LoadoutHeader", "LOADOUT & ECON FINISHES", 40, 76, 1144, 42, RGB(20, 26, 35), RGB(230, 168, 50), 220, false, 0x2);
    MakePanel(menu, menu.root, "WepRow_0", "AK-47  (7.62mm | 36 Dmg | 77.5% Armor)", 40, 136, 520, 52, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "WepRow_1", "M4A1-S  (5.56mm | 38 Dmg | 70.0% Armor)", 40, 198, 520, 52, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "WepRow_2", "AWP  (.338 Lapua | 115 Dmg | 97.5% Armor)", 40, 260, 520, 52, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "WepRow_3", "DESERT EAGLE  (.50 AE | 53 Dmg | 93.2% Armor)", 40, 322, 520, 52, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "SkinRow_0", "Factory Standard", 40, 404, 250, 38, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "SkinRow_1", "Redline Carbon", 310, 404, 250, 38, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "SkinRow_2", "Case Hardened Blue", 40, 452, 250, 38, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "SkinRow_3", "Asiimov Tactical", 310, 452, 250, 38, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "SkinRow_4", "Gold Arabesque / Fade", 40, 500, 250, 38, RGB(24, 32, 44), RGB(75, 100, 130), 220, true, 0x2);
    MakePanel(menu, menu.root, "LoadoutDetails", "WEAPON & PAINT KIT TELEMETRY", 588, 136, 596, 480, RGB(18, 24, 33), RGB(65, 85, 112), 220, false, 0x2);

    // PLAY TAB (0x4)
    MakePanel(menu, menu.root, "PlayBackdrop", "", 0, 54, 1224, 666, RGB(14, 18, 24), RGB(40, 52, 68), 210, false, 0x4);
    MakePanel(menu, menu.root, "MapBrowserPanel", "OFFICIAL & WORKSHOP MAPS", 36, 74, 430, 560, RGB(18, 24, 33), RGB(65, 85, 112), 220, false, 0x4);
    MakePanel(menu, menu.root, "BtnScrollUp", "PREV", 50, 114, 194, 30, RGB(32, 42, 56), RGB(90, 125, 165), 225, true, 0x4);
    MakePanel(menu, menu.root, "BtnScrollDown", "NEXT", 256, 114, 194, 30, RGB(32, 42, 56), RGB(90, 125, 165), 225, true, 0x4);
    for (int i = 0; i < 10; ++i) {
        MakePanel(menu, menu.root, "MapRow_" + std::to_string(i), "",
                  50, 156.0f + i * 42.0f, 400, 36, RGB(24, 32, 44), RGB(70, 90, 118), 220, true, 0x4);
    }
    MakePanel(menu, menu.root, "VpkInspectorPanel", "MAP PREVIEW & VPK ARCHIVE", 490, 74, 694, 490, RGB(18, 24, 33), RGB(65, 85, 112), 215, false, 0x4);
    MakePanel(menu, menu.root, "BtnLaunchPlay", "GO  //  LAUNCH SANDBOX", 924, 584, 260, 50, RGB(42, 138, 76), RGB(105, 235, 145), 240, true, 0x4);

    // SETTINGS TAB (0x8) - CS2 Horizontal Row Layout
    MakePanel(menu, menu.root, "SettingsBackdrop", "", 0, 54, 1224, 666, RGB(16, 20, 26), RGB(45, 58, 75), 225, false, 0x8);
    MakePanel(menu, menu.root, "SetSubVideo", "VIDEO", 380, 72, 110, 34, RGB(36, 48, 64), RGB(100, 150, 210), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetSubGame", "GAME", 510, 72, 110, 34, RGB(36, 48, 64), RGB(100, 150, 210), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetSubMouse", "KEYBOARD / MOUSE", 640, 72, 180, 34, RGB(36, 48, 64), RGB(100, 150, 210), 0, true, 0x8);

    MakePanel(menu, menu.root, "SetRow_DisplayMode", "", 160, 156, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_Resolution", "", 160, 204, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_FOV", "", 160, 252, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_Wireframe", "", 160, 156, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_DebugHud", "", 160, 204, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_CrosshairGap", "", 160, 252, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_NoSpread", "", 160, 300, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);
    MakePanel(menu, menu.root, "SetRow_Sensitivity", "", 160, 156, 900, 44, RGB(26, 34, 46), RGB(72, 92, 120), 0, true, 0x8);

    MakePanel(menu, menu.root, "BtnDiscardSettings", "DISCARD", 540, 610, 154, 38, RGB(58, 36, 40), RGB(160, 80, 90), 220, true, 0x8);
    MakePanel(menu, menu.root, "BtnResetSettings", "RESET DEFAULTS", 710, 610, 180, 38, RGB(40, 48, 60), RGB(110, 125, 145), 220, true, 0x8);
    MakePanel(menu, menu.root, "BtnApplySettings", "APPLY CHANGES", 906, 610, 180, 38, RGB(42, 138, 76), RGB(95, 220, 135), 235, true, 0x8);

    // PANORAMA DOM TAB (0x10)
    MakePanel(menu, menu.root, "DomBackdrop", "", 0, 54, 1224, 666, RGB(14, 18, 24), RGB(40, 52, 68), 215, false, 0x10);
    MakePanel(menu, menu.root, "PanoramaDomPanel", "LIVE PANORAMA DOM TREE & EVENT QUEUE", 36, 74, 1148, 560, RGB(18, 24, 33), RGB(230, 168, 50), 225, false, 0x10);

    if (!menu.maps.empty()) {
        for (size_t i = 0; i < menu.maps.size(); ++i) {
            if (menu.maps[i].name == "ar_pool_day") {
                menu.selected_map_idx = static_cast<int>(i);
                break;
            }
        }
        menu.active_vpk = InspectVpkFile(menu.maps[menu.selected_map_idx].full_path);
    }
    SyncMenuVisibility(menu);
}

// ============================================================================
// 3D Arena & Reversed Source 2 Movement / Camera
// ============================================================================
std::vector<AABB> BuildArena() {
    std::vector<AABB> boxes;
    boxes.push_back({{-2048.0f, -2048.0f, -64.0f}, {2048.0f, 2048.0f, 0.0f}, 0.36f, 0.38f, 0.42f, false});
    boxes.push_back({{-1024.0f, -1040.0f, 0.0f}, {1024.0f, -1024.0f, 256.0f}, 0.44f, 0.46f, 0.50f, false});
    boxes.push_back({{-1024.0f, 1024.0f, 0.0f}, {1024.0f, 1040.0f, 256.0f}, 0.44f, 0.46f, 0.50f, false});
    boxes.push_back({{-1040.0f, -1024.0f, 0.0f}, {-1024.0f, 1024.0f, 256.0f}, 0.44f, 0.46f, 0.50f, false});
    boxes.push_back({{1024.0f, -1024.0f, 0.0f}, {1040.0f, 1024.0f, 256.0f}, 0.44f, 0.46f, 0.50f, false});
    for (int i = 0; i < 6; ++i) {
        float x0 = 160.0f + i * 48.0f;
        float h = 16.0f * (i + 1);
        boxes.push_back({{x0, -180.0f, 0.0f}, {x0 + 48.0f, -60.0f, h}, 0.35f, 0.52f, 0.72f, false});
    }
    boxes.push_back({{200.0f, 100.0f, 0.0f}, {290.0f, 190.0f, 52.0f}, 0.78f, 0.56f, 0.24f, false});
    boxes.push_back({{330.0f, 100.0f, 0.0f}, {420.0f, 190.0f, 64.0f}, 0.85f, 0.44f, 0.20f, false});
    for (int i = 0; i < 5; ++i) {
        float x0 = -80.0f - i * 160.0f;
        float y0 = 240.0f + ((i % 2) ? 80.0f : -20.0f);
        boxes.push_back({{x0 - 48.0f, y0, 0.0f}, {x0 + 48.0f, y0 + 96.0f, 32.0f}, 0.26f, 0.68f, 0.72f, false});
    }
    boxes.push_back({{540.0f, -180.0f, 0.0f}, {564.0f, -120.0f, 72.0f}, 0.88f, 0.24f, 0.24f, true});
    boxes.push_back({{620.0f, -30.0f, 0.0f}, {644.0f, 30.0f, 72.0f}, 0.88f, 0.24f, 0.24f, true});
    boxes.push_back({{700.0f, 120.0f, 0.0f}, {724.0f, 180.0f, 72.0f}, 0.88f, 0.24f, 0.24f, true});
    return boxes;
}

struct SweepResult {
    float fraction = 1.0f;
    Vector3 endPos;
    Vector3 normal{0.0f, 0.0f, 0.0f};
    bool startSolid = false;
    bool hit = false;
    bool hitTarget = false;
};

SweepResult SweepAABB(const Vector3& start, const Vector3& end, float halfW, float height, const std::vector<AABB>& world) {
    SweepResult res;
    res.endPos = end;
    Vector3 delta = end - start;
    const cs2::vphysics2::Ray_t ray{{start.x, start.y, start.z}, {delta.x, delta.y, delta.z}};
    for (const auto& box : world) {
        const cs2::vphysics2::AABB_t aabb{
            {box.min.x - halfW, box.min.y - halfW, box.min.z - height},
            {box.max.x + halfW, box.max.y + halfW, box.max.z}
        };
        if (start.x > aabb.mins.x + 1e-4f && start.x < aabb.maxs.x - 1e-4f &&
            start.y > aabb.mins.y + 1e-4f && start.y < aabb.maxs.y - 1e-4f &&
            start.z > aabb.mins.z + 1e-4f && start.z < aabb.maxs.z - 1e-4f) {
            res.startSolid = true; res.fraction = 0.0f; res.endPos = start; return res;
        }
        const auto hit = cs2::vphysics2::CRubikonCollision::IntersectRayAABB(ray, aabb, 0.0f);
        if (hit.hit && hit.fraction >= 0.0f && hit.fraction < res.fraction && hit.fraction < 1.0f) {
            res.fraction = std::max(0.0f, hit.fraction - 0.001f);
            res.normal = {hit.normal.x, hit.normal.y, hit.normal.z};
            res.hit = true;
            res.hitTarget = box.isTarget;
        }
    }
    res.endPos = start + delta * res.fraction;
    return res;
}

struct TriSpatialGrid {
    static constexpr float kCellSize = 128.0f;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;

    static std::uint64_t Key(int cx, int cy) noexcept {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) |
               static_cast<std::uint32_t>(cy);
    }

    void Build(const std::vector<MapTriangle>& tris) {
        cells.clear();
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(tris.size()); ++i) {
            const auto& t = tris[i];
            int x0 = static_cast<int>(std::floor(std::min({t.v0.x, t.v1.x, t.v2.x}) / kCellSize));
            int x1 = static_cast<int>(std::floor(std::max({t.v0.x, t.v1.x, t.v2.x}) / kCellSize));
            int y0 = static_cast<int>(std::floor(std::min({t.v0.y, t.v1.y, t.v2.y}) / kCellSize));
            int y1 = static_cast<int>(std::floor(std::max({t.v0.y, t.v1.y, t.v2.y}) / kCellSize));
            if ((x1 - x0) > 32 || (y1 - y0) > 32) continue; // skip huge skybox/outer planes if any
            for (int cx = x0; cx <= x1; ++cx)
                for (int cy = y0; cy <= y1; ++cy)
                    cells[Key(cx, cy)].push_back(i);
        }
    }
};

inline bool PointInTriangle2D(float px, float py, const Vector3& a, const Vector3& b, const Vector3& c) noexcept {
    float d1 = (px - b.x) * (a.y - b.y) - (a.x - b.x) * (py - b.y);
    float d2 = (px - c.x) * (b.y - c.y) - (b.x - c.x) * (py - c.y);
    float d3 = (px - a.x) * (c.y - a.y) - (c.x - a.x) * (py - a.y);
    bool hasNeg = (d1 < -1e-3f) || (d2 < -1e-3f) || (d3 < -1e-3f);
    bool hasPos = (d1 > 1e-3f) || (d2 > 1e-3f) || (d3 > 1e-3f);
    return !(hasNeg && hasPos);
}

static bool QueryMapGround(float x, float y, float maxZ, const std::vector<MapTriangle>& tris,
                           const TriSpatialGrid& grid, float& outZ, Vector3& outNormal) noexcept {
    bool found = false;
    float bestZ = -1e9f;
    const float offs[5][2] = {{0,0}, {10,0}, {-10,0}, {0,10}, {0,-10}};
    int cx0 = static_cast<int>(std::floor(x / TriSpatialGrid::kCellSize));
    int cy0 = static_cast<int>(std::floor(y / TriSpatialGrid::kCellSize));
    for (int dx = -1; dx <= 1; ++dx) {
        for (int dy = -1; dy <= 1; ++dy) {
            auto it = grid.cells.find(TriSpatialGrid::Key(cx0 + dx, cy0 + dy));
            if (it == grid.cells.end()) continue;
            for (std::uint32_t idx : it->second) {
                const auto& t = tris[idx];
                if (t.normal.z < 0.65f) continue;
                float minX = std::min({t.v0.x, t.v1.x, t.v2.x}) - 12.0f;
                float maxX = std::max({t.v0.x, t.v1.x, t.v2.x}) + 12.0f;
                float minY = std::min({t.v0.y, t.v1.y, t.v2.y}) - 12.0f;
                float maxY = std::max({t.v0.y, t.v1.y, t.v2.y}) + 12.0f;
                if (x < minX || x > maxX || y < minY || y > maxY) continue;
                for (int oi = 0; oi < 5; ++oi) {
                    float sx = x + offs[oi][0], sy = y + offs[oi][1];
                    if (!PointInTriangle2D(sx, sy, t.v0, t.v1, t.v2)) continue;
                    float z = t.v0.z - (t.normal.x * (sx - t.v0.x) + t.normal.y * (sy - t.v0.y)) / t.normal.z;
                    if (z <= maxZ && z > bestZ) {
                        bestZ = z; outZ = z; outNormal = t.normal; found = true;
                    }
                }
            }
        }
    }
    return found;
}

static void ResolveMapWalls(Vector3& origin, Vector3& velocity, float height,
                            const std::vector<MapTriangle>& tris, const TriSpatialGrid& grid) noexcept {
    int cx0 = static_cast<int>(std::floor(origin.x / TriSpatialGrid::kCellSize));
    int cy0 = static_cast<int>(std::floor(origin.y / TriSpatialGrid::kCellSize));
    const float zLow = origin.z + CPlayerMovement::SV_STEPSIZE;
    const float zHigh = origin.z + height - 4.0f;
    for (int dx = -1; dx <= 1; ++dx) {
        for (int dy = -1; dy <= 1; ++dy) {
            auto it = grid.cells.find(TriSpatialGrid::Key(cx0 + dx, cy0 + dy));
            if (it == grid.cells.end()) continue;
            for (std::uint32_t idx : it->second) {
                const auto& t = tris[idx];
                if (std::abs(t.normal.z) >= 0.65f) continue; // only wall triangles
                float tMinZ = std::min({t.v0.z, t.v1.z, t.v2.z});
                float tMaxZ = std::max({t.v0.z, t.v1.z, t.v2.z});
                if (tMaxZ < zLow || tMinZ > zHigh) continue;
                float minX = std::min({t.v0.x, t.v1.x, t.v2.x}) - kPlayerHalfW;
                float maxX = std::max({t.v0.x, t.v1.x, t.v2.x}) + kPlayerHalfW;
                float minY = std::min({t.v0.y, t.v1.y, t.v2.y}) - kPlayerHalfW;
                float maxY = std::max({t.v0.y, t.v1.y, t.v2.y}) + kPlayerHalfW;
                if (origin.x < minX || origin.x > maxX || origin.y < minY || origin.y > maxY) continue;
                // Signed distance to wall plane
                Vector3 c = (t.v0 + t.v1 + t.v2) * (1.0f / 3.0f);
                Vector3 pMid{origin.x, origin.y, (zLow + zHigh) * 0.5f};
                float dist = (pMid - c).Dot(t.normal);
                if (std::abs(dist) < kPlayerHalfW) {
                    float sign = (dist >= 0.0f) ? 1.0f : -1.0f;
                    float push = kPlayerHalfW - std::abs(dist);
                    Vector3 pushN{t.normal.x * sign, t.normal.y * sign, 0.0f};
                    float pl = std::sqrt(pushN.x * pushN.x + pushN.y * pushN.y);
                    if (pl > 1e-4f) {
                        pushN = pushN * (1.0f / pl);
                        origin.x += pushN.x * push;
                        origin.y += pushN.y * push;
                        CPlayerMovement::ClipVelocity(velocity, pushN, velocity, 1.0f);
                    }
                }
            }
        }
    }
}

SweepResult RaycastWorld(const Vector3& start, const Vector3& dir, float maxDist,
                         const std::vector<AABB>& world, const std::vector<MapTriangle>& mapTris) {
    if (mapTris.empty()) {
        return SweepAABB(start, start + dir * maxDist, 0.0f, 0.0f, world);
    }
    SweepResult res;
    res.endPos = start + dir * maxDist;
    float bestT = maxDist;
    for (const auto& t : mapTris) {
        Vector3 e1 = t.v1 - t.v0, e2 = t.v2 - t.v0;
        Vector3 h{dir.y * e2.z - dir.z * e2.y, dir.z * e2.x - dir.x * e2.z, dir.x * e2.y - dir.y * e2.x};
        float a = e1.Dot(h);
        if (std::abs(a) < 1e-6f) continue;
        float f = 1.0f / a;
        Vector3 s = start - t.v0;
        float u = f * s.Dot(h);
        if (u < 0.0f || u > 1.0f) continue;
        Vector3 q{s.y * e1.z - s.z * e1.y, s.z * e1.x - s.x * e1.z, s.x * e1.y - s.y * e1.x};
        float v = f * dir.Dot(q);
        if (v < 0.0f || u + v > 1.0f) continue;
        float dist = f * e2.Dot(q);
        if (dist > 0.01f && dist < bestT) {
            bestT = dist;
            res.hit = true;
            res.normal = t.normal;
            res.endPos = start + dir * dist;
            res.fraction = dist / maxDist;
        }
    }
    return res;
}

struct PlayerState {
    PlayerMovementServices services;
    PlayerMoveData mv;
    Vector3 origin{-120.0f, 0.0f, 2.0f};
    Vector3 velocity{0.0f, 0.0f, 0.0f};
    QAngle angles{0.0f, 0.0f, 0.0f};
    QAngle aimPunch{0.0f, 0.0f, 0.0f};
    bool onGround = false;
    bool ducking = false;
    bool noclip = false;
    uint32_t hits = 0;
    uint32_t kills = 0;
    uint64_t ticks = 0;

    // Phase 4: Reversed Weapon Accuracy, Recoil, Ammo & CS2 4-Slot Loadout (Primary/Secondary/Knife/Utility)
    int activeSlot = 0;    // 0 = Primary, 1 = Secondary, 2 = Knife, 3 = Utility
    int lastSlot = 2;      // Quick-switch (Q / lastinv) target
    int primaryWeapon = 0; // Active primary gun: 0 = AK-47, 1 = M4A1-S, 2 = AWP (or custom Buy_*)
    int utilityType = 0;   // Active utility: 0 = Smoke, 1 = Flashbang, 2 = HE, 3 = Incendiary, 4 = Decoy
    std::string primaryBuyId{"Buy_AK47"};
    std::string secondaryBuyId{"Buy_Deagle"};
    int primaryAmmo[2] = {30, 90};
    int secondaryAmmo[2] = {7, 35};
    int ammoInMag[4] = {30, 20, 5, 7};
    int reserveAmmo[4] = {90, 80, 30, 35};
    float flashAlpha = 0.0f;
    [[nodiscard]] int ActiveModelIdx() const noexcept {
        if (activeSlot == 0) return std::clamp(primaryWeapon, 0, 2);
        if (activeSlot == 1) return 3; // Secondary
        if (activeSlot == 2) return 4; // CT Knife
        return 5 + std::clamp(utilityType, 0, 4); // Utility (5..9)
    }
    float simTime = 0.0f;
    float nextFireTime = 0.0f;
    float viewBobPhase = 0.0f;
    float viewKick = 0.0f;
    float inspectTimer = 0.0f;
    float hitmarkerTimer = 0.0f;
    bool hitmarkerHeadshot = false;
    bool scoped = false;
    float wallbangDamageBonus = 0.0f;
    std::string lastHitSummary{"Ready (LMB Fire | 1-4 Slots | Q QuickSwitch | B Buy | R Reload)"};
    cs2::client::WeaponAccuracyState accState{};
    cs2::client::AimPunchState punchState{};
    uint64_t prevButtons = 0;
};

struct BotTarget {
    uint32_t pawnIndex = 1;
    Vector3 baseOrigin{};
    Vector3 origin{};
    float strafePhase = 0.0f;
    float strafeAmp = 55.0f;
    int32_t health = 100;
    int32_t armor = 100;
    bool hasHelmet = true;
    bool alive = true;
    float respawnTimer = 0.0f;
    float hitFlinchTimer = 0.0f;
    cs2::shared::CSkeletonInstance skeleton;
    cs2::client::C_BaseEntityAnimGraph animGraph;
};

struct BotRayHit {
    bool hit = false;
    float dist = 1e9f;
    int botIdx = -1;
    cs2::server::HitGroup_t hitGroup = cs2::server::HitGroup_t::HITGROUP_CHEST;
    Vector3 hitPos{};
};

inline bool RaySphereHit(const Vector3& ro, const Vector3& rd, const Vector3& center, float radius, float maxDist, float& outT) noexcept {
    Vector3 oc = ro - center;
    float b = oc.Dot(rd);
    float c = oc.Dot(oc) - radius * radius;
    float disc = b * b - c;
    if (disc < 0.0f) return false;
    float t = -b - std::sqrt(disc);
    if (t < 0.0f) t = -b + std::sqrt(disc);
    if (t >= 0.0f && t <= maxDist) {
        outT = t;
        return true;
    }
    return false;
}

inline BotRayHit RaycastBots(const Vector3& ro, const Vector3& rd, float maxDist, const std::vector<BotTarget>& bots) noexcept {
    BotRayHit best;
    best.dist = maxDist;
    for (int i = 0; i < static_cast<int>(bots.size()); ++i) {
        if (!bots[i].alive) continue;
        float t = 0.0f;
        // Head hitbox sphere
        Vector3 headPos = bots[i].origin + Vector3{0.0f, 0.0f, 64.0f};
        if (RaySphereHit(ro, rd, headPos, 9.5f, best.dist, t)) {
            best = {true, t, i, cs2::server::HitGroup_t::HITGROUP_HEAD, ro + rd * t};
        }
        // Chest & Stomach spheres approximating player capsule
        Vector3 chestPos = bots[i].origin + Vector3{0.0f, 0.0f, 44.0f};
        if (RaySphereHit(ro, rd, chestPos, 15.0f, best.dist, t)) {
            best = {true, t, i, cs2::server::HitGroup_t::HITGROUP_CHEST, ro + rd * t};
        }
        Vector3 pelvisPos = bots[i].origin + Vector3{0.0f, 0.0f, 24.0f};
        if (RaySphereHit(ro, rd, pelvisPos, 14.0f, best.dist, t)) {
            best = {true, t, i, cs2::server::HitGroup_t::HITGROUP_STOMACH, ro + rd * t};
        }
    }
    return best;
}

inline cs2::client::CCSWeaponBaseVData_Accuracy MakeWeaponAccuracyVData(int slot) noexcept {
    cs2::client::CCSWeaponBaseVData_Accuracy v{};
    // Verified against scripts/weapons.vdata_c (CS2 pak01_dir.vpk)
    if (slot == 0) { // AK-47
        v.m_flSpread = 0.00060f;
        v.m_flInaccuracyCrouch = 0.00481f;
        v.m_flInaccuracyStand = 0.00641f;
        v.m_flInaccuracyJump = 0.14076f;
        v.m_flInaccuracyLand = 0.000242f;
        v.m_flInaccuracyLadder = 0.14000f;
        v.m_flInaccuracyFire = 0.00780f;
        v.m_flInaccuracyMove = 0.17506f;
        v.m_flRecoilAngle = 0.0f;
        v.m_flRecoilAngleVariance = 70.0f;
        v.m_flRecoilMagnitude = 30.0f;
        v.m_flRecoilMagnitudeVariance = 0.0f;
        v.m_nRecoilSeed = 223;
        v.m_bIsFullAuto = true;
        v.m_flCycleTime = 0.100f;
        v.m_flMaxSpeed = 215.0f;
    } else if (slot == 1) { // M4A1-S
        v.m_flSpread = 0.00045f;
        v.m_flInaccuracyCrouch = 0.00368f;
        v.m_flInaccuracyStand = 0.00490f;
        v.m_flInaccuracyJump = 0.09727f;
        v.m_flInaccuracyLand = 0.000197f;
        v.m_flInaccuracyLadder = 0.113672f;
        v.m_flInaccuracyFire = 0.00634f;
        v.m_flInaccuracyMove = 0.12200f;
        v.m_flRecoilAngle = 0.0f;
        v.m_flRecoilAngleVariance = 70.0f;
        v.m_flRecoilMagnitude = 21.0f;
        v.m_flRecoilMagnitudeVariance = 0.0f;
        v.m_nRecoilSeed = 38965;
        v.m_bIsFullAuto = true;
        v.m_flCycleTime = 0.100f;
        v.m_flMaxSpeed = 225.0f;
    } else if (slot == 2) { // AWP
        v.m_flSpread = 0.00020f;
        v.m_flInaccuracyCrouch = 0.00150f;
        v.m_flInaccuracyStand = 0.00200f;
        v.m_flInaccuracyJump = 0.13383f;
        v.m_flInaccuracyLand = 0.000307f;
        v.m_flInaccuracyLadder = 0.13650f;
        v.m_flInaccuracyFire = 0.05385f;
        v.m_flInaccuracyMove = 0.17648f;
        v.m_flRecoilAngle = 0.0f;
        v.m_flRecoilAngleVariance = 20.0f;
        v.m_flRecoilMagnitude = 78.0f;
        v.m_flRecoilMagnitudeVariance = 15.0f;
        v.m_nRecoilSeed = 4100;
        v.m_bIsFullAuto = false;
        v.m_flCycleTime = 1.455f;
        v.m_flMaxSpeed = 200.0f;
    } else { // Desert Eagle
        v.m_flSpread = 0.00200f;
        v.m_flInaccuracyCrouch = 0.00218f;
        v.m_flInaccuracyStand = 0.00420f;
        v.m_flInaccuracyJump = 0.04055f;
        v.m_flInaccuracyLand = 0.000043f;
        v.m_flInaccuracyLadder = 0.15200f;
        v.m_flInaccuracyFire = 0.07223f;
        v.m_flInaccuracyMove = 0.04810f;
        v.m_flRecoilAngle = 0.0f;
        v.m_flRecoilAngleVariance = 60.0f;
        v.m_flRecoilMagnitude = 48.2f;
        v.m_flRecoilMagnitudeVariance = 18.0f;
        v.m_nRecoilSeed = 1454;
        v.m_bIsFullAuto = false;
        v.m_flCycleTime = 0.225f;
        v.m_flMaxSpeed = 230.0f;
    }
    return v;
}

static void TryPlayerMove(PlayerState& p, float height, const std::vector<AABB>& world, float dt) {
    float timeLeft = dt;
    Vector3 planes[4];
    int numPlanes = 0;
    for (int bump = 0; bump < 4; ++bump) {
        if (p.velocity.LengthSqr() < 1e-6f) break;
        SweepResult tr = SweepAABB(p.origin, p.origin + p.velocity * timeLeft, kPlayerHalfW, height, world);
        p.origin = tr.endPos;
        if (!tr.hit) break;
        timeLeft -= timeLeft * tr.fraction;
        if (numPlanes < 4) planes[numPlanes++] = tr.normal;
        if (p.onGround && std::abs(tr.normal.z) < 0.1f) {
            Vector3 upStart{p.origin.x, p.origin.y, p.origin.z + CPlayerMovement::SV_STEPSIZE};
            SweepResult upTr = SweepAABB(p.origin, upStart, kPlayerHalfW, height, world);
            SweepResult fwdTr = SweepAABB(upTr.endPos, upTr.endPos + Vector3{p.velocity.x * timeLeft, p.velocity.y * timeLeft, 0.0f}, kPlayerHalfW, height, world);
            SweepResult downTr = SweepAABB(fwdTr.endPos, {fwdTr.endPos.x, fwdTr.endPos.y, p.origin.z}, kPlayerHalfW, height, world);
            if (!fwdTr.startSolid && downTr.fraction < 1.0f && downTr.normal.z >= CPlayerMovement::SV_STANDABLE_NORMAL_Z &&
                (fwdTr.endPos - upTr.endPos).LengthSqr() > 1e-4f) {
                p.origin = downTr.endPos;
                continue;
            }
        }
        CPlayerMovement::ClipVelocity(p.velocity, tr.normal, p.velocity, 1.0f);
        for (int j = 0; j < numPlanes; ++j) {
            if (p.velocity.Dot(planes[j]) < -0.01f) CPlayerMovement::ClipVelocity(p.velocity, planes[j], p.velocity, 1.0f);
        }
    }
}

void StepPlayerTick(PlayerState& p, uint64_t buttons, const std::vector<AABB>& world, const std::vector<MapTriangle>& mapTris, const TriSpatialGrid& grid) {
    constexpr float dt = CPlayerMovement::TICK_INTERVAL;
    ++p.ticks;
    p.aimPunch.pitch *= 0.85f;
    p.aimPunch.yaw *= 0.85f;
    p.ducking = (buttons & cs2::client::IN_DUCK) != 0;
    float height = p.ducking ? kDuckHeight : kStandHeight;

    Vector3 fwd, right;
    CViewRender::AngleVectors({0.0f, p.angles.yaw, 0.0f}, &fwd, &right, nullptr);
    float fmove = ((buttons & cs2::client::IN_FORWARD) ? 250.0f : 0.0f) - ((buttons & cs2::client::IN_BACK) ? 250.0f : 0.0f);
    float smove = ((buttons & cs2::client::IN_MOVERIGHT) ? 250.0f : 0.0f) - ((buttons & cs2::client::IN_MOVELEFT) ? 250.0f : 0.0f);

    if (p.noclip) {
        Vector3 viewFwd;
        CViewRender::AngleVectors(p.angles, &viewFwd, &right, nullptr);
        p.velocity = (viewFwd * fmove + right * smove) * 2.0f;
        p.origin = p.origin + p.velocity * dt;
        return;
    }

    Vector3 wishvel = fwd * fmove + right * smove;
    wishvel.z = 0.0f;
    float maxSpd = 250.0f * (p.ducking ? CPlayerMovement::CS_DUCK_SPEED_MULTIPLIER : ((buttons & cs2::client::IN_WALK) ? CPlayerMovement::CS_WALK_SPEED_MULTIPLIER : 1.0f));
    float wishspeed = std::min(wishvel.Length(), maxSpd);
    Vector3 wishdir = wishvel.Normalized();

    float mapGndZ = -1e9f;
    Vector3 mapGndN{0, 0, 1};
    bool hasMapGnd = !mapTris.empty() && QueryMapGround(p.origin.x, p.origin.y, p.origin.z + CPlayerMovement::SV_STEPSIZE, mapTris, grid, mapGndZ, mapGndN);
    if (mapTris.empty()) {
        SweepResult gnd = SweepAABB(p.origin, {p.origin.x, p.origin.y, p.origin.z - 2.0f}, kPlayerHalfW, height, world);
        p.onGround = (gnd.hit && gnd.normal.z >= CPlayerMovement::SV_STANDABLE_NORMAL_Z && p.velocity.z <= 140.0f);
    } else {
        p.onGround = (hasMapGnd && p.origin.z <= mapGndZ + 6.0f && p.velocity.z <= 140.0f);
        if (p.onGround && p.origin.z > mapGndZ) p.origin.z = mapGndZ;
    }

    p.services.m_bDucked = p.ducking;
    p.mv.origin = p.origin;
    p.mv.velocity = p.velocity;
    p.mv.buttons = buttons;
    p.mv.onGround = p.onGround;
    p.mv.clientMaxSpeed = 250.0f;

    if (p.onGround) {
        p.mv.velocity.z = 0.0f;
        CPlayerMovement::Friction(p.services, p.mv, dt);
        if (buttons & cs2::client::IN_JUMP) {
            p.mv.velocity.z = CPlayerMovement::SV_JUMP_IMPULSE;
            p.onGround = false;
        } else {
            CPlayerMovement::Accelerate(p.services, p.mv, wishdir, wishspeed, CPlayerMovement::SV_ACCELERATE, dt);
        }
    }

    if (!p.onGround) {
        p.mv.velocity.z -= CPlayerMovement::SV_GRAVITY * 0.5f * dt;
        CPlayerMovement::AirAccelerate(p.services, p.mv, wishdir, wishspeed, CPlayerMovement::SV_AIRACCELERATE, dt);
        p.velocity = p.mv.velocity;
        if (mapTris.empty()) TryPlayerMove(p, height, world, dt);
        else { p.origin = p.origin + p.velocity * dt; ResolveMapWalls(p.origin, p.velocity, height, mapTris, grid); }
        p.velocity.z -= CPlayerMovement::SV_GRAVITY * 0.5f * dt;
    } else {
        p.velocity = p.mv.velocity;
        if (mapTris.empty()) TryPlayerMove(p, height, world, dt);
        else { p.origin = p.origin + p.velocity * dt; ResolveMapWalls(p.origin, p.velocity, height, mapTris, grid); }
    }

    if (mapTris.empty()) {
        SweepResult postGnd = SweepAABB(p.origin, {p.origin.x, p.origin.y, p.origin.z - 2.0f}, kPlayerHalfW, height, world);
        p.onGround = (postGnd.hit && postGnd.normal.z >= CPlayerMovement::SV_STANDABLE_NORMAL_Z && p.velocity.z <= 0.0f);
        if (p.onGround) p.velocity.z = 0.0f;
    } else {
        float postZ = -1e9f;
        Vector3 postN{0, 0, 1};
        if (QueryMapGround(p.origin.x, p.origin.y, p.origin.z + CPlayerMovement::SV_STEPSIZE, mapTris, grid, postZ, postN) &&
            p.origin.z <= postZ + 2.0f && p.velocity.z <= 0.0f) {
            p.origin.z = postZ;
            p.onGround = true;
            p.velocity.z = 0.0f;
        } else {
            p.onGround = false;
        }
    }
}

// ============================================================================
// DirectX 11 Shader & Geometry
// ============================================================================
static const char* kShaderSrc = R"(
cbuffer FrameCB : register(b0) {
    matrix mvp;
    float4 lightDir;
};

struct VSIn {
    float3 pos : POSITION;
    float3 norm : NORMAL;
    float4 col : COLOR;
};

struct PSIn {
    float4 pos : SV_POSITION;
    float3 wpos : TEXCOORD0;
    float3 norm : TEXCOORD1;
    float4 col : COLOR;
};

PSIn VSMain(VSIn input) {
    PSIn o;
    o.pos = mul(float4(input.pos, 1.0f), mvp);
    o.wpos = input.pos;
    o.norm = input.norm;
    o.col = input.col;
    return o;
}

float4 PSMain(PSIn input) : SV_TARGET {
    float3 n = normalize(input.norm);
    float ndotl = saturate(dot(n, normalize(lightDir.xyz)));
    float shade = 0.45f + 0.55f * ndotl;
    float3 g64 = abs(frac(input.wpos / 64.0f - 0.5f) - 0.5f) / max(fwidth(input.wpos / 64.0f), 0.0001f);
    float3 g16 = abs(frac(input.wpos / 16.0f - 0.5f) - 0.5f) / max(fwidth(input.wpos / 16.0f), 0.0001f);
    float3 mask = 1.0f - abs(n);
    float line64 = 1.0f - saturate(min(mask.x > 0.5f ? g64.x : 10.0f, min(mask.y > 0.5f ? g64.y : 10.0f, mask.z > 0.5f ? g64.z : 10.0f)));
    float line16 = 1.0f - saturate(min(mask.x > 0.5f ? g16.x : 10.0f, min(mask.y > 0.5f ? g16.y : 10.0f, mask.z > 0.5f ? g16.z : 10.0f)));
    float3 baseCol = input.col.rgb * shade;
    baseCol = lerp(baseCol, baseCol * 0.78f, line16 * 0.45f);
    baseCol = lerp(baseCol, float3(0.92f, 0.94f, 0.98f), line64 * 0.35f);
    return float4(baseCol, input.col.a);
}
)";

static void AppendBox(std::vector<Vertex>& verts, const AABB& b) {
    const float x0 = b.min.x, y0 = b.min.y, z0 = b.min.z;
    const float x1 = b.max.x, y1 = b.max.y, z1 = b.max.z;
    const float r = b.r, g = b.g, bl = b.b;
    auto quad = [&](float ax, float ay, float az, float bx, float by, float bz,
                    float cx, float cy, float cz, float dx, float dy, float dz,
                    float nx, float ny, float nz) {
        verts.push_back({ax, ay, az, nx, ny, nz, r, g, bl, 1.0f});
        verts.push_back({bx, by, bz, nx, ny, nz, r, g, bl, 1.0f});
        verts.push_back({cx, cy, cz, nx, ny, nz, r, g, bl, 1.0f});
        verts.push_back({ax, ay, az, nx, ny, nz, r, g, bl, 1.0f});
        verts.push_back({cx, cy, cz, nx, ny, nz, r, g, bl, 1.0f});
        verts.push_back({dx, dy, dz, nx, ny, nz, r, g, bl, 1.0f});
    };
    quad(x0, y0, z1, x0, y1, z1, x1, y1, z1, x1, y0, z1, 0, 0, 1);
    quad(x0, y0, z0, x1, y0, z0, x1, y1, z0, x0, y1, z0, 0, 0, -1);
    quad(x0, y0, z0, x0, y0, z1, x1, y0, z1, x1, y0, z0, 0, -1, 0);
    quad(x0, y1, z0, x1, y1, z0, x1, y1, z1, x0, y1, z1, 0, 1, 0);
    quad(x0, y0, z0, x0, y1, z0, x0, y1, z1, x0, y0, z1, -1, 0, 0);
    quad(x1, y0, z0, x1, y0, z1, x1, y1, z1, x1, y1, z0, 1, 0, 0);
}

struct TexConstantBufferData {
    float mvp[16];
    float model[16];
    float lightViewProj[16];
    float lightDir[4];
    float camPos[4];
    float shaderParams[4]; // x=specStrength, y=specPower, z=fogDensity, w=rimStrength
    float tintColor[4]{1.0f, 1.0f, 1.0f, 1.0f};
};

struct SkyConstantBufferData {
    float camFwd[4];
    float camRight[4];
    float camUp[4];
    float lightDir[4];
    float skyParams[4]; // x=aspect*tanHalfFov, y=tanHalfFov
};

static const char* kSkyShaderSrc = R"(
cbuffer SkyCB : register(b0) {
    float4 camFwd;
    float4 camRight;
    float4 camUp;
    float4 lightDir;
    float4 skyParams;
};

struct SkyPSIn {
    float4 pos : SV_POSITION;
    float3 rayDir : TEXCOORD0;
};

SkyPSIn SkyVSMain(uint vid : SV_VertexID) {
    float2 ndc = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? -3.0f : 1.0f);
    SkyPSIn o;
    o.pos = float4(ndc, 0.9999f, 1.0f);
    o.rayDir = camFwd.xyz + camRight.xyz * (ndc.x * skyParams.x) + camUp.xyz * (ndc.y * skyParams.y);
    return o;
}

float hash21(float2 p) {
    p = frac(p * float2(123.34f, 456.21f));
    p += dot(p, p + 45.32f);
    return frac(p.x * p.y);
}

float noise2(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    float a = hash21(i);
    float b = hash21(i + float2(1.0f, 0.0f));
    float c = hash21(i + float2(0.0f, 1.0f));
    float d = hash21(i + float2(1.0f, 1.0f));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float4 SkyPSMain(SkyPSIn input) : SV_TARGET {
    float3 dir = normalize(input.rayDir);
    float3 sunDir = normalize(lightDir.xyz);
    float h = saturate(dir.z);
    float3 horizon = float3(0.68f, 0.78f, 0.90f);
    float3 zenith  = float3(0.16f, 0.40f, 0.78f);
    float3 ground  = float3(0.28f, 0.31f, 0.36f);
    float3 col = (dir.z >= 0.0f) ? lerp(horizon, zenith, pow(h, 0.55f)) : lerp(horizon, ground, saturate(-dir.z * 3.0f));

    // Sun glow + disc
    float sunDot = saturate(dot(dir, sunDir));
    col += float3(1.0f, 0.78f, 0.45f) * pow(sunDot, 12.0f) * 0.42f;
    col += float3(1.0f, 0.94f, 0.80f) * smoothstep(0.9985f, 0.9996f, sunDot) * 2.5f;

    // Soft CS2 procedural clouds above horizon
    if (dir.z > 0.02f) {
        float2 uv = dir.xy / (dir.z + 0.22f) * 1.6f;
        float n = noise2(uv) * 0.55f + noise2(uv * 2.1f) * 0.30f + noise2(uv * 4.3f) * 0.15f;
        float cloud = smoothstep(0.54f, 0.82f, n) * smoothstep(0.02f, 0.22f, dir.z);
        float3 cloudCol = lerp(float3(0.86f, 0.90f, 0.96f), float3(1.0f, 0.97f, 0.92f), sunDot);
        col = lerp(col, cloudCol, cloud * 0.55f);
    }

    // ACES filmic + gamma
    col = (col * (2.51f * col + 0.03f)) / (col * (2.43f * col + 0.59f) + 0.14f);
    col = pow(saturate(col), 1.0f / 2.2f);
    return float4(col, 1.0f);
}
)";

struct BonePaletteCB {
    float bones[128][16];
};

static const char* kTexShaderSrc = R"(
cbuffer TexFrameCB : register(b0) {
    matrix mvp;
    matrix model;
    matrix lightViewProj;
    float4 lightDir;
    float4 camPos;
    float4 shaderParams;
    float4 tintColor;
};
cbuffer BonePaletteCB : register(b1) {
    matrix gBones[128];
};
Texture2D gTex : register(t0);
Texture2D gShadowMap : register(t1);
SamplerState gSamp : register(s0);
SamplerComparisonState gShadowSamp : register(s1);

struct TVSIn {
    float3 pos : POSITION;
    float3 norm : NORMAL;
    float2 uv : TEXCOORD0;
    float4 col : COLOR;
    uint4  bIdx : BLENDINDICES;
    float4 bWt  : BLENDWEIGHT;
};

struct TPSIn {
    float4 pos : SV_POSITION;
    float3 wpos : TEXCOORD2;
    float3 norm : TEXCOORD0;
    float2 uv : TEXCOORD1;
    float4 col : COLOR;
    float4 shadowPos : TEXCOORD3;
};

TPSIn TVSMain(TVSIn input) {
    TPSIn o;
    float4 lpos = float4(input.pos, 1.0f);
    float3 lnorm = input.norm;
    float wsum = input.bWt.x + input.bWt.y + input.bWt.z + input.bWt.w;
    if (wsum > 0.001f) {
        matrix skin = gBones[min(input.bIdx.x, 127u)] * input.bWt.x
                    + gBones[min(input.bIdx.y, 127u)] * input.bWt.y
                    + gBones[min(input.bIdx.z, 127u)] * input.bWt.z
                    + gBones[min(input.bIdx.w, 127u)] * input.bWt.w;
        lpos = mul(lpos, skin);
        lnorm = mul(float4(lnorm, 0.0f), skin).xyz;
    }
    o.pos = mul(lpos, mvp);
    float4 wp = mul(lpos, model);
    o.wpos = wp.xyz;
    o.norm = mul(float4(lnorm, 0.0f), model).xyz;
    o.uv = input.uv;
    o.col = input.col;
    o.shadowPos = mul(wp, lightViewProj);
    return o;
}

float4 ShadowVSMain(TVSIn input) : SV_POSITION {
    float4 lpos = float4(input.pos, 1.0f);
    float4 wp = mul(lpos, model);
    return mul(wp, lightViewProj);
}

float SampleShadowPCF(float4 sp, float ndotl) {
    float3 proj = sp.xyz / max(sp.w, 0.0001f);
    float2 suv = float2(proj.x * 0.5f + 0.5f, -proj.y * 0.5f + 0.5f);
    if (suv.x < 0.01f || suv.x > 0.99f || suv.y < 0.01f || suv.y > 0.99f || proj.z < 0.0f || proj.z > 1.0f) {
        return 1.0f;
    }
    float bias = lerp(0.0022f, 0.00045f, ndotl);
    float2 texel = float2(1.0f / 2048.0f, 1.0f / 2048.0f);
    float sum = 0.0f;
    sum += gShadowMap.SampleCmpLevelZero(gShadowSamp, suv + float2(-texel.x, -texel.y), proj.z - bias);
    sum += gShadowMap.SampleCmpLevelZero(gShadowSamp, suv + float2( texel.x, -texel.y), proj.z - bias);
    sum += gShadowMap.SampleCmpLevelZero(gShadowSamp, suv + float2(-texel.x,  texel.y), proj.z - bias);
    sum += gShadowMap.SampleCmpLevelZero(gShadowSamp, suv + float2( texel.x,  texel.y), proj.z - bias);
    return sum * 0.25f;
}

float4 TPSMain(TPSIn input) : SV_TARGET {
    float3 n = normalize(input.norm);
    float3 l = normalize(lightDir.xyz);
    float3 v = normalize(camPos.xyz - input.wpos);
    float dist = length(camPos.xyz - input.wpos);

    float4 texCol = gTex.Sample(gSamp, input.uv);
    float3 albedo = pow(max(texCol.rgb, 0.0001f), 2.2f) * input.col.rgb * tintColor.rgb;

    float ndotl = saturate(dot(n, l));
    float ndotv = max(dot(n, v), 0.001f);
    float hemi = 0.5f + 0.5f * n.z;
    float bounce = saturate(-n.z * 0.6f + 0.4f);

    float shadow = (shaderParams.z > 0.00001f) ? SampleShadowPCF(input.shadowPos, ndotl) : 1.0f;
    float3 skyAmbient = lerp(float3(0.16f, 0.17f, 0.19f), float3(0.28f, 0.42f, 0.64f), hemi);
    float3 groundBounce = float3(0.14f, 0.12f, 0.10f) * bounce;
    float3 sunLight = float3(1.35f, 1.18f, 0.96f) * ndotl * shadow;

    // Microfacet GGX-style specular (smooth normals -> zero white sparkle)
    float3 hVec = normalize(l + v);
    float ndoth = saturate(dot(n, hVec));
    float rough = clamp(1.0f - shaderParams.x * 0.65f, 0.28f, 0.88f);
    float a2 = rough * rough * rough * rough;
    float denom = (ndoth * ndoth * (a2 - 1.0f) + 1.0f);
    float D = a2 / max(3.14159f * denom * denom, 0.001f);
    float F = 0.04f + 0.96f * pow(1.0f - saturate(dot(hVec, v)), 5.0f);
    float spec = min(D * F * shaderParams.x * 0.35f, 1.2f) * ndotl * shadow;

    float rim = pow(1.0f - ndotv, 3.5f) * shaderParams.w * (0.4f + 0.6f * hemi);
    float3 lit = albedo * (skyAmbient + groundBounce + sunLight)
               + float3(1.0f, 0.94f, 0.86f) * spec
               + float3(0.55f, 0.72f, 0.95f) * rim;

    // Atmospheric distance fog
    float fogFactor = 1.0f - exp(-dist * shaderParams.z);
    float3 fogCol = float3(0.46f, 0.58f, 0.74f);
    lit = lerp(lit, fogCol, saturate(fogFactor));

    // ACES filmic tone mapping + sRGB gamma
    lit = (lit * (2.51f * lit + 0.03f)) / (lit * (2.43f * lit + 0.59f) + 0.14f);
    lit = pow(saturate(lit), 1.0f / 2.2f);
    return float4(lit, input.col.a);
}
)";

static void AppendTexBox(std::vector<TexturedVertex>& verts, const AABB& b) {
    const float x0 = b.min.x, y0 = b.min.y, z0 = b.min.z;
    const float x1 = b.max.x, y1 = b.max.y, z1 = b.max.z;
    const float r = b.r, g = b.g, bl = b.b;
    auto quad = [&](float ax, float ay, float az, float bx, float by, float bz,
                    float cx, float cy, float cz, float dx, float dy, float dz,
                    float nx, float ny, float nz) {
        auto uvOf = [&](float x, float y, float z) -> std::pair<float, float> {
            if (std::abs(nz) > 0.5f) return {x / 128.0f, y / 128.0f};
            if (std::abs(nx) > 0.5f) return {y / 128.0f, z / 128.0f};
            return {x / 128.0f, z / 128.0f};
        };
        auto [ua, va] = uvOf(ax, ay, az);
        auto [ub, vb] = uvOf(bx, by, bz);
        auto [uc, vc] = uvOf(cx, cy, cz);
        auto [ud, vd] = uvOf(dx, dy, dz);
        verts.push_back({ax, ay, az, nx, ny, nz, ua, va, r, g, bl, 1.0f});
        verts.push_back({bx, by, bz, nx, ny, nz, ub, vb, r, g, bl, 1.0f});
        verts.push_back({cx, cy, cz, nx, ny, nz, uc, vc, r, g, bl, 1.0f});
        verts.push_back({ax, ay, az, nx, ny, nz, ua, va, r, g, bl, 1.0f});
        verts.push_back({cx, cy, cz, nx, ny, nz, uc, vc, r, g, bl, 1.0f});
        verts.push_back({dx, dy, dz, nx, ny, nz, ud, vd, r, g, bl, 1.0f});
    };
    quad(x0, y0, z1, x0, y1, z1, x1, y1, z1, x1, y0, z1, 0, 0, 1);
    quad(x0, y0, z0, x1, y0, z0, x1, y1, z0, x0, y1, z0, 0, 0, -1);
    quad(x0, y0, z0, x0, y0, z1, x1, y0, z1, x1, y0, z0, 0, -1, 0);
    quad(x0, y1, z0, x1, y1, z0, x1, y1, z1, x0, y1, z1, 0, 1, 0);
    quad(x0, y0, z0, x0, y1, z0, x0, y1, z1, x0, y0, z1, -1, 0, 0);
    quad(x1, y0, z0, x1, y0, z1, x1, y1, z1, x1, y1, z0, 1, 0, 0);
}

static void AppendTexMapTriangles(std::vector<TexturedVertex>& floorVerts,
                                  std::vector<TexturedVertex>& wallVerts,
                                  const std::vector<MapTriangle>& tris) {
    for (const auto& t : tris) {
        bool isFloor = t.normal.z >= 0.70f;
        bool isCeil  = t.normal.z <= -0.50f;
        auto& dst = isFloor ? floorVerts : wallVerts;
        float tint = isFloor ? 0.96f : (isCeil ? 0.68f : 0.90f);
        auto pushV = [&](const Vector3& p) {
            float u = 0.0f, v = 0.0f;
            if (isFloor || isCeil) {
                u = p.x / 96.0f;
                v = p.y / 96.0f;
            } else if (std::abs(t.normal.x) > std::abs(t.normal.y)) {
                u = p.y / 96.0f;
                v = -p.z / 96.0f;
            } else {
                u = p.x / 96.0f;
                v = -p.z / 96.0f;
            }
            dst.push_back({p.x, p.y, p.z, t.normal.x, t.normal.y, t.normal.z, u, v, tint, tint, tint, 1.0f});
        };
        pushV(t.v0);
        pushV(t.v1);
        pushV(t.v2);
    }
}

static void MulMat4(const float a[16], const float b[16], float out[16]) noexcept {
    std::memset(out, 0, 16 * sizeof(float));
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k)
                out[r * 4 + c] += a[r * 4 + k] * b[k * 4 + c];
}

static void BuildIdentityMat4(float out[16]) noexcept {
    std::memset(out, 0, 16 * sizeof(float));
    out[0] = out[5] = out[10] = out[15] = 1.0f;
}

static void BuildSunLightViewProj(const Vector3& center, float outMat[16]) noexcept {
    Vector3 ldir = Vector3{0.45f, 0.55f, 0.75f}.Normalized();
    Vector3 eye = center + ldir * 1200.0f;
    Vector3 fwd = (center - eye).Normalized();
    Vector3 upRef{0.0f, 0.0f, 1.0f};
    Vector3 right{fwd.y * upRef.z - fwd.z * upRef.y, fwd.z * upRef.x - fwd.x * upRef.z, fwd.x * upRef.y - fwd.y * upRef.x};
    right = right.Normalized();
    Vector3 up{right.y * fwd.z - right.z * fwd.y, right.z * fwd.x - right.x * fwd.z, right.x * fwd.y - right.y * fwd.x};
    float view[16] = {
        right.x, right.y, right.z, -right.Dot(eye),
        up.x,    up.y,    up.z,    -up.Dot(eye),
        fwd.x,   fwd.y,   fwd.z,   -fwd.Dot(eye),
        0.0f,    0.0f,    0.0f,     1.0f
    };
    const float half = 950.0f;
    const float zn = 100.0f, zf = 2800.0f;
    float ortho[16] = {
        1.0f / half, 0, 0, 0,
        0, 1.0f / half, 0, 0,
        0, 0, 1.0f / (zf - zn), -zn / (zf - zn),
        0, 0, 0, 1.0f
    };
    MulMat4(ortho, view, outMat);
}

static void BuildViewmodelMatrix(const Vector3& eye, const QAngle& ang, float bobY, float kick, float outModel[16], float inspectT = 0.0f, const Vector3& weaponOffset = {0.0f, 0.0f, 0.0f}) noexcept {
    QAngle vmAng = ang;
    vmAng.pitch -= kick * 1.4f;
    float insEnv = 0.0f, insFlip = 0.0f;
    if (inspectT > 0.001f && inspectT < 1.0f) {
        insEnv = std::sin(3.14159265f * inspectT);
        insEnv = insEnv * insEnv * (3.0f - 2.0f * insEnv);
        if (inspectT > 0.38f && inspectT < 0.88f) {
            float fu = (inspectT - 0.38f) / 0.50f;
            insFlip = std::sin(3.14159265f * fu);
        }
    }
    vmAng.yaw   += insEnv * 38.0f;
    vmAng.pitch += insEnv * 8.0f;
    vmAng.roll  += -insEnv * 32.0f + insFlip * 52.0f;
    Vector3 fwd, right, up;
    CViewRender::AngleVectors(vmAng, &fwd, &right, &up);
    Vector3 left = right * -1.0f;
    // Reversed from idle_awp.vnmclip_c wpn track (16.735, -5.085, -3.249) + ViewModel_ApplyPreset (0x180d0c890)
    const Vector3 anchor = eye + fwd * (16.735f - kick * 1.1f - insEnv * 2.0f)
                               + right * (5.085f - insEnv * 3.2f)
                               + up * (-3.249f + bobY - kick * 0.25f + insEnv * 0.9f);
    // Subtract weapon_offset pivot so every weapon (AK47/M4A1-S/AWP/Deagle) aligns at the same CS2 viewmodel anchor
    const Vector3 pos = anchor - fwd * weaponOffset.x - left * weaponOffset.y - up * weaponOffset.z;
    // Source 2 weapon model space: +X = forward, +Y = left, +Z = up
    outModel[0] = fwd.x;  outModel[1] = left.x;  outModel[2] = up.x;  outModel[3] = pos.x;
    outModel[4] = fwd.y;  outModel[5] = left.y;  outModel[6] = up.y;  outModel[7] = pos.y;
    outModel[8] = fwd.z;  outModel[9] = left.z;  outModel[10] = up.z; outModel[11] = pos.z;
    outModel[12] = 0.0f;  outModel[13] = 0.0f;   outModel[14] = 0.0f;  outModel[15] = 1.0f;
}

static void BuildBotModelMatrix(const Vector3& origin, float yawDeg, float outModel[16]) noexcept {
    Vector3 fwd, right, up;
    CViewRender::AngleVectors({0.0f, yawDeg, 0.0f}, &fwd, &right, &up);
    Vector3 left = right * -1.0f;
    outModel[0] = fwd.x;  outModel[1] = left.x;  outModel[2] = up.x;  outModel[3] = origin.x;
    outModel[4] = fwd.y;  outModel[5] = left.y;  outModel[6] = up.y;  outModel[7] = origin.y;
    outModel[8] = fwd.z;  outModel[9] = left.z;  outModel[10] = up.z; outModel[11] = origin.z;
    outModel[12] = 0.0f;  outModel[13] = 0.0f;   outModel[14] = 0.0f;  outModel[15] = 1.0f;
}

static void BuildViewProjMatrix(const Vector3& eye, const QAngle& ang, float aspect, float fovDeg, float outM[16]) {
    Vector3 fwd, right, up;
    CViewRender::AngleVectors(ang, &fwd, &right, &up);
    float view[16] = {
        right.x, right.y, right.z, -right.Dot(eye),
        up.x,    up.y,    up.z,    -up.Dot(eye),
        fwd.x,   fwd.y,   fwd.z,   -fwd.Dot(eye),
        0.0f,    0.0f,    0.0f,     1.0f
    };
    float yScale = 1.0f / std::tan(fovDeg * kDeg2Rad * 0.5f);
    float xScale = yScale / aspect;
    float zn = 1.0f, zf = 8192.0f, q = zf / (zf - zn);
    float proj[16] = {
        xScale, 0, 0, 0,
        0, yScale, 0, 0,
        0, 0, q, -zn * q,
        0, 0, 1, 0
    };
    std::memset(outM, 0, 16 * sizeof(float));
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 4; ++k) outM[r * 4 + c] += proj[r * 4 + k] * view[k * 4 + c];
}

struct ProjDebug {
    float cx, cy, cz, cw;
    float ndcX, ndcY, ndcZ;
    bool inFrustum;
};

static ProjDebug ProjectPointDebug(const Vector3& pt, const Vector3& eye, const QAngle& ang, float aspect, float fovDeg) {
    float m[16]{};
    BuildViewProjMatrix(eye, ang, aspect, fovDeg, m);
    float cx = m[0]*pt.x + m[1]*pt.y + m[2]*pt.z + m[3];
    float cy = m[4]*pt.x + m[5]*pt.y + m[6]*pt.z + m[7];
    float cz = m[8]*pt.x + m[9]*pt.y + m[10]*pt.z + m[11];
    float cw = m[12]*pt.x + m[13]*pt.y + m[14]*pt.z + m[15];
    ProjDebug d{cx, cy, cz, cw, 0, 0, 0, false};
    if (cw > 0.001f) {
        d.ndcX = cx / cw; d.ndcY = cy / cw; d.ndcZ = cz / cw;
        d.inFrustum = (d.ndcX >= -1.0f && d.ndcX <= 1.0f && d.ndcY >= -1.0f && d.ndcY <= 1.0f && d.ndcZ >= 0.0f && d.ndcZ <= 1.0f);
    }
    return d;
}

// ============================================================================
// Direct2D + DirectWrite Translucent CS2 Panorama UI Renderer
// ============================================================================
inline D2D1_COLOR_F ToD2D(COLORREF c, BYTE a) noexcept {
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a / 255.0f);
}

static void DrawInGameHUD_D2D(PanoramaD2D& d2d, const PlayerState& p, const char* wepName,
                              const WeaponEconLoadout& econ, const PanoramaBuyMenu& buyMenu, bool buyMenuOpen,
                              const std::vector<BotTarget>& bots,
                              bool consoleOpen, const std::string& consoleInput, const std::vector<std::string>& consoleLog,
                              float crosshairGap, int winW, int winH) {
    auto* rt = d2d.RT();
    if (!rt) return;
    const float w = static_cast<float>(winW);
    const float h = static_cast<float>(winH);
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;

    rt->BeginDraw();

    // 1. Dynamic CS2 Crosshair (expands with inaccuracy + kick, honors cl_crosshairgap)
    if (!buyMenuOpen) {
        const float gap = std::clamp(crosshairGap + p.accState.m_fAccuracyPenalty * 190.0f + p.viewKick * 6.0f, 3.0f, 36.0f);
        const float barLen = 9.0f;
        const float barThick = 2.0f;
        const D2D1_COLOR_F chOut = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.78f);
        const D2D1_COLOR_F chCol = D2D1::ColorF(0.22f, 1.0f, 0.36f, 0.96f);
        auto drawBar = [&](float x, float y, float bw, float bh) {
            d2d.FillRect(x - 1.0f, y - 1.0f, bw + 2.0f, bh + 2.0f, chOut);
            d2d.FillRect(x, y, bw, bh, chCol);
        };
        drawBar(cx - gap - barLen, cy - barThick * 0.5f, barLen, barThick);
        drawBar(cx + gap, cy - barThick * 0.5f, barLen, barThick);
        drawBar(cx - barThick * 0.5f, cy - gap - barLen, barThick, barLen);
        drawBar(cx - barThick * 0.5f, cy + gap, barThick, barLen);

        if (p.hitmarkerTimer > 0.0f) {
            float hmAlpha = std::clamp(p.hitmarkerTimer / 0.28f, 0.0f, 1.0f);
            D2D1_COLOR_F hmCol = p.hitmarkerHeadshot ? D2D1::ColorF(1.0f, 0.24f, 0.16f, hmAlpha)
                                                     : D2D1::ColorF(0.98f, 0.98f, 0.98f, hmAlpha);
            for (int sx : {-1, 1}) {
                for (int sy : {-1, 1}) {
                    d2d.DrawLine(cx + sx * 6.0f, cy + sy * 6.0f, cx + sx * 13.0f, cy + sy * 13.0f, hmCol, 2.2f);
                }
            }
        }
    }

    // 2. Top-Left Circular CS2 Radar + Live Enemy Blips
    {
        std::vector<RadarBotBlip> blips;
        blips.reserve(bots.size());
        for (const auto& b : bots) blips.push_back({b.origin, b.alive});
        DrawRadar_D2D(d2d, p.origin, p.angles.yaw, blips, winW, winH);
    }

    // 3. Top-Center CS2 Round Timer & Team Counters (csgostyles.vcss_c: ct-color #96C8FA, t-color #eabe54)
    {
        const D2D1_COLOR_F kCtBg = D2D1::ColorF(0.004f, 0.114f, 0.212f, 0.75f); // ct-color-alpha75
        const D2D1_COLOR_F kCtFg = D2D1::ColorF(0.588f, 0.784f, 0.980f, 1.00f); // ct-color rgb(150,200,250)
        const D2D1_COLOR_F kTBg  = D2D1::ColorF(0.200f, 0.161f, 0.004f, 0.75f); // t-color-alpha75
        const D2D1_COLOR_F kTFg  = D2D1::ColorF(0.918f, 0.745f, 0.329f, 1.00f); // t-color #eabe54
        int remSec = std::max(0, 115 - static_cast<int>(p.simTime) % 115);
        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%d:%02d", remSec / 60, remSec % 60);
        d2d.FillRect(cx - 42.0f, 12.0f, 84.0f, 26.0f, D2D1::ColorF(0.078f, 0.078f, 0.078f, 0.65f), 3.0f);
        d2d.DrawTextUtf8(tbuf, cx - 42.0f, 12.0f, 84.0f, 26.0f, d2d.FmtTab(), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), true, true);
        d2d.FillRect(cx - 42.0f, 40.0f, 40.0f, 24.0f, kCtBg, 2.0f);
        d2d.FillRect(cx + 2.0f, 40.0f, 40.0f, 24.0f, kTBg, 2.0f);
        d2d.DrawTextUtf8(std::to_string(p.kills), cx - 42.0f, 40.0f, 40.0f, 24.0f, d2d.FmtBody(), kCtFg, true, true);
        int aliveBots = 0;
        for (const auto& b : bots) if (b.alive) ++aliveBots;
        d2d.DrawTextUtf8(std::to_string(aliveBots), cx + 2.0f, 40.0f, 40.0f, 24.0f, d2d.FmtBody(), kTFg, true, true);
    }

    // 4. Bottom-Left Money (hudmoney.vcss_c) & Bottom-Center CSGOHudHealthAmmoCenter (hudhealthammocenter.vcss_c)
    // healthHeight: 53px, margin-bottom: 16px, hud-HA-bar: 65x8px
    d2d.DrawTextUtf8("$" + std::to_string(buyMenu.cash), 24.0f, h - 104.0f, 150.0f, 32.0f,
                     d2d.FmtTab(), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.96f), false, true);

    const float barW = 470.0f;
    const float barH = 53.0f; // define healthHeight: 53px
    const float barX = cx - barW * 0.5f;
    const float barY = h - barH - 16.0f; // margin-bottom: 16px
    d2d.FillRect(barX, barY, barW, barH, D2D1::ColorF(0.004f, 0.114f, 0.212f, 0.62f), 3.0f);
    d2d.FillRect(barX, barY, barW * 0.5f, barH, D2D1::ColorF(0.078f, 0.078f, 0.078f, 0.32f), 3.0f);
    d2d.DrawTextUtf8("100", barX + 16.0f, barY + 4.0f, 68.0f, 34.0f, d2d.FmtHuge(), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), false, true);
    // .hud-HA-bar { width: 65px; height: 8px; }
    d2d.FillRect(barX + 18.0f, barY + 40.0f, 65.0f, 8.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f), 1.0f);
    d2d.FillRect(barX + 19.0f, barY + 41.0f, 63.0f, 6.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), 1.0f);
    d2d.DrawTextUtf8(buyMenu.hasHelmet ? "SH+" : "SH", barX + 94.0f, barY + 14.0f, 34.0f, 24.0f, d2d.FmtMono(), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.92f), false, true);
    d2d.DrawTextUtf8(std::to_string(buyMenu.armor), barX + 128.0f, barY + 8.0f, 52.0f, 34.0f, d2d.FmtTab(), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.98f), false, true);
    d2d.StrokeCircle(cx, barY + 26.0f, 13.0f, D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.85f), 1.5f);
    d2d.DrawTextUtf8("CT", cx - 12.0f, barY + 16.0f, 24.0f, 20.0f, d2d.FmtMono(), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.98f), true, true);
    const int modelIdx = p.ActiveModelIdx();
    if (p.activeSlot == 0 || p.activeSlot == 1) {
        const int gunIdx = std::clamp(modelIdx, 0, 3);
        d2d.DrawTextUtf8(std::to_string(p.ammoInMag[gunIdx]), barX + barW - 150.0f, barY + 7.0f, 62.0f, 38.0f, d2d.FmtHuge(), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), false, true, true);
        d2d.DrawTextUtf8("/ " + std::to_string(p.reserveAmmo[gunIdx]), barX + barW - 84.0f, barY + 15.0f, 66.0f, 24.0f, d2d.FmtTab(), D2D1::ColorF(0.78f, 0.84f, 0.90f, 0.85f), false, true);
    } else if (p.activeSlot == 3) {
        d2d.DrawTextUtf8("1", barX + barW - 150.0f, barY + 7.0f, 62.0f, 38.0f, d2d.FmtHuge(), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), false, true, true);
        d2d.DrawTextUtf8("/ 0", barX + barW - 84.0f, barY + 15.0f, 66.0f, 24.0f, d2d.FmtTab(), D2D1::ColorF(0.78f, 0.84f, 0.90f, 0.85f), false, true);
    }

    // 5. Bottom-Right CS2 4-Slot Loadout Stack + Econ Skin Pill
    {
        static constexpr const char* kUtilNames[5] = {"SMOKE", "FLASHBANG", "HE GRENADE", "INCENDIARY", "DECOY"};
        auto shortName = [](const std::string& id) -> const char* {
            if (id == "Buy_AK47") return "AK-47";
            if (id == "Buy_M4A1S") return "M4A1-S";
            if (id == "Buy_M4A4") return "M4A4";
            if (id == "Buy_AWP") return "AWP";
            if (id == "Buy_AUG") return "AUG";
            if (id == "Buy_MP9") return "MP9";
            if (id == "Buy_MP7") return "MP7";
            if (id == "Buy_UMP45") return "UMP-45";
            if (id == "Buy_MP5SD") return "MP5-SD";
            if (id == "Buy_XM1014") return "XM1014";
            if (id == "Buy_USPS") return "USP-S";
            if (id == "Buy_P250") return "P250";
            if (id == "Buy_FiveSeven") return "FIVE-SEVEN";
            if (id == "Buy_Dualies") return "DUAL BERETTAS";
            return "DESERT EAGLE";
        };
        const char* slotLabels[4] = {
            shortName(p.primaryBuyId),
            shortName(p.secondaryBuyId),
            "KNIFE",
            kUtilNames[std::clamp(p.utilityType, 0, 4)]
        };
        for (int i = 0; i < 4; ++i) {
            bool act = (i == p.activeSlot);
            float wy = h - 180.0f + i * 26.0f;
            d2d.FillRect(w - 178.0f, wy, 154.0f, 22.0f,
                         act ? D2D1::ColorF(0.95f, 0.76f, 0.26f, 0.24f) : D2D1::ColorF(0.05f, 0.07f, 0.10f, 0.45f), 2.0f);
            d2d.DrawTextUtf8(std::to_string(i + 1) + "  " + slotLabels[i], w - 172.0f, wy, 142.0f, 22.0f, d2d.FmtMono(),
                             act ? D2D1::ColorF(0.98f, 0.86f, 0.38f, 0.98f) : D2D1::ColorF(0.75f, 0.80f, 0.86f, 0.65f), false, true, true);
        }
        const int sidx = std::clamp(modelIdx, 0, 3);
        const auto& presets = GetEconSkinPresets();
        const auto& sk = presets[std::clamp(econ.skinIdx[sidx], 0, static_cast<int>(presets.size()) - 1)];
        auto vis = EvaluateWeaponEconVisual(econ, sidx);
        d2d.FillRect(w - 280.0f, h - 58.0f, 256.0f, 24.0f, D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.70f), 3.0f);
        std::string skinTxt = std::string(wepName) + " | " + sk.name + " ST:" + std::to_string(econ.statTrakKills[sidx]);
        d2d.DrawTextUtf8(skinTxt, w - 274.0f, h - 58.0f, 244.0f, 24.0f, d2d.FmtMono(),
                         D2D1::ColorF(0.95f * vis.tintR, 0.88f * vis.tintG, 0.72f * vis.tintB, 0.96f), false, true, true);
    }

    // 6. Top-Right Killfeed / Hit Banner
    if (p.hitmarkerTimer > 0.0f || p.kills > 0) {
        d2d.FillRect(w - 310.0f, 18.0f, 286.0f, 28.0f, D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.72f), 3.0f);
        if (p.hitmarkerHeadshot) d2d.StrokeRect(w - 310.0f, 18.0f, 286.0f, 28.0f, D2D1::ColorF(0.95f, 0.28f, 0.22f, 0.85f), 1.2f, 3.0f);
        D2D1_COLOR_F kCol = p.hitmarkerHeadshot ? D2D1::ColorF(1.0f, 0.42f, 0.30f, 0.98f) : D2D1::ColorF(0.88f, 0.93f, 0.98f, 0.95f);
        d2d.DrawTextUtf8(p.lastHitSummary, w - 300.0f, 18.0f, 266.0f, 28.0f, d2d.FmtBody(), kCol, false, true);
    }

    // 7. AWP Scope Overlay (solid black outer mask + circular lens + mil-dot crosshair)
    if (p.scoped) {
        const float rLens = h * 0.44f;
        const D2D1_COLOR_F blk = D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f);
        d2d.FillRect(0.0f, 0.0f, std::max(0.0f, cx - rLens), h, blk);
        d2d.FillRect(cx + rLens, 0.0f, std::max(0.0f, w - (cx + rLens)), h, blk);
        d2d.FillRect(cx - rLens, 0.0f, rLens * 2.0f, std::max(0.0f, cy - rLens), blk);
        d2d.FillRect(cx - rLens, cy + rLens, rLens * 2.0f, std::max(0.0f, h - (cy + rLens)), blk);
        d2d.StrokeCircle(cx, cy, rLens * 1.21f, blk, rLens * 0.42f);
        d2d.StrokeCircle(cx, cy, rLens, D2D1::ColorF(0.08f, 0.10f, 0.12f, 0.90f), 2.5f);
        d2d.DrawLine(cx - rLens, cy, cx + rLens, cy, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.94f), 1.6f);
        d2d.DrawLine(cx, cy - rLens, cx, cy + rLens, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.94f), 1.6f);
        for (int ti = -3; ti <= 3; ++ti) {
            if (ti == 0) continue;
            float off = ti * (rLens * 0.18f);
            d2d.DrawLine(cx + off, cy - 5.0f, cx + off, cy + 5.0f, blk, 1.4f);
            d2d.DrawLine(cx - 5.0f, cy + off, cx + 5.0f, cy + off, blk, 1.4f);
        }
    }

    // 8. CS2 5-Column Panorama Buy Menu ([B])
    if (buyMenuOpen) {
        DrawBuyMenu_D2D(d2d, buyMenu, p.ActiveModelIdx(), winW, winH);
    }

    // 10. Flashbang Whiteout Overlay
    if (p.flashAlpha > 0.01f) {
        d2d.FillRect(0.0f, 0.0f, w, h, D2D1::ColorF(1.0f, 1.0f, 1.0f, std::clamp(p.flashAlpha, 0.0f, 0.95f)));
    }

    // 11. Developer Console ([F5] CCvarEngine + Live Debug Telemetry)
    if (consoleOpen) {
        d2d.FillRect(40.0f, 36.0f, w - 80.0f, 280.0f, D2D1::ColorF(0.04f, 0.06f, 0.09f, 0.92f), 4.0f);
        d2d.StrokeRect(40.0f, 36.0f, w - 80.0f, 280.0f, D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.65f), 1.5f, 4.0f);
        std::string logBlock = " [F5] CS2 Developer Console (CCvarEngine)\n";
        for (size_t i = 0; i < consoleLog.size() && i < 11; ++i) {
            logBlock += "  " + consoleLog[consoleLog.size() - 1 - i] + "\n";
        }
        d2d.DrawTextUtf8(logBlock, 52.0f, 44.0f, w - 104.0f, 228.0f, d2d.FmtMono(), D2D1::ColorF(0.84f, 0.92f, 0.98f, 0.96f));
        d2d.FillRect(52.0f, 280.0f, w - 104.0f, 26.0f, D2D1::ColorF(0.10f, 0.14f, 0.20f, 0.95f), 3.0f);
        d2d.DrawTextUtf8("> " + consoleInput + "_", 60.0f, 280.0f, w - 120.0f, 26.0f, d2d.FmtMono(), D2D1::ColorF(0.45f, 0.95f, 0.62f, 1.0f), false, true);
    }

    rt->EndDraw();
}

static void DrawPanoramaUI_D2D(PanoramaD2D& d2d, PanoramaMenuState& menu, const WeaponEconLoadout& econ, int winW, int winH) {
    auto* rt = d2d.RT();
    if (!rt) return;

    const float sx = static_cast<float>(winW) / kVirtualW;
    const float sy = static_cast<float>(winH) / kVirtualH;
    auto Sx = [&](float v) -> float { return v * sx; };
    auto Sy = [&](float v) -> float { return v * sy; };

    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    cs2::panorama::DOMTreeTraversal::TraversePreOrder(menu.root, [&](cs2::panorama::CUIPanel* p) -> bool {
        auto* meta = menu.FindMeta(p);
        if (!meta || !meta->visible) return true;
        const auto r = cs2::panorama::LayoutBoxClipper::ComputeAbsoluteBounds(p);
        float x = Sx(r.flX), y = Sy(r.flY), w = Sx(r.flWidth), h = Sy(r.flHeight);

        const bool isHovered = (meta->id == menu.hovered_panel_id);
        const bool isNavTab = (meta->id.rfind("Tab", 0) == 0);
        const bool isNavIcon = (meta->id.rfind("NavIcon", 0) == 0);
        const bool isSetSub = (meta->id.rfind("SetSub", 0) == 0);
        const bool isSetRow = (meta->id.rfind("SetRow_", 0) == 0);
        const bool isFriends = (meta->id == "FriendsRail");
        const bool isHeader = (meta->id == "TopHeaderGlass");

        bool isActiveTab = (meta->id == "TabHome" && menu.active_tab == MenuTab::Home) ||
                           (meta->id == "TabLoadout" && menu.active_tab == MenuTab::Loadout) ||
                           (meta->id == "TabPlay" && menu.active_tab == MenuTab::Play) ||
                           (meta->id == "TabSettings" && menu.active_tab == MenuTab::Settings) ||
                           (meta->id == "TabDom" && menu.active_tab == MenuTab::PanoramaDom);
        bool isActiveSetSub = (meta->id == "SetSubVideo" && menu.settings_tab == SettingsSubTab::Video) ||
                              (meta->id == "SetSubGame" && menu.settings_tab == SettingsSubTab::Game) ||
                              (meta->id == "SetSubMouse" && menu.settings_tab == SettingsSubTab::KeyboardMouse);
        bool isSelectedRow = false;
        if (meta->id.rfind("MapRow_", 0) == 0) {
            int rowIdx = std::atoi(meta->id.c_str() + 7);
            isSelectedRow = (menu.map_scroll_offset + rowIdx == menu.selected_map_idx);
        } else if (meta->id.rfind("WepRow_", 0) == 0) {
            isSelectedRow = (std::atoi(meta->id.c_str() + 7) == menu.selected_weapon_idx);
        } else if (meta->id.rfind("SkinRow_", 0) == 0) {
            int skIdx = std::atoi(meta->id.c_str() + 8);
            isSelectedRow = (econ.skinIdx[std::clamp(menu.selected_weapon_idx, 0, 3)] == skIdx);
        }

        if (isHeader) {
            d2d.FillRect(x, y, w, h, D2D1::ColorF(0.06f, 0.08f, 0.11f, 0.76f));
            d2d.DrawLine(x, y + h, x + w, y + h, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), 1.0f);
            return true;
        }
        if (isFriends) {
            d2d.FillRect(x, y, w, h, D2D1::ColorF(0.05f, 0.07f, 0.10f, 0.70f));
            d2d.DrawLine(x, y, x, y + h, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), 1.0f);
            d2d.FillRect(x + Sx(10), y + Sy(10), Sx(36), Sy(36), D2D1::ColorF(0.22f, 0.28f, 0.36f, 0.90f), 3.0f);
            d2d.DrawTextUtf8("13", x, y + Sy(48), w, Sy(16), d2d.FmtMono(), D2D1::ColorF(0.75f, 0.85f, 0.92f, 0.88f), true, true);
            for (int fi = 0; fi < 9; ++fi) {
                float fy = y + Sy(72.0f + fi * 44.0f);
                d2d.FillRect(x + Sx(11), fy, Sx(34), Sy(34), D2D1::ColorF(0.14f, 0.18f, 0.24f, 0.88f), 3.0f);
                D2D1_COLOR_F stCol = (fi < 4) ? D2D1::ColorF(0.32f, 0.88f, 0.48f, 0.95f) : D2D1::ColorF(0.35f, 0.68f, 0.95f, 0.88f);
                d2d.FillRect(x + Sx(8), fy + Sy(2), Sx(3), Sy(30), stCol);
            }
            return true;
        }
        if (isNavIcon) {
            float icx = x + w * 0.5f, icy = y + h * 0.5f;
            D2D1_COLOR_F icCol = isHovered ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f) : D2D1::ColorF(0.76f, 0.82f, 0.90f, 0.82f);
            if (isHovered) d2d.FillRect(x, y, w, h, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), 4.0f);
            if (meta->id == "NavIconHome") {
                d2d.DrawLine(icx - Sx(9), icy, icx, icy - Sy(8), icCol, 1.8f);
                d2d.DrawLine(icx, icy - Sy(8), icx + Sx(9), icy, icCol, 1.8f);
                d2d.StrokeRect(icx - Sx(6), icy, Sx(12), Sy(9), icCol, 1.6f);
            } else if (meta->id == "NavIconSettings") {
                d2d.StrokeCircle(icx, icy, Sx(6.5f), icCol, 2.0f);
                d2d.FillCircle(icx, icy, Sx(2.2f), icCol);
            } else if (meta->id == "NavIconQuit") {
                d2d.StrokeCircle(icx, icy + Sy(1), Sx(7.0f), icCol, 1.8f);
                d2d.DrawLine(icx, icy - Sy(9), icx, icy, icCol, 2.0f);
            }
            return true;
        }
        if (isNavTab || isSetSub) {
            bool act = isActiveTab || isActiveSetSub;
            if (isHovered) d2d.FillRect(x, y, w, h, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), 3.0f);
            if (act) d2d.FillRect(x + Sx(12), y + h - Sy(2), w - Sx(24), Sy(2.5f), D2D1::ColorF(0.95f, 0.98f, 1.0f, 0.96f));
            D2D1_COLOR_F tcol = act ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)
                                    : (isHovered ? D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.95f) : D2D1::ColorF(0.72f, 0.78f, 0.85f, 0.78f));
            auto* fmt = (meta->id == "TabPlay") ? d2d.FmtTitle() : d2d.FmtTab();
            d2d.DrawTextUtf8(meta->label, x, y, w, h, fmt, tcol, true, true);
            return true;
        }
        if (isSetRow) {
            if (isHovered) d2d.FillRect(x, y, w, h, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f));
            d2d.DrawLine(x, y + h, x + w, y + h, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f), 1.0f);
            auto colon = meta->label.find(" :   ");
            std::string lhs = (colon != std::string::npos) ? meta->label.substr(0, colon) : meta->label;
            std::string rhs = (colon != std::string::npos) ? meta->label.substr(colon + 5) : "";
            d2d.DrawTextUtf8(lhs, x + Sx(12), y, w * 0.52f, h, d2d.FmtBody(), D2D1::ColorF(0.86f, 0.90f, 0.95f, 0.94f), false, true);

            bool isSlider = (meta->id == "SetRow_FOV" || meta->id == "SetRow_Sensitivity" || meta->id == "SetRow_CrosshairGap");
            if (isSlider) {
                float norm = 0.5f;
                if (meta->id == "SetRow_FOV") norm = std::clamp((menu.pending_settings.fov - 65.0f) / 45.0f, 0.0f, 1.0f);
                else if (meta->id == "SetRow_Sensitivity") norm = std::clamp((menu.pending_settings.sensitivity - 0.5f) / 4.5f, 0.0f, 1.0f);
                else norm = std::clamp((menu.pending_settings.crosshairGap - 1.0f) / 11.0f, 0.0f, 1.0f);
                float trackX = x + w - Sx(290), trackW = Sx(180), trackY = y + h * 0.5f - Sy(2);
                d2d.FillRect(trackX, trackY, trackW, Sy(4), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), 2.0f);
                d2d.FillRect(trackX, trackY, trackW * norm, Sy(4), D2D1::ColorF(0.86f, 0.92f, 0.98f, 0.85f), 2.0f);
                d2d.FillRect(trackX + trackW * norm - Sx(5), y + h * 0.5f - Sy(8), Sx(10), Sy(16), D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.98f), 2.0f);
                d2d.FillRect(x + w - Sx(92), y + Sy(8), Sx(78), h - Sy(16), D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.72f), 2.0f);
                d2d.StrokeRect(x + w - Sx(92), y + Sy(8), Sx(78), h - Sy(16), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), 1.0f, 2.0f);
                d2d.DrawTextUtf8(rhs, x + w - Sx(92), y + Sy(8), Sx(78), h - Sy(16), d2d.FmtMono(), D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.96f), true, true);
            } else {
                d2d.DrawTextUtf8(rhs + "  v", x + w - Sx(240), y, Sx(226), h, d2d.FmtBody(), D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.96f), false, true, true);
            }
            return true;
        }

        D2D1_COLOR_F fill = ToD2D(meta->fill_col, meta->alpha);
        if (isHovered && meta->interactive) {
            fill.r = std::min(1.0f, fill.r + 0.08f);
            fill.g = std::min(1.0f, fill.g + 0.09f);
            fill.b = std::min(1.0f, fill.b + 0.12f);
        }
        float rad = meta->interactive ? 3.0f : 2.0f;
        d2d.FillRect(x, y, w, h, fill, rad);

        D2D1_COLOR_F border = isHovered ? D2D1::ColorF(1.0f, 0.80f, 0.28f, 0.95f)
                                        : (isSelectedRow ? D2D1::ColorF(0.40f, 0.80f, 1.0f, 0.95f) : ToD2D(meta->border_col, 130));
        d2d.StrokeRect(x, y, w, h, border, (isHovered || isSelectedRow) ? 1.8f : 1.0f, rad);

        if (!meta->label.empty()) {
            bool center = (meta->id.rfind("Btn", 0) == 0 || meta->id.rfind("SkinRow_", 0) == 0 ||
                           meta->id == "HomeQuickPlay" || meta->id == "HomeOpenMaps");
            auto* fmt = meta->interactive ? d2d.FmtBody() : d2d.FmtTitle();
            D2D1_COLOR_F tcol = meta->interactive ? D2D1::ColorF(0.95f, 0.97f, 1.0f, 1.0f) : D2D1::ColorF(0.92f, 0.72f, 0.28f, 1.0f);
            float padX = center ? 0.0f : Sx(14.0f);
            float padY = (!meta->interactive && !center) ? Sy(8.0f) : 0.0f;
            d2d.DrawTextUtf8(meta->label, x + padX, y + padY, w - padX * 2.0f, h - padY, fmt, tcol, center, center || meta->interactive);
        }
        return true;
    });

    if (menu.active_tab == MenuTab::Home) {
        const char* weps[4] = {"AK-47", "M4A1-S", "AWP", "Desert Eagle"};
        std::string mapName = menu.maps.empty() ? "practice_arena" : menu.maps[menu.selected_map_idx].name;
        // Centered CS2 Player Card at agent's feet
        d2d.DrawTextUtf8("CS2 Sandbox", Sx(524), Sy(520), Sx(184), Sy(24), d2d.FmtTab(), D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.98f), true, true);
        d2d.StrokeCircle(Sx(616), Sy(568), Sx(16), D2D1::ColorF(0.45f, 0.72f, 0.98f, 0.95f), 2.0f);
        d2d.DrawTextUtf8("*", Sx(604), Sy(556), Sx(24), Sy(24), d2d.FmtTab(), D2D1::ColorF(0.96f, 0.78f, 0.30f, 0.98f), true, true);
        d2d.FillRect(Sx(544), Sy(596), Sx(144), Sy(5), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), 2.0f);
        d2d.FillRect(Sx(544), Sy(596), Sx(96), Sy(5), D2D1::ColorF(0.35f, 0.72f, 0.98f, 0.92f), 2.0f);
        d2d.DrawTextUtf8("Active: " + mapName + "  |  " + weps[std::clamp(menu.selected_weapon_idx, 0, 3)],
                         Sx(28), Sy(574), Sx(340), Sy(26), d2d.FmtMono(), D2D1::ColorF(0.88f, 0.93f, 0.98f, 0.92f));
    } else if (menu.active_tab == MenuTab::Loadout) {
        const char* desc[4] = {
            "AK-47 (weapon_rif_ak47)\nBase Damage: 36  |  Armor Ratio: 1.55 (77.5%)\nPenetration Power: 2.00  |  Cycle: 0.100s (600 RPM)",
            "M4A1-S (weapon_rif_m4a1_silencer)\nBase Damage: 38  |  Armor Ratio: 1.40 (70.0%)\nPenetration Power: 2.00  |  Suppressed Low-Spread",
            "AWP (weapon_snip_awp)\nBase Damage: 115 |  Armor Ratio: 1.95 (97.5%)\nPenetration Power: 2.50  |  Cycle: 1.455s",
            "Desert Eagle (weapon_pist_deagle)\nBase Damage: 53  |  Armor Ratio: 1.864 (93.2%)\nPenetration Power: 2.00  |  4.0x Headshot"
        };
        const int sidx = std::clamp(menu.selected_weapon_idx, 0, 3);
        const auto& sk = GetEconSkinPresets()[std::clamp(econ.skinIdx[sidx], 0, 4)];
        auto vis = EvaluateWeaponEconVisual(econ, sidx);
        std::string fullDesc = std::string(desc[sidx]) + "\n\nActive Paint Kit : " + sk.name +
                               "\nWear Condition   : " + vis.wearLabel +
                               "\nPattern Seed     : " + std::to_string(econ.seed[sidx]) +
                               "\nStatTrak Kills   : " + std::to_string(econ.statTrakKills[sidx]);
        d2d.DrawTextUtf8(fullDesc, Sx(606), Sy(196), Sx(560), Sy(380), d2d.FmtMono(), D2D1::ColorF(0.86f, 0.91f, 0.96f, 1.0f));
    } else if (menu.active_tab == MenuTab::Play) {
        std::string vpkText;
        if (menu.maps.empty()) {
            vpkText = "No CS2 maps/*.vpk found on C..H drives.";
        } else {
            const auto& m = menu.maps[menu.selected_map_idx];
            const auto& v = menu.active_vpk;
            char buf[2048];
            std::snprintf(buf, sizeof(buf),
                          "Selected Map : %s.vpk (%zu maps)\n"
                          "VPK Header   : %s (v%u | %u files)\n"
                          "NavMesh      : %.1f KB  |  World: %u B\n"
                          "Physics      : %.2f MB  |  Entities: %.1f KB",
                          m.name.c_str(), menu.maps.size(),
                          v.valid ? "VALID 0x55AA1234" : "INVALID", v.version, v.total_files,
                          v.nav_bytes / 1024.0, v.world_bytes,
                          v.physics_bytes / (1024.0 * 1024.0), v.entities_bytes / 1024.0);
            vpkText = buf;
        }
        d2d.DrawTextUtf8(vpkText, Sx(508), Sy(390), Sx(650), Sy(170), d2d.FmtMono(), D2D1::ColorF(0.85f, 0.91f, 0.96f, 1.0f));
    } else if (menu.active_tab == MenuTab::Settings) {
        const char* sec = (menu.settings_tab == SettingsSubTab::Video) ? "Video & Display"
                        : ((menu.settings_tab == SettingsSubTab::Game) ? "Game & HUD" : "Keyboard / Mouse");
        d2d.DrawTextUtf8(sec, Sx(160), Sy(120), Sx(400), Sy(28), d2d.FmtTab(), D2D1::ColorF(0.62f, 0.68f, 0.76f, 0.88f));
    } else if (menu.active_tab == MenuTab::PanoramaDom) {
        std::string domText = "Root: CSGOMainMenu (Virtual 1280x720 -> " + std::to_string(winW) + "x" + std::to_string(winH) + ")\n";
        domText += "Hovered Panel: " + menu.hovered_panel_id + "\n\nVisible DOM Children:\n";
        for (std::int32_t ci = 0; ci < menu.root->m_nChildCount; ++ci) {
            const auto* ch = menu.root->m_pChildren[ci];
            if (!ch || !ch->m_bVisibilityFlags) continue;
            domText += std::string(" - ") + (ch->m_pszID ? ch->m_pszID : "?") + "\n";
        }
        d2d.DrawTextUtf8(domText, Sx(54), Sy(120), Sx(1120), Sy(500), d2d.FmtMono(), D2D1::ColorF(0.85f, 0.91f, 0.96f, 1.0f));
    }

    d2d.DrawTextUtf8("CS2 Sandbox // Panorama Engine  |  " + menu.last_event_log,
                     Sx(20), Sy(692), Sx(1180), Sy(24), d2d.FmtMono(), D2D1::ColorF(0.64f, 0.72f, 0.80f, 0.72f), false, true);
    rt->EndDraw();
}

// ============================================================================
// Win32 Application State
// ============================================================================
struct AppState {
    ScreenMode screen = ScreenMode::MainMenu;
    bool mouseCaptured = false;
    bool running = true;
    int width = 1280;
    int height = 720;
    float deltaYaw = 0.0f;
    float deltaPitch = 0.0f;
    bool firePressed = false;
    bool fireHeld = false;
    bool reloadPressed = false;
    bool inspectPressed = false;
    int switchSlot = -1;
    bool quickSwitchPressed = false;
    int buyPrimary = -1;
    int buyUtility = -1;
    std::string buyWeaponId;
    bool resetPressed = false;
    bool noclipToggled = false;
    bool resized = false;
    bool wireframeDirty = false;
    bool buyMenuOpen = false;
    bool consoleOpen = false;
    bool scopeToggled = false;
    bool cycleSkinPressed = false;
    bool cycleWearPressed = false;
    WeaponEconLoadout econ;
    PanoramaBuyMenu buyMenu;
    std::string consoleInput;
    std::vector<std::string> consoleLog{"CS2 CCvarEngine initialized (type sv_gravity / weapon_accuracy_nospread / cl_fov)"};
    PanoramaMenuState menu;
};

static AppState g_app;

static void HandleMenuClick(float winX, float winY) {
    const float vx = winX * (kVirtualW / static_cast<float>(g_app.width));
    const float vy = winY * (kVirtualH / static_cast<float>(g_app.height));
    cs2::panorama::UIRect_t vp{0, 0, kVirtualW, kVirtualH};
    auto* hit = cs2::panorama::LayoutBoxClipper::HitTest(g_app.menu.root, vx, vy, vp);
    if (!hit || !hit->m_pszID) return;

    std::string id = hit->m_pszID;
    g_app.menu.event_queue.EnqueueEvent(
        std::make_unique<cs2::panorama::CConcreteUIEvent>(cs2::panorama::CUIEventID_t{1}, cs2::panorama::PanelHandle_t{0}, hit, true));
    g_app.menu.event_queue.ProcessEventQueue([&](cs2::panorama::PanelHandle_t) -> cs2::panorama::CUIPanel* { return hit; });
    g_app.menu.last_event_log = "Click -> #" + id;

    if (id == "BtnLaunchTop" || id == "HomeQuickPlay" || id == "BtnLaunchPlay") {
        g_app.menu.request_launch_sandbox = true;
    } else if (id == "NavIconQuit") {
        g_app.menu.request_quit = true;
    } else if (id == "TabHome" || id == "NavIconHome") {
        g_app.menu.active_tab = MenuTab::Home;
    } else if (id == "TabLoadout") {
        g_app.menu.active_tab = MenuTab::Loadout;
    } else if (id.rfind("WepRow_", 0) == 0) {
        g_app.menu.selected_weapon_idx = std::atoi(id.c_str() + 7);
    } else if (id.rfind("SkinRow_", 0) == 0) {
        int skIdx = std::atoi(id.c_str() + 8);
        g_app.econ.skinIdx[std::clamp(g_app.menu.selected_weapon_idx, 0, 3)] = skIdx;
        g_app.menu.last_event_log = "Equipped Skin #" + std::to_string(skIdx);
    } else if (id == "TabPlay" || id == "HomeOpenMaps") {
        g_app.menu.active_tab = MenuTab::Play;
    } else if (id == "TabSettings" || id == "NavIconSettings") {
        g_app.menu.active_tab = MenuTab::Settings;
    } else if (id == "TabDom") {
        g_app.menu.active_tab = MenuTab::PanoramaDom;
    } else if (id == "BtnScrollUp") {
        g_app.menu.map_scroll_offset = std::max(0, g_app.menu.map_scroll_offset - 5);
    } else if (id == "BtnScrollDown") {
        int maxOff = std::max(0, static_cast<int>(g_app.menu.maps.size()) - 10);
        g_app.menu.map_scroll_offset = std::min(maxOff, g_app.menu.map_scroll_offset + 5);
    } else if (id.rfind("MapRow_", 0) == 0) {
        int idx = g_app.menu.map_scroll_offset + std::atoi(id.c_str() + 7);
        if (idx >= 0 && idx < static_cast<int>(g_app.menu.maps.size())) {
            g_app.menu.selected_map_idx = idx;
            g_app.menu.active_vpk = InspectVpkFile(g_app.menu.maps[idx].full_path);
            g_app.menu.last_event_log = "Loaded VPK -> " + g_app.menu.maps[idx].name + ".vpk";
            g_app.menu.request_reload_preview = true;
        }
    } else if (id == "SetSubVideo") {
        g_app.menu.settings_tab = SettingsSubTab::Video;
    } else if (id == "SetSubGame") {
        g_app.menu.settings_tab = SettingsSubTab::Game;
    } else if (id == "SetSubMouse") {
        g_app.menu.settings_tab = SettingsSubTab::KeyboardMouse;
    } else if (id == "BtnDiscardSettings") {
        g_app.menu.pending_settings = g_app.menu.settings;
        g_app.menu.last_event_log = "Pending settings discarded";
    } else if (id == "SetRow_DisplayMode") {
        g_app.menu.pending_settings.displayMode = (g_app.menu.pending_settings.displayMode + 1) % 2;
    } else if (id == "SetRow_Resolution") {
        g_app.menu.pending_settings.resIndex = (g_app.menu.pending_settings.resIndex + 1) % 3;
    } else if (id == "SetRow_FOV") {
        const float trackLeft = 160.0f + 900.0f - 290.0f;
        const float trackW = 180.0f;
        if (vx >= trackLeft && vx <= trackLeft + trackW) {
            g_app.menu.pending_settings.fov = std::round(65.0f + std::clamp((vx - trackLeft) / trackW, 0.0f, 1.0f) * 45.0f);
        } else {
            const float fovs[3] = {75.0f, 90.0f, 105.0f};
            int cur = (g_app.menu.pending_settings.fov < 80.0f) ? 1 : (g_app.menu.pending_settings.fov < 95.0f ? 2 : 0);
            g_app.menu.pending_settings.fov = fovs[cur];
        }
    } else if (id == "SetRow_Wireframe") {
        g_app.menu.pending_settings.wireframe = !g_app.menu.pending_settings.wireframe;
    } else if (id == "SetRow_DebugHud") {
        g_app.menu.pending_settings.debugHud = !g_app.menu.pending_settings.debugHud;
    } else if (id == "SetRow_CrosshairGap") {
        const float trackLeft = 160.0f + 900.0f - 290.0f;
        const float trackW = 180.0f;
        if (vx >= trackLeft && vx <= trackLeft + trackW) {
            g_app.menu.pending_settings.crosshairGap = 1.0f + std::clamp((vx - trackLeft) / trackW, 0.0f, 1.0f) * 11.0f;
        } else {
            g_app.menu.pending_settings.crosshairGap += 1.5f;
            if (g_app.menu.pending_settings.crosshairGap > 12.0f) g_app.menu.pending_settings.crosshairGap = 1.0f;
        }
    } else if (id == "SetRow_NoSpread") {
        g_app.menu.pending_settings.noSpread = !g_app.menu.pending_settings.noSpread;
    } else if (id == "SetRow_Sensitivity") {
        const float trackLeft = 160.0f + 900.0f - 290.0f;
        const float trackW = 180.0f;
        if (vx >= trackLeft && vx <= trackLeft + trackW) {
            g_app.menu.pending_settings.sensitivity = 0.5f + std::clamp((vx - trackLeft) / trackW, 0.0f, 1.0f) * 4.5f;
        } else {
            g_app.menu.pending_settings.sensitivity += 0.5f;
            if (g_app.menu.pending_settings.sensitivity > 4.0f) g_app.menu.pending_settings.sensitivity = 1.0f;
        }
    } else if (id == "BtnResetSettings") {
        g_app.menu.pending_settings = SandboxSettings{};
    } else if (id == "BtnApplySettings") {
        g_app.menu.settings = g_app.menu.pending_settings;
        cs2::engine2::CCvarEngine::Get().SetClientConVar("cl_fov", std::to_string(static_cast<int>(g_app.menu.settings.fov)), true);
        cs2::engine2::CCvarEngine::Get().SetClientConVar("cl_crosshairgap", std::to_string(g_app.menu.settings.crosshairGap), true);
        cs2::engine2::CCvarEngine::Get().SetClientConVar("weapon_accuracy_nospread", g_app.menu.settings.noSpread ? "1" : "0", true);
        g_app.wireframeDirty = true;
        g_app.menu.request_apply_display = true;
        g_app.menu.last_event_log = "Settings Applied!";
    }
    SyncMenuVisibility(g_app.menu);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_DESTROY:
        g_app.running = false;
        PostQuitMessage(0);
        return 0;
    case WM_SIZE:
        g_app.width = std::max(1, static_cast<int>(LOWORD(lParam)));
        g_app.height = std::max(1, static_cast<int>(HIWORD(lParam)));
        g_app.resized = true;
        return 0;
    case WM_MOUSEMOVE:
        if (g_app.screen == ScreenMode::MainMenu && g_app.menu.root) {
            const float vx = static_cast<float>(LOWORD(lParam)) * (kVirtualW / static_cast<float>(g_app.width));
            const float vy = static_cast<float>(HIWORD(lParam)) * (kVirtualH / static_cast<float>(g_app.height));
            cs2::panorama::UIRect_t vp{0, 0, kVirtualW, kVirtualH};
            auto* hit = cs2::panorama::LayoutBoxClipper::HitTest(g_app.menu.root, vx, vy, vp);
            g_app.menu.hovered_panel_id = (hit && hit->m_pszID) ? hit->m_pszID : "none";
        } else if (g_app.screen == ScreenMode::InGameSandbox && g_app.buyMenuOpen) {
            const float vx = static_cast<float>(LOWORD(lParam)) * (kVirtualW / static_cast<float>(g_app.width));
            const float vy = static_cast<float>(HIWORD(lParam)) * (kVirtualH / static_cast<float>(g_app.height));
            auto hitId = g_app.buyMenu.HitTest(vx, vy);
            if (!hitId.empty()) g_app.buyMenu.hovered_id = hitId;
        }
        return 0;
    case WM_RBUTTONDOWN:
        if (g_app.screen == ScreenMode::InGameSandbox && g_app.mouseCaptured && !g_app.buyMenuOpen) {
            g_app.scopeToggled = true;
        }
        return 0;
    case WM_LBUTTONDOWN:
        if (g_app.screen == ScreenMode::MainMenu) {
            HandleMenuClick(static_cast<float>(LOWORD(lParam)), static_cast<float>(HIWORD(lParam)));
        } else if (g_app.buyMenuOpen) {
            const float vx = static_cast<float>(LOWORD(lParam)) * (kVirtualW / static_cast<float>(g_app.width));
            const float vy = static_cast<float>(HIWORD(lParam)) * (kVirtualH / static_cast<float>(g_app.height));
            auto hitId = g_app.buyMenu.HitTest(vx, vy);
            if (const auto* item = g_app.buyMenu.FindItem(hitId)) {
                if (g_app.buyMenu.cash >= item->price) {
                    g_app.buyMenu.cash -= item->price;
                    if (item->col == 2 || item->col == 3) {
                        g_app.buyWeaponId = item->id;
                        g_app.buyPrimary = (item->id == "Buy_M4A1S") ? 1 : (item->id == "Buy_AWP" ? 2 : 0);
                        g_app.switchSlot = 0;
                    } else if (item->col == 1) {
                        g_app.buyWeaponId = item->id;
                        g_app.switchSlot = 1;
                    }
                    if (item->id == "Buy_Smoke")   { g_app.buyUtility = 0; g_app.switchSlot = 3; }
                    if (item->id == "Buy_Flash")   { g_app.buyUtility = 1; g_app.switchSlot = 3; }
                    if (item->id == "Buy_HE")      { g_app.buyUtility = 2; g_app.switchSlot = 3; }
                    if (item->id == "Buy_Molotov") { g_app.buyUtility = 3; g_app.switchSlot = 3; }
                    if (item->id == "Buy_Decoy")   { g_app.buyUtility = 4; g_app.switchSlot = 3; }
                    if (item->id == "Buy_Kevlar") g_app.buyMenu.armor = 100;
                    if (item->id == "Buy_Helmet") { g_app.buyMenu.armor = 100; g_app.buyMenu.hasHelmet = true; }
                    g_app.buyMenuOpen = false;
                    g_app.mouseCaptured = true;
                    ShowCursor(FALSE);
                    RECT rc; GetClientRect(hwnd, &rc);
                    POINT tl{rc.left, rc.top}, br{rc.right, rc.bottom};
                    ClientToScreen(hwnd, &tl); ClientToScreen(hwnd, &br);
                    RECT clip{tl.x, tl.y, br.x, br.y};
                    ClipCursor(&clip);
                }
            }
        } else if (!g_app.mouseCaptured) {
            g_app.mouseCaptured = true;
            ShowCursor(FALSE);
            RECT rc; GetClientRect(hwnd, &rc);
            POINT tl{rc.left, rc.top}, br{rc.right, rc.bottom};
            ClientToScreen(hwnd, &tl); ClientToScreen(hwnd, &br);
            RECT clip{tl.x, tl.y, br.x, br.y};
            ClipCursor(&clip);
        } else {
            g_app.firePressed = true;
            g_app.fireHeld = true;
        }
        return 0;
    case WM_LBUTTONUP:
        g_app.fireHeld = false;
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            if (g_app.screen == ScreenMode::InGameSandbox) {
                if (g_app.buyMenuOpen) {
                    g_app.buyMenuOpen = false;
                    g_app.mouseCaptured = true;
                    ShowCursor(FALSE);
                    RECT rc; GetClientRect(hwnd, &rc);
                    POINT tl{rc.left, rc.top}, br{rc.right, rc.bottom};
                    ClientToScreen(hwnd, &tl); ClientToScreen(hwnd, &br);
                    RECT clip{tl.x, tl.y, br.x, br.y};
                    ClipCursor(&clip);
                } else if (g_app.mouseCaptured) {
                    g_app.mouseCaptured = false;
                    g_app.fireHeld = false;
                    ShowCursor(TRUE);
                    ClipCursor(nullptr);
                } else {
                    g_app.screen = ScreenMode::MainMenu;
                }
            }
        } else if (wParam == 'M' && g_app.screen == ScreenMode::InGameSandbox) {
            g_app.mouseCaptured = false;
            g_app.fireHeld = false;
            ShowCursor(TRUE);
            ClipCursor(nullptr);
            g_app.screen = ScreenMode::MainMenu;
        } else if (wParam == 'R') {
            if (g_app.screen == ScreenMode::InGameSandbox && g_app.mouseCaptured) g_app.reloadPressed = true;
        } else if (wParam == 'F') {
            if (g_app.screen == ScreenMode::InGameSandbox && g_app.mouseCaptured) g_app.inspectPressed = true;
            else g_app.resetPressed = true;
        } else if (wParam == '1') {
            g_app.switchSlot = 0;
        } else if (wParam == '2') {
            g_app.switchSlot = 1;
        } else if (wParam == '3') {
            g_app.switchSlot = 2;
        } else if (wParam == '4') {
            g_app.switchSlot = 3;
        } else if (wParam == VK_F1) {
            g_app.noclipToggled = true;
        } else if (wParam == VK_F2) {
            g_app.menu.settings.debugHud = !g_app.menu.settings.debugHud;
        } else if (wParam == VK_F3) {
            g_app.menu.settings.wireframe = !g_app.menu.settings.wireframe;
            g_app.wireframeDirty = true;
        } else if (wParam == VK_F4) {
            g_app.menu.settings.engineTelemetry = !g_app.menu.settings.engineTelemetry;
        } else if (wParam == VK_F5 && g_app.screen == ScreenMode::InGameSandbox) {
            g_app.consoleOpen = !g_app.consoleOpen;
            g_app.mouseCaptured = !g_app.consoleOpen;
            ShowCursor(g_app.consoleOpen ? TRUE : FALSE);
            if (g_app.consoleOpen) ClipCursor(nullptr);
        } else if (wParam == 'T' && g_app.screen == ScreenMode::InGameSandbox && !g_app.consoleOpen) {
            g_app.cycleSkinPressed = true;
        } else if (wParam == 'Y' && g_app.screen == ScreenMode::InGameSandbox && !g_app.consoleOpen) {
            g_app.cycleWearPressed = true;
        } else if (wParam == 'B' && g_app.screen == ScreenMode::InGameSandbox && !g_app.consoleOpen) {
            g_app.buyMenuOpen = !g_app.buyMenuOpen;
            g_app.mouseCaptured = !g_app.buyMenuOpen;
            ShowCursor(g_app.buyMenuOpen ? TRUE : FALSE);
            if (g_app.buyMenuOpen) {
                ClipCursor(nullptr);
            } else {
                RECT rc; GetClientRect(hwnd, &rc);
                POINT tl{rc.left, rc.top}, br{rc.right, rc.bottom};
                ClientToScreen(hwnd, &tl); ClientToScreen(hwnd, &br);
                RECT clip{tl.x, tl.y, br.x, br.y};
                ClipCursor(&clip);
            }
        } else if (wParam == 'Q' && g_app.screen == ScreenMode::InGameSandbox && !g_app.consoleOpen && !g_app.buyMenuOpen) {
            g_app.quickSwitchPressed = true;
        } else if (g_app.consoleOpen) {
            if (wParam == VK_BACK && !g_app.consoleInput.empty()) {
                g_app.consoleInput.pop_back();
            } else if (wParam == VK_RETURN && !g_app.consoleInput.empty()) {
                std::string cmd = g_app.consoleInput;
                g_app.consoleInput.clear();
                auto sp = cmd.find(' ');
                if (sp != std::string::npos) {
                    std::string k = cmd.substr(0, sp), v = cmd.substr(sp + 1);
                    bool ok = cs2::engine2::CCvarEngine::Get().SetClientConVar(k, v, true);
                    g_app.consoleLog.push_back(ok ? (k + " = " + v) : ("Unknown/locked cvar: " + k));
                } else if (const auto* r = cs2::engine2::CCvarEngine::Get().FindConVar(cmd)) {
                    g_app.consoleLog.push_back(r->name + " = " + r->value);
                } else {
                    g_app.consoleLog.push_back("Unknown command: " + cmd);
                }
            }
        }
        return 0;
    case WM_KEYUP:
        return 0;
    case WM_CHAR:
        if (g_app.consoleOpen && wParam >= 32 && wParam < 127 && wParam != '`' && wParam != '~') {
            g_app.consoleInput.push_back(static_cast<char>(wParam));
        }
        return 0;
    case WM_INPUT: {
        if (g_app.screen != ScreenMode::InGameSandbox || !g_app.mouseCaptured) break;
        UINT sz = sizeof(RAWINPUT);
        RAWINPUT raw{};
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
            if (raw.header.dwType == RIM_TYPEMOUSE) {
                constexpr float m_yaw = 0.022f;
                const float sens = g_app.menu.settings.sensitivity;
                g_app.deltaYaw -= static_cast<float>(raw.data.mouse.lLastX) * m_yaw * sens;
                g_app.deltaPitch += static_cast<float>(raw.data.mouse.lLastY) * m_yaw * sens;
            }
        }
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int RunHeadlessTest() {
    auto world = BuildArena();
    PlayerState p;
    for (int i = 0; i < 64; ++i) {
        uint64_t btns = cs2::client::IN_FORWARD;
        if (i == 5) btns |= cs2::client::IN_JUMP;
        TriSpatialGrid emptyGrid; StepPlayerTick(p, btns, world, {}, emptyGrid);
    }
    PanoramaMenuState menu;
    BuildPanoramaMainMenu(menu);
    PanoramaBuyMenu buyMenuTest;
    buyMenuTest.Init();
    bool buyHitOk = (buyMenuTest.HitTest(640.0f, 200.0f) == "Buy_AK47");
    std::printf("[Panorama UI] BuyMenuHit(640,200)=%s (%d)\n", buyMenuTest.HitTest(640.0f, 200.0f).c_str(), buyHitOk ? 1 : 0);
    cs2::panorama::UIRect_t vp{0, 0, kVirtualW, kVirtualH};
    auto* btn = cs2::panorama::LayoutBoxClipper::HitTest(menu.root, 1100.0f, 25.0f, vp);
    Vector3 eye{0.0f, 0.0f, 64.0f};
    QAngle ang{0.0f, 0.0f, 0.0f};
    auto pAhead = ProjectPointDebug({100.0f, 0.0f, 64.0f}, eye, ang, 16.0f / 9.0f, 90.0f);
    auto pRight = ProjectPointDebug({100.0f, -50.0f, 64.0f}, eye, ang, 16.0f / 9.0f, 90.0f);
    auto pUp    = ProjectPointDebug({100.0f, 0.0f, 90.0f}, eye, ang, 16.0f / 9.0f, 90.0f);
    auto pBack  = ProjectPointDebug({-100.0f, 0.0f, 64.0f}, eye, ang, 16.0f / 9.0f, 90.0f);
    size_t navTris = 0;
    Vector3 ctSpawn{};
    for (const auto& m : menu.maps) {
        if (m.name == "ar_pool_day") {
            auto lg = LoadMapWorldGeometry(m.full_path, m.name);
            navTris = lg.triangles.size();
            ctSpawn = lg.spawn_pos;
            break;
        }
    }
    // Phase 4 headless verification: WeaponAccuracy + LagCompensation + Penetration + Damage
    auto vdata = MakeWeaponAccuracyVData(0);
    cs2::client::PlayerPawnAccuracyContext actx{};
    cs2::client::WeaponAccuracyState astate{};
    cs2::client::AccuracyConVars acvars{};
    float spread = 0.0f;
    float inacc = cs2::client::CWeaponAccuracyPipeline::GetInaccuracy(astate, vdata, actx, &spread, nullptr, acvars);
    Vector3 fwd{1.0f, 0.0f, 0.0f}, right{0.0f, -1.0f, 0.0f}, up{0.0f, 0.0f, 1.0f};
    Vector3 ray = cs2::client::CWeaponAccuracyPipeline::CalculateSpreadConeRay(inacc, spread, 0.25f, 0.5f, fwd, right, up);
    auto& lag = cs2::server::CLagCompensationManager::Get();
    lag.ClearHistory();
    lag.RecordDataIntoTrack(1, cs2::server::EntityHandle{1}, 0.50f, 32, 0.25f, {300.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, {-16,-16,0}, {16,16,72}, nullptr, 0);
    bool lagOk = lag.StartLagCompensationSubTick(0, 32, 0.25f, 0.0f);
    lag.FinishLagCompensation();
    cs2::server::CCSPlayerPawnDamageEvaluator dmgEval;
    dmgEval.m_iHealth = 100; dmgEval.m_ArmorValue = 100; dmgEval.m_ItemServices.m_bHasHelmet = true;
    cs2::server::CTakeDamageInfo dinfo{};
    dinfo.m_flArmorPenetration = 1.55f;
    dinfo.m_nHitGroup = cs2::server::HitGroup_t::HITGROUP_HEAD;
    auto dmgRes = dmgEval.ApplyArmorDamageCalculation(dinfo, 36.0f, 0.98f, 300.0f);
    cs2::server::WeaponBallistics_t penWep{"AK-47", 36.0f, 0.98f, 2.0f, 1.55f, 8192.0f, 4};
    cs2::server::PenetrationStep_t penStep{};
    float penDmg = 36.0f;
    int remPen = 4;
    bool penOk = cs2::server::CBulletPenetration::EvaluateSurfacePenetrationDetailed(
        penWep, cs2::server::CBulletPenetration::GetSurfaceWood(), cs2::server::CBulletPenetration::GetSurfaceWood(),
        12.0f, 200.0f, penDmg, remPen, penStep);
    auto ikTest = cs2::animationsystem::CTwoBoneIKSolver::Solve({0,0,0}, {10,0,0}, {5,0,-8}, 7.0f, 7.0f);
    WeaponEconLoadout econTest{};
    econTest.skinIdx[0] = 2; econTest.wear[0] = 0.12f; econTest.seed[0] = 661;
    auto econVis = EvaluateWeaponEconVisual(econTest, 0);
    auto& cvarEng = cs2::engine2::CCvarEngine::Get();
    cvarEng.RegisterConVar("sv_gravity", "800", cs2::engine2::FCVAR_REPLICATED, "World gravity");
    cvarEng.RegisterConVar("sv_airaccelerate", "12", cs2::engine2::FCVAR_REPLICATED, "Air acceleration");
    cvarEng.RegisterConVar("weapon_accuracy_nospread", "0", cs2::engine2::FCVAR_CHEAT, "Disable weapon spread");
    cvarEng.RegisterConVar("cl_fov", "90", cs2::engine2::FCVAR_CLIENTDLL, "Camera FOV");
    cvarEng.RegisterConVar("cl_crosshairgap", "4.0", cs2::engine2::FCVAR_CLIENTDLL, "Crosshair gap");
    bool cvarOk = (cvarEng.FindConVar("sv_gravity") != nullptr);
    std::printf("[Headless Test] 64 ticks pos=(%.2f, %.2f, %.2f) | Panorama HitTest(1100,25)=%s | Maps=%zu | ar_pool_day tris=%zu spawn=(%.0f,%.0f,%.0f)\n",
                p.origin.x, p.origin.y, p.origin.z, (btn && btn->m_pszID) ? btn->m_pszID : "null",
                menu.maps.size(), navTris, ctSpawn.x, ctSpawn.y, ctSpawn.z);
    std::printf("[Phase 4 Reversed] RayLen=%.3f | LagComp=%d | AK47 HeadshotDmg=%d (remHP=%d) | Pen=%d(dmg=%.1f) | IK=%d | CVar=%d | Econ=%s\n",
                ray.Length(), lagOk ? 1 : 0, dmgRes.nHealthLost, dmgRes.nRemainingHealth,
                penOk ? 1 : 0, penDmg, ikTest.reachedTarget ? 1 : 0, cvarOk ? 1 : 0, econVis.wearLabel.c_str());
    std::printf("[Diag ViewProj] Ahead ndc=(%.3f,%.3f,%.3f) w=%.1f | Right ndcX=%.3f | Up ndcY=%.3f | Back w=%.1f\n",
                pAhead.ndcX, pAhead.ndcY, pAhead.ndcZ, pAhead.cw, pRight.ndcX, pUp.ndcY, pBack.cw);
    bool projOk = pAhead.inFrustum && std::abs(pAhead.ndcX) < 0.01f && pRight.ndcX > 0.1f && pUp.ndcY > 0.1f && pBack.cw < 0.0f;
    // Verify real CS2 .vmdl_c + .vtex_c loading
    bool modelsOk = true;
    if (!menu.maps.empty()) {
        fs::path pakCandidate = fs::path(menu.maps[0].full_path).parent_path().parent_path() / "pak01_dir.vpk";
        if (fs::exists(pakCandidate)) {
            for (const char* mp : {"weapons/models/ak47/weapon_rif_ak47.vmdl_c",
                                   "weapons/models/m4a1_silencer/weapon_rif_m4a1_silencer.vmdl_c",
                                   "agents/models/shared/arms/glove_fullfinger/glove_fullfinger.vmdl_c",
                                   "agents/models/tm_professional/tm_professional_varf.vmdl_c",
                                   "agents/models/ctm_sas/ctm_sas.vmdl_c"}) {
                auto raw = ExtractVpkEntry(pakCandidate.string(), mp);
                auto blocks = cs2::resourcesystem::vmdl_detail::ParseResourceBlocks(raw);
                std::vector<cs2::resourcesystem::vmdl_detail::CtrlBufferDesc> dvbs, dibs;
                for (const auto& b : blocks) {
                    if (b.tag == "CTRL") cs2::resourcesystem::vmdl_detail::ParseCtrlBuffers(b.data, dvbs, dibs);
                }
                auto mesh = cs2::resourcesystem::LoadVmdlMesh(raw, mp);
                if (std::string(mp).find("ctm_sas") != std::string::npos) {
                    std::printf("  [SAS Anim] draw_calls=%zu bones=%zu mats=%zu\n",
                                mesh.draw_calls.size(), mesh.bones.size(), mesh.material_paths.size());
                    if (mesh.bones.size() < 64) modelsOk = false;
                }
                int nzUv = 0, badIdx = 0;
                float minx=1e9f, maxx=-1e9f, minz=1e9f, maxz=-1e9f;
                for (const auto& v : mesh.vertices) {
                    if (std::abs(v.u) > 1e-4f || std::abs(v.v) > 1e-4f) ++nzUv;
                    if (v.px < minx) minx = v.px; if (v.px > maxx) maxx = v.px;
                    if (v.pz < minz) minz = v.pz; if (v.pz > maxz) maxz = v.pz;
                }
                for (uint32_t idx : mesh.indices) {
                    if (idx >= mesh.vertices.size()) ++badIdx;
                }
                std::printf("[Model Check] %s: valid=%d sub=%u verts=%zu idxs=%zu nz_uv=%d badIdx=%d dx=%.2f z=(%.1f..%.1f)\n",
                            mp, mesh.valid?1:0, mesh.submesh_count, mesh.vertices.size(), mesh.indices.size(), nzUv, badIdx, maxx - minx, minz, maxz);
                if (!mesh.valid || nzUv == 0 || badIdx > 0 || (maxx - minx) < 1.0f) modelsOk = false;
            }
        }
    }
    float vpMat[16]{}, vmMat[16]{}, vmMvp[16]{};
    BuildViewProjMatrix(eye, ang, 16.0f / 9.0f, 90.0f, vpMat);
    BuildViewmodelMatrix(eye, ang, 0.0f, 0.0f, vmMat);
    MulMat4(vpMat, vmMat, vmMvp);
    float vmx = vmMvp[0]*5.0f + vmMvp[3], vmy = vmMvp[4]*5.0f + vmMvp[7], vmz = vmMvp[8]*5.0f + vmMvp[11], vmw = vmMvp[12]*5.0f + vmMvp[15];
    std::printf("[Diag Viewmodel] (5,0,0) ndc=(%.3f,%.3f,%.3f) w=%.2f\n",
                vmw > 0.001f ? vmx/vmw : 0.0f, vmw > 0.001f ? vmy/vmw : 0.0f, vmw > 0.001f ? vmz/vmw : 0.0f, vmw);

    // Phase 5 Engine-First Subsystem Checks
    cs2::rendersystemdx11::CRenderDeviceMgrDX11 testRenderMgr;
    bool dx11MgrOk = testRenderMgr.Init({1280, 720, false, 0});
    testRenderMgr.Shutdown();

    game::vfx_dx11::CVfxDx11Compiler testVfx;
    std::uint32_t bcSize = 0;
    bool vfxOk = testVfx.CompileShader({cs2::vfx_dx11::ShaderStage::Pixel, 0, "cs2_lit_pbr.vfx", "TPSMain"}, bcSize) && testVfx.GetShaderModelVersion() == 50;

    cs2::scenesystem::CShadowAtlas testAtlas(2048, 2048, 2048, 64);
    testAtlas.BeginFrame();
    cs2::scenesystem::ShadowAtlasRect_t testTile{};
    bool testReused = false;
    bool shadowAtlasOk = testAtlas.AllocateTile(cs2::scenesystem::ShadowTileKey_t{0x554E0001ULL, 0, 0}, 1024, 1024, testTile, testReused) &&
                         (testTile.m_nWidth == 1024 && testTile.m_nHeight == 1024);

    cs2::worldrenderer::CWorldRendererMgr testWorldMgr;
    bool wrOk = testWorldMgr.Init();
    auto* testWorld = testWorldMgr.LoadWorld("ar_pool_day");
    cs2::worldrenderer::WorldDrawBatch visBatches[4]{};
    if (testWorld) {
        reinterpret_cast<cs2::worldrenderer::WorldInstance*>(testWorld)->AddClusterNode({{{-512,-512,-64},{512,512,256}}, {0,0,0,120}, true});
        wrOk = wrOk && (testWorldMgr.CollectVisibleBatches(testWorld, {0,0,64}, 4096.0f, visBatches, 4) == 1);
    }
    testWorldMgr.Shutdown();

    cs2::meshsystem::CMeshSystem testMeshSys;
    bool meshSysOk = testMeshSys.Init() && (testMeshSys.FindOrCreateMesh("weapons/models/ak47/weapon_rif_ak47.vmdl_c") != nullptr);
    testMeshSys.Shutdown();

    cs2::particles::CParticleCollection testPartCol(64);
    std::uint32_t pidx = testPartCol.AllocateParticles(1);
    bool partOk = (pidx == 0);
    if (partOk) {
        testPartCol.SetPosition(0, {0, 0, 10});
        testPartCol.SetVelocity(0, {10, 0, 0});
        testPartCol.SetLifeDuration(0, 1.0f);
        cs2::particles::COpMovementBasic opMove;
        opMove.Operate(&testPartCol, 0.1f);
        partOk = (testPartCol.GetPosition(0).x > 0.5f);
    }

    auto& testSoundMgr = cs2::soundsystem::CSoundManager::Get();
    testSoundMgr.Initialize();
    float sndGain = SoundBank::DispatchCS2SoundEvent("Weapon.Fire", {0, 0, 0}, {100, 0, 0});
    bool soundOk = (sndGain > 0.0f && sndGain <= 1.0f);

    std::printf("[Engine-First Subsystems] DX11Mgr=%d VFX=%d ShadowAtlas=%d WorldRenderer=%d MeshSys=%d Particles=%d SoundSys=%d\n",
                dx11MgrOk?1:0, vfxOk?1:0, shadowAtlasOk?1:0, wrOk?1:0, meshSysOk?1:0, partOk?1:0, soundOk?1:0);

    bool engineOk = dx11MgrOk && vfxOk && shadowAtlasOk && wrOk && meshSysOk && partOk && soundOk;

    // Verify first-person arms+sleeves loading, CViewModelArmSolver, and Quaternion48/Float16 decoders
    bool fpArmsOk = false;
    if (!menu.maps.empty()) {
        fs::path pakCand = fs::path(menu.maps[0].full_path).parent_path().parent_path() / "pak01_dir.vpk";
        if (fs::exists(pakCand)) {
            auto sasRaw = ExtractVpkEntry(pakCand.string(), "agents/models/ctm_sas/ctm_sas.vmdl_c");
            auto fpMesh = cs2::resourcesystem::LoadVmdlMesh(sasRaw, "ctm_sas_fp", true);
            cs2::client::CViewModelArmSolver solver;
            std::vector<std::string> bNames;
            std::vector<int> bParents;
            std::vector<cs2::shared::CTransform> bLocal;
            for (const auto& b : fpMesh.bones) {
                bNames.push_back(b.name);
                bParents.push_back(b.parent);
                bLocal.emplace_back(b.rot[0], b.rot[1], b.rot[2], b.rot[3], b.pos[0], b.pos[1], b.pos[2], 1.0f);
            }
            solver.InitSkeleton(bNames, bParents, bLocal, true);
            std::vector<cs2::shared::matrix3x4_t> skin;
            cs2::client::CViewModelArmSolver::HandTarget lh{{9.2f, 1.4f, -2.0f}, 0.0f, 0.0f, 0.0f, 1.0f, 0.4f};
            cs2::client::CViewModelArmSolver::HandTarget rh{{-4.6f, -0.7f, -3.8f}, 0.0f, 0.0f, 0.0f, 1.0f, 0.45f};
            solver.SolveHandsAndArms(lh, rh, {-8.0f, 9.0f, -10.0f}, {-8.0f, -9.0f, -10.0f}, {-2.0f, 15.0f, -18.0f}, {-2.0f, -15.0f, -18.0f}, skin);
            fpArmsOk = fpMesh.valid && !fpMesh.vertices.empty() && solver.IsValid() && skin.size() == fpMesh.bones.size();
            std::printf("[FirstPerson Arms] ctm_sas_fp valid=%d sub=%zu verts=%zu bones=%zu solver=%d lenL=(%.1f,%.1f)\n",
                        fpMesh.valid ? 1 : 0, fpMesh.draw_calls.size(), fpMesh.vertices.size(), fpMesh.bones.size(),
                        solver.IsValid() ? 1 : 0, solver.GetLeftArm().lenUpper, solver.GetLeftArm().lenLower);
        }
    }
    const std::uint16_t idQ48[3]{16384u, 16384u, 16384u};
    auto decQ = cs2::animationsystem::DecodeQuaternion48(idQ48);
    float decF16 = cs2::animationsystem::DecodeFloat16(0x3C00u); // 1.0f
    bool animCodecOk = (std::abs(decQ.w - 1.0f) < 1e-3f) && (std::abs(decF16 - 1.0f) < 1e-4f);

    return (projOk && modelsOk && lagOk && dmgRes.nHealthLost > 90 && engineOk && fpArmsOk && animCodecOk && btn && btn->m_pszID && std::string(btn->m_pszID) == "BtnLaunchTop") ? 0 : 1;
}

} // namespace cs2::sandbox

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--headless-test") == 0) {
        return cs2::sandbox::RunHeadlessTest();
    }

    using namespace cs2::sandbox;
    BuildPanoramaMainMenu(g_app.menu);
    g_app.buyMenu.Init();

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"CS2SandboxWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName,
        L"Counter-Strike 2 // Panorama Main Menu & Subtick Sandbox",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720, nullptr, nullptr, hInst, nullptr);

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;
    rid.hwndTarget = hwnd;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 1;
    scd.BufferDesc.Width = 1280;
    scd.BufferDesc.Height = 720;
    scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    scd.Flags = DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                             D3D11_SDK_VERSION, &scd, &sc, &dev, nullptr, &ctx))) {
        MessageBoxW(hwnd, L"Failed to initialize DirectX 11 device.", L"CS2 Sandbox", MB_ICONERROR);
        return 1;
    }

    auto createTargets = [&](int w, int h, ID3D11RenderTargetView*& rtv, ID3D11DepthStencilView*& dsv) {
        ID3D11Texture2D* backBuf = nullptr;
        sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf));
        dev->CreateRenderTargetView(backBuf, nullptr, &rtv);
        backBuf->Release();

        D3D11_TEXTURE2D_DESC dsd{};
        dsd.Width = static_cast<UINT>(w);
        dsd.Height = static_cast<UINT>(h);
        dsd.MipLevels = 1; dsd.ArraySize = 1;
        dsd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsd.SampleDesc.Count = 1;
        dsd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D* depthTex = nullptr;
        dev->CreateTexture2D(&dsd, nullptr, &depthTex);
        dev->CreateDepthStencilView(depthTex, nullptr, &dsv);
        depthTex->Release();
    };

    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    createTargets(1280, 720, rtv, dsv);
    PanoramaD2D d2d;
    d2d.Init();
    d2d.BindSwapChain(sc);
    TexturedQuadPass quadPass;
    quadPass.Init(dev);
    ID3D11ShaderResourceView* mapPreviewSRV = nullptr;

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    ID3D11RasterizerState* rsState = nullptr;
    dev->CreateRasterizerState(&rsDesc, &rsState);
    rsDesc.FillMode = D3D11_FILL_WIREFRAME;
    ID3D11RasterizerState* rsWire = nullptr;
    dev->CreateRasterizerState(&rsDesc, &rsWire);
    ctx->RSSetState(rsState);

    D3D11_DEPTH_STENCIL_DESC dsStateDesc{};
    dsStateDesc.DepthEnable = TRUE;
    dsStateDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsStateDesc.DepthFunc = D3D11_COMPARISON_LESS;
    ID3D11DepthStencilState* dsState = nullptr;
    dev->CreateDepthStencilState(&dsStateDesc, &dsState);
    D3D11_DEPTH_STENCIL_DESC dsOffDesc{};
    dsOffDesc.DepthEnable = FALSE;
    dsOffDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    ID3D11DepthStencilState* dsOff = nullptr;
    dev->CreateDepthStencilState(&dsOffDesc, &dsOff);
    ctx->OMSetDepthStencilState(dsState, 0);

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    cs2::rendersystemdx11::CRenderDeviceMgrDX11 renderMgr;
    renderMgr.Init({static_cast<std::uint32_t>(kVirtualW), static_cast<std::uint32_t>(kVirtualH), false, 0});
    game::vfx_dx11::CVfxDx11Compiler vfxCompiler;
    std::uint32_t vfxBcBytes = 0;
    vfxCompiler.CompileShader({cs2::vfx_dx11::ShaderStage::Vertex, 0, "cs2_unlit.vfx", "VSMain"}, vfxBcBytes);
    D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsBlob, nullptr);
    vfxCompiler.CompileShader({cs2::vfx_dx11::ShaderStage::Pixel, 0, "cs2_unlit.vfx", "PSMain"}, vfxBcBytes);
    D3DCompile(kShaderSrc, std::strlen(kShaderSrc), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, nullptr);

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

    D3D11_INPUT_ELEMENT_DESC ied[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout* layout = nullptr;
    dev->CreateInputLayout(ied, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &layout);
    vsBlob->Release(); psBlob->Release();

    // Textured World + Weapon Viewmodel Pipeline
    ID3DBlob* tvsBlob = nullptr;
    ID3DBlob* tpsBlob = nullptr;
    ID3DBlob* terrBlob = nullptr;
    HRESULT tvsHr = D3DCompile(kTexShaderSrc, std::strlen(kTexShaderSrc), nullptr, nullptr, nullptr, "TVSMain", "vs_5_0", 0, 0, &tvsBlob, &terrBlob);
    std::string shaderErr;
    if (FAILED(tvsHr) && terrBlob) {
        shaderErr += "TVS: " + std::string(static_cast<const char*>(terrBlob->GetBufferPointer()), terrBlob->GetBufferSize()) + "\n";
        terrBlob->Release(); terrBlob = nullptr;
    }
    HRESULT tpsHr = D3DCompile(kTexShaderSrc, std::strlen(kTexShaderSrc), nullptr, nullptr, nullptr, "TPSMain", "ps_5_0", 0, 0, &tpsBlob, &terrBlob);
    if (FAILED(tpsHr) && terrBlob) {
        shaderErr += "TPS: " + std::string(static_cast<const char*>(terrBlob->GetBufferPointer()), terrBlob->GetBufferSize()) + "\n";
        terrBlob->Release(); terrBlob = nullptr;
    }
    ID3D11VertexShader* tvs = nullptr;
    ID3D11PixelShader* tps = nullptr;
    dev->CreateVertexShader(tvsBlob->GetBufferPointer(), tvsBlob->GetBufferSize(), nullptr, &tvs);
    dev->CreatePixelShader(tpsBlob->GetBufferPointer(), tpsBlob->GetBufferSize(), nullptr, &tps);
    D3D11_INPUT_ELEMENT_DESC tied[] = {
        {"POSITION",     0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",       0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD",     0, DXGI_FORMAT_R32G32_FLOAT,       0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",        0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"BLENDINDICES", 0, DXGI_FORMAT_R32G32B32A32_UINT,  0, 48, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"BLENDWEIGHT",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 64, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11InputLayout* tlayout = nullptr;
    dev->CreateInputLayout(tied, 6, tvsBlob->GetBufferPointer(), tvsBlob->GetBufferSize(), &tlayout);
    tvsBlob->Release(); tpsBlob->Release();

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_ANISOTROPIC;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sampDesc.MaxAnisotropy = 8;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* wrapSamp = nullptr;
    dev->CreateSamplerState(&sampDesc, &wrapSamp);

    // 2048x2048 Directional Sun Shadow Map + Comparison Sampler
    ID3DBlob* shVsBlob = nullptr;
    D3DCompile(kTexShaderSrc, std::strlen(kTexShaderSrc), nullptr, nullptr, nullptr, "ShadowVSMain", "vs_5_0", 0, 0, &shVsBlob, nullptr);
    ID3D11VertexShader* shadowVs = nullptr;
    if (shVsBlob) { dev->CreateVertexShader(shVsBlob->GetBufferPointer(), shVsBlob->GetBufferSize(), nullptr, &shadowVs); shVsBlob->Release(); }

    D3D11_TEXTURE2D_DESC shTexDesc{};
    shTexDesc.Width = 2048; shTexDesc.Height = 2048;
    shTexDesc.MipLevels = 1; shTexDesc.ArraySize = 1;
    shTexDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    shTexDesc.SampleDesc.Count = 1;
    shTexDesc.Usage = D3D11_USAGE_DEFAULT;
    shTexDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* shadowTex = nullptr;
    ID3D11DepthStencilView* shadowDsv = nullptr;
    ID3D11ShaderResourceView* shadowSrv = nullptr;
    if (SUCCEEDED(dev->CreateTexture2D(&shTexDesc, nullptr, &shadowTex)) && shadowTex) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format = DXGI_FORMAT_D32_FLOAT; dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(shadowTex, &dsvd, &shadowDsv);
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_R32_FLOAT; srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(shadowTex, &srvd, &shadowSrv);
        shadowTex->Release();
    }
    D3D11_SAMPLER_DESC shSampDesc{};
    shSampDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    shSampDesc.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
    shSampDesc.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
    shSampDesc.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
    shSampDesc.BorderColor[0] = shSampDesc.BorderColor[1] = shSampDesc.BorderColor[2] = shSampDesc.BorderColor[3] = 1.0f;
    shSampDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    ID3D11SamplerState* shadowSamp = nullptr;
    dev->CreateSamplerState(&shSampDesc, &shadowSamp);

    D3D11_BUFFER_DESC tcbd{};
    tcbd.Usage = D3D11_USAGE_DEFAULT;
    tcbd.ByteWidth = sizeof(TexConstantBufferData);
    tcbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* tcb = nullptr;
    dev->CreateBuffer(&tcbd, nullptr, &tcb);

    D3D11_BUFFER_DESC boneCbd{};
    boneCbd.Usage = D3D11_USAGE_DEFAULT;
    boneCbd.ByteWidth = sizeof(BonePaletteCB);
    boneCbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* boneCb = nullptr;
    dev->CreateBuffer(&boneCbd, nullptr, &boneCb);
    BonePaletteCB identityBones{};
    for (int bi = 0; bi < 128; ++bi) BuildIdentityMat4(identityBones.bones[bi]);
    ctx->UpdateSubresource(boneCb, 0, nullptr, &identityBones, 0, 0);
    ID3D11Buffer* vsCbs[2] = {tcb, boneCb};

    // Procedural CS2 Sky Dome Pipeline
    ID3DBlob* skyVsBlob = nullptr;
    ID3DBlob* skyPsBlob = nullptr;
    D3DCompile(kSkyShaderSrc, std::strlen(kSkyShaderSrc), nullptr, nullptr, nullptr, "SkyVSMain", "vs_5_0", 0, 0, &skyVsBlob, nullptr);
    D3DCompile(kSkyShaderSrc, std::strlen(kSkyShaderSrc), nullptr, nullptr, nullptr, "SkyPSMain", "ps_5_0", 0, 0, &skyPsBlob, nullptr);
    ID3D11VertexShader* skyVs = nullptr;
    ID3D11PixelShader* skyPs = nullptr;
    if (skyVsBlob) { dev->CreateVertexShader(skyVsBlob->GetBufferPointer(), skyVsBlob->GetBufferSize(), nullptr, &skyVs); skyVsBlob->Release(); }
    if (skyPsBlob) { dev->CreatePixelShader(skyPsBlob->GetBufferPointer(), skyPsBlob->GetBufferSize(), nullptr, &skyPs); skyPsBlob->Release(); }
    D3D11_BUFFER_DESC skyCbd{};
    skyCbd.Usage = D3D11_USAGE_DEFAULT;
    skyCbd.ByteWidth = sizeof(SkyConstantBufferData);
    skyCbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* skyCb = nullptr;
    dev->CreateBuffer(&skyCbd, nullptr, &skyCb);

    auto drawSkyDome = [&](const QAngle& camAng, float aspect, float fovDeg) {
        if (!skyVs || !skyPs || !skyCb) return;
        Vector3 sf, sr, su;
        CViewRender::AngleVectors(camAng, &sf, &sr, &su);
        float tanHalf = std::tan(fovDeg * kDeg2Rad * 0.5f);
        SkyConstantBufferData scb{};
        scb.camFwd[0] = sf.x; scb.camFwd[1] = sf.y; scb.camFwd[2] = sf.z;
        scb.camRight[0] = sr.x; scb.camRight[1] = sr.y; scb.camRight[2] = sr.z;
        scb.camUp[0] = su.x; scb.camUp[1] = su.y; scb.camUp[2] = su.z;
        scb.lightDir[0] = 0.45f; scb.lightDir[1] = 0.55f; scb.lightDir[2] = 0.75f;
        scb.skyParams[0] = aspect * tanHalf;
        scb.skyParams[1] = tanHalf;
        ctx->UpdateSubresource(skyCb, 0, nullptr, &scb, 0, 0);
        ctx->OMSetDepthStencilState(dsOff, 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(skyVs, nullptr, 0);
        ctx->PSSetShader(skyPs, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &skyCb);
        ctx->PSSetConstantBuffers(0, 1, &skyCb);
        ctx->Draw(3, 0);
        ctx->OMSetDepthStencilState(dsState, 0);
    };

    ID3D11ShaderResourceView* fallbackFloorSRV = CreateFallbackCheckerSrv(dev, 72, 82, 96, 56, 64, 76);
    ID3D11ShaderResourceView* fallbackWallSRV  = CreateFallbackCheckerSrv(dev, 122, 106, 86, 98, 84, 68);
    ID3D11ShaderResourceView* worldFloorSRV = nullptr;
    ID3D11ShaderResourceView* worldWallSRV  = nullptr;

    std::string pakDirPath;
    if (!g_app.menu.maps.empty()) {
        fs::path csgoDir = fs::path(g_app.menu.maps[0].full_path).parent_path().parent_path();
        fs::path pakCandidate = csgoDir / "pak01_dir.vpk";
        if (fs::exists(pakCandidate)) pakDirPath = pakCandidate.string();
    }
    WeaponViewmodel vmWeapons[10];
    vmWeapons[0] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/ak47/weapon_rif_ak47.vmdl_c", "AK-47", 110, 82, 54);
    vmWeapons[1] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/m4a1_silencer/weapon_rif_m4a1_silencer.vmdl_c", "M4A1-S", 66, 72, 82);
    vmWeapons[2] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/awp/weapon_snip_awp.vmdl_c", "AWP", 52, 88, 62);
    vmWeapons[3] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/deagle/weapon_pist_deagle.vmdl_c", "Desert Eagle", 145, 150, 160);
    vmWeapons[4] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/knife/knife_default_ct/weapon_knife_default_ct.vmdl_c", "CT Knife", 160, 165, 175);
    vmWeapons[5] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/grenade/smokegrenade/weapon_smokegrenade.vmdl_c", "Smoke Grenade", 120, 128, 134);
    vmWeapons[6] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/grenade/flashbang/weapon_flashbang.vmdl_c", "Flashbang", 140, 145, 135);
    vmWeapons[7] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/grenade/hegrenade/weapon_hegrenade.vmdl_c", "HE Grenade", 95, 110, 85);
    vmWeapons[8] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/grenade/incendiary/weapon_incendiarygrenade.vmdl_c", "Incendiary", 165, 95, 55);
    vmWeapons[9] = LoadWeaponViewmodel(dev, pakDirPath, "weapons/models/grenade/decoy/weapon_decoy.vmdl_c", "Decoy Grenade", 110, 118, 126);

    std::unordered_map<std::string, WeaponViewmodel> extraVmCache;
    auto getBuyVmdlPath = [](const std::string& id) -> const char* {
        if (id == "Buy_M4A4")      return "weapons/models/m4a4/weapon_rif_m4a4.vmdl_c";
        if (id == "Buy_AUG")       return "weapons/models/aug/weapon_rif_aug.vmdl_c";
        if (id == "Buy_USPS")      return "weapons/models/usp_silencer/weapon_pist_usp_silencer.vmdl_c";
        if (id == "Buy_P250")      return "weapons/models/p250/weapon_pist_p250.vmdl_c";
        if (id == "Buy_FiveSeven") return "weapons/models/fiveseven/weapon_pist_fiveseven.vmdl_c";
        if (id == "Buy_Dualies")   return "weapons/models/elite/weapon_pist_elite.vmdl_c";
        if (id == "Buy_MP9")       return "weapons/models/mp9/weapon_smg_mp9.vmdl_c";
        if (id == "Buy_MP7")       return "weapons/models/mp7/weapon_smg_mp7.vmdl_c";
        if (id == "Buy_UMP45")     return "weapons/models/ump45/weapon_smg_ump45.vmdl_c";
        if (id == "Buy_MP5SD")     return "weapons/models/mp5sd/weapon_smg_mp5sd.vmdl_c";
        if (id == "Buy_XM1014")    return "weapons/models/xm1014/weapon_shot_xm1014.vmdl_c";
        return nullptr;
    };
    struct ActiveUtility {
        int type{0}; // 0=Smoke, 1=Flash, 2=HE, 3=Incendiary, 4=Decoy
        Vector3 pos{};
        Vector3 vel{};
        float fuseTimer{1.35f};
        float activeTimer{0.0f};
        float tickTimer{0.0f};
        bool detonated{false};
    };
    std::vector<ActiveUtility> activeUtils;
    WeaponViewmodel vmArms = LoadWeaponViewmodel(dev, pakDirPath, "agents/models/ctm_sas/ctm_sas.vmdl_c", "SAS FirstPerson", 72, 66, 62, true);
    if (!vmArms.valid) {
        vmArms = LoadWeaponViewmodel(dev, pakDirPath, "agents/models/shared/arms/glove_fullfinger/glove_fullfinger.vmdl_c", "Gloves", 72, 66, 62);
    }
    cs2::client::CViewModelArmSolver vmArmSolver;
    if (vmArms.valid && !vmArms.bones.empty()) {
        std::vector<std::string> bNames;
        std::vector<int> bParents;
        std::vector<cs2::shared::CTransform> bLocal;
        bNames.reserve(vmArms.bones.size());
        bParents.reserve(vmArms.bones.size());
        bLocal.reserve(vmArms.bones.size());
        for (const auto& b : vmArms.bones) {
            bNames.push_back(b.name);
            bParents.push_back(b.parent);
            bLocal.emplace_back(b.rot[0], b.rot[1], b.rot[2], b.rot[3], b.pos[0], b.pos[1], b.pos[2], 1.0f);
        }
        vmArmSolver.InitSkeleton(bNames, bParents, bLocal, true);
    }
    WeaponViewmodel botModel = LoadWeaponViewmodel(dev, pakDirPath, "agents/models/ctm_sas/ctm_sas.vmdl_c", "SAS Operator", 160, 72, 62);
    cs2::meshsystem::CMeshSystem meshSys;
    meshSys.Init();
    for (const char* mp : {"weapons/models/ak47/weapon_rif_ak47.vmdl_c",
                           "weapons/models/m4a1_silencer/weapon_rif_m4a1_silencer.vmdl_c",
                           "weapons/models/awp/weapon_snip_awp.vmdl_c",
                           "weapons/models/deagle/weapon_pist_deagle.vmdl_c",
                           "agents/models/shared/arms/glove_fullfinger/glove_fullfinger.vmdl_c",
                           "agents/models/ctm_sas/ctm_sas.vmdl_c"}) {
        meshSys.FindOrCreateMesh(mp);
    }
    cs2::scenesystem::CShadowAtlas shadowAtlas(2048, 2048, 2048, 64);
    cs2::worldrenderer::CWorldRendererMgr worldRendererMgr;
    worldRendererMgr.Init();
    cs2::worldrenderer::IWorldInstance* activeWorldInst = nullptr;
    SoundBank soundBank;
    soundBank.Init();
    {
        auto& cv = cs2::engine2::CCvarEngine::Get();
        cv.RegisterConVar("sv_gravity", "800", cs2::engine2::FCVAR_REPLICATED, "World gravity");
        cv.RegisterConVar("sv_airaccelerate", "12", cs2::engine2::FCVAR_REPLICATED, "Air acceleration");
        cv.RegisterConVar("weapon_accuracy_nospread", "0", cs2::engine2::FCVAR_CHEAT, "Disable weapon spread");
        cv.RegisterConVar("cl_fov", "90", cs2::engine2::FCVAR_CLIENTDLL, "Camera FOV");
        cv.RegisterConVar("cl_crosshairgap", "4.0", cs2::engine2::FCVAR_CLIENTDLL, "Crosshair gap");
    }
    cs2::sandbox_fx::ParticleSystem fxSys;
    fxSys.Init(dev);

    // Register & listen to Engine2 GameEvents (weapon_fire, player_hurt, player_death)
    struct SandboxEventListener final : cs2::engine2::IGameEventListener {
        std::deque<std::string> recent;
        void OnEventFired(const cs2::engine2::EventInstance& ev) override {
            std::string s = "ev#" + std::to_string(ev.eventId);
            for (const auto& kv : ev.values) s += " " + kv.first + "=" + kv.second;
            recent.push_front(std::move(s));
            if (recent.size() > 4) recent.pop_back();
        }
    } eventListener;
    auto& evtDisp = cs2::engine2::CGameEventDispatcher::Get();
    evtDisp.RegisterEventDescriptor(1, "weapon_fire", {{"weapon", 4}, {"ammo", 2}});
    evtDisp.RegisterEventDescriptor(2, "player_hurt", {{"dmg", 2}, {"hitgroup", 4}, {"hp", 2}});
    evtDisp.RegisterEventDescriptor(3, "player_death", {{"weapon", 4}});
    evtDisp.AddListener("weapon_fire", &eventListener);
    evtDisp.AddListener("player_hurt", &eventListener);
    evtDisp.AddListener("player_death", &eventListener);

    std::string worldFloorTexName = "FALLBACK_CHECKER";
    std::string worldWallTexName  = "FALLBACK_CHECKER";
    auto writeDebugLog = [&](const std::string& line) {
        std::ofstream lf("sandbox_debug.log", std::ios::app);
        if (lf) lf << line << "\n";
    };
    { std::ofstream lf("sandbox_debug.log", std::ios::trunc); }
    if (!shaderErr.empty()) writeDebugLog("ShaderErr: " + shaderErr);
    char sbuf[256];
    std::snprintf(sbuf, sizeof(sbuf), "D3D11: tvs=%p tps=%p tlayout=%p samp=%p tcb=%p",
                  static_cast<void*>(tvs), static_cast<void*>(tps), static_cast<void*>(tlayout),
                  static_cast<void*>(wrapSamp), static_cast<void*>(tcb));
    writeDebugLog(sbuf);
    writeDebugLog("PakDir: " + (pakDirPath.empty() ? std::string("EMPTY") : pakDirPath));
    auto logVm = [&](const char* tag, const WeaponViewmodel& m) {
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "%s %s valid=%d verts=%zu nz_uv=%zu idxs=%u srv=%p vb_hr=0x%08lX ib_hr=0x%08lX bbox=(%.1f,%.1f,%.1f)-(%.1f,%.1f,%.1f) tex=%s",
            tag, m.name.c_str(), m.valid ? 1 : 0, m.vert_count, m.nz_uv_count, m.index_count,
            static_cast<void*>(m.srv), static_cast<unsigned long>(m.vb_hr), static_cast<unsigned long>(m.ib_hr),
            m.bbox_min.x, m.bbox_min.y, m.bbox_min.z, m.bbox_max.x, m.bbox_max.y, m.bbox_max.z,
            m.tex_debug.c_str());
        writeDebugLog(buf);
    };
    for (int i = 0; i < 4; ++i) {
        char tag[16]; std::snprintf(tag, sizeof(tag), "VM[%d]", i);
        logVm(tag, vmWeapons[i]);
    }
    logVm("Arms", vmArms);
    logVm("BotModel", botModel);
    bool loggedFirstInGameFrame = false;

    auto world = BuildArena();
    LoadedMapGeometry activeMap;
    TriSpatialGrid mapGrid;
    ID3D11Buffer* arenaFloorVB = nullptr;
    ID3D11Buffer* arenaWallVB  = nullptr;
    UINT activeFloorVertCount = 0;
    UINT activeWallVertCount  = 0;
    WorldVisualScene worldVisuals;
    std::vector<BotTarget> bots;
    auto spawnBotsForMap = [&](const LoadedMapGeometry& lg) {
        bots.clear();
        cs2::server::CLagCompensationManager::Get().ClearHistory();
        for (int i = 0; i < 3; ++i) {
            BotTarget b;
            b.pawnIndex = static_cast<uint32_t>(i + 1);
            b.strafePhase = static_cast<float>(i) * 2.1f;
            if (i < static_cast<int>(lg.t_spawns.size()) && std::abs(lg.t_spawns[i].z - lg.spawn_pos.z) < 512.0f) {
                b.baseOrigin = lg.t_spawns[i];
                b.baseOrigin.z += 4.0f;
            } else if (lg.loaded_from_vpk) {
                b.baseOrigin = lg.spawn_pos + Vector3{260.0f + i * 90.0f, (i - 1) * 110.0f, 0.0f};
            } else {
                b.baseOrigin = {480.0f + i * 60.0f, (i - 1) * 130.0f, 0.0f};
            }
            b.origin = b.baseOrigin;
            static constexpr int kBotParents[8] = {-1, 0, 1, 2, 2, 2, 0, 0};
            b.animGraph.AttachSkeleton(&b.skeleton, kBotParents, 8);
            bots.push_back(b);
        }
    };

    auto rebuildMapVB = [&](const std::string& vpkPath, const std::string& mapName) {
        activeMap = LoadMapWorldGeometry(vpkPath, mapName);
        if (worldFloorSRV) { worldFloorSRV->Release(); worldFloorSRV = nullptr; }
        if (worldWallSRV)  { worldWallSRV->Release(); worldWallSRV = nullptr; }
        if (arenaFloorVB)  { arenaFloorVB->Release(); arenaFloorVB = nullptr; }
        if (arenaWallVB)   { arenaWallVB->Release(); arenaWallVB = nullptr; }
        worldVisuals.Release();

        worldFloorTexName = "FALLBACK_CHECKER";
        worldWallTexName  = "FALLBACK_CHECKER";
        std::vector<TexturedVertex> floorVerts, wallVerts;
        if (activeMap.loaded_from_vpk) {
            mapGrid.Build(activeMap.triangles);
            AppendTexMapTriangles(floorVerts, wallVerts, activeMap.triangles);
            worldFloorSRV = LoadMapWallFloorTexture(dev, vpkPath, pakDirPath, true, &worldFloorTexName);
            worldWallSRV  = LoadMapWallFloorTexture(dev, vpkPath, pakDirPath, false, &worldWallTexName);
            worldVisuals = LoadWorldnodeVisualBatches(dev, vpkPath, pakDirPath, worldWallSRV ? worldWallSRV : fallbackWallSRV);
            activeWorldInst = worldRendererMgr.LoadWorld(mapName.c_str());
            if (activeWorldInst) {
                auto* wInst = reinterpret_cast<cs2::worldrenderer::WorldInstance*>(activeWorldInst);
                for (std::uint32_t bi = 0; bi < static_cast<std::uint32_t>(worldVisuals.batches.size()); ++bi) {
                    wInst->AddClusterNode({
                        {{activeMap.spawn_pos.x - 4096.0f, activeMap.spawn_pos.y - 4096.0f, -1024.0f},
                         {activeMap.spawn_pos.x + 4096.0f, activeMap.spawn_pos.y + 4096.0f, 2048.0f}},
                        {bi, 0, 0, worldVisuals.batches[bi].index_count},
                        true
                    });
                }
            }
        } else {
            for (const auto& box : world) AppendTexBox(wallVerts, box);
        }
        writeDebugLog("Map=" + mapName + " tris=" + std::to_string(activeMap.triangles.size()) +
                      " visualBatches=" + std::to_string(worldVisuals.batches.size()) +
                      " visualTris=" + std::to_string(worldVisuals.total_tris) +
                      " hulls=" + std::to_string(activeMap.hulls.size()) +
                      " ct_spawns=" + std::to_string(activeMap.ct_spawns.size()) +
                      " t_spawns=" + std::to_string(activeMap.t_spawns.size()) +
                      " floorTex=" + worldFloorTexName + " wallTex=" + worldWallTexName);
        auto makeVB = [&](const std::vector<TexturedVertex>& v, ID3D11Buffer*& outBuf, UINT& outCnt) {
            outCnt = static_cast<UINT>(v.size());
            if (v.empty()) return;
            D3D11_BUFFER_DESC nbd{};
            nbd.Usage = D3D11_USAGE_DEFAULT;
            nbd.ByteWidth = static_cast<UINT>(v.size() * sizeof(TexturedVertex));
            nbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            D3D11_SUBRESOURCE_DATA nsd{v.data(), 0, 0};
            dev->CreateBuffer(&nbd, &nsd, &outBuf);
        };
        makeVB(floorVerts, arenaFloorVB, activeFloorVertCount);
        makeVB(wallVerts, arenaWallVB, activeWallVertCount);
        spawnBotsForMap(activeMap);
    };
    if (!g_app.menu.maps.empty()) {
        const auto& sel = g_app.menu.maps[g_app.menu.selected_map_idx];
        rebuildMapVB(sel.full_path, sel.name);
    } else {
        std::vector<TexturedVertex> wallVerts;
        for (const auto& box : world) AppendTexBox(wallVerts, box);
        activeWallVertCount = static_cast<UINT>(wallVerts.size());
        D3D11_BUFFER_DESC nbd{static_cast<UINT>(wallVerts.size() * sizeof(TexturedVertex)), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA nsd{wallVerts.data(), 0, 0};
        dev->CreateBuffer(&nbd, &nsd, &arenaWallVB);
        spawnBotsForMap(activeMap);
    }

    D3D11_BUFFER_DESC dynDesc{};
    dynDesc.Usage = D3D11_USAGE_DYNAMIC;
    dynDesc.ByteWidth = 65536 * sizeof(Vertex);
    dynDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    dynDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* dynVB = nullptr;
    dev->CreateBuffer(&dynDesc, nullptr, &dynVB);

    D3D11_BUFFER_DESC cbd{};
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.ByteWidth = sizeof(ConstantBufferData);
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* cb = nullptr;
    dev->CreateBuffer(&cbd, nullptr, &cb);

    PlayerState player;
    if (activeMap.loaded_from_vpk) player.origin = activeMap.spawn_pos;
    auto prevTime = std::chrono::high_resolution_clock::now();
    double accumulator = 0.0;
    double menuOrbitTime = 0.0;

    while (g_app.running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (g_app.menu.request_quit) { g_app.running = false; break; }

        if (g_app.menu.request_apply_display) {
            g_app.menu.request_apply_display = false;
            const int resW[3] = {1280, 1600, 1920};
            const int resH[3] = {720, 900, 1080};
            if (g_app.menu.settings.displayMode == 1) {
                SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                SetWindowPos(hwnd, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED);
            } else {
                SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
                int idx = std::clamp(g_app.menu.settings.resIndex, 0, 2);
                SetWindowPos(hwnd, HWND_TOP, 40, 40, resW[idx], resH[idx], SWP_FRAMECHANGED);
            }
        }

        if (g_app.menu.request_launch_sandbox) {
            g_app.menu.request_launch_sandbox = false;
            if (!g_app.menu.maps.empty()) {
                const auto& sel = g_app.menu.maps[g_app.menu.selected_map_idx];
                if (activeMap.map_name != sel.name) {
                    rebuildMapVB(sel.full_path, sel.name);
                }
                player = PlayerState{};
                const int menuWep = std::clamp(g_app.menu.selected_weapon_idx, 0, 3);
                if (menuWep <= 2) {
                    player.primaryWeapon = menuWep;
                    player.primaryBuyId = (menuWep == 1) ? "Buy_M4A1S" : (menuWep == 2 ? "Buy_AWP" : "Buy_AK47");
                    player.activeSlot = 0;
                    player.lastSlot = 1;
                } else {
                    player.secondaryBuyId = "Buy_Deagle";
                    player.activeSlot = 1;
                    player.lastSlot = 0;
                }
                if (activeMap.loaded_from_vpk) player.origin = activeMap.spawn_pos;
                spawnBotsForMap(activeMap);
                fxSys.Clear();
            }
            g_app.screen = ScreenMode::InGameSandbox;
            g_app.mouseCaptured = true;
            ShowCursor(FALSE);
            RECT rc; GetClientRect(hwnd, &rc);
            POINT tl{rc.left, rc.top}, br{rc.right, rc.bottom};
            ClientToScreen(hwnd, &tl); ClientToScreen(hwnd, &br);
            RECT clip{tl.x, tl.y, br.x, br.y};
            ClipCursor(&clip);
        }

        if (g_app.wireframeDirty) {
            g_app.wireframeDirty = false;
            ctx->RSSetState(g_app.menu.settings.wireframe ? rsWire : rsState);
        }

        if (g_app.menu.request_reload_preview && !g_app.menu.maps.empty()) {
            g_app.menu.request_reload_preview = false;
            if (mapPreviewSRV) { mapPreviewSRV->Release(); mapPreviewSRV = nullptr; }
            const auto& sel = g_app.menu.maps[g_app.menu.selected_map_idx];
            auto vtexRaw = ExtractVpkEntry(sel.full_path, "panorama/images/map_icons/screenshots/1080p/" + sel.name + "_png.vtex_c");
            if (!vtexRaw.empty()) {
                auto vt = cs2::resourcesystem::ParseVtexResource(vtexRaw);
                mapPreviewSRV = CreateSrvFromVtex(dev, vt);
            }
        }
        if (g_app.resized) {
            g_app.resized = false;
            d2d.ReleaseTarget();
            if (rtv) rtv->Release();
            if (dsv) dsv->Release();
            sc->ResizeBuffers(0, static_cast<UINT>(g_app.width), static_cast<UINT>(g_app.height), DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
            createTargets(g_app.width, g_app.height, rtv, dsv);
            d2d.BindSwapChain(sc);
        }

        auto now = std::chrono::high_resolution_clock::now();
        double frameDt = std::min(0.1, std::chrono::duration<double>(now - prevTime).count());
        prevTime = now;

        const float skyBg[4] = {0.42f, 0.58f, 0.78f, 1.0f};
        ctx->OMSetRenderTargets(1, &rtv, dsv);
        ctx->ClearRenderTargetView(rtv, skyBg);
        ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);

        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(g_app.width), static_cast<float>(g_app.height), 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);

        if (g_app.screen == ScreenMode::MainMenu) {
            menuOrbitTime += frameDt;
            float camAng = static_cast<float>(menuOrbitTime * 12.0);
            Vector3 bgCenter = activeMap.loaded_from_vpk ? activeMap.spawn_pos : Vector3{-120.0f, 0.0f, 32.0f}; Vector3 bgEye{bgCenter.x + std::cos(camAng * kDeg2Rad) * 140.0f, bgCenter.y + std::sin(camAng * kDeg2Rad) * 140.0f, bgCenter.z + 110.0f};
            QAngle bgAng{8.0f, camAng * 0.35f, 0.0f};
            float aspect = static_cast<float>(g_app.width) / static_cast<float>(g_app.height);
            drawSkyDome(bgAng, aspect, g_app.menu.settings.fov);
            TexConstantBufferData tcbData{};
            BuildViewProjMatrix(bgEye, bgAng, aspect, g_app.menu.settings.fov, tcbData.mvp);
            BuildIdentityMat4(tcbData.model);
            BuildSunLightViewProj(bgCenter, tcbData.lightViewProj);
            tcbData.lightDir[0] = 0.45f; tcbData.lightDir[1] = 0.55f; tcbData.lightDir[2] = 0.75f; tcbData.lightDir[3] = 0.0f;
            tcbData.camPos[0] = bgEye.x; tcbData.camPos[1] = bgEye.y; tcbData.camPos[2] = bgEye.z; tcbData.camPos[3] = 1.0f;
            tcbData.shaderParams[0] = 0.14f; tcbData.shaderParams[1] = 24.0f; tcbData.shaderParams[2] = 0.00045f; tcbData.shaderParams[3] = 0.0f;
            ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
            ctx->IASetInputLayout(tlayout); ctx->VSSetShader(tvs, nullptr, 0); ctx->PSSetShader(tps, nullptr, 0);
            ctx->UpdateSubresource(boneCb, 0, nullptr, &identityBones, 0, 0);
            ctx->VSSetConstantBuffers(0, 2, vsCbs); ctx->PSSetConstantBuffers(0, 1, &tcb);
            ctx->PSSetSamplers(0, 1, &wrapSamp);
            ctx->PSSetSamplers(1, 1, &shadowSamp);
            if (shadowSrv) ctx->PSSetShaderResources(1, 1, &shadowSrv);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            UINT tstride = sizeof(TexturedVertex), offset = 0;
            if (!worldVisuals.batches.empty()) {
                std::vector<cs2::worldrenderer::WorldDrawBatch> visBatches(worldVisuals.batches.size());
                std::uint32_t visCount = activeWorldInst
                    ? worldRendererMgr.CollectVisibleBatches(activeWorldInst,
                                                              {tcbData.camPos[0], tcbData.camPos[1], tcbData.camPos[2]}, 16384.0f,
                                                              visBatches.data(), static_cast<std::uint32_t>(visBatches.size()))
                    : 0;
                if (visCount > 0) {
                    for (std::uint32_t vi = 0; vi < visCount; ++vi) {
                        const auto& wb = worldVisuals.batches[visBatches[vi].node_index];
                        if (!wb.vb || !wb.ib || wb.index_count == 0) continue;
                        ID3D11ShaderResourceView* wsrv = wb.srv ? wb.srv : fallbackWallSRV;
                        ctx->PSSetShaderResources(0, 1, &wsrv);
                        ctx->IASetVertexBuffers(0, 1, &wb.vb, &tstride, &offset);
                        ctx->IASetIndexBuffer(wb.ib, DXGI_FORMAT_R32_UINT, 0);
                        ctx->DrawIndexed(wb.index_count, 0, 0);
                    }
                } else {
                    for (const auto& wb : worldVisuals.batches) {
                        if (!wb.vb || !wb.ib || wb.index_count == 0) continue;
                        ID3D11ShaderResourceView* wsrv = wb.srv ? wb.srv : fallbackWallSRV;
                        ctx->PSSetShaderResources(0, 1, &wsrv);
                        ctx->IASetVertexBuffers(0, 1, &wb.vb, &tstride, &offset);
                        ctx->IASetIndexBuffer(wb.ib, DXGI_FORMAT_R32_UINT, 0);
                        ctx->DrawIndexed(wb.index_count, 0, 0);
                    }
                }
            } else {
                if (arenaFloorVB && activeFloorVertCount > 0) {
                    ID3D11ShaderResourceView* fsrv = worldFloorSRV ? worldFloorSRV : fallbackFloorSRV;
                    ctx->PSSetShaderResources(0, 1, &fsrv);
                    ctx->IASetVertexBuffers(0, 1, &arenaFloorVB, &tstride, &offset);
                    ctx->Draw(activeFloorVertCount, 0);
                }
                if (arenaWallVB && activeWallVertCount > 0) {
                    ID3D11ShaderResourceView* wsrv = worldWallSRV ? worldWallSRV : fallbackWallSRV;
                    ctx->PSSetShaderResources(0, 1, &wsrv);
                    ctx->IASetVertexBuffers(0, 1, &arenaWallVB, &tstride, &offset);
                    ctx->Draw(activeWallVertCount, 0);
                }
            }

            auto buildBotBones = [&](float phase, float flinchTimer, bool walking, BonePaletteCB& outPal) {
                outPal = identityBones;
                const std::size_t nBones = std::min<std::size_t>(botModel.bones.size(), 128);
                if (nBones == 0) return;

                using cs2::animationsystem::Quaternion;
                using cs2::animationsystem::Vector3;
                std::vector<Quaternion> qAnimW(nBones);
                std::vector<Vector3> pBindW(nBones), pAnimW(nBones);

                const float walkAmp = walking ? 1.0f : 0.0f;
                const float gait = std::sin(phase * 2.6f) * walkAmp;
                const float breathe = std::sin(phase * 1.4f);
                const float flinchPitch = (flinchTimer > 0.0f) ? (-flinchTimer * 2.2f) : 0.0f;

                for (std::size_t i = 0; i < nBones; ++i) {
                    const auto& bn = botModel.bones[i];
                    pBindW[i] = Vector3{bn.pos[0], bn.pos[1], bn.pos[2]};
                }

                for (std::size_t i = 0; i < nBones; ++i) {
                    const auto& bn = botModel.bones[i];
                    const std::int32_t par = bn.parent;
                    const bool hasPar = (par >= 0 && static_cast<std::size_t>(par) < i);
                    Vector3 pLocal = hasPar ? (pBindW[i] - pBindW[par]) : pBindW[i];

                    Quaternion qDelta{0.0f, 0.0f, 0.0f, 1.0f};
                    Vector3 pAnimL = pLocal;

                    // CS2 character skeleton bone animations (bind-pose A-pose -> tactical combat stance + walk + flinch)
                    if (bn.name == "pelvis") {
                        pAnimL.z += std::abs(gait) * 1.35f;
                        qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, gait * 0.06f);
                    } else if (bn.name == "spine_1" || bn.name == "spine_2") {
                        qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, 0.04f + breathe * 0.025f + flinchPitch * 0.14f)
                               * Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, -0.10f);
                    } else if (bn.name == "head_0") {
                        qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, 0.10f + std::sin(phase * 0.8f) * 0.10f)
                               * Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, flinchPitch * 0.25f);
                    } else if (bn.name == "arm_upper_L") {
                        // Bring left upper arm down from A-pose and forward toward rifle forend
                        qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, -0.58f + breathe * 0.02f)
                               * Quaternion::FromAngleAxis({1.0f, 0.0f, 0.0f}, -0.55f);
                    } else if (bn.name == "arm_lower_L") {
                        // Bend left elbow across chest
                        qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, -0.85f);
                    } else if (bn.name == "arm_upper_R") {
                        // Bring right upper arm down and forward to rifle grip
                        qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, 0.48f - breathe * 0.02f)
                               * Quaternion::FromAngleAxis({1.0f, 0.0f, 0.0f}, 0.52f);
                    } else if (bn.name == "arm_lower_R") {
                        // Bend right elbow forward
                        qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, 0.95f);
                    } else if (bn.name == "leg_upper_L") {
                        qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, gait * 0.34f);
                    } else if (bn.name == "leg_upper_R") {
                        qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, -gait * 0.34f);
                    } else if (bn.name == "leg_lower_L") {
                        qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, std::max(0.0f, -gait) * 0.55f);
                    } else if (bn.name == "leg_lower_R") {
                        qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, std::max(0.0f, gait) * 0.55f);
                    }

                    if (hasPar) {
                        qAnimW[i] = (qAnimW[par] * qDelta).Normalized();
                        pAnimW[i] = pAnimW[par] + qAnimW[par].RotateVector(pAnimL);
                    } else {
                        qAnimW[i] = qDelta.Normalized();
                        pAnimW[i] = pAnimL;
                    }

                    const Quaternion& qSkin = qAnimW[i];
                    Vector3 pSkin = pAnimW[i] - qSkin.RotateVector(pBindW[i]);
                    Vector3 rx = qSkin.RotateVector({1.0f, 0.0f, 0.0f});
                    Vector3 ry = qSkin.RotateVector({0.0f, 1.0f, 0.0f});
                    Vector3 rz = qSkin.RotateVector({0.0f, 0.0f, 1.0f});
                    outPal.bones[i][0] = rx.x; outPal.bones[i][1] = ry.x; outPal.bones[i][2]  = rz.x; outPal.bones[i][3]  = pSkin.x;
                    outPal.bones[i][4] = rx.y; outPal.bones[i][5] = ry.y; outPal.bones[i][6]  = rz.y; outPal.bones[i][7]  = pSkin.y;
                    outPal.bones[i][8] = rx.z; outPal.bones[i][9] = ry.z; outPal.bones[i][10] = rz.z; outPal.bones[i][11] = pSkin.z;
                    outPal.bones[i][12] = 0.0f; outPal.bones[i][13] = 0.0f; outPal.bones[i][14] = 0.0f; outPal.bones[i][15] = 1.0f;
                }
            };

            if (botModel.valid && botModel.vb && botModel.ib) {
                static float s_menuAnimPhase = 0.0f;
                s_menuAnimPhase += 0.016f;
                BonePaletteCB menuBones{};
                buildBotBones(s_menuAnimPhase, 0.0f, false, menuBones);
                ctx->UpdateSubresource(boneCb, 0, nullptr, &menuBones, 0, 0);
                Vector3 mfwd, mright, mup;
                CViewRender::AngleVectors(bgAng, &mfwd, &mright, &mup);
                Vector3 agentPos = bgEye + mfwd * 88.0f - mup * 54.0f;
                float bm[16]{}, mvp[16]{};
                BuildViewProjMatrix(bgEye, bgAng, aspect, g_app.menu.settings.fov, mvp);
                BuildBotModelMatrix(agentPos, bgAng.yaw + 180.0f, bm);
                MulMat4(mvp, bm, tcbData.mvp);
                std::memcpy(tcbData.model, bm, sizeof(bm));
                tcbData.shaderParams[0] = 0.24f; tcbData.shaderParams[1] = 28.0f; tcbData.shaderParams[2] = 0.0f; tcbData.shaderParams[3] = 0.22f;
                ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
                ctx->IASetVertexBuffers(0, 1, &botModel.vb, &tstride, &offset);
                ctx->IASetIndexBuffer(botModel.ib, DXGI_FORMAT_R32_UINT, 0);
                botModel.Draw(ctx, true);
                ctx->UpdateSubresource(boneCb, 0, nullptr, &identityBones, 0, 0);
            }

            SetWindowTextW(hwnd, L"Counter-Strike 2 // Panorama Main Menu & Subtick Sandbox");
            if (mapPreviewSRV && g_app.menu.active_tab == MenuTab::Play) {
                const float sx = static_cast<float>(g_app.width) / kVirtualW;
                const float sy = static_cast<float>(g_app.height) / kVirtualH;
                quadPass.Draw(ctx, mapPreviewSRV, 508.0f * sx, 114.0f * sy, 660.0f * sx, 260.0f * sy, g_app.width, g_app.height);
            }
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            DrawPanoramaUI_D2D(d2d, g_app.menu, g_app.econ, g_app.width, g_app.height);
        } else {
            accumulator += frameDt;
            player.angles.yaw += g_app.deltaYaw;
            player.angles.pitch = std::clamp(player.angles.pitch + g_app.deltaPitch, -89.0f, 89.0f);
            g_app.deltaYaw = 0.0f; g_app.deltaPitch = 0.0f;
            if (g_app.resetPressed) { player = PlayerState{}; if (activeMap.loaded_from_vpk) player.origin = activeMap.spawn_pos; spawnBotsForMap(activeMap); fxSys.Clear(); g_app.resetPressed = false; }
            if (g_app.noclipToggled) { player.noclip = !player.noclip; g_app.noclipToggled = false; }
            if (!g_app.buyWeaponId.empty()) {
                const std::string bid = g_app.buyWeaponId;
                g_app.buyWeaponId.clear();
                if (const char* vpath = getBuyVmdlPath(bid)) {
                    if (extraVmCache.find(bid) == extraVmCache.end()) {
                        extraVmCache[bid] = LoadWeaponViewmodel(dev, pakDirPath, vpath, bid.c_str(), 120, 130, 140);
                    }
                }
                if (bid == "Buy_USPS" || bid == "Buy_P250" || bid == "Buy_FiveSeven" || bid == "Buy_Deagle" || bid == "Buy_Dualies") {
                    player.secondaryBuyId = bid;
                    const int clip = (bid == "Buy_USPS") ? 12 : (bid == "Buy_P250" ? 13 : (bid == "Buy_FiveSeven" ? 20 : (bid == "Buy_Dualies" ? 30 : 7)));
                    const int res  = (bid == "Buy_USPS") ? 24 : (bid == "Buy_P250" ? 26 : (bid == "Buy_FiveSeven" ? 100 : (bid == "Buy_Dualies" ? 120 : 35)));
                    player.ammoInMag[3] = clip;
                    player.reserveAmmo[3] = res;
                } else {
                    player.primaryBuyId = bid;
                    const int pSlot = (bid == "Buy_M4A1S") ? 1 : (bid == "Buy_AWP" ? 2 : 0);
                    const int clip = (bid == "Buy_M4A1S") ? 20 : (bid == "Buy_AWP" ? 5 : (bid == "Buy_UMP45" ? 25 : (bid == "Buy_XM1014" ? 7 : 30)));
                    const int res  = (bid == "Buy_M4A1S") ? 80 : (bid == "Buy_AWP" ? 30 : (bid == "Buy_XM1014" ? 32 : 90));
                    player.ammoInMag[pSlot] = clip;
                    player.reserveAmmo[pSlot] = res;
                }
            }
            if (g_app.buyPrimary >= 0) {
                player.primaryWeapon = std::clamp(g_app.buyPrimary, 0, 2);
                g_app.buyPrimary = -1;
            }
            if (g_app.buyUtility >= 0) {
                player.utilityType = std::clamp(g_app.buyUtility, 0, 4);
                g_app.buyUtility = -1;
            }
            if (g_app.switchSlot >= 0) {
                const int targetSlot = std::clamp(g_app.switchSlot, 0, 3);
                if (targetSlot == 3 && player.activeSlot == 3) {
                    player.utilityType = (player.utilityType + 1) % 5;
                } else if (targetSlot != player.activeSlot) {
                    player.lastSlot = player.activeSlot;
                    player.activeSlot = targetSlot;
                }
                player.scoped = false;
                player.inspectTimer = 0.0f;
                g_app.switchSlot = -1;
                soundBank.PlaySwitch();
            }
            if (g_app.quickSwitchPressed) {
                g_app.quickSwitchPressed = false;
                if (player.lastSlot != player.activeSlot) {
                    std::swap(player.activeSlot, player.lastSlot);
                    player.scoped = false;
                    player.inspectTimer = 0.0f;
                    soundBank.PlaySwitch();
                }
            }
            if (g_app.scopeToggled) {
                g_app.scopeToggled = false;
                player.inspectTimer = 0.0f;
                if (player.ActiveModelIdx() == 2) player.scoped = !player.scoped;
                else player.scoped = false;
            }
            if (g_app.cycleSkinPressed) {
                g_app.cycleSkinPressed = false;
                int sidx = std::clamp(player.ActiveModelIdx(), 0, 3);
                g_app.econ.skinIdx[sidx] = (g_app.econ.skinIdx[sidx] + 1) % static_cast<int>(GetEconSkinPresets().size());
            }
            if (g_app.cycleWearPressed) {
                g_app.cycleWearPressed = false;
                int sidx = std::clamp(player.ActiveModelIdx(), 0, 3);
                g_app.econ.wear[sidx] = std::fmod(g_app.econ.wear[sidx] + 0.18f, 0.95f);
            }
            auto reloadSlot = [&](int s) {
                if (s < 0 || s > 3) return;
                const int maxClip = cs2::client::GetWeaponClipSize(s);
                const int need = maxClip - player.ammoInMag[s];
                if (need > 0 && player.reserveAmmo[s] > 0) {
                    const int take = std::min(need, player.reserveAmmo[s]);
                    player.ammoInMag[s] += take;
                    player.reserveAmmo[s] -= take;
                }
            };
            if (g_app.reloadPressed) {
                g_app.reloadPressed = false;
                if (player.activeSlot == 0 || player.activeSlot == 1) {
                    reloadSlot(player.ActiveModelIdx());
                    player.scoped = false;
                    player.inspectTimer = 0.0f;
                    soundBank.PlayReload();
                }
            }
            if (g_app.inspectPressed) { g_app.inspectPressed = false; if (!player.scoped) player.inspectTimer = 3.4f; }
            player.inspectTimer = std::max(0.0f, player.inspectTimer - static_cast<float>(frameDt));

            uint64_t buttons = 0;
            if (GetAsyncKeyState('W') & 0x8000) buttons |= cs2::client::IN_FORWARD;
            if (GetAsyncKeyState('S') & 0x8000) buttons |= cs2::client::IN_BACK;
            if (GetAsyncKeyState('A') & 0x8000) buttons |= cs2::client::IN_MOVELEFT;
            if (GetAsyncKeyState('D') & 0x8000) buttons |= cs2::client::IN_MOVERIGHT;
            if (GetAsyncKeyState(VK_SPACE) & 0x8000) buttons |= cs2::client::IN_JUMP;
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) buttons |= cs2::client::IN_DUCK;
            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) buttons |= cs2::client::IN_WALK;

            const int activeGunModel = player.ActiveModelIdx();
            const auto wepVData = MakeWeaponAccuracyVData(std::clamp(activeGunModel, 0, 3));
            const cs2::client::AccuracyConVars accCvars{};

            if ((g_app.firePressed || g_app.fireHeld) && player.simTime >= player.nextFireTime) {
                g_app.firePressed = false;
                if (player.activeSlot == 2) {
                    // Knife slash
                    player.nextFireTime = player.simTime + 0.40f;
                    player.inspectTimer = 0.0f;
                    player.viewKick = 0.65f;
                    soundBank.PlaySwitch();
                    Vector3 eye = player.origin + Vector3{0.0f, 0.0f, player.ducking ? kDuckEye : kStandEye};
                    Vector3 fwd, right, up;
                    CViewRender::AngleVectors(player.angles, &fwd, &right, &up);
                    auto kh = RaycastBots(eye, fwd, 68.0f, bots);
                    if (kh.hit && bots[kh.botIdx].alive) {
                        bots[kh.botIdx].health -= 55;
                        bots[kh.botIdx].hitFlinchTimer = 0.18f;
                        player.hits++;
                        player.hitmarkerTimer = 0.20f;
                        player.hitmarkerHeadshot = false;
                        if (bots[kh.botIdx].health <= 0) {
                            bots[kh.botIdx].alive = false;
                            bots[kh.botIdx].respawnTimer = 3.0f;
                            player.kills++;
                        }
                        player.lastHitSummary = "KNIFE -55 HP";
                    }
                } else if (player.activeSlot == 3) {
                    // Throw live CS2 utility projectile (Smoke / Flashbang / HE / Incendiary / Decoy)
                    player.nextFireTime = player.simTime + 0.65f;
                    player.inspectTimer = 0.0f;
                    player.viewKick = 0.45f;
                    Vector3 eye = player.origin + Vector3{0.0f, 0.0f, player.ducking ? kDuckEye : kStandEye};
                    Vector3 fwd, right, up;
                    CViewRender::AngleVectors(player.angles, &fwd, &right, &up);
                    ActiveUtility u;
                    u.type = std::clamp(player.utilityType, 0, 4);
                    u.pos = eye + fwd * 14.0f + right * 4.0f;
                    u.vel = fwd * 560.0f + up * 165.0f + player.velocity * 0.5f;
                    u.fuseTimer = (u.type == 3) ? 1.10f : 1.35f;
                    activeUtils.push_back(u);
                    soundBank.PlayReload();
                    static constexpr const char* kThrowMsg[5] = {"SMOKE THROWN", "FLASHBANG THROWN", "HE GRENADE THROWN", "INCENDIARY THROWN", "DECOY THROWN"};
                    player.lastHitSummary = kThrowMsg[u.type];
                } else {
                const int s = std::clamp(activeGunModel, 0, 3);
                if (player.ammoInMag[s] <= 0) {
                    const int maxClip = cs2::client::GetWeaponClipSize(s);
                    const int need = maxClip - player.ammoInMag[s];
                    if (need > 0 && player.reserveAmmo[s] > 0) {
                        const int take = std::min(need, player.reserveAmmo[s]);
                        player.ammoInMag[s] += take;
                        player.reserveAmmo[s] -= take;
                        soundBank.PlayReload();
                    }
                    player.nextFireTime = player.simTime + 0.45f;
                } else {
                    --player.ammoInMag[s];
                    player.nextFireTime = player.simTime + wepVData.m_flCycleTime;
                    player.inspectTimer = 0.0f;
                    player.viewKick = std::min(1.0f, player.viewKick + 0.55f);

                    Vector3 eye = player.origin + Vector3{0.0f, 0.0f, player.ducking ? kDuckEye : kStandEye};
                    QAngle shootAng = CViewRender::ApplyRecoilPunch(player.angles, player.punchState.m_aimPunchAngle);
                    Vector3 fwd, right, up;
                    CViewRender::AngleVectors(shootAng, &fwd, &right, &up);

                    cs2::client::PlayerPawnAccuracyContext pctx{player.velocity, player.angles, player.onGround, player.ducking, player.scoped, 0};
                    float moveInacc = 0.0f;
                    float inacc = cs2::client::CWeaponAccuracyPipeline::GetInaccuracy(player.accState, wepVData, pctx, &moveInacc, nullptr, accCvars);
                    float spread = cs2::client::CWeaponAccuracyPipeline::GetSpread(wepVData, 0);
                    static constexpr uint16_t kDefIds[4] = {7, 60, 9, 1}; // AK47, M4A1-S, AWP, Deagle
                    auto spreadVec = cs2::client::CWeaponAccuracyPipeline::CalculateSpreadVector(
                        kDefIds[s], 0, 1, 0,
                        static_cast<int32_t>(player.ticks + 1), inacc, spread, player.accState.m_flRecoilIndex, accCvars);
                    Vector3 dir = cs2::client::CWeaponAccuracyPipeline::CalculateSpreadConeRay(spreadVec, fwd, right, up);

                    // Lag-compensated hitscan against live bots + world geometry
                    auto& lagMgr = cs2::server::CLagCompensationManager::Get();
                    lagMgr.StartLagCompensationSubTick(0, static_cast<uint32_t>(player.ticks), 0.5f, 0.0f);
                    SweepResult worldHit = RaycastWorld(eye, dir, 4096.0f, world, activeMap.triangles);
                    BotRayHit botHit = RaycastBots(eye, dir, worldHit.fraction * 4096.0f, bots);
                    lagMgr.FinishLagCompensation();

                    Vector3 endPos = botHit.hit ? botHit.hitPos : worldHit.endPos;
                    bool hitBot = botHit.hit;
                    bool isWallbang = false;
                    float penDamageScale = 1.0f;
                    if (!hitBot && worldHit.hit) {
                        // Wallbang penetration check through thin walls using CBulletPenetration
                        Vector3 probeStart = worldHit.endPos + dir * 24.0f;
                        SweepResult backHit = RaycastWorld(probeStart, dir * -1.0f, 24.0f, world, activeMap.triangles);
                        if (backHit.hit) {
                            float thickness = (backHit.endPos - worldHit.endPos).Length();
                            if (thickness > 0.5f && thickness < 22.0f) {
                                static constexpr float kPenPowers[4] = {2.0f, 2.0f, 2.5f, 2.0f};
                                static constexpr float kBaseDmgsPen[4] = {36.0f, 38.0f, 115.0f, 53.0f};
                                int sidx = std::clamp(player.activeSlot, 0, 3);
                                cs2::server::WeaponBallistics_t wb{"Weapon", kBaseDmgsPen[sidx], 0.98f, kPenPowers[sidx], 1.55f, 8192.0f, 4};
                                float curDmg = kBaseDmgsPen[sidx];
                                int remP = 4;
                                cs2::server::PenetrationStep_t pstep{};
                                if (cs2::server::CBulletPenetration::EvaluateSurfacePenetrationDetailed(
                                        wb, cs2::server::CBulletPenetration::GetSurfaceWood(),
                                        cs2::server::CBulletPenetration::GetSurfaceWood(),
                                        thickness, worldHit.fraction * 4096.0f, curDmg, remP, pstep)) {
                                    fxSys.SpawnWorldImpact(backHit.endPos, backHit.normal, dir * -1.0f);
                                    SweepResult postWall = RaycastWorld(backHit.endPos + dir * 1.0f, dir, 2048.0f, world, activeMap.triangles);
                                    BotRayHit wbBot = RaycastBots(backHit.endPos + dir * 1.0f, dir, postWall.fraction * 2048.0f, bots);
                                    if (wbBot.hit) {
                                        botHit = wbBot;
                                        hitBot = true;
                                        isWallbang = true;
                                        penDamageScale = std::clamp(curDmg / kBaseDmgsPen[sidx], 0.15f, 1.0f);
                                        endPos = wbBot.hitPos;
                                    }
                                }
                            }
                        }
                    }
                    if (hitBot) {
                        ++player.hits;
                        auto& bot = bots[botHit.botIdx];
                        cs2::server::CCSPlayerPawnDamageEvaluator eval;
                        eval.m_iHealth = bot.health;
                        eval.m_ArmorValue = bot.armor;
                        eval.m_iTeamNum = 2;
                        eval.m_ItemServices.m_bHasHelmet = bot.hasHelmet;
                        cs2::server::CTakeDamageInfo dinfo{};
                        static constexpr float kArmorRatios[4] = {1.55f, 1.40f, 1.95f, 1.864f};
                        static constexpr float kBaseDmgs[4]    = {36.0f, 38.0f, 115.0f, 53.0f};
                        static constexpr float kRangeMods[4]   = {0.98f, 0.94f, 0.99f, 0.81f};
                        int sidx = std::clamp(player.activeSlot, 0, 3);
                        dinfo.m_flArmorPenetration = kArmorRatios[sidx];
                        dinfo.m_nHitGroup = botHit.hitGroup;
                        auto res = eval.ApplyArmorDamageCalculation(dinfo, kBaseDmgs[sidx] * penDamageScale, kRangeMods[sidx], botHit.dist);
                        bot.health = res.nRemainingHealth;
                        bot.armor = res.nRemainingArmor;
                        bot.hitFlinchTimer = 0.22f;
                        player.hitmarkerTimer = 0.28f;
                        player.hitmarkerHeadshot = (botHit.hitGroup == cs2::server::HitGroup_t::HITGROUP_HEAD);
                        char hbuf[128];
                        std::snprintf(hbuf, sizeof(hbuf), "%s%s -%d HP (Armor %d) [%.0fu]",
                                      isWallbang ? "[WB] " : "",
                                      player.hitmarkerHeadshot ? "HEADSHOT" : "BODY",
                                      res.nHealthLost, bot.armor, botHit.dist);
                        player.lastHitSummary = hbuf;
                        if (res.bIsFatal) {
                            bot.alive = false;
                            bot.respawnTimer = 2.0f;
                            ++player.kills;
                            ++g_app.econ.statTrakKills[sidx];
                        }
                    }
                    Vector3 muzzlePos = eye + fwd * 18.0f + right * 5.0f - up * 3.0f;
                    fxSys.SpawnMuzzleFlash(muzzlePos, fwd, right, up, player.activeSlot);
                    fxSys.SpawnTracer(muzzlePos, endPos, hitBot, hitBot && player.hitmarkerHeadshot);
                    if (hitBot) {
                        fxSys.SpawnBotHit(botHit.hitPos, dir, player.hitmarkerHeadshot, !bots[botHit.botIdx].alive);
                    } else if (worldHit.hit) {
                        fxSys.SpawnWorldImpact(worldHit.endPos, worldHit.normal, dir);
                    }
                    soundBank.PlayShot(player.activeSlot, hitBot && player.hitmarkerHeadshot, hitBot && !player.hitmarkerHeadshot);
                    cs2::client::CWeaponAccuracyPipeline::OnWeaponFired(player.accState, wepVData, player.punchState, player.simTime);
                    // Dispatch Engine2 GameEvents + evaluate client DamagePrediction
                    cs2::engine2::EventInstance fireEv{1, {{"weapon", std::to_string(player.activeSlot)}, {"ammo", std::to_string(player.ammoInMag[s])}}};
                    evtDisp.DispatchEvent(fireEv);
                    if (hitBot) {
                        cs2::client::DamagePredictionPawnState_t dpPawn{true, true, false, false, 0.015f};
                        cs2::client::DamagePredictionConVars_t dpCvars{true, true, true, true, 0.20f};
                        cs2::client::PredictedShotRecord_t dpRec{};
                        cs2::client::FX_EvaluateDamagePredictionFlags(dpPawn, dpCvars, dpRec);
                        cs2::engine2::EventInstance hurtEv{2, {{"dmg", std::to_string(bots[botHit.botIdx].health)}, {"hitgroup", player.hitmarkerHeadshot ? "HEAD" : "BODY"}}};
                        evtDisp.DispatchEvent(hurtEv);
                        if (!bots[botHit.botIdx].alive) {
                            evtDisp.DispatchEvent({3, {{"weapon", std::to_string(player.activeSlot)}}});
                        }
                    }
                    char shotBuf[256];
                    std::snprintf(shotBuf, sizeof(shotBuf),
                        "[SHOT] slot=%d inacc=%.4f spread=(%.4f,%.4f) hitBot=%d dist=%.1f punch=(%.2f,%.2f) punchVel=(%.2f,%.2f)",
                        s, inacc, spreadVec.x, spreadVec.y, hitBot ? 1 : 0, botHit.dist,
                        player.punchState.m_aimPunchAngle.pitch, player.punchState.m_aimPunchAngle.yaw,
                        player.punchState.m_aimPunchAngleVel.pitch, player.punchState.m_aimPunchAngleVel.yaw);
                    writeDebugLog(shotBuf);
                }
                }
            }
            g_app.firePressed = false;

            while (accumulator >= CPlayerMovement::TICK_INTERVAL) {
                constexpr float dt = CPlayerMovement::TICK_INTERVAL;
                player.simTime += dt;
                bool wasOnGround = player.onGround;
                StepPlayerTick(player, buttons, world, activeMap.triangles, mapGrid);
                if (!wasOnGround && player.onGround) {
                    fxSys.SpawnFootstepDust(player.origin, 1.35f);
                }

                cs2::client::PlayerPawnAccuracyContext pctx{player.velocity, player.angles, player.onGround, player.ducking, false, 0};
                cs2::client::CWeaponAccuracyPipeline::UpdateAccuracyPenalty(player.accState, wepVData, pctx, player.simTime, dt, accCvars);
                cs2::client::CWeaponAccuracyPipeline::SimulateAimPunchDecay(player.punchState, dt, 4.5f);
                player.aimPunch = player.punchState.m_aimPunchAngle;

                // Update bots & record 64Hz snapshots into CLagCompensationManager
                auto& lagMgr = cs2::server::CLagCompensationManager::Get();
                for (auto& b : bots) {
                    if (!b.alive) {
                        b.respawnTimer -= dt;
                        if (b.respawnTimer <= 0.0f) {
                            b.alive = true;
                            b.health = 100;
                            b.armor = 100;
                        }
                    } else {
                        b.strafePhase += dt * 1.8f;
                        b.hitFlinchTimer = std::max(0.0f, b.hitFlinchTimer - dt);
                        b.origin = b.baseOrigin + Vector3{0.0f, std::sin(b.strafePhase) * b.strafeAmp, 0.0f};
                        float breathZ = std::sin(player.simTime * 2.6f + static_cast<float>(b.pawnIndex)) * 0.45f;
                        float flinchBack = (b.hitFlinchTimer > 0.0f) ? (b.hitFlinchTimer * 12.0f) : 0.0f;
                        b.skeleton.m_nodeToWorld.px = b.origin.x;
                        b.skeleton.m_nodeToWorld.py = b.origin.y;
                        b.skeleton.m_nodeToWorld.pz = b.origin.z + breathZ;
                        cs2::shared::CTransform flinchXf{};
                        flinchXf.px = flinchBack;
                        b.animGraph.SetLocalBoneTransform(1, flinchXf);
                        b.animGraph.CalculateWorldBones(0xFFFFFFFFu);
                        lagMgr.RecordDataIntoTrack(b.pawnIndex, cs2::server::EntityHandle{b.pawnIndex},
                                                   player.simTime, static_cast<uint32_t>(player.ticks), 0.0f,
                                                   b.origin, {0.0f, 180.0f, 0.0f}, {-16, -16, 0}, {16, 16, 72}, nullptr, 0);
                    }
                }
                accumulator -= dt;
            }
            player.viewKick = std::max(0.0f, player.viewKick - static_cast<float>(frameDt) * 4.5f);
            player.hitmarkerTimer = std::max(0.0f, player.hitmarkerTimer - static_cast<float>(frameDt));
            player.flashAlpha = std::max(0.0f, player.flashAlpha - static_cast<float>(frameDt) * 0.48f);
            for (std::size_t ui = 0; ui < activeUtils.size();) {
                auto& u = activeUtils[ui];
                const float fdt = static_cast<float>(frameDt);
                if (!u.detonated) {
                    u.vel.z -= 800.0f * fdt;
                    const float stepLen = u.vel.Length() * fdt;
                    if (stepLen > 0.01f) {
                        Vector3 dirU = u.vel * (1.0f / u.vel.Length());
                        SweepResult uh = RaycastWorld(u.pos, dirU, stepLen + 2.0f, world, activeMap.triangles);
                        if (uh.hit) {
                            u.pos = uh.endPos + uh.normal * 2.5f;
                            const float vn = u.vel.Dot(uh.normal);
                            u.vel = (u.vel - uh.normal * (1.55f * vn)) * 0.65f;
                            if (u.type == 3 && uh.normal.z > 0.6f) u.fuseTimer = 0.0f; // Molotov breaks on floor
                        } else {
                            u.pos = u.pos + u.vel * fdt;
                        }
                    }
                    u.fuseTimer -= fdt;
                    if (u.fuseTimer <= 0.0f) {
                        u.detonated = true;
                        u.tickTimer = 0.0f;
                        if (u.type == 0) {
                            u.activeTimer = 10.0f;
                            fxSys.SpawnFootstepDust(u.pos, 3.0f);
                        } else if (u.type == 1) {
                            u.activeTimer = 0.1f;
                            Vector3 eyeU = player.origin + Vector3{0.0f, 0.0f, player.ducking ? kDuckEye : kStandEye};
                            Vector3 fwdU, rU, upU; CViewRender::AngleVectors(player.angles, &fwdU, &rU, &upU);
                            Vector3 toF = (u.pos - eyeU);
                            float distF = toF.Length();
                            if (distF > 1.0f && distF < 900.0f && fwdU.Dot(toF * (1.0f / distF)) > 0.15f) {
                                player.flashAlpha = std::max(player.flashAlpha, 0.85f);
                            }
                            fxSys.SpawnMuzzleFlash(u.pos, {0,0,1}, {1,0,0}, {0,1,0}, 2);
                        } else if (u.type == 2) {
                            u.activeTimer = 0.1f;
                            fxSys.SpawnWorldImpact(u.pos, {0,0,1}, {0,0,-1});
                            soundBank.PlayShot(2, false, false);
                            for (auto& b : bots) {
                                if (!b.alive) continue;
                                float d = (b.origin + Vector3{0,0,36} - u.pos).Length();
                                if (d < 340.0f) {
                                    int dmg = std::max(8, static_cast<int>(98.0f * (1.0f - d / 340.0f)));
                                    b.health -= dmg;
                                    b.hitFlinchTimer = 0.25f;
                                    player.hitmarkerTimer = 0.28f;
                                    player.hits++;
                                    if (b.health <= 0) { b.alive = false; b.respawnTimer = 2.5f; player.kills++; }
                                    player.lastHitSummary = "HE GRENADE -" + std::to_string(dmg) + " HP";
                                }
                            }
                        } else if (u.type == 3) {
                            u.activeTimer = 6.0f;
                        } else if (u.type == 4) {
                            u.activeTimer = 5.0f;
                        }
                    }
                } else {
                    u.activeTimer -= fdt;
                    u.tickTimer -= fdt;
                    if (u.tickTimer <= 0.0f) {
                        if (u.type == 0) {
                            u.tickTimer = 0.25f;
                            fxSys.SpawnFootstepDust(u.pos + Vector3{0,0,16}, 2.4f);
                        } else if (u.type == 3) {
                            u.tickTimer = 0.30f;
                            fxSys.SpawnMuzzleFlash(u.pos + Vector3{0,0,10}, {0,0,1}, {1,0,0}, {0,1,0}, 0);
                            for (auto& b : bots) {
                                if (!b.alive) continue;
                                if ((b.origin - u.pos).Length() < 150.0f) {
                                    b.health -= 8;
                                    if (b.health <= 0) { b.alive = false; b.respawnTimer = 2.5f; player.kills++; }
                                }
                            }
                        } else if (u.type == 4) {
                            u.tickTimer = 0.55f;
                            soundBank.PlayShot(0, false, false);
                        }
                    }
                    if (u.activeTimer <= 0.0f) {
                        activeUtils.erase(activeUtils.begin() + static_cast<std::ptrdiff_t>(ui));
                        continue;
                    }
                }
                ++ui;
            }
            fxSys.Update(static_cast<float>(frameDt));

            float speed2D = std::sqrt(player.velocity.x * player.velocity.x + player.velocity.y * player.velocity.y);
            if (speed2D > 10.0f && player.onGround) {
                float prevBob = player.viewBobPhase;
                player.viewBobPhase += static_cast<float>(frameDt) * (speed2D * 0.045f);
                if (static_cast<int>(prevBob / 3.14159265f) != static_cast<int>(player.viewBobPhase / 3.14159265f)) {
                    soundBank.PlayStep();
                    fxSys.SpawnFootstepDust(player.origin, 0.75f);
                }
            }
            static constexpr const char* kWepNames[10] = {"AK-47", "M4A1-S", "AWP", "Desert Eagle", "CT Knife", "Smoke Grenade", "Flashbang", "HE Grenade", "Incendiary", "Decoy Grenade"};
            const int titleModelIdx = std::clamp(player.ActiveModelIdx(), 0, 9);
            const char* activeWepName = kWepNames[titleModelIdx];
            const int titleGunIdx = std::clamp(titleModelIdx, 0, 3);
            wchar_t title[256];
            std::swprintf(title, 256, L"CS2 Sandbox [%hs] | %hs (%d/%d) | Kills: %u | Speed: %.1f u/s | M Menu",
                          activeMap.loaded_from_vpk ? activeMap.map_name.c_str() : "practice_arena",
                          activeWepName,
                          (player.activeSlot <= 1) ? player.ammoInMag[titleGunIdx] : 0,
                          (player.activeSlot <= 1) ? cs2::client::GetWeaponClipSize(titleGunIdx) : 0,
                          player.kills, speed2D);
            SetWindowTextW(hwnd, title);

            Vector3 eye = player.origin + Vector3{0.0f, 0.0f, player.ducking ? kDuckEye : kStandEye};
            QAngle camPunch = cs2::client::GetCameraViewPunchAngle(player.punchState);
            QAngle renderAng{
                std::clamp(player.angles.pitch + camPunch.pitch, -89.0f, 89.0f),
                player.angles.yaw + camPunch.yaw,
                player.angles.roll + camPunch.roll
            };
            float viewProj[16]{};
            float activeFov = player.scoped ? 32.0f : g_app.menu.settings.fov;
            float aspect = static_cast<float>(g_app.width) / static_cast<float>(g_app.height);
            BuildViewProjMatrix(eye, renderAng, aspect, activeFov, viewProj);

            TexConstantBufferData tcbData{};
            BuildSunLightViewProj(player.origin, tcbData.lightViewProj);

            // 0a. 2048x2048 Sun Shadow Depth Pass via CShadowAtlas (world + bots)
            shadowAtlas.BeginFrame();
            cs2::scenesystem::ShadowAtlasRect_t sunTile{0, 0, 0, 2048, 2048};
            bool sunReused = false;
            shadowAtlas.AllocateTile(cs2::scenesystem::ShadowTileKey_t{0x554E0001ULL, 0, 0}, 2048, 2048, sunTile, sunReused);
            if (shadowVs && shadowDsv) {
                D3D11_VIEWPORT shVp{static_cast<float>(sunTile.m_nX), static_cast<float>(sunTile.m_nY),
                                    static_cast<float>(sunTile.m_nWidth), static_cast<float>(sunTile.m_nHeight), 0.0f, 1.0f};
                ctx->RSSetViewports(1, &shVp);
                ID3D11ShaderResourceView* nullSrv = nullptr;
                ctx->PSSetShaderResources(1, 1, &nullSrv);
                ctx->OMSetRenderTargets(0, nullptr, shadowDsv);
                ctx->ClearDepthStencilView(shadowDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
                BuildIdentityMat4(tcbData.model);
                ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
                ctx->IASetInputLayout(tlayout);
                ctx->VSSetShader(shadowVs, nullptr, 0);
                ctx->PSSetShader(nullptr, nullptr, 0);
                ctx->VSSetConstantBuffers(0, 2, vsCbs);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                UINT shStride = sizeof(TexturedVertex), shOff = 0;
                if (!worldVisuals.batches.empty()) {
                    for (const auto& wb : worldVisuals.batches) {
                        if (!wb.vb || !wb.ib || wb.index_count == 0) continue;
                        ctx->IASetVertexBuffers(0, 1, &wb.vb, &shStride, &shOff);
                        ctx->IASetIndexBuffer(wb.ib, DXGI_FORMAT_R32_UINT, 0);
                        ctx->DrawIndexed(wb.index_count, 0, 0);
                    }
                } else {
                    if (arenaFloorVB && activeFloorVertCount > 0) {
                        ctx->IASetVertexBuffers(0, 1, &arenaFloorVB, &shStride, &shOff);
                        ctx->Draw(activeFloorVertCount, 0);
                    }
                    if (arenaWallVB && activeWallVertCount > 0) {
                        ctx->IASetVertexBuffers(0, 1, &arenaWallVB, &shStride, &shOff);
                        ctx->Draw(activeWallVertCount, 0);
                    }
                }
                if (botModel.valid && botModel.vb && botModel.ib && botModel.vert_count > 1500) {
                    for (const auto& b : bots) {
                        if (!b.alive) continue;
                        float bm[16]{};
                        BuildBotModelMatrix(b.origin, 180.0f, bm);
                        std::memcpy(tcbData.model, bm, sizeof(bm));
                        ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
                        ctx->IASetVertexBuffers(0, 1, &botModel.vb, &shStride, &shOff);
                        ctx->IASetIndexBuffer(botModel.ib, DXGI_FORMAT_R32_UINT, 0);
                        ctx->DrawIndexed(botModel.index_count, 0, 0);
                    }
                }
                ctx->OMSetRenderTargets(1, &rtv, dsv);
                ctx->RSSetViewports(1, &vp);
            }

            // 0b. Render Procedural CS2 Sky Dome
            drawSkyDome(renderAng, aspect, activeFov);

            // 1. Render Textured World
            std::memcpy(tcbData.mvp, viewProj, sizeof(viewProj));
            BuildIdentityMat4(tcbData.model);
            tcbData.lightDir[0] = 0.45f; tcbData.lightDir[1] = 0.55f; tcbData.lightDir[2] = 0.75f; tcbData.lightDir[3] = 0.0f;
            tcbData.camPos[0] = eye.x; tcbData.camPos[1] = eye.y; tcbData.camPos[2] = eye.z; tcbData.camPos[3] = 1.0f;
            tcbData.shaderParams[0] = 0.14f; tcbData.shaderParams[1] = 24.0f; tcbData.shaderParams[2] = 0.00045f; tcbData.shaderParams[3] = 0.0f;
            ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
            ctx->IASetInputLayout(tlayout); ctx->VSSetShader(tvs, nullptr, 0); ctx->PSSetShader(tps, nullptr, 0);
            ctx->UpdateSubresource(boneCb, 0, nullptr, &identityBones, 0, 0);
            ctx->VSSetConstantBuffers(0, 2, vsCbs); ctx->PSSetConstantBuffers(0, 1, &tcb);
            ctx->PSSetSamplers(0, 1, &wrapSamp);
            ctx->PSSetSamplers(1, 1, &shadowSamp);
            if (shadowSrv) ctx->PSSetShaderResources(1, 1, &shadowSrv);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

            UINT tstride = sizeof(TexturedVertex), offset = 0;
            if (!worldVisuals.batches.empty()) {
                std::vector<cs2::worldrenderer::WorldDrawBatch> visBatches(worldVisuals.batches.size());
                std::uint32_t visCount = activeWorldInst
                    ? worldRendererMgr.CollectVisibleBatches(activeWorldInst,
                                                              {tcbData.camPos[0], tcbData.camPos[1], tcbData.camPos[2]}, 16384.0f,
                                                              visBatches.data(), static_cast<std::uint32_t>(visBatches.size()))
                    : 0;
                if (visCount > 0) {
                    for (std::uint32_t vi = 0; vi < visCount; ++vi) {
                        const auto& wb = worldVisuals.batches[visBatches[vi].node_index];
                        if (!wb.vb || !wb.ib || wb.index_count == 0) continue;
                        ID3D11ShaderResourceView* wsrv = wb.srv ? wb.srv : fallbackWallSRV;
                        ctx->PSSetShaderResources(0, 1, &wsrv);
                        ctx->IASetVertexBuffers(0, 1, &wb.vb, &tstride, &offset);
                        ctx->IASetIndexBuffer(wb.ib, DXGI_FORMAT_R32_UINT, 0);
                        ctx->DrawIndexed(wb.index_count, 0, 0);
                    }
                } else {
                    for (const auto& wb : worldVisuals.batches) {
                        if (!wb.vb || !wb.ib || wb.index_count == 0) continue;
                        ID3D11ShaderResourceView* wsrv = wb.srv ? wb.srv : fallbackWallSRV;
                        ctx->PSSetShaderResources(0, 1, &wsrv);
                        ctx->IASetVertexBuffers(0, 1, &wb.vb, &tstride, &offset);
                        ctx->IASetIndexBuffer(wb.ib, DXGI_FORMAT_R32_UINT, 0);
                        ctx->DrawIndexed(wb.index_count, 0, 0);
                    }
                }
            } else {
                if (arenaFloorVB && activeFloorVertCount > 0) {
                    ID3D11ShaderResourceView* fsrv = worldFloorSRV ? worldFloorSRV : fallbackFloorSRV;
                    ctx->PSSetShaderResources(0, 1, &fsrv);
                    ctx->IASetVertexBuffers(0, 1, &arenaFloorVB, &tstride, &offset);
                    ctx->Draw(activeFloorVertCount, 0);
                }
                if (arenaWallVB && activeWallVertCount > 0) {
                    ID3D11ShaderResourceView* wsrv = worldWallSRV ? worldWallSRV : fallbackWallSRV;
                    ctx->PSSetShaderResources(0, 1, &wsrv);
                    ctx->IASetVertexBuffers(0, 1, &arenaWallVB, &tstride, &offset);
                    ctx->Draw(activeWallVertCount, 0);
                }
            }

            // 2. Render Target Bot Models (only if full-body > 1500 verts; otherwise render clear 3D capsules)
            const bool useBotMesh = (botModel.valid && botModel.vb && botModel.ib && botModel.vert_count > 1500);
            if (useBotMesh) {
                auto buildBotBones = [&](const BotTarget& b, BonePaletteCB& outPal) {
                    outPal = identityBones;
                    const std::size_t nBones = std::min<std::size_t>(botModel.bones.size(), 128);
                    if (nBones == 0) return;

                    using cs2::animationsystem::Quaternion;
                    using cs2::animationsystem::Vector3;
                    std::vector<Quaternion> qAnimW(nBones);
                    std::vector<Vector3> pBindW(nBones), pAnimW(nBones);

                    const float gait = std::sin(b.strafePhase * 2.6f);
                    const float breathe = std::sin(b.strafePhase * 1.4f);
                    const float flinchPitch = (b.hitFlinchTimer > 0.0f) ? (-b.hitFlinchTimer * 2.2f) : 0.0f;

                    for (std::size_t i = 0; i < nBones; ++i) {
                        const auto& bn = botModel.bones[i];
                        pBindW[i] = Vector3{bn.pos[0], bn.pos[1], bn.pos[2]};
                    }

                    for (std::size_t i = 0; i < nBones; ++i) {
                        const auto& bn = botModel.bones[i];
                        const std::int32_t par = bn.parent;
                        const bool hasPar = (par >= 0 && static_cast<std::size_t>(par) < i);
                        Vector3 pLocal = hasPar ? (pBindW[i] - pBindW[par]) : pBindW[i];

                        Quaternion qDelta{0.0f, 0.0f, 0.0f, 1.0f};
                        Vector3 pAnimL = pLocal;

                        if (bn.name == "pelvis") {
                            pAnimL.z += std::abs(gait) * 1.35f;
                            qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, gait * 0.06f);
                        } else if (bn.name == "spine_1" || bn.name == "spine_2") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, 0.04f + breathe * 0.025f + flinchPitch * 0.14f)
                                   * Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, -0.10f);
                        } else if (bn.name == "head_0") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, 0.10f + std::sin(b.strafePhase * 0.8f) * 0.10f)
                                   * Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, flinchPitch * 0.25f);
                        } else if (bn.name == "arm_upper_L") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, -0.58f + breathe * 0.02f)
                                   * Quaternion::FromAngleAxis({1.0f, 0.0f, 0.0f}, -0.55f);
                        } else if (bn.name == "arm_lower_L") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, -0.85f);
                        } else if (bn.name == "arm_upper_R") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, 0.48f - breathe * 0.02f)
                                   * Quaternion::FromAngleAxis({1.0f, 0.0f, 0.0f}, 0.52f);
                        } else if (bn.name == "arm_lower_R") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 0.0f, 1.0f}, 0.95f);
                        } else if (bn.name == "leg_upper_L") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, gait * 0.34f);
                        } else if (bn.name == "leg_upper_R") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, -gait * 0.34f);
                        } else if (bn.name == "leg_lower_L") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, std::max(0.0f, -gait) * 0.55f);
                        } else if (bn.name == "leg_lower_R") {
                            qDelta = Quaternion::FromAngleAxis({0.0f, 1.0f, 0.0f}, std::max(0.0f, gait) * 0.55f);
                        }

                        if (hasPar) {
                            qAnimW[i] = (qAnimW[par] * qDelta).Normalized();
                            pAnimW[i] = pAnimW[par] + qAnimW[par].RotateVector(pAnimL);
                        } else {
                            qAnimW[i] = qDelta.Normalized();
                            pAnimW[i] = pAnimL;
                        }

                        const Quaternion& qSkin = qAnimW[i];
                        Vector3 pSkin = pAnimW[i] - qSkin.RotateVector(pBindW[i]);
                        Vector3 rx = qSkin.RotateVector({1.0f, 0.0f, 0.0f});
                        Vector3 ry = qSkin.RotateVector({0.0f, 1.0f, 0.0f});
                        Vector3 rz = qSkin.RotateVector({0.0f, 0.0f, 1.0f});
                        outPal.bones[i][0] = rx.x; outPal.bones[i][1] = ry.x; outPal.bones[i][2]  = rz.x; outPal.bones[i][3]  = pSkin.x;
                        outPal.bones[i][4] = rx.y; outPal.bones[i][5] = ry.y; outPal.bones[i][6]  = rz.y; outPal.bones[i][7]  = pSkin.y;
                        outPal.bones[i][8] = rx.z; outPal.bones[i][9] = ry.z; outPal.bones[i][10] = rz.z; outPal.bones[i][11] = pSkin.z;
                        outPal.bones[i][12] = 0.0f; outPal.bones[i][13] = 0.0f; outPal.bones[i][14] = 0.0f; outPal.bones[i][15] = 1.0f;
                    }
                };

                for (const auto& b : bots) {
                    if (!b.alive) continue;
                    BonePaletteCB botBones{};
                    buildBotBones(b, botBones);
                    ctx->UpdateSubresource(boneCb, 0, nullptr, &botBones, 0, 0);
                    float bm[16]{};
                    BuildBotModelMatrix(b.origin, 180.0f, bm);
                    MulMat4(viewProj, bm, tcbData.mvp);
                    std::memcpy(tcbData.model, bm, sizeof(bm));
                    tcbData.shaderParams[0] = 0.24f; tcbData.shaderParams[1] = 28.0f; tcbData.shaderParams[2] = 0.00045f; tcbData.shaderParams[3] = 0.18f;
                    ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
                    ctx->IASetVertexBuffers(0, 1, &botModel.vb, &tstride, &offset);
                    ctx->IASetIndexBuffer(botModel.ib, DXGI_FORMAT_R32_UINT, 0);
                    botModel.Draw(ctx, true);
                }
            }

            // 2b. Render Tracers & Crosshair (plus bot capsules when full-body bot mesh unavailable)
            ConstantBufferData cbData{};
            std::memcpy(cbData.mvp, viewProj, sizeof(viewProj));
            cbData.lightDir[0] = 0.45f; cbData.lightDir[1] = 0.55f; cbData.lightDir[2] = 0.75f; cbData.lightDir[3] = 0.0f;
            ctx->UpdateSubresource(cb, 0, nullptr, &cbData, 0, 0);
            ctx->IASetInputLayout(layout); ctx->VSSetShader(vs, nullptr, 0); ctx->PSSetShader(ps, nullptr, 0);
            ctx->VSSetConstantBuffers(0, 1, &cb);

            std::vector<Vertex> dynVerts;
            if (!useBotMesh) {
                for (const auto& b : bots) {
                    if (!b.alive) continue;
                    float hpRatio = std::clamp(static_cast<float>(b.health) / 100.0f, 0.0f, 1.0f);
                    AppendBox(dynVerts, {{b.origin.x - 13.0f, b.origin.y - 13.0f, b.origin.z + 2.0f},
                                         {b.origin.x + 13.0f, b.origin.y + 13.0f, b.origin.z + 54.0f},
                                         0.85f, 0.22f * hpRatio + 0.12f, 0.18f, true});
                    AppendBox(dynVerts, {{b.origin.x - 7.5f, b.origin.y - 7.5f, b.origin.z + 56.0f},
                                         {b.origin.x + 7.5f, b.origin.y + 7.5f, b.origin.z + 72.0f},
                                         0.95f, 0.72f * hpRatio + 0.10f, 0.20f, true});
                }
            }
            Vector3 viewDir, camRight, camUp;
            CViewRender::AngleVectors(renderAng, &viewDir, &camRight, &camUp);

            if (!dynVerts.empty()) {
                UINT stride = sizeof(Vertex);
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(ctx->Map(dynVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                    std::memcpy(mapped.pData, dynVerts.data(), dynVerts.size() * sizeof(Vertex));
                    ctx->Unmap(dynVB, 0);
                    ctx->IASetVertexBuffers(0, 1, &dynVB, &stride, &offset);
                    ctx->Draw(static_cast<UINT>(dynVerts.size()), 0);
                }
            }

            // 2c. Render Particles, Decals, Muzzle Flashes & 3D Tracer Beams
            fxSys.Render(ctx, viewProj, eye, camRight, camUp, dsState);

            // 3. Render First-Person CS2 Weapon + Gloves Viewmodel (depth cleared so gun never clips walls)
            const std::string activeBuyId = (player.activeSlot == 0) ? player.primaryBuyId : (player.activeSlot == 1 ? player.secondaryBuyId : "");
            auto extraIt = !activeBuyId.empty() ? extraVmCache.find(activeBuyId) : extraVmCache.end();
            const WeaponViewmodel& activeVm = (extraIt != extraVmCache.end() && extraIt->second.valid)
                ? extraIt->second
                : vmWeapons[std::clamp(player.ActiveModelIdx(), 0, 9)];
            if (!loggedFirstInGameFrame) {
                loggedFirstInGameFrame = true;
                float vmM[16]{}, vmMvp[16]{};
                BuildViewmodelMatrix(eye, renderAng, 0.0f, 0.0f, vmM);
                MulMat4(viewProj, vmM, vmMvp);
                Vector3 vmCenter = (activeVm.bbox_min + activeVm.bbox_max) * 0.5f;
                float cx = vmMvp[0]*vmCenter.x + vmMvp[1]*vmCenter.y + vmMvp[2]*vmCenter.z + vmMvp[3];
                float cy = vmMvp[4]*vmCenter.x + vmMvp[5]*vmCenter.y + vmMvp[6]*vmCenter.z + vmMvp[7];
                float cz = vmMvp[8]*vmCenter.x + vmMvp[9]*vmCenter.y + vmMvp[10]*vmCenter.z + vmMvp[11];
                float cw = vmMvp[12]*vmCenter.x + vmMvp[13]*vmCenter.y + vmMvp[14]*vmCenter.z + vmMvp[15];
                ProjDebug b0 = bots.empty() ? ProjDebug{} : ProjectPointDebug(bots[0].origin + Vector3{0,0,40}, eye, renderAng, static_cast<float>(g_app.width)/static_cast<float>(g_app.height), g_app.menu.settings.fov);
                char fbuf[512];
                std::snprintf(fbuf, sizeof(fbuf),
                    "[FRAME0] eye=(%.1f,%.1f,%.1f) vmCenter=(%.1f,%.1f,%.1f) vmNDC=(%.2f,%.2f,%.2f) w=%.2f | bot0=(%.1f,%.1f,%.1f) botNDC=(%.2f,%.2f) w=%.1f",
                    eye.x, eye.y, eye.z, vmCenter.x, vmCenter.y, vmCenter.z,
                    cw > 0.001f ? cx/cw : 0.0f, cw > 0.001f ? cy/cw : 0.0f, cw > 0.001f ? cz/cw : 0.0f, cw,
                    bots.empty() ? 0.0f : bots[0].origin.x, bots.empty() ? 0.0f : bots[0].origin.y, bots.empty() ? 0.0f : bots[0].origin.z,
                    b0.ndcX, b0.ndcY, b0.cw);
                writeDebugLog(fbuf);
            }
            if ((activeVm.valid && activeVm.vb && activeVm.ib) || (vmArms.valid && vmArms.vb && vmArms.ib)) {
                ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
                float vmModel[16]{};
                float vmViewProj[16]{};
                // Reversed from client.dll @ ViewModel_ApplyPreset (0x180d0c890): Classic viewmodel_fov = 68.0f
                BuildViewProjMatrix(eye, renderAng, aspect, 68.0f, vmViewProj);
                Vector3 wepOff{0.0f, 0.0f, 0.0f};
                if (!activeVm.bones.empty()) {
                    wepOff = {activeVm.bones[0].pos[0], activeVm.bones[0].pos[1], activeVm.bones[0].pos[2]};
                }
                float bobY = std::sin(player.viewBobPhase) * 0.35f;
                float inspectT = (player.inspectTimer > 0.0f) ? (1.0f - player.inspectTimer / 3.4f) : 0.0f;
                BuildViewmodelMatrix(eye, renderAng, bobY, player.viewKick, vmModel, inspectT, wepOff);
                auto econVis = EvaluateWeaponEconVisual(g_app.econ, player.activeSlot);
                MulMat4(vmViewProj, vmModel, tcbData.mvp);
                std::memcpy(tcbData.model, vmModel, sizeof(vmModel));
                tcbData.shaderParams[0] = econVis.specStrength;
                tcbData.shaderParams[1] = econVis.specPower;
                tcbData.shaderParams[2] = 0.0f;
                tcbData.shaderParams[3] = econVis.rimStrength;
                tcbData.tintColor[0] = econVis.tintR;
                tcbData.tintColor[1] = econVis.tintG;
                tcbData.tintColor[2] = econVis.tintB;
                tcbData.tintColor[3] = 1.0f;
                ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);

                ctx->IASetInputLayout(tlayout); ctx->VSSetShader(tvs, nullptr, 0); ctx->PSSetShader(tps, nullptr, 0);
                ctx->UpdateSubresource(boneCb, 0, nullptr, &identityBones, 0, 0);
                ctx->VSSetConstantBuffers(0, 2, vsCbs); ctx->PSSetConstantBuffers(0, 1, &tcb);
                ctx->PSSetSamplers(0, 1, &wrapSamp);
                if (!player.scoped && activeVm.valid && activeVm.vb && activeVm.ib) {
                    ctx->IASetVertexBuffers(0, 1, &activeVm.vb, &tstride, &offset);
                    ctx->IASetIndexBuffer(activeVm.ib, DXGI_FORMAT_R32_UINT, 0);
                    activeVm.Draw(ctx, true);
                }
                tcbData.tintColor[0] = tcbData.tintColor[1] = tcbData.tintColor[2] = tcbData.tintColor[3] = 1.0f;
                constexpr bool kEnableFirstPersonArms = false; // Temporarily disabled until native .vnmclip_c hand animation playback is wired
                if constexpr (kEnableFirstPersonArms) {
                if (!player.scoped && vmArms.valid && vmArms.vb && vmArms.ib && vmArmSolver.IsValid()) {
                    BonePaletteCB armBones = identityBones;
                    using cs2::animationsystem::Quaternion;
                    using HandTarget = cs2::client::CViewModelArmSolver::HandTarget;

                    // Weapon-specific grip/forend targets relative to weapon_offset (+X=barrel, +Y=left, +Z=up)
                    const bool isPistol = (player.activeSlot == 3);
                    const bool isAwp    = (player.activeSlot == 2);
                    cs2::shared::Vector3D leftPos  = isPistol ? cs2::shared::Vector3D{wepOff.x - 3.6f, wepOff.y + 0.6f, wepOff.z - 4.0f}
                                                   : (isAwp   ? cs2::shared::Vector3D{wepOff.x + 8.5f, wepOff.y + 1.1f, wepOff.z - 2.3f}
                                                              : cs2::shared::Vector3D{wepOff.x + 9.0f, wepOff.y + 1.1f, wepOff.z - 2.2f});
                    cs2::shared::Vector3D rightPos = isPistol ? cs2::shared::Vector3D{wepOff.x - 3.8f, wepOff.y - 0.6f, wepOff.z - 3.6f}
                                                              : cs2::shared::Vector3D{wepOff.x - 3.4f, wepOff.y - 0.8f, wepOff.z - 3.2f};
                    if (player.inspectTimer > 0.0f) {
                        const float r = std::sin(std::clamp(player.inspectTimer / 2.2f, 0.0f, 1.0f) * 3.14159265f);
                        leftPos.z += 1.0f * r;
                        leftPos.y += 0.8f * r;
                    }

                    HandTarget lh{leftPos,  0.0f, 0.0f, 0.0f, 1.0f, isPistol ? 0.65f : 0.58f, false, 0.0f,
                                  true, {0.55f, -0.82f, 0.15f}, {0.65f, 0.20f, 0.73f}};
                    HandTarget rh{rightPos, 0.0f, 0.0f, 0.0f, 1.0f, 0.68f,                      false, 0.0f,
                                  true, {0.62f,  0.76f, -0.18f}, {0.50f, -0.35f, 0.79f}};

                    const cs2::shared::Vector3D shoulderL{wepOff.x - 10.0f, wepOff.y + 8.5f, wepOff.z - 9.0f};
                    const cs2::shared::Vector3D shoulderR{wepOff.x - 10.0f, wepOff.y - 8.5f, wepOff.z - 9.0f};
                    const cs2::shared::Vector3D elbowPoleL{wepOff.x - 3.0f, wepOff.y + 15.0f, wepOff.z - 16.0f};
                    const cs2::shared::Vector3D elbowPoleR{wepOff.x - 3.0f, wepOff.y - 15.0f, wepOff.z - 16.0f};

                    std::vector<cs2::shared::matrix3x4_t> skinMats;
                    vmArmSolver.SolveHandsAndArms(lh, rh, shoulderL, shoulderR, elbowPoleL, elbowPoleR, skinMats);
                    const std::size_t nArmBones = std::min<std::size_t>(skinMats.size(), 128);
                    for (std::size_t i = 0; i < nArmBones; ++i) {
                        const auto& m = skinMats[i];
                        armBones.bones[i][0]  = m.m[0][0]; armBones.bones[i][1]  = m.m[0][1]; armBones.bones[i][2]  = m.m[0][2]; armBones.bones[i][3]  = m.m[0][3];
                        armBones.bones[i][4]  = m.m[1][0]; armBones.bones[i][5]  = m.m[1][1]; armBones.bones[i][6]  = m.m[1][2]; armBones.bones[i][7]  = m.m[1][3];
                        armBones.bones[i][8]  = m.m[2][0]; armBones.bones[i][9]  = m.m[2][1]; armBones.bones[i][10] = m.m[2][2]; armBones.bones[i][11] = m.m[2][3];
                        armBones.bones[i][12] = 0.0f;      armBones.bones[i][13] = 0.0f;      armBones.bones[i][14] = 0.0f;      armBones.bones[i][15] = 1.0f;
                    }
                    ctx->UpdateSubresource(boneCb, 0, nullptr, &armBones, 0, 0);
                    MulMat4(vmViewProj, vmModel, tcbData.mvp);
                    std::memcpy(tcbData.model, vmModel, sizeof(vmModel));
                    tcbData.shaderParams[0] = 0.20f; tcbData.shaderParams[1] = 20.0f; tcbData.shaderParams[2] = 0.0f; tcbData.shaderParams[3] = 0.16f;
                    ctx->UpdateSubresource(tcb, 0, nullptr, &tcbData, 0, 0);
                    ctx->IASetVertexBuffers(0, 1, &vmArms.vb, &tstride, &offset);
                    ctx->IASetIndexBuffer(vmArms.ib, DXGI_FORMAT_R32_UINT, 0);
                    vmArms.Draw(ctx, true);
                    ctx->UpdateSubresource(boneCb, 0, nullptr, &identityBones, 0, 0);
                }
                }
            }

            if (g_app.consoleOpen) {
                char dbg[512];
                const int dbgSlot = std::clamp(player.ActiveModelIdx(), 0, 3);
                const int dbgAmmo = (player.activeSlot <= 1) ? player.ammoInMag[dbgSlot] : 0;
                const int dbgClip = (player.activeSlot <= 1) ? cs2::client::GetWeaponClipSize(dbgSlot) : 0;
                std::snprintf(dbg, sizeof(dbg),
                    "Map=%s | %s (%d/%d) | Eye=(%.1f,%.1f,%.1f) Ang=(%.1f,%.1f) Vel=%.1f | Kills=%u Hits=%u",
                    activeMap.status_msg.c_str(), activeWepName, dbgAmmo, dbgClip,
                    eye.x, eye.y, eye.z, renderAng.pitch, renderAng.yaw, speed2D, player.kills, player.hits);
                if (g_app.consoleLog.empty() || g_app.consoleLog.back().rfind("Map=", 0) != 0) {
                    g_app.consoleLog.push_back(dbg);
                } else {
                    g_app.consoleLog.back() = dbg;
                }
            }
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            DrawInGameHUD_D2D(d2d, player, activeWepName, g_app.econ, g_app.buyMenu, g_app.buyMenuOpen,
                              bots,
                              g_app.consoleOpen, g_app.consoleInput, g_app.consoleLog,
                              g_app.menu.settings.crosshairGap, g_app.width, g_app.height);
        }

        renderMgr.Present(true);
        sc->Present(1, 0);
    }

    worldRendererMgr.Shutdown();
    meshSys.Shutdown();
    renderMgr.Shutdown();

    if (shadowSamp) shadowSamp->Release(); if (shadowSrv) shadowSrv->Release(); if (shadowDsv) shadowDsv->Release(); if (shadowVs) shadowVs->Release();
    if (boneCb) boneCb->Release();
    if (skyCb) skyCb->Release(); if (skyPs) skyPs->Release(); if (skyVs) skyVs->Release(); if (dsOff) dsOff->Release();

    for (auto& wvm : vmWeapons) wvm.Release();
    for (auto& kv : extraVmCache) kv.second.Release();
    vmArms.Release(); botModel.Release();
    if (worldFloorSRV) worldFloorSRV->Release(); if (worldWallSRV) worldWallSRV->Release();
    if (fallbackFloorSRV) fallbackFloorSRV->Release(); if (fallbackWallSRV) fallbackWallSRV->Release();
    worldVisuals.Release();
    if (arenaFloorVB) arenaFloorVB->Release(); if (arenaWallVB) arenaWallVB->Release();
    tcb->Release(); wrapSamp->Release(); tlayout->Release(); tps->Release(); tvs->Release();
    if (mapPreviewSRV) mapPreviewSRV->Release(); quadPass.Shutdown(); d2d.Shutdown();
    cb->Release(); dynVB->Release(); layout->Release();
    ps->Release(); vs->Release(); dsState->Release(); rsWire->Release(); rsState->Release();
    dsv->Release(); rtv->Release(); sc->Release(); ctx->Release(); dev->Release();
    return 0;
}
