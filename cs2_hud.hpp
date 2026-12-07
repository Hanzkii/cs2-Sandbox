#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "../game/client/viewmatrix.h"
#include "../game/panorama/panorama_engine.h"
#include "panorama_d2d.hpp"

namespace cs2::sandbox {

struct BuyItemDesc {
    std::string id;
    int col{0};        // 0=Equipment, 1=Pistols, 2=Mid-Tier, 3=Rifles, 4=Grenades
    int row{0};
    std::string name;
    int price{0};
    int weaponSlot{-1}; // 0=AK-47, 1=M4A1-S, 2=AWP, 3=Deagle, -1=utility/kevlar
    std::string desc;
    int stars{2};
};

struct PanoramaBuyMenu {
    std::unique_ptr<cs2::panorama::CReconstructedUIEngine> ui_engine;
    cs2::panorama::CUIPanel* root{nullptr};
    std::vector<BuyItemDesc> items;
    std::string hovered_id{"Buy_AK47"};
    int cash{16000};
    int armor{100};
    bool hasHelmet{true};

    void Init() {
        ui_engine = std::make_unique<cs2::panorama::CReconstructedUIEngine>();
        root = ui_engine->CreatePanel("Panel", "CSGOBuyMenu", nullptr);
        root->m_flActualX = 0.0f;
        root->m_flActualY = 0.0f;
        root->m_flActualWidth = 1280.0f;
        root->m_flActualHeight = 720.0f;
        root->m_bVisibilityFlags = 0x01;
        root->m_nLayoutFlags = cs2::panorama::EPanelLayoutFlags::Visible;

        items = {
            {"Buy_Kevlar",     0, 0, "Kevlar Vest",     650,  -1, "Body armor reducing torso damage.", 2},
            {"Buy_Helmet",     0, 1, "Kevlar + Helmet", 1000, -1, "Full torso + head armor protection.", 3},
            {"Buy_Zeus",       0, 2, "Zeus x27",        200,  -1, "Close-range taser.", 1},
            {"Buy_Defuse",     0, 3, "Defuse Kit",      400,  -1, "Halves C4 defuse time.", 2},

            {"Buy_USPS",       1, 0, "USP-S",           200,   1, "Suppressed precision sidearm.", 2},
            {"Buy_P250",       1, 1, "P250",            300,   3, "High armor-penetration eco pistol.", 2},
            {"Buy_FiveSeven",  1, 2, "Five-SeveN",      500,   3, "20-round anti-armor pistol.", 2},
            {"Buy_Deagle",     1, 3, "Desert Eagle",    700,   3, "High-caliber .50 AE handcannon.", 3},
            {"Buy_Dualies",    1, 4, "Dual Berettas",   300,   3, "High-capacity dual pistols.", 1},

            {"Buy_MP9",        2, 0, "MP9",             1250,  1, "Rapid-fire close-quarters SMG.", 2},
            {"Buy_MP7",        2, 1, "MP7",             1500,  1, "Versatile tactical SMG.", 2},
            {"Buy_UMP45",      2, 2, "UMP-45",          1200,  1, "Hard-hitting .45 ACP SMG.", 2},
            {"Buy_MP5SD",      2, 3, "MP5-SD",          1500,  1, "Suppressed mobility SMG.", 2},
            {"Buy_XM1014",     2, 4, "XM1014",          2000,  0, "Semi-automatic combat shotgun.", 2},

            {"Buy_AK47",       3, 0, "AK-47",           2700,  0, "Iconic 7.62mm rifle. 1-tap headshot.", 3},
            {"Buy_M4A1S",      3, 1, "M4A1-S",          2900,  1, "Suppressed 5.56mm precision rifle.", 2},
            {"Buy_M4A4",       3, 2, "M4A4",            3100,  1, "30-round full-auto CT rifle.", 2},
            {"Buy_AWP",        3, 3, "AWP",             4750,  2, "High-impact .338 Lapua sniper.", 3},
            {"Buy_AUG",        3, 4, "AUG",             3300,  1, "Scoped bullpup assault rifle.", 2},

            {"Buy_Flash",      4, 0, "Flashbang",       200,  -1, "Temporarily blinds enemies.", 2},
            {"Buy_Smoke",      4, 1, "Smoke Grenade",   300,  -1, "Volumetric smoke screen.", 2},
            {"Buy_HE",         4, 2, "HE Grenade",      300,  -1, "High-explosive frag grenade.", 2},
            {"Buy_Molotov",    4, 3, "Incendiary",      600,  -1, "Area-denial fire grenade.", 2},
            {"Buy_Decoy",      4, 4, "Decoy Grenade",   50,   -1, "Emits simulated gunfire.", 1},
        };

        const float gridX = 148.0f;
        const float gridY = 178.0f;
        const float colW = 144.0f;
        const float rowH = 74.0f;
        for (const auto& it : items) {
            auto* p = ui_engine->CreatePanel("Button", it.id.c_str(), root);
            p->m_flActualX = gridX + it.col * (colW + 8.0f);
            p->m_flActualY = gridY + it.row * (rowH + 8.0f);
            p->m_flActualWidth = colW;
            p->m_flActualHeight = rowH;
            p->m_bVisibilityFlags = 0x01;
            p->m_nLayoutFlags = cs2::panorama::EPanelLayoutFlags::Visible | cs2::panorama::EPanelLayoutFlags::AcceptsInput;
        }
    }

