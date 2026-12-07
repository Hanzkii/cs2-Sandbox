#pragma once

// ============================================================================
// First-Person Weapon Viewmodel & Textured World Material Manager (D3D11)
// Loads CS2 .vmdl_c weapon meshes (AK-47, M4A1-S) and .vtex_c textures from
// pak01_dir.vpk, plus map .vtex_c textures for textured world rendering.
// ============================================================================

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <d3d11.h>

#include "../game/client/viewmatrix.h"
#include "resources/vmdl_mesh_loader.hpp"
#include "resources/vtex_decoder.hpp"
#include "panorama_d2d.hpp"
#include "vpk_reader.hpp"

namespace cs2::sandbox {

struct TexturedVertex {
    float x, y, z;
    float nx, ny, nz;
    float u, v;
    float r, g, b, a;
    std::uint32_t boneIdx[4]{0, 0, 0, 0};
    float boneWt[4]{1.0f, 0.0f, 0.0f, 0.0f};
};

struct SubmeshDraw {
    UINT start_index{0};
    UINT index_count{0};
    ID3D11ShaderResourceView* srv{nullptr};
};

struct WeaponViewmodel {
    std::string name;
    ID3D11Buffer* vb{nullptr};
    ID3D11Buffer* ib{nullptr};
    UINT index_count{0};
    ID3D11ShaderResourceView* srv{nullptr};
    std::vector<SubmeshDraw> submeshes;
    std::unordered_map<std::string, ID3D11ShaderResourceView*> mat_srvs;
    std::vector<cs2::resourcesystem::VmdlBone> bones;
    std::string tex_debug{"none"};
    std::size_t vert_count{0};
    std::size_t nz_uv_count{0};
    std::uint32_t submesh_count{0};
    bool has_skinning{false};
    cs2::client::Vector3 bbox_min{};
    cs2::client::Vector3 bbox_max{};
    HRESULT vb_hr{S_OK};
    HRESULT ib_hr{S_OK};
    bool valid{false};

    void Draw(ID3D11DeviceContext* ctx, bool bindTextures = true) const {
        if (!ctx || !vb || !ib || index_count == 0) return;
        if (!submeshes.empty()) {
            for (const auto& sm : submeshes) {
                if (sm.index_count == 0) continue;
                if (bindTextures) {
                    ID3D11ShaderResourceView* s = sm.srv ? sm.srv : srv;
                    if (s) ctx->PSSetShaderResources(0, 1, &s);
                }
                ctx->DrawIndexed(sm.index_count, sm.start_index, 0);
            }
        } else {
            if (bindTextures && srv) ctx->PSSetShaderResources(0, 1, &srv);
            ctx->DrawIndexed(index_count, 0, 0);
        }
    }

    void Release() {
        if (vb) { vb->Release(); vb = nullptr; }
        if (ib) { ib->Release(); ib = nullptr; }
        for (auto& kv : mat_srvs) {
            if (kv.second) kv.second->Release();
        }
        mat_srvs.clear();
        submeshes.clear();
        bones.clear();
        if (srv) { srv->Release(); srv = nullptr; }
        index_count = 0;
        vert_count = 0;
        nz_uv_count = 0;
        tex_debug = "none";
        valid = false;
    }
};

inline ID3D11ShaderResourceView* CreateFallbackCheckerSrv(ID3D11Device* dev,
                                                          std::uint8_t r0, std::uint8_t g0, std::uint8_t b0,
                                                          std::uint8_t r1, std::uint8_t g1, std::uint8_t b1) {
    if (!dev) return nullptr;
    constexpr int W = 64, H = 64;
    std::vector<std::uint8_t> px(W * H * 4);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            bool border = (x == 0 || y == 0 || x == W - 1 || y == H - 1);
            bool chk = ((x / 16) + (y / 16)) & 1;
            std::size_t idx = static_cast<std::size_t>((y * W + x) * 4);
            if (border) {
                px[idx + 0] = static_cast<std::uint8_t>(std::min(255, r0 + 45));
                px[idx + 1] = static_cast<std::uint8_t>(std::min(255, g0 + 45));
                px[idx + 2] = static_cast<std::uint8_t>(std::min(255, b0 + 45));
            } else {
                px[idx + 0] = chk ? r0 : r1;
                px[idx + 1] = chk ? g0 : g1;
                px[idx + 2] = chk ? b0 : b1;
            }
            px[idx + 3] = 255;
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = px.data();
    sd.SysMemPitch = W * 4;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, &sd, &tex)) || !tex) return nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    dev->CreateShaderResourceView(tex, nullptr, &srv);
    tex->Release();
    return srv;
}

