#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "../game/client/viewmatrix.h"
#include "../game/particles/particle_system.h"

namespace cs2::sandbox_fx {

using cs2::client::Vector3;

inline Vector3 CrossVec(const Vector3& a, const Vector3& b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

struct ParticleVertex {
    float x, y, z;
    float u, v;
    float r, g, b, a;
    float shape; // 0 = soft radial glow/smoke, 1 = sharp spark/tracer/star, 2 = bullet hole decal
};

struct ParticleCB {
    float viewProj[16];
};

struct Particle {
    Vector3 pos{};
    Vector3 vel{};
    Vector3 normal{};     // used when oriented == true (bullet hole decals)
    float life = 0.0f;
    float maxLife = 1.0f;
    float sizeStart = 4.0f;
    float sizeEnd = 4.0f;
    float gravity = 0.0f;
    float drag = 0.0f;
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
    float shape = 0.0f;   // 0=soft, 1=spark, 2=decal
    bool additive = false;
    bool oriented = false;
    bool bounceFloor = false;
    float floorZ = 0.0f;
};

struct BeamTracer {
    Vector3 start{};
    Vector3 end{};
    float life = 0.16f;
    float maxLife = 0.16f;
    float width = 1.1f;
    float r = 1.0f, g = 0.82f, b = 0.42f;
};

static const char* kParticleShaderSrc = R"(
cbuffer ParticleFrameCB : register(b0) {
    matrix viewProj;
};

struct PVSIn {
    float3 pos : POSITION;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR;
    float  shp : TEXCOORD1;
};

struct PPSIn {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR;
    float  shp : TEXCOORD1;
};

PPSIn PVSMain(PVSIn input) {
    PPSIn o;
    o.pos = mul(float4(input.pos, 1.0f), viewProj);
    o.uv  = input.uv;
    o.col = input.col;
    o.shp = input.shp;
    return o;
}

float4 PPSMain(PPSIn input) : SV_TARGET {
    float2 p = input.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float dist = sqrt(r2);
    float alpha = 1.0f;
    float3 rgb = input.col.rgb;

    if (input.shp < 0.5f) {
        // Soft radial smoke / blood mist / muzzle glow
        alpha = saturate(1.0f - dist);
        alpha = alpha * alpha;
    } else if (input.shp < 1.5f) {
        // Sharp spark / tracer / star flare
        float core = saturate(1.0f - dist * 1.1f);
        float crossX = saturate(1.0f - abs(p.y) * 5.0f) * saturate(1.0f - abs(p.x));
        float crossY = saturate(1.0f - abs(p.x) * 5.0f) * saturate(1.0f - abs(p.y));
        float star = max(core * core, max(crossX, crossY) * 0.65f);
        alpha = star;
        rgb = lerp(rgb, float3(1.0f, 1.0f, 0.96f), core * 0.55f);
    } else {
        // Bullet hole scorch decal
        float edge = saturate(1.0f - dist);
        float hole = smoothstep(0.32f, 0.14f, dist);
        alpha = smoothstep(0.0f, 0.45f, edge);
        rgb = lerp(rgb, float3(0.03f, 0.03f, 0.03f), hole);
    }

    alpha *= input.col.a;
    if (alpha < 0.01f) discard;
    return float4(rgb, alpha);
}
)";

class ParticleSystem {
public:
    bool Init(ID3D11Device* dev) {
        if (!dev) return false;

        ID3DBlob* vsBlob = nullptr;
        ID3DBlob* psBlob = nullptr;
        if (FAILED(D3DCompile(kParticleShaderSrc, std::strlen(kParticleShaderSrc), nullptr, nullptr, nullptr, "PVSMain", "vs_5_0", 0, 0, &vsBlob, nullptr)))
            return false;
        if (FAILED(D3DCompile(kParticleShaderSrc, std::strlen(kParticleShaderSrc), nullptr, nullptr, nullptr, "PPSMain", "ps_5_0", 0, 0, &psBlob, nullptr))) {
            vsBlob->Release();
            return false;
        }
        dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_);
        dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps_);