    const BuyItemDesc* FindItem(const std::string& id) const noexcept {
        for (const auto& it : items) {
            if (it.id == id) return &it;
        }
        return nullptr;
    }

    std::string HitTest(float vx, float vy) const noexcept {
        if (!root) return {};
        cs2::panorama::UIRect_t vp{0, 0, 1280.0f, 720.0f};
        auto* hit = cs2::panorama::LayoutBoxClipper::HitTest(root, vx, vy, vp);
        return (hit && hit->m_pszID) ? std::string(hit->m_pszID) : std::string{};
    }
};

inline void DrawBuyMenu_D2D(PanoramaD2D& d2d, const PanoramaBuyMenu& buy, int activeSlot, int winW, int winH) {
    auto* rt = d2d.RT();
    if (!rt || !buy.root) return;
    const float sx = static_cast<float>(winW) / 1280.0f;
    const float sy = static_cast<float>(winH) / 720.0f;
    auto Sx = [&](float v) { return v * sx; };
    auto Sy = [&](float v) { return v * sy; };

    // Full-screen translucent dim (buymenu.vcss_c: rgba(0,0,0,0.95) / 0.75)
    d2d.FillRect(0, 0, static_cast<float>(winW), static_cast<float>(winH), D2D1::ColorF(0.02f, 0.03f, 0.04f, 0.68f));

    // Main CS2 5-column container (buymenuBackgroundColor: rgba(0, 0, 0, 0.75))
    d2d.FillRect(Sx(134), Sy(108), Sx(776), Sy(486), D2D1::ColorF(0.05f, 0.06f, 0.08f, 0.86f), 3.0f);
    d2d.StrokeRect(Sx(134), Sy(108), Sx(776), Sy(486), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), 1.0f, 3.0f);
    d2d.DrawTextUtf8("BUY MENU  |  TIME REMAINING 00:28", Sx(148), Sy(114), Sx(748), Sy(28),
                     d2d.FmtTab(), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.96f), true, true);
    d2d.DrawLine(Sx(148), Sy(144), Sx(896), Sy(144), D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), 1.0f);

    static constexpr const char* kColHeaders[5] = {"1  EQUIPMENT", "2  PISTOLS", "3  MID-TIER", "4  RIFLES", "5  GRENADES"};
    for (int c = 0; c < 5; ++c) {
        d2d.DrawTextUtf8(kColHeaders[c], Sx(148.0f + c * 152.0f), Sy(148), Sx(144), Sy(24),
                         d2d.FmtMono(), D2D1::ColorF(0.76f, 0.82f, 0.88f, 0.88f), false, true);
    }

    for (const auto& it : buy.items) {
        auto* p = cs2::panorama::DOMTreeTraversal::FindChildByID(buy.root, it.id);
        if (!p) continue;
        const auto r = cs2::panorama::LayoutBoxClipper::ComputeAbsoluteBounds(p);
        float x = Sx(r.flX), y = Sy(r.flY), w = Sx(r.flWidth), h = Sy(r.flHeight);
        bool afford = (buy.cash >= it.price);
        bool hov = (buy.hovered_id == it.id);
        bool equipped = (it.weaponSlot >= 0 && it.weaponSlot == activeSlot &&
                         (it.id == "Buy_AK47" || it.id == "Buy_M4A1S" || it.id == "Buy_AWP" || it.id == "Buy_Deagle"));

        // csgostyles.vcss_c: itemBackgroundGradient (#1e2a38dd -> #19232fdd), ct-color #96C8FA
        D2D1_COLOR_F bg = afford
            ? (hov ? D2D1::ColorF(0.16f, 0.24f, 0.34f, 0.92f) : D2D1::ColorF(0.118f, 0.165f, 0.220f, 0.86f))
            : D2D1::ColorF(0.08f, 0.09f, 0.11f, 0.68f);
        D2D1_COLOR_F bd = equipped ? D2D1::ColorF(0.918f, 0.745f, 0.329f, 0.96f)
                                   : (hov ? D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.96f)
                                          : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f));
        d2d.FillRect(x, y, w, h, bg, 3.0f);
        d2d.StrokeRect(x, y, w, h, bd, (hov || equipped) ? 1.8f : 1.0f, 3.0f);

        d2d.DrawTextUtf8(std::to_string(it.row + 1), x + Sx(6), y + Sy(4), Sx(18), Sy(18),
                         d2d.FmtMono(), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.72f));
        d2d.DrawTextUtf8(it.name, x + Sx(8), y + Sy(22), w - Sx(16), Sy(26),
                         d2d.FmtBody(), D2D1::ColorF(0.95f, 0.98f, 1.0f, afford ? 0.98f : 0.42f), true, true);
        d2d.DrawTextUtf8("$" + std::to_string(it.price), x + Sx(8), y + h - Sy(22), w - Sx(14), Sy(18),
                         d2d.FmtMono(), D2D1::ColorF(0.588f, 0.784f, 0.980f, afford ? 0.95f : 0.40f), false, true, true);
    }

    // Right-side weapon detail card (.buymenu-item-info: #000000d0)
    if (const auto* hov = buy.FindItem(buy.hovered_id)) {
        d2d.FillRect(Sx(930), Sy(462), Sx(266), Sy(118), D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.82f), 3.0f);
        d2d.StrokeRect(Sx(930), Sy(462), Sx(266), Sy(118), D2D1::ColorF(0.588f, 0.784f, 0.980f, 0.28f), 1.0f, 3.0f);
        d2d.DrawTextUtf8(hov->name, Sx(944), Sy(470), Sx(238), Sy(26), d2d.FmtTab(), D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        d2d.DrawTextUtf8(hov->desc, Sx(944), Sy(500), Sx(238), Sy(44), d2d.FmtBody(), D2D1::ColorF(0.78f, 0.84f, 0.90f, 0.92f));
        std::string stars = "Difficulty: ";
        for (int s = 0; s < 3; ++s) stars += (s < hov->stars) ? "*" : "-";
        d2d.DrawTextUtf8(stars + "   |   $" + std::to_string(hov->price), Sx(944), Sy(548), Sx(238), Sy(22),
                         d2d.FmtMono(), D2D1::ColorF(0.96f, 0.76f, 0.30f, 0.95f));
    }

    // Bottom cash + footer controls
    d2d.DrawTextUtf8("$" + std::to_string(buy.cash), Sx(24), Sy(658), Sx(180), Sy(44),
                     d2d.FmtHuge(), D2D1::ColorF(0.86f, 0.94f, 0.98f, 0.98f), false, true);
    d2d.DrawTextUtf8("[CLICK] BUY WEAPON   |   [B] / [ESC] CLOSE BUY MENU", Sx(340), Sy(672), Sx(600), Sy(28),
                     d2d.FmtBody(), D2D1::ColorF(0.76f, 0.82f, 0.90f, 0.90f), true, true);
}