inline WeaponViewmodel LoadWeaponViewmodel(ID3D11Device* dev,
                                           const std::string& pak_dir_vpk,
                                           const std::string& vmdl_rel_path,
                                           const std::string& display_name,
                                           std::uint8_t fallback_r,
                                           std::uint8_t fallback_g,
                                           std::uint8_t fallback_b,
                                           bool firstperson_only = false) {
    WeaponViewmodel vm;
    vm.name = display_name;
    if (!dev || pak_dir_vpk.empty()) return vm;

    auto raw = ExtractVpkEntry(pak_dir_vpk, vmdl_rel_path);
    if (raw.empty()) return vm;

    auto mesh = cs2::resourcesystem::LoadVmdlMesh(raw, display_name, firstperson_only);
    if (!mesh.valid) return vm;

    std::vector<TexturedVertex> verts(mesh.vertices.size());
    vm.bbox_min = {1e9f, 1e9f, 1e9f};
    vm.bbox_max = {-1e9f, -1e9f, -1e9f};
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const auto& s = mesh.vertices[i];
        if (s.px < vm.bbox_min.x) vm.bbox_min.x = s.px; if (s.px > vm.bbox_max.x) vm.bbox_max.x = s.px;
        if (s.py < vm.bbox_min.y) vm.bbox_min.y = s.py; if (s.py > vm.bbox_max.y) vm.bbox_max.y = s.py;
        if (s.pz < vm.bbox_min.z) vm.bbox_min.z = s.pz; if (s.pz > vm.bbox_max.z) vm.bbox_max.z = s.pz;
        if (std::abs(s.u) > 1e-4f || std::abs(s.v) > 1e-4f) ++vm.nz_uv_count;
        if (s.has_skinning) vm.has_skinning = true;
        verts[i] = {s.px, s.py, s.pz, s.nx, s.ny, s.nz, s.u, s.v, 1.0f, 1.0f, 1.0f, 1.0f,
                    {s.bone_idx[0], s.bone_idx[1], s.bone_idx[2], s.bone_idx[3]},
                    {s.bone_wt[0], s.bone_wt[1], s.bone_wt[2], s.bone_wt[3]}};
    }
    vm.submesh_count = mesh.submesh_count;

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = static_cast<UINT>(verts.size() * sizeof(TexturedVertex));
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd{verts.data(), 0, 0};
    vm.vb_hr = dev->CreateBuffer(&vbd, &vsd, &vm.vb);
    if (FAILED(vm.vb_hr) || !vm.vb) return vm;

    D3D11_BUFFER_DESC ibd{};
    ibd.ByteWidth = static_cast<UINT>(mesh.indices.size() * sizeof(std::uint32_t));
    ibd.Usage = D3D11_USAGE_IMMUTABLE;
    ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA isd{mesh.indices.data(), 0, 0};
    vm.ib_hr = dev->CreateBuffer(&ibd, &isd, &vm.ib);
    if (FAILED(vm.ib_hr) || !vm.ib) {
        vm.Release();
        return vm;
    }
    vm.index_count = static_cast<UINT>(mesh.indices.size());
    vm.vert_count = mesh.vertices.size();
    vm.bones = std::move(mesh.bones);

    auto loadMatSrv = [&](const std::string& mp) -> ID3D11ShaderResourceView* {
        if (mp.empty()) return nullptr;
        auto it = vm.mat_srvs.find(mp);
        if (it != vm.mat_srvs.end()) return it->second;
        ID3D11ShaderResourceView* res = nullptr;
        auto vmat = ExtractVpkEntry(pak_dir_vpk, mp);
        auto vtex_path = cs2::resourcesystem::FindDiffuseVtexFromVmat(vmat);
        if (!vtex_path.empty()) {
            auto vtex_raw = ExtractVpkEntry(pak_dir_vpk, vtex_path);
            auto decoded = cs2::resourcesystem::ParseVtexResource(vtex_raw);
            if (decoded.valid && decoded.width >= 32) {
                res = CreateSrvFromVtex(dev, decoded);
                if (res && vm.tex_debug == "none") {
                    vm.tex_debug = vtex_path + " (" + std::to_string(decoded.width) + "x" + std::to_string(decoded.height) + ")";
                }
            }
        }
        vm.mat_srvs.emplace(mp, res);
        return res;
    };

    for (const auto& dc : mesh.draw_calls) {
        if (dc.index_count == 0) continue;
        ID3D11ShaderResourceView* dsrv = loadMatSrv(dc.material_path);
        vm.submeshes.push_back({dc.start_index, dc.index_count, dsrv});
        if (!vm.srv && dsrv) vm.srv = dsrv;
    }

    // Try loading diffuse .vtex_c from the model's .vmat_c materials (preferring model-specific HD textures over shared/eyes)
    auto isSecondaryCharMat = [](const std::string& mp) {
        return mp.find("eyeball") != std::string::npos || mp.find("eyes/") != std::string::npos ||
               mp.find("teeth") != std::string::npos || mp.find("lashes") != std::string::npos ||
               mp.find("hair") != std::string::npos || mp.find("shadow") != std::string::npos;
    };
    std::vector<std::string> ordered_mats;
    for (const auto& mp : mesh.material_paths) {
        if ((mp.find("weapons/models/") != std::string::npos || mp.find("agents/models/") != std::string::npos || mp.find("characters/models/") != std::string::npos) &&
            mp.find("shared/") == std::string::npos && mp.find("bare_arm") == std::string::npos && !isSecondaryCharMat(mp))
            ordered_mats.push_back(mp);
    }
    for (const auto& mp : mesh.material_paths) {
        if (!isSecondaryCharMat(mp) && std::find(ordered_mats.begin(), ordered_mats.end(), mp) == ordered_mats.end())
            ordered_mats.push_back(mp);
    }
    for (const auto& mp : mesh.material_paths) {
        if (std::find(ordered_mats.begin(), ordered_mats.end(), mp) == ordered_mats.end())
            ordered_mats.push_back(mp);
    }
    for (const auto& mp : ordered_mats) {
        auto vmat = ExtractVpkEntry(pak_dir_vpk, mp);
        auto vtex_path = cs2::resourcesystem::FindDiffuseVtexFromVmat(vmat);
        if (!vtex_path.empty()) {
            auto vtex_raw = ExtractVpkEntry(pak_dir_vpk, vtex_path);
            auto decoded = cs2::resourcesystem::ParseVtexResource(vtex_raw);
            if (decoded.valid && decoded.width >= 64) {
                vm.srv = CreateSrvFromVtex(dev, decoded);
                if (vm.srv) {
                    vm.tex_debug = vtex_path + " (" + std::to_string(decoded.width) + "x" + std::to_string(decoded.height) + ")";
                    break;
                }
            }
        }
    }
    if (!vm.srv) {
        vm.tex_debug = "FALLBACK_CHECKER";
        vm.srv = CreateFallbackCheckerSrv(dev, fallback_r, fallback_g, fallback_b,
                                          static_cast<std::uint8_t>(fallback_r * 3 / 4),
                                          static_cast<std::uint8_t>(fallback_g * 3 / 4),
                                          static_cast<std::uint8_t>(fallback_b * 3 / 4));
    } else {
        // Ensure vm.srv isn't double-released if it points into mat_srvs
        bool inCache = false;
        for (const auto& kv : vm.mat_srvs) {
            if (kv.second == vm.srv) { inCache = true; break; }
        }
        if (inCache) {
            // Keep ownership in mat_srvs; AddRef so Release() can safely Release() both
            vm.srv->AddRef();
        }
    }

    vm.valid = true;
    return vm;
}

