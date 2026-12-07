#pragma once

// ============================================================================
// CS2 Clean-Room Direct2D + DirectWrite + DX11 .vtex_c Panorama Compositor
// Zero third-party dependencies (standard Windows d2d1.lib + dwrite.lib).
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d2d1.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dwrite.h>
#include <dxgi.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "resources/vtex_decoder.hpp"

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

namespace cs2::sandbox {

inline ID3D11ShaderResourceView* CreateSrvFromVtex(ID3D11Device* dev, const cs2::resourcesystem::DecodedVtex& vt) {
    if (!dev || !vt.valid || vt.mip0_bytes.empty()) return nullptr;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    switch (vt.format) {
    case cs2::resourcesystem::VtexPixelFormat::BC1: fmt = DXGI_FORMAT_BC1_UNORM; break;
    case cs2::resourcesystem::VtexPixelFormat::BC3: fmt = DXGI_FORMAT_BC3_UNORM; break;
    case cs2::resourcesystem::VtexPixelFormat::RGBA8888: fmt = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case cs2::resourcesystem::VtexPixelFormat::BC7: fmt = DXGI_FORMAT_BC7_UNORM; break;
    default: return nullptr;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = vt.width;
    td.Height = vt.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = vt.mip0_bytes.data();
    sd.SysMemPitch = vt.row_pitch;

    ID3D11Texture2D* tex = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, &sd, &tex)) || !tex) return nullptr;

    ID3D11ShaderResourceView* srv = nullptr;
    dev->CreateShaderResourceView(tex, nullptr, &srv);
    tex->Release();
    return srv;
}

class PanoramaD2D {
public:
    bool Init() {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory_))) return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(&dw_factory_)))) return false;

        dw_factory_->CreateTextFormat(L"Bahnschrift", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 18.0f, L"en-US", &fmt_tab_);
        if (!fmt_tab_) {
            dw_factory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 18.0f, L"en-US", &fmt_tab_);
        }
        dw_factory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 22.0f, L"en-US", &fmt_title_);
        dw_factory_->CreateTextFormat(L"Bahnschrift", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 28.0f, L"en-US", &fmt_huge_);
        if (!fmt_huge_) {
            dw_factory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 28.0f, L"en-US", &fmt_huge_);
        }
        dw_factory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-US", &fmt_body_);
        dw_factory_->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"en-US", &fmt_mono_);
        return true;
    }

    void BindSwapChain(IDXGISwapChain* sc) {
        ReleaseTarget();
        if (!sc || !d2d_factory_) return;
        IDXGISurface* surf = nullptr;
        if (SUCCEEDED(sc->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(&surf)))) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            d2d_factory_->CreateDxgiSurfaceRenderTarget(surf, &props, &rt_);
            surf->Release();
        }
    }

    void ReleaseTarget() {
        if (rt_) { rt_->Release(); rt_ = nullptr; }
    }

    void Shutdown() {
        ReleaseTarget();
        if (fmt_mono_) { fmt_mono_->Release(); fmt_mono_ = nullptr; }
        if (fmt_huge_) { fmt_huge_->Release(); fmt_huge_ = nullptr; }
        if (fmt_body_) { fmt_body_->Release(); fmt_body_ = nullptr; }
        if (fmt_title_) { fmt_title_->Release(); fmt_title_ = nullptr; }
        if (fmt_tab_) { fmt_tab_->Release(); fmt_tab_ = nullptr; }
        if (dw_factory_) { dw_factory_->Release(); dw_factory_ = nullptr; }
        if (d2d_factory_) { d2d_factory_->Release(); d2d_factory_ = nullptr; }
    }

    ID2D1RenderTarget* RT() const noexcept { return rt_; }
    IDWriteTextFormat* FmtTab() const noexcept { return fmt_tab_; }
    IDWriteTextFormat* FmtTitle() const noexcept { return fmt_title_; }
    IDWriteTextFormat* FmtHuge() const noexcept { return fmt_huge_; }
    IDWriteTextFormat* FmtBody() const noexcept { return fmt_body_; }
    IDWriteTextFormat* FmtMono() const noexcept { return fmt_mono_; }

    void FillRect(float x, float y, float w, float h, D2D1_COLOR_F col, float radius = 0.0f) {
        if (!rt_) return;
        ID2D1SolidColorBrush* br = nullptr;
        rt_->CreateSolidColorBrush(col, &br);
        if (!br) return;
        D2D1_RECT_F r{x, y, x + w, y + h};
        if (radius > 0.5f) rt_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), br);
        else rt_->FillRectangle(r, br);
        br->Release();
    }

    void StrokeRect(float x, float y, float w, float h, D2D1_COLOR_F col, float stroke = 1.0f, float radius = 0.0f) {
        if (!rt_) return;
        ID2D1SolidColorBrush* br = nullptr;
        rt_->CreateSolidColorBrush(col, &br);
        if (!br) return;
        D2D1_RECT_F r{x, y, x + w, y + h};
        if (radius > 0.5f) rt_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), br, stroke);
        else rt_->DrawRectangle(r, br, stroke);
        br->Release();
    }

    void DrawLine(float x0, float y0, float x1, float y1, D2D1_COLOR_F col, float stroke = 1.5f) {
        if (!rt_) return;
        ID2D1SolidColorBrush* br = nullptr;
        rt_->CreateSolidColorBrush(col, &br);
        if (!br) return;
        rt_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), br, stroke);
        br->Release();
    }

    void FillCircle(float cx, float cy, float r, D2D1_COLOR_F col) {
        if (!rt_) return;
        ID2D1SolidColorBrush* br = nullptr;
        rt_->CreateSolidColorBrush(col, &br);
        if (!br) return;
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br);
        br->Release();
    }

    void StrokeCircle(float cx, float cy, float r, D2D1_COLOR_F col, float stroke = 1.5f) {
        if (!rt_) return;
        ID2D1SolidColorBrush* br = nullptr;
        rt_->CreateSolidColorBrush(col, &br);
        if (!br) return;
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br, stroke);
        br->Release();
    }