struct RadarBotBlip {
    cs2::client::Vector3 pos;
    bool alive;
};

inline void DrawRadar_D2D(PanoramaD2D& d2d, const cs2::client::Vector3& playerPos, float yawDeg,
                          const std::vector<RadarBotBlip>& blips, int winW, int winH) {
    const float sc = std::min(static_cast<float>(winW) / 1280.0f, static_cast<float>(winH) / 720.0f);
    const float r = 74.0f * sc;
    const float cx = 24.0f * sc + r;
    const float cy = 22.0f * sc + r;

    d2d.FillCircle(cx, cy, r, D2D1::ColorF(0.06f, 0.09f, 0.13f, 0.76f));
    d2d.StrokeCircle(cx, cy, r * 0.55f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), 1.0f);
    d2d.StrokeCircle(cx, cy, r, D2D1::ColorF(0.75f, 0.84f, 0.94f, 0.28f), 1.5f);

    // Player FOV cone (pointing up on radar)
    d2d.DrawLine(cx, cy, cx - r * 0.42f, cy - r * 0.62f, D2D1::ColorF(0.85f, 0.92f, 1.0f, 0.24f), 1.2f);
    d2d.DrawLine(cx, cy, cx + r * 0.42f, cy - r * 0.62f, D2D1::ColorF(0.85f, 0.92f, 1.0f, 0.24f), 1.2f);

    // North indicator rotated around radar perimeter
    const float yawRad = yawDeg * (3.14159265f / 180.0f);
    const float c = std::cos(yawRad);
    const float s = std::sin(yawRad);
    const float nx = cx + (-s) * (r - 9.0f * sc);
    const float ny = cy + (-c) * (r - 9.0f * sc);
    d2d.DrawTextUtf8("N", nx - 8.0f, ny - 8.0f, 16.0f, 16.0f, d2d.FmtMono(), D2D1::ColorF(0.95f, 0.82f, 0.35f, 0.90f), true, true);

    // Project bot positions into player-relative radar space (forward = up, right = right)
    const float worldScale = r / 1100.0f;
    for (const auto& b : blips) {
        if (!b.alive) continue;
        float dx = b.pos.x - playerPos.x;
        float dy = b.pos.y - playerPos.y;
        // Source 2: fwd = (cos yaw, sin yaw), right = (sin yaw, -cos yaw)
        float fwd = dx * c + dy * s;
        float right = dx * s - dy * c;
        float bx = right * worldScale;
        float by = -fwd * worldScale;
        float dist = std::sqrt(bx * bx + by * by);
        if (dist > r - 6.0f * sc) {
            float k = (r - 6.0f * sc) / dist;
            bx *= k;
            by *= k;
        }
        d2d.FillCircle(cx + bx, cy + by, 4.2f * sc, D2D1::ColorF(0.96f, 0.26f, 0.22f, 0.96f));
        d2d.StrokeCircle(cx + bx, cy + by, 4.2f * sc, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.70f), 1.0f);
    }

    // Center player chevron
    d2d.FillCircle(cx, cy, 4.5f * sc, D2D1::ColorF(0.32f, 0.94f, 0.48f, 0.98f));
    d2d.DrawLine(cx, cy - 8.0f * sc, cx, cy, D2D1::ColorF(0.96f, 1.0f, 0.96f, 0.95f), 2.0f);
}

} // namespace cs2::sandbox