inline ID3D11ShaderResourceView* LoadMapWallFloorTexture(ID3D11Device* dev,
                                                         const std::string& map_vpk_path,
                                                         const std::string& pak_dir_vpk,
                                                         bool prefer_floor,
                                                         std::string* out_tex_name = nullptr) {
    if (!dev || map_vpk_path.empty()) return nullptr;
    auto tryVtex = [&](const std::string& vpk, const std::string& vtex_path) -> ID3D11ShaderResourceView* {
        if (vpk.empty() || vtex_path.empty()) return nullptr;
        auto raw = ExtractVpkEntry(vpk, vtex_path);
        if (raw.empty()) return nullptr;
        auto dec = cs2::resourcesystem::ParseVtexResource(raw);
        if (dec.valid && dec.width >= 128 && dec.height >= 128) {
            auto* srv = CreateSrvFromVtex(dev, dec);
            if (srv && out_tex_name) *out_tex_name = vtex_path;
            return srv;
        }
        return nullptr;
    };

    // 1. Direct _color .vtex_c inside map VPK (never load heightmaps, skyboxes, normals, or lightmaps as diffuse)
    auto entries = ListVpkEntries(map_vpk_path, ".vtex_c");
    for (const auto& e : entries) {
        if (e.path.find("_color") == std::string::npos) continue;
        if (e.path.find("_normal") != std::string::npos ||
            e.path.find("_rough") != std::string::npos ||
            e.path.find("_ao") != std::string::npos ||
            e.path.find("height") != std::string::npos ||
            e.path.find("skybox") != std::string::npos ||
            e.path.find("lightmap") != std::string::npos ||
            e.path.find("panorama/") != std::string::npos ||
            e.path.find("default/") != std::string::npos) {
            continue;
        }
        bool is_floor_name = (e.path.find("floor") != std::string::npos ||
                              e.path.find("tile") != std::string::npos ||
                              e.path.find("ground") != std::string::npos ||
                              e.path.find("cobble") != std::string::npos ||
                              e.path.find("concrete") != std::string::npos);
        if (prefer_floor && !is_floor_name) continue;
        if (!prefer_floor && is_floor_name) continue;
        if (auto* srv = tryVtex(map_vpk_path, e.path)) return srv;
    }

    // 2. .vmat_c inside map VPK -> resolve diffuse .vtex_c from map VPK or pak01_dir.vpk
    auto vmats = ListVpkEntries(map_vpk_path, ".vmat_c");
    for (const auto& m : vmats) {
        bool is_floor_name = (m.path.find("floor") != std::string::npos ||
                              m.path.find("tile") != std::string::npos ||
                              m.path.find("ground") != std::string::npos ||
                              m.path.find("cobble") != std::string::npos ||
                              m.path.find("concrete") != std::string::npos);
        if (prefer_floor && !is_floor_name) continue;
        if (!prefer_floor && is_floor_name) continue;
        auto vmatRaw = ExtractVpkEntry(map_vpk_path, m.path);
        auto vtPath = cs2::resourcesystem::FindDiffuseVtexFromVmat(vmatRaw);
        if (auto* srv = tryVtex(map_vpk_path, vtPath)) return srv;
        if (auto* srv = tryVtex(pak_dir_vpk, vtPath)) return srv;
    }

    // 2b. Worldnode render .vmdl_c RERL inside map VPK -> .vmat_c -> .vtex_c in pak01_dir.vpk (e.g. cs_italy)
    if (!pak_dir_vpk.empty()) {
        auto worldVmdls = ListVpkEntries(map_vpk_path, ".vmdl_c");
        int checked = 0;
        for (const auto& wm : worldVmdls) {
            if (wm.path.find("worldnodes/") == std::string::npos) continue;
            if (++checked > 24) break;
            auto raw = ExtractVpkEntry(map_vpk_path, wm.path);
            auto blocks = cs2::resourcesystem::vmdl_detail::ParseResourceBlocks(raw);
            for (const auto& b : blocks) {
                if (b.tag != "RERL") continue;
                auto refs = cs2::resourcesystem::vmdl_detail::ParseRerl(b.data);
                for (const auto& r : refs) {
                    if (r.size() < 5 || r.substr(r.size() - 5) != ".vmat") continue;
                    std::string vmat_c = r + "_c";
                    bool is_floor_name = (vmat_c.find("floor") != std::string::npos ||
                                          vmat_c.find("tile") != std::string::npos ||
                                          vmat_c.find("ground") != std::string::npos ||
                                          vmat_c.find("cobble") != std::string::npos ||
                                          vmat_c.find("concrete") != std::string::npos ||
                                          vmat_c.find("stone") != std::string::npos);
                    if (prefer_floor && !is_floor_name) continue;
                    if (!prefer_floor && is_floor_name) continue;
                    auto vmatRaw = ExtractVpkEntry(pak_dir_vpk, vmat_c);
                    auto vtPath = cs2::resourcesystem::FindDiffuseVtexFromVmat(vmatRaw);
                    if (auto* srv = tryVtex(pak_dir_vpk, vtPath)) return srv;
                }
            }
        }
    }

    // 3. Fallback: any valid world _color .vtex_c in map VPK (excluding lightmaps/panorama/default)
    for (const auto& e : entries) {
        if (e.path.find("_color") == std::string::npos) continue;
        if (e.path.find("lightmap") != std::string::npos ||
            e.path.find("panorama/") != std::string::npos ||
            e.path.find("default/") != std::string::npos ||
            e.path.find("height") != std::string::npos) {
            continue;
        }
        if (auto* srv = tryVtex(map_vpk_path, e.path)) return srv;
    }
    return nullptr;
}

