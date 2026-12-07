#pragma once

// ============================================================================
// Zero-Dependency Win32 PCM Wave Audio FX (winmm.lib PlaySoundA)
// Generates crisp in-memory 22050Hz 16-bit PCM WAV buffers for CS2 weapon fire,
// headshot dinks, body hits, reload, weapon switch, jump, and footsteps.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "../game/soundsystem/sound_ops.h"

#pragma comment(lib, "winmm.lib")

namespace cs2::sandbox {

struct SoundBank {
    std::vector<std::uint8_t> wavWeapon[4]; // AK-47, M4A1-S, AWP, Deagle
    std::vector<std::uint8_t> wavHeadshot;
    std::vector<std::uint8_t> wavBodyHit;
    std::vector<std::uint8_t> wavReload;
    std::vector<std::uint8_t> wavSwitch;
    std::vector<std::uint8_t> wavStep;

    static std::vector<std::uint8_t> BuildWav(const std::vector<std::int16_t>& samples, std::uint32_t sampleRate = 22050) {
        const std::uint32_t dataBytes = static_cast<std::uint32_t>(samples.size() * 2);
        const std::uint32_t riffSize = 36 + dataBytes;
        std::vector<std::uint8_t> out(44 + dataBytes);
        auto w32 = [&](std::size_t off, std::uint32_t v) { std::memcpy(out.data() + off, &v, 4); };
        auto w16 = [&](std::size_t off, std::uint16_t v) { std::memcpy(out.data() + off, &v, 2); };
        std::memcpy(out.data() + 0, "RIFF", 4);
        w32(4, riffSize);
        std::memcpy(out.data() + 8, "WAVEfmt ", 8);
        w32(16, 16);
        w16(20, 1); // PCM
        w16(22, 1); // Mono
        w32(24, sampleRate);
        w32(28, sampleRate * 2);
        w16(32, 2);
        w16(34, 16);
        std::memcpy(out.data() + 36, "data", 4);
        w32(40, dataBytes);
        if (!samples.empty()) {
            std::memcpy(out.data() + 44, samples.data(), dataBytes);
        }
        return out;
    }

    static std::vector<std::uint8_t> SynthShot(float durationSec, float baseHz, float decay, float noiseMix, float amp) {
        constexpr std::uint32_t SR = 22050;
        const std::size_t n = static_cast<std::size_t>(durationSec * SR);
        std::vector<std::int16_t> pcm(n);
        std::uint32_t rng = 0x13579BDFu;
        for (std::size_t i = 0; i < n; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(SR);
            rng = rng * 1664525u + 1013904223u;
            float noise = (static_cast<float>(rng & 0xFFFFu) / 32768.0f) - 1.0f;
            float env = std::exp(-t * decay);
            float body = std::sin(2.0f * 3.14159265f * baseHz * t * std::exp(-t * 8.0f));
            float s = (body * (1.0f - noiseMix) + noise * noiseMix) * env * amp;
            pcm[i] = static_cast<std::int16_t>(std::clamp(s, -1.0f, 1.0f) * 32000.0f);
        }
        return BuildWav(pcm, SR);
    }

    void Init() {
        cs2::soundsystem::CSoundManager::Get().Initialize();
        wavWeapon[0] = SynthShot(0.16f, 145.0f, 24.0f, 0.72f, 0.85f); // AK-47
        wavWeapon[1] = SynthShot(0.11f, 260.0f, 36.0f, 0.58f, 0.55f); // M4A1-S (suppressed)
        wavWeapon[2] = SynthShot(0.32f, 85.0f,  11.0f, 0.78f, 0.95f); // AWP
        wavWeapon[3] = SynthShot(0.18f, 180.0f, 22.0f, 0.75f, 0.88f); // Desert Eagle

        wavHeadshot = SynthShot(0.09f, 1850.0f, 38.0f, 0.25f, 0.80f); // Metallic helmet dink
        wavBodyHit  = SynthShot(0.07f, 220.0f,  45.0f, 0.60f, 0.55f); // Kevlar thud
        wavReload   = SynthShot(0.12f, 680.0f,  28.0f, 0.45f, 0.45f); // Bolt/mag click
        wavSwitch   = SynthShot(0.06f, 520.0f,  55.0f, 0.35f, 0.35f); // Draw click
        wavStep     = SynthShot(0.05f, 95.0f,   60.0f, 0.65f, 0.28f); // Footstep/jump thud
    }

    static void PlayMem(const std::vector<std::uint8_t>& buf) {
        if (!buf.empty()) {
            PlaySoundA(reinterpret_cast<LPCSTR>(buf.data()), nullptr, SND_MEMORY | SND_ASYNC);
        }
    }

    static float DispatchCS2SoundEvent(const char* eventName,
                                       const cs2::shared::Vector3D& emitterPos,
                                       const cs2::shared::Vector3D& listenerPos) {
        auto& sm = cs2::soundsystem::CSoundManager::Get();
        sm.SetListenerOrientation(listenerPos, {1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
        auto info = cs2::soundsystem::CSoundManager::CreateSpatialSoundInfo(emitterPos, 1.0f, 1.0f);
        sm.StartSoundEvent(eventName, &info, cs2::soundsystem::SoundBus::SFX);
        const float dx = emitterPos.x - listenerPos.x;
        const float dy = emitterPos.y - listenerPos.y;
        const float dz = emitterPos.z - listenerPos.z;
        const float distMeters = std::sqrt(dx * dx + dy * dy + dz * dz) * 0.0254f;
        cs2::soundsystem::DistanceAttenuationParams atten{};
        return cs2::soundsystem::AcousticWaveSolver::CalculateDistanceAttenuation(distMeters, atten);
    }

    void PlayShot(int slot, bool headshot, bool bodyHit) const {
        DispatchCS2SoundEvent(headshot ? "Player.Headshot" : (bodyHit ? "Player.DamageBody" : "Weapon.Fire"),
                              {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
        if (headshot) { PlayMem(wavHeadshot); return; }
        if (bodyHit)  { PlayMem(wavBodyHit); return; }
        PlayMem(wavWeapon[std::clamp(slot, 0, 3)]);
    }
    void PlayReload() const {
        DispatchCS2SoundEvent("Weapon.Reload", {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
        PlayMem(wavReload);
    }
    void PlaySwitch() const {
        DispatchCS2SoundEvent("Weapon.Deploy", {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
        PlayMem(wavSwitch);
    }
    void PlayStep()   const {
        DispatchCS2SoundEvent("Player.Footstep", {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
        PlayMem(wavStep);
    }
};

} // namespace cs2::sandbox