        D3D11_INPUT_ELEMENT_DESC ied[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT,          0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        dev->CreateInputLayout(ied, 4, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &layout_);
        vsBlob->Release();
        psBlob->Release();

        D3D11_BUFFER_DESC cbd{};
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.ByteWidth = sizeof(ParticleCB);
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dev->CreateBuffer(&cbd, nullptr, &cb_);

        D3D11_BUFFER_DESC vbd{};
        vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.ByteWidth = kMaxVerts * sizeof(ParticleVertex);
        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&vbd, nullptr, &vb_);

        D3D11_BLEND_DESC abd{};
        abd.RenderTarget[0].BlendEnable = TRUE;
        abd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        abd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        abd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        abd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        abd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        abd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        abd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&abd, &blendAlpha_);

        D3D11_BLEND_DESC addDesc = abd;
        addDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        addDesc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        dev->CreateBlendState(&addDesc, &blendAdditive_);

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        dev->CreateDepthStencilState(&dsd, &dsReadOnly_);

        return vs_ && ps_ && layout_ && cb_ && vb_ && blendAlpha_ && blendAdditive_ && dsReadOnly_;
    }

    void Clear() {
        alphaCollection_.Reset();
        addCollection_.Reset();
        decals_.clear();
        tracers_.clear();
    }

    void SpawnMuzzleFlash(const Vector3& muzzlePos, const Vector3& fwd, const Vector3& right, const Vector3& up, int slot) {
        const bool suppressed = (slot == 1); // M4A1-S
        const float scale = (slot == 2) ? 1.55f : (suppressed ? 0.55f : 1.0f);

        if (!suppressed) {
            Particle core{};
            core.pos = muzzlePos + fwd * 4.0f;
            core.vel = fwd * 45.0f;
            core.life = core.maxLife = 0.055f;
            core.sizeStart = 11.0f * scale;
            core.sizeEnd = 2.0f * scale;
            core.r = 1.0f; core.g = 0.86f; core.b = 0.42f; core.a = 0.95f;
            core.shape = 1.0f;
            core.additive = true;
            PushParticle(core);

            Particle halo = core;
            halo.life = halo.maxLife = 0.075f;
            halo.sizeStart = 16.0f * scale;
            halo.sizeEnd = 5.0f * scale;
            halo.r = 1.0f; halo.g = 0.55f; halo.b = 0.15f; halo.a = 0.55f;
            halo.shape = 0.0f;
            PushParticle(halo);
        }

        // Muzzle smoke puff (more visible on suppressed M4A1-S)
        for (int i = 0; i < (suppressed ? 3 : 2); ++i) {
            Particle smoke{};
            smoke.pos = muzzlePos + fwd * (4.0f + i * 3.0f);
            smoke.vel = fwd * RandRange(28.0f, 65.0f) + right * RandRange(-14.0f, 14.0f) + up * RandRange(8.0f, 26.0f);
            smoke.life = smoke.maxLife = RandRange(0.24f, 0.42f);
            smoke.sizeStart = 3.5f * scale;
            smoke.sizeEnd = 13.0f * scale;
            smoke.drag = 3.2f;
            smoke.r = 0.78f; smoke.g = 0.80f; smoke.b = 0.84f;
            smoke.a = suppressed ? 0.34f : 0.22f;
            smoke.shape = 0.0f;
            PushParticle(smoke);
        }

        // Ejected brass shell casing
        Particle brass{};
        brass.pos = muzzlePos - fwd * 8.0f + right * 3.0f;
        brass.vel = right * RandRange(75.0f, 110.0f) + up * RandRange(45.0f, 75.0f) + fwd * RandRange(-15.0f, 15.0f);
        brass.life = brass.maxLife = 0.85f;
        brass.sizeStart = 1.6f;
        brass.sizeEnd = 1.4f;
        brass.gravity = 780.0f;
        brass.r = 0.96f; brass.g = 0.76f; brass.b = 0.28f; brass.a = 0.95f;
        brass.shape = 1.0f;
        brass.bounceFloor = true;
        brass.floorZ = muzzlePos.z - 58.0f;
        PushParticle(brass);
    }

    void SpawnTracer(const Vector3& start, const Vector3& end, bool hitBot, bool headshot) {
        BeamTracer bt{};
        bt.start = start;
        bt.end = end;
        bt.life = bt.maxLife = 0.14f;
        bt.width = hitBot ? 1.35f : 1.05f;
        if (headshot) {
            bt.r = 1.0f; bt.g = 0.95f; bt.b = 0.55f;
        } else if (hitBot) {
            bt.r = 1.0f; bt.g = 0.45f; bt.b = 0.25f;
        } else {
            bt.r = 1.0f; bt.g = 0.84f; bt.b = 0.46f;
        }
        if (tracers_.size() >= 64) tracers_.erase(tracers_.begin());
        tracers_.push_back(bt);
    }

    void SpawnWorldImpact(const Vector3& pos, const Vector3& rawNormal, const Vector3& rayDir) {
        Vector3 n = rawNormal;
        if (n.LengthSqr() < 1e-4f) n = rayDir * -1.0f;
        else n = n.Normalized();
        if (n.Dot(rayDir) > 0.0f) n = n * -1.0f;

        // Persistent bullet hole decal
        Particle decal{};
        decal.pos = pos + n * 0.45f;
        decal.normal = n;
        decal.life = decal.maxLife = 14.0f;
        decal.sizeStart = RandRange(2.4f, 3.2f);
        decal.sizeEnd = decal.sizeStart;
        decal.r = 0.16f; decal.g = 0.15f; decal.b = 0.14f; decal.a = 0.92f;
        decal.shape = 2.0f;
        decal.oriented = true;
        if (decals_.size() >= 64) decals_.erase(decals_.begin());
        decals_.push_back(decal);

        // Ricochet sparks
        for (int i = 0; i < 8; ++i) {
            Particle sp{};
            sp.pos = pos + n * 0.8f;
            sp.vel = n * RandRange(70.0f, 190.0f) + Vector3{RandRange(-95.0f, 95.0f), RandRange(-95.0f, 95.0f), RandRange(-40.0f, 110.0f)};
            sp.life = sp.maxLife = RandRange(0.14f, 0.30f);
            sp.sizeStart = RandRange(2.0f, 3.4f);
            sp.sizeEnd = 0.4f;
            sp.gravity = 620.0f;
            sp.r = 1.0f; sp.g = RandRange(0.62f, 0.88f); sp.b = 0.25f; sp.a = 1.0f;
            sp.shape = 1.0f;
            sp.additive = true;
            PushParticle(sp);
        }

        // Concrete dust cloud
        for (int i = 0; i < 4; ++i) {
            Particle dust{};
            dust.pos = pos + n * 2.0f;
            dust.vel = n * RandRange(22.0f, 55.0f) + Vector3{RandRange(-28.0f, 28.0f), RandRange(-28.0f, 28.0f), RandRange(5.0f, 35.0f)};
            dust.life = dust.maxLife = RandRange(0.35f, 0.65f);
            dust.sizeStart = 4.5f;
            dust.sizeEnd = 16.0f;
            dust.drag = 2.8f;
            dust.r = 0.72f; dust.g = 0.70f; dust.b = 0.66f; dust.a = 0.48f;
            dust.shape = 0.0f;
            PushParticle(dust);
        }
    }

    void SpawnBotHit(const Vector3& pos, const Vector3& rayDir, bool headshot, bool fatal) {
        const int bloodCount = headshot ? 16 : 10;
        for (int i = 0; i < bloodCount; ++i) {
            Particle b{};
            b.pos = pos;
            b.vel = rayDir * RandRange(35.0f, 130.0f) + Vector3{RandRange(-85.0f, 85.0f), RandRange(-85.0f, 85.0f), RandRange(-20.0f, 110.0f)};
            b.life = b.maxLife = RandRange(0.22f, 0.48f);
            b.sizeStart = headshot ? 5.5f : 4.2f;
            b.sizeEnd = 12.0f;
            b.gravity = 320.0f;
            b.drag = 2.0f;
            b.r = RandRange(0.55f, 0.82f); b.g = 0.04f; b.b = 0.05f; b.a = 0.82f;
            b.shape = 0.0f;
            PushParticle(b);
        }

        if (headshot) {
            // Helmet dink bright star flash + sparks
            Particle dink{};
            dink.pos = pos;
            dink.life = dink.maxLife = 0.14f;
            dink.sizeStart = 18.0f;
            dink.sizeEnd = 4.0f;
            dink.r = 1.0f; dink.g = 0.94f; dink.b = 0.55f; dink.a = 1.0f;
            dink.shape = 1.0f;
            dink.additive = true;
            PushParticle(dink);

            for (int i = 0; i < 8; ++i) {
                Particle sp{};
                sp.pos = pos;
                sp.vel = Vector3{RandRange(-160.0f, 160.0f), RandRange(-160.0f, 160.0f), RandRange(30.0f, 180.0f)};
                sp.life = sp.maxLife = RandRange(0.18f, 0.34f);
                sp.sizeStart = 3.2f;
                sp.sizeEnd = 0.5f;
                sp.gravity = 640.0f;
                sp.r = 1.0f; sp.g = 0.88f; sp.b = 0.40f; sp.a = 1.0f;
                sp.shape = 1.0f;
                sp.additive = true;
                PushParticle(sp);
            }
        }

        if (fatal) {
            for (int i = 0; i < 6; ++i) {
                Particle ko{};
                ko.pos = pos + Vector3{RandRange(-8.0f, 8.0f), RandRange(-8.0f, 8.0f), RandRange(-8.0f, 8.0f)};
                ko.vel = Vector3{RandRange(-60.0f, 60.0f), RandRange(-60.0f, 60.0f), RandRange(25.0f, 95.0f)};
                ko.life = ko.maxLife = RandRange(0.45f, 0.75f);
                ko.sizeStart = 8.0f;
                ko.sizeEnd = 24.0f;
                ko.drag = 2.2f;
                ko.r = 0.65f; ko.g = 0.12f; ko.b = 0.10f; ko.a = 0.55f;
                ko.shape = 0.0f;
                PushParticle(ko);
            }
        }
    }

    void SpawnFootstepDust(const Vector3& feetPos, float scale = 1.0f) {
        for (int i = 0; i < 3; ++i) {
            Particle d{};
            d.pos = feetPos + Vector3{RandRange(-6.0f, 6.0f), RandRange(-6.0f, 6.0f), 2.5f};
            d.vel = Vector3{RandRange(-24.0f, 24.0f), RandRange(-24.0f, 24.0f), RandRange(8.0f, 26.0f)};
            d.life = d.maxLife = RandRange(0.28f, 0.45f);
            d.sizeStart = 4.0f * scale;
            d.sizeEnd = 14.0f * scale;
            d.drag = 2.5f;
            d.r = 0.72f; d.g = 0.72f; d.b = 0.70f; d.a = 0.25f;
            d.shape = 0.0f;
            PushParticle(d);
        }
    }

    void Update(float dt) {
        alphaCollection_.AdvanceTime(dt);
        addCollection_.AdvanceTime(dt);

        opSmokeMove_.Operate(&alphaCollection_, dt);
        opAlphaFade_.Operate(&alphaCollection_, dt);

        opSparkMove_.Operate(&addCollection_, dt);
        opAddFade_.Operate(&addCollection_, dt);

        for (auto& d : decals_) d.life -= dt;
        decals_.erase(std::remove_if(decals_.begin(), decals_.end(), [](const Particle& p) { return p.life <= 0.0f; }), decals_.end());
        for (auto& t : tracers_) t.life -= dt;
        tracers_.erase(std::remove_if(tracers_.begin(), tracers_.end(), [](const BeamTracer& t) { return t.life <= 0.0f; }), tracers_.end());
    }

    void Render(ID3D11DeviceContext* ctx, const float* viewProj, const Vector3& camPos, const Vector3& camRight, const Vector3& camUp,
                ID3D11DepthStencilState* restoreDepth) {
        if (!ctx || !vs_ || !ps_ || !vb_ ||
            (alphaCollection_.GetActiveParticleCount() == 0 && addCollection_.GetActiveParticleCount() == 0 &&
             decals_.empty() && tracers_.empty())) return;

        std::vector<ParticleVertex> alphaVerts;
        std::vector<ParticleVertex> addVerts;
        alphaVerts.reserve((decals_.size() + alphaCollection_.GetActiveParticleCount()) * 6);
        addVerts.reserve((addCollection_.GetActiveParticleCount() + tracers_.size()) * 6);

        auto emitQuad = [](std::vector<ParticleVertex>& out, const Vector3& center, const Vector3& rx, const Vector3& ry,
                           float r, float g, float b, float a, float shape) {
            if (out.size() + 6 > kMaxVerts) return;
            Vector3 p0 = center - rx - ry;
            Vector3 p1 = center + rx - ry;
            Vector3 p2 = center + rx + ry;
            Vector3 p3 = center - rx + ry;
            out.push_back({p0.x, p0.y, p0.z, 0.0f, 1.0f, r, g, b, a, shape});
            out.push_back({p1.x, p1.y, p1.z, 1.0f, 1.0f, r, g, b, a, shape});
            out.push_back({p2.x, p2.y, p2.z, 1.0f, 0.0f, r, g, b, a, shape});
            out.push_back({p0.x, p0.y, p0.z, 0.0f, 1.0f, r, g, b, a, shape});
            out.push_back({p2.x, p2.y, p2.z, 1.0f, 0.0f, r, g, b, a, shape});
            out.push_back({p3.x, p3.y, p3.z, 0.0f, 0.0f, r, g, b, a, shape});
        };

        for (const auto& d : decals_) {
            float t = std::clamp(d.life / d.maxLife, 0.0f, 1.0f);
            float alpha = d.a * std::min(1.0f, t * 4.0f);
            Vector3 ref = (std::abs(d.normal.z) < 0.92f) ? Vector3{0.0f, 0.0f, 1.0f} : Vector3{1.0f, 0.0f, 0.0f};
            Vector3 tx = CrossVec(d.normal, ref).Normalized() * d.sizeStart;
            Vector3 ty = CrossVec(d.normal, tx).Normalized() * d.sizeStart;
            emitQuad(alphaVerts, d.pos, tx, ty, d.r, d.g, d.b, alpha, d.shape);
        }

        auto appendCollection = [&](const cs2::particles::CParticleCollection& col, std::vector<ParticleVertex>& out, float shape) {
            std::vector<cs2::particles::ParticleQuadVertex> qv;
            std::vector<std::uint32_t> qi;
            spriteRenderer_.Render(&col, {camRight.x, camRight.y, camRight.z}, {camUp.x, camUp.y, camUp.z}, qv, qi);
            for (std::uint32_t idx : qi) {
                if (out.size() >= kMaxVerts) break;
                const auto& v = qv[idx];
                out.push_back({v.m_vPosition.x, v.m_vPosition.y, v.m_vPosition.z,
                               v.m_vTexCoord.x, v.m_vTexCoord.y,
                               v.m_vColor.r, v.m_vColor.g, v.m_vColor.b, v.m_vColor.a, shape});
            }
        };

        appendCollection(alphaCollection_, alphaVerts, 0.0f);
        appendCollection(addCollection_, addVerts, 1.0f);

        for (const auto& tr : tracers_) {
            if (addVerts.size() + 6 > kMaxVerts) break;
            float t = std::clamp(tr.life / tr.maxLife, 0.0f, 1.0f);
            Vector3 dir = tr.end - tr.start;
            float len = dir.Length();
            if (len < 1e-3f) continue;
            dir = dir * (1.0f / len);
            Vector3 mid = (tr.start + tr.end) * 0.5f;
            Vector3 toCam = (camPos - mid).Normalized();
            Vector3 side = CrossVec(dir, toCam);
            if (side.LengthSqr() < 1e-4f) side = camRight;
            else side = side.Normalized();
            Vector3 off = side * (tr.width * (0.4f + 0.6f * t));
            float a = t * 0.92f;
            Vector3 a0 = tr.start - off, a1 = tr.start + off;
            Vector3 b1 = tr.end + off,   b0 = tr.end - off;
            addVerts.push_back({a0.x, a0.y, a0.z, 0.1f, 0.0f, tr.r, tr.g, tr.b, a * 0.25f, 1.0f});
            addVerts.push_back({a1.x, a1.y, a1.z, 0.9f, 0.0f, tr.r, tr.g, tr.b, a * 0.25f, 1.0f});
            addVerts.push_back({b1.x, b1.y, b1.z, 0.9f, 0.5f, tr.r, tr.g, tr.b, a,         1.0f});
            addVerts.push_back({a0.x, a0.y, a0.z, 0.1f, 0.0f, tr.r, tr.g, tr.b, a * 0.25f, 1.0f});
            addVerts.push_back({b1.x, b1.y, b1.z, 0.9f, 0.5f, tr.r, tr.g, tr.b, a,         1.0f});
            addVerts.push_back({b0.x, b0.y, b0.z, 0.1f, 0.5f, tr.r, tr.g, tr.b, a,         1.0f});
        }

        ParticleCB cbData{};
        std::memcpy(cbData.viewProj, viewProj, sizeof(cbData.viewProj));
        ctx->UpdateSubresource(cb_, 0, nullptr, &cbData, 0, 0);
        ctx->IASetInputLayout(layout_);
        ctx->VSSetShader(vs_, nullptr, 0);
        ctx->PSSetShader(ps_, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cb_);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->OMSetDepthStencilState(dsReadOnly_, 0);

        auto drawBatch = [&](const std::vector<ParticleVertex>& verts, ID3D11BlendState* bs) {
            if (verts.empty()) return;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(ctx->Map(vb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                std::memcpy(mapped.pData, verts.data(), verts.size() * sizeof(ParticleVertex));
                ctx->Unmap(vb_, 0);
                UINT stride = sizeof(ParticleVertex), offset = 0;
                const float blendFactor[4] = {0, 0, 0, 0};
                ctx->OMSetBlendState(bs, blendFactor, 0xFFFFFFFF);
                ctx->IASetVertexBuffers(0, 1, &vb_, &stride, &offset);
                ctx->Draw(static_cast<UINT>(verts.size()), 0);
            }
        };

        drawBatch(alphaVerts, blendAlpha_);
        drawBatch(addVerts, blendAdditive_);

        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        if (restoreDepth) ctx->OMSetDepthStencilState(restoreDepth, 0);
    }

private:
    static constexpr UINT kMaxVerts = 16384;

    void PushParticle(const Particle& p) {
        auto& col = p.additive ? addCollection_ : alphaCollection_;
        if (col.GetActiveParticleCount() >= col.GetMaxParticles()) {
            col.KillParticle(0);
        }
        const std::uint32_t idx = col.AllocateParticles(1);
        if (idx == 0xFFFFFFFFu) return;
        col.SetPosition(idx, {p.pos.x, p.pos.y, p.pos.z});
        col.SetPrevPosition(idx, {p.pos.x, p.pos.y, p.pos.z});
        col.SetVelocity(idx, {p.vel.x, p.vel.y, p.vel.z});
        col.SetColor(idx, {p.r, p.g, p.b, p.a});
        col.SetRadius(idx, p.sizeStart);
        col.SetLifeDuration(idx, std::max(0.01f, p.maxLife));
    }

    float RandRange(float lo, float hi) noexcept {
        rngState_ = rngState_ * 1664525u + 1013904223u;
        float u = static_cast<float>((rngState_ >> 8) & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
        return lo + (hi - lo) * u;
    }

    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11InputLayout* layout_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11Buffer* vb_ = nullptr;
    ID3D11BlendState* blendAlpha_ = nullptr;
    ID3D11BlendState* blendAdditive_ = nullptr;
    ID3D11DepthStencilState* dsReadOnly_ = nullptr;
    cs2::particles::CParticleCollection alphaCollection_{1024};
    cs2::particles::CParticleCollection addCollection_{512};
    cs2::particles::COpMovementBasic opSmokeMove_{{0.0f, 0.0f, -220.0f}, 2.2f};
    cs2::particles::COpMovementBasic opSparkMove_{{0.0f, 0.0f, -640.0f}, 0.5f};
    cs2::particles::COpFadeAndKill opAlphaFade_{0.05f, 0.80f, 1.0f};
    cs2::particles::COpFadeAndKill opAddFade_{0.02f, 0.70f, 1.0f};
    cs2::particles::CParticleRendererSprite spriteRenderer_;
    std::vector<Particle> decals_;
    std::vector<BeamTracer> tracers_;
    std::uint32_t rngState_ = 0x13572468u;
};

} // namespace cs2::sandbox_fx