struct WorldRenderBatch {
    ID3D11Buffer* vb{nullptr};
    ID3D11Buffer* ib{nullptr};
    UINT index_count{0};
    ID3D11ShaderResourceView* srv{nullptr};
    std::string material_name;

    void Release() {
        if (vb) { vb->Release(); vb = nullptr; }
        if (ib) { ib->Release(); ib = nullptr; }
        index_count = 0;
        srv = nullptr;
    }
};

struct WorldVisualScene {
    std::vector<WorldRenderBatch> batches;
    std::vector<ID3D11ShaderResourceView*> owned_srvs;
    std::size_t total_tris{0};

    void Release() {
        for (auto& b : batches) b.Release();
        batches.clear();
        for (auto* s : owned_srvs) if (s) s->Release();
        owned_srvs.clear();
        total_tris = 0;
    }
};

inline WorldVisualScene LoadWorldnodeVisualBatches(ID3D11Device* dev,
                                                    const std::string& map_vpk_path,
                                                    const std::string& pak_dir_vpk,
                                                    ID3D11ShaderResourceView* fallback_srv) {
    WorldVisualScene scene;
    if (!dev || map_vpk_path.empty()) return scene;

    auto worldVmdls = ListVpkEntries(map_vpk_path, ".vmdl_c");
    std::unordered_map<std::string, ID3D11ShaderResourceView*> vmatCache;
    struct Bucket {
        ID3D11ShaderResourceView* srv{nullptr};
        std::string matName;
        std::vector<TexturedVertex> verts;
        std::vector<std::uint32_t> idxs;
    };
    std::unordered_map<ID3D11ShaderResourceView*, std::size_t> srvToBucket;
    std::vector<Bucket> buckets;

    auto resolveMatSrv = [&](const std::string& vmatPath) -> ID3D11ShaderResourceView* {
        auto it = vmatCache.find(vmatPath);
        if (it != vmatCache.end()) return it->second;

        ID3D11ShaderResourceView* srv = nullptr;
        auto vmatRaw = ExtractVpkEntry(map_vpk_path, vmatPath);
        if (vmatRaw.empty() && !pak_dir_vpk.empty()) vmatRaw = ExtractVpkEntry(pak_dir_vpk, vmatPath);
        if (!vmatRaw.empty()) {
            auto vtPath = cs2::resourcesystem::FindDiffuseVtexFromVmat(vmatRaw);
            if (!vtPath.empty() && vtPath.find("lightmap") == std::string::npos &&
                vtPath.find("skybox") == std::string::npos && vtPath.find("default/") == std::string::npos) {
                auto vtRaw = ExtractVpkEntry(map_vpk_path, vtPath);
                if (vtRaw.empty() && !pak_dir_vpk.empty()) vtRaw = ExtractVpkEntry(pak_dir_vpk, vtPath);
                if (!vtRaw.empty()) {
                    auto dec = cs2::resourcesystem::ParseVtexResource(vtRaw);
                    if (dec.valid && dec.width >= 32) {
                        srv = CreateSrvFromVtex(dev, dec);
                        if (srv) scene.owned_srvs.push_back(srv);
                    }
                }
            }
        }
        vmatCache[vmatPath] = srv;
        return srv;
    };

    int loadedNodes = 0;
    for (const auto& wm : worldVmdls) {
        if (wm.path.find("worldnodes/") == std::string::npos) continue;
        if (++loadedNodes > 96) break;
        auto raw = ExtractVpkEntry(map_vpk_path, wm.path);
        if (raw.empty()) continue;
        auto mesh = cs2::resourcesystem::LoadVmdlMesh(raw, wm.path);
        if (!mesh.valid || mesh.vertices.empty() || mesh.indices.empty()) continue;

        ID3D11ShaderResourceView* chosenSrv = nullptr;
        std::string chosenMat = "fallback";
        for (const auto& mp : mesh.material_paths) {
            if (mp.find("skybox") != std::string::npos || mp.find("toolsnodraw") != std::string::npos ||
                mp.find("toolsclip") != std::string::npos || mp.find("toolstrigger") != std::string::npos ||
                mp.find("lightmap") != std::string::npos) {
                continue;
            }
            if (auto* s = resolveMatSrv(mp)) {
                chosenSrv = s;
                chosenMat = mp;
                break;
            }
        }
        if (!chosenSrv) chosenSrv = fallback_srv;
        if (!chosenSrv) continue;

        auto bit = srvToBucket.find(chosenSrv);
        std::size_t bIdx = 0;
        if (bit == srvToBucket.end()) {
            bIdx = buckets.size();
            srvToBucket[chosenSrv] = bIdx;
            buckets.push_back({chosenSrv, chosenMat, {}, {}});
        } else {
            bIdx = bit->second;
        }
        auto& bk = buckets[bIdx];
        const std::uint32_t baseV = static_cast<std::uint32_t>(bk.verts.size());
        bk.verts.reserve(bk.verts.size() + mesh.vertices.size());
        for (const auto& v : mesh.vertices) {
            bk.verts.push_back({v.px, v.py, v.pz, v.nx, v.ny, v.nz, v.u, v.v, 1.0f, 1.0f, 1.0f, 1.0f});
        }
        bk.idxs.reserve(bk.idxs.size() + mesh.indices.size());
        for (std::uint32_t idx : mesh.indices) {
            bk.idxs.push_back(baseV + idx);
        }
    }

    for (auto& bk : buckets) {
        if (bk.verts.empty() || bk.idxs.empty()) continue;
        WorldRenderBatch batch;
        batch.srv = bk.srv;
        batch.material_name = bk.matName;
        batch.index_count = static_cast<UINT>(bk.idxs.size());
        D3D11_BUFFER_DESC vbd{};
        vbd.ByteWidth = static_cast<UINT>(bk.verts.size() * sizeof(TexturedVertex));
        vbd.Usage = D3D11_USAGE_IMMUTABLE;
        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vsd{bk.verts.data(), 0, 0};
        if (FAILED(dev->CreateBuffer(&vbd, &vsd, &batch.vb)) || !batch.vb) continue;

        D3D11_BUFFER_DESC ibd{};
        ibd.ByteWidth = static_cast<UINT>(bk.idxs.size() * sizeof(std::uint32_t));
        ibd.Usage = D3D11_USAGE_IMMUTABLE;
        ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd{bk.idxs.data(), 0, 0};
        if (FAILED(dev->CreateBuffer(&ibd, &isd, &batch.ib)) || !batch.ib) {
            batch.Release();
            continue;
        }
        scene.total_tris += bk.idxs.size() / 3;
        scene.batches.push_back(batch);
    }
    return scene;
}

} // namespace cs2::sandbox
