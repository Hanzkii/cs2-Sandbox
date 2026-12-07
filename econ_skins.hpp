#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include "../game/client/inventory_schema.h"

namespace cs2::sandbox {

struct EconSkinPreset {
    std::string name;
    std::uint32_t paintKitId{0};
    float r{1.0f}, g{1.0f}, b{1.0f};
    float specBoost{0.55f};
    float specPower{44.0f};
    float rimBoost{0.26f};
};

struct WeaponEconLoadout {
    int skinIdx[4]{0, 0, 0, 0};
    float wear[4]{0.07f, 0.07f, 0.07f, 0.07f};
    std::int32_t seed[4]{661, 321, 555, 118};
    std::uint32_t statTrakKills[4]{0, 0, 0, 0};
};

inline const std::array<EconSkinPreset, 5>& GetEconSkinPresets() noexcept {
    static const std::array<EconSkinPreset, 5> kPresets = {{
        {"Factory Standard",       0,   1.00f, 1.00f, 1.00f, 0.55f, 44.0f, 0.26f},
        {"Redline Carbon",         282, 0.62f, 0.22f, 0.22f, 0.72f, 56.0f, 0.34f},
        {"Case Hardened Blue",     44,  0.48f, 0.72f, 1.12f, 0.95f, 72.0f, 0.42f},
        {"Asiimov Tactical",       279, 1.15f, 0.78f, 0.42f, 0.48f, 36.0f, 0.24f},
        {"Gold Arabesque / Fade",  38,  1.20f, 0.96f, 0.44f, 1.05f, 84.0f, 0.46f},
    }};
    return kPresets;
}

struct EconShaderVisual {
    float tintR{1.0f}, tintG{1.0f}, tintB{1.0f};
    float specStrength{0.55f};
    float specPower{44.0f};
    float rimStrength{0.26f};
    std::string wearLabel{"Factory New"};
};

inline EconShaderVisual EvaluateWeaponEconVisual(const WeaponEconLoadout& loadout, int slot) noexcept {
    const int s = std::clamp(slot, 0, 3);
    const auto& presets = GetEconSkinPresets();
    const auto& p = presets[std::clamp(loadout.skinIdx[s], 0, static_cast<int>(presets.size()) - 1)];

    cs2::sdk::CPaintKitDefinition kit{};
    kit.m_nID = p.paintKitId;
    kit.m_flWearRemapMin = 0.0f;
    kit.m_flWearRemapMax = 1.0f;

    const float remappedWear = cs2::client::WearDegradationPipeline::RemapWear(loadout.wear[s], kit.m_flWearRemapMin, kit.m_flWearRemapMax);
    const auto rating = cs2::client::WearDegradationPipeline::EvaluateWearCondition(remappedWear);
    const float abrasion = cs2::client::WearDegradationPipeline::EvaluateAbrasionAlpha(remappedWear, 0.50f, 0.12f);

    float offX = 0.0f, offY = 0.0f, rotDeg = 0.0f;
    cs2::client::ProceduralTextureMapper::ComputeSeedFactors(loadout.seed[s], kit, offX, offY, rotDeg);

    const float seedHue = 0.92f + 0.16f * std::abs(offX - offY);
    const float paintKeep = 1.0f - abrasion * 0.55f;

    EconShaderVisual out;
    out.tintR = std::clamp((1.0f * (1.0f - paintKeep) + p.r * paintKeep) * seedHue, 0.35f, 1.35f);
    out.tintG = std::clamp((1.0f * (1.0f - paintKeep) + p.g * paintKeep), 0.22f, 1.25f);
    out.tintB = std::clamp((1.0f * (1.0f - paintKeep) + p.b * paintKeep) * (2.0f - seedHue), 0.22f, 1.35f);
    out.specStrength = p.specBoost * (1.0f - remappedWear * 0.45f);
    out.specPower = p.specPower * (1.0f - remappedWear * 0.35f);
    out.rimStrength = p.rimBoost;
    out.wearLabel = cs2::client::WearDegradationPipeline::GetWearRatingName(rating);
    return out;
}

} // namespace cs2::sandbox