#ifdef DrawText
#undef DrawText
#endif
    void DrawTextUtf8(const std::string& s, float x, float y, float w, float h,
                      IDWriteTextFormat* fmt, D2D1_COLOR_F col, bool centerH = false, bool centerV = false, bool rightAlign = false) {
        if (!rt_ || !fmt || s.empty()) return;
        std::wstring ws(s.begin(), s.end());
        fmt->SetTextAlignment(centerH ? DWRITE_TEXT_ALIGNMENT_CENTER
                                      : (rightAlign ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING));
        fmt->SetParagraphAlignment(centerV ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        ID2D1SolidColorBrush* br = nullptr;
        rt_->CreateSolidColorBrush(col, &br);
        if (!br) return;
        rt_->DrawText(ws.c_str(), static_cast<UINT32>(ws.size()), fmt, D2D1::RectF(x, y, x + w, y + h), br);
        br->Release();
    }

private:
    ID2D1Factory* d2d_factory_{nullptr};
    IDWriteFactory* dw_factory_{nullptr};
    ID2D1RenderTarget* rt_{nullptr};
    IDWriteTextFormat* fmt_tab_{nullptr};
    IDWriteTextFormat* fmt_title_{nullptr};
    IDWriteTextFormat* fmt_huge_{nullptr};
    IDWriteTextFormat* fmt_body_{nullptr};
    IDWriteTextFormat* fmt_mono_{nullptr};
};

class TexturedQuadPass {
public:
    bool Init(ID3D11Device* dev) {
        static constexpr const char* kQuadHLSL = R"(
Texture2D tex0 : register(t0);
SamplerState samp0 : register(s0);
struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
PSIn VSMain(VSIn i) { PSIn o; o.pos = float4(i.pos, 0.0f, 1.0f); o.uv = i.uv; return o; }
float4 PSMain(PSIn i) : SV_TARGET { return tex0.Sample(samp0, i.uv); }
)";
        ID3DBlob* vsb = nullptr;
        ID3DBlob* psb = nullptr;
        D3DCompile(kQuadHLSL, std::strlen(kQuadHLSL), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsb, nullptr);
        D3DCompile(kQuadHLSL, std::strlen(kQuadHLSL), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psb, nullptr);
        if (!vsb || !psb) return false;
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps_);
        D3D11_INPUT_ELEMENT_DESC ied[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        dev->CreateInputLayout(ied, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout_);
        vsb->Release();
        psb->Release();

        D3D11_BUFFER_DESC vbd{};
        vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.ByteWidth = 6 * 16;
        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&vbd, nullptr, &vb_);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, &samp_);
        return vs_ && ps_ && layout_ && vb_ && samp_;
    }

    void Draw(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv,
              float x, float y, float w, float h, int winW, int winH) {
        if (!ctx || !srv || !vb_) return;
        float x0 = (x / static_cast<float>(winW)) * 2.0f - 1.0f;
        float x1 = ((x + w) / static_cast<float>(winW)) * 2.0f - 1.0f;
        float y0 = 1.0f - (y / static_cast<float>(winH)) * 2.0f;
        float y1 = 1.0f - ((y + h) / static_cast<float>(winH)) * 2.0f;
        const float verts[24] = {
            x0, y0, 0.0f, 0.0f,
            x1, y0, 1.0f, 0.0f,
            x1, y1, 1.0f, 1.0f,
            x0, y0, 0.0f, 0.0f,
            x1, y1, 1.0f, 1.0f,
            x0, y1, 0.0f, 1.0f
        };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(vb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, verts, sizeof(verts));
            ctx->Unmap(vb_, 0);
        }
        UINT stride = 16, off = 0;
        ctx->IASetInputLayout(layout_);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb_, &stride, &off);
        ctx->VSSetShader(vs_, nullptr, 0);
        ctx->PSSetShader(ps_, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->PSSetSamplers(0, 1, &samp_);
        ctx->Draw(6, 0);
    }

    void Shutdown() {
        if (samp_) { samp_->Release(); samp_ = nullptr; }
        if (vb_) { vb_->Release(); vb_ = nullptr; }
        if (layout_) { layout_->Release(); layout_ = nullptr; }
        if (ps_) { ps_->Release(); ps_ = nullptr; }
        if (vs_) { vs_->Release(); vs_ = nullptr; }
    }

private:
    ID3D11VertexShader* vs_{nullptr};
    ID3D11PixelShader* ps_{nullptr};
    ID3D11InputLayout* layout_{nullptr};
    ID3D11Buffer* vb_{nullptr};
    ID3D11SamplerState* samp_{nullptr};
};

} // namespace cs2::sandbox
