#pragma once

// ============================================================================
// Source 2 Clean-Room .vmdl_c & .vmat_c Mesh + Texture Loader
// Extracts MVTX/MIDX (MeshOptimizer compressed) geometry and RERL material
// diffuse .vtex_c paths from CS2 compiled models (pak01_dir.vpk / map VPKs).
// ============================================================================

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "../../game/resourcesystem/kv3_parser.h"
#include "../../game/meshsystem/meshopt_decoder.hpp"
#include "zstd_decoder.hpp"

namespace cs2::resourcesystem {

struct VmdlVertex {
    float px{0.0f}, py{0.0f}, pz{0.0f};
    float nx{0.0f}, ny{0.0f}, nz{1.0f};
    float u{0.0f}, v{0.0f};
    std::uint8_t bone_idx[4]{0, 0, 0, 0};
    float bone_wt[4]{1.0f, 0.0f, 0.0f, 0.0f};
    bool has_skinning{false};
};

struct VmdlBone {
    std::string name;
    std::int32_t parent{-1};
    float pos[3]{0.0f, 0.0f, 0.0f};
    float rot[4]{0.0f, 0.0f, 0.0f, 1.0f}; // x, y, z, w
};

struct VmdlSubmeshDrawCall {
    std::uint32_t start_index{0};
    std::uint32_t index_count{0};
    std::string material_path;
};

struct VmdlMeshData {
    bool valid{false};
    std::string model_name;
    std::vector<VmdlVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<VmdlSubmeshDrawCall> draw_calls;
    std::vector<std::string> material_paths; // .vmat paths from RERL
    std::vector<VmdlBone> bones;
    std::uint32_t submesh_count{0};
};

namespace vmdl_detail {

struct BlockSpan {
    std::string tag;
    std::span<const std::uint8_t> data;
};

inline std::vector<BlockSpan> ParseResourceBlocks(std::span<const std::uint8_t> raw) {
    std::vector<BlockSpan> out;
    if (raw.size() < 16) return out;
    std::uint32_t boff = 0, bcnt = 0;
    std::memcpy(&boff, raw.data() + 8, 4);
    std::memcpy(&bcnt, raw.data() + 12, 4);
    std::size_t tpos = 8 + boff;
    for (std::uint32_t i = 0; i < bcnt; ++i) {
        if (tpos + 12 > raw.size()) break;
        char tag[5]{};
        std::memcpy(tag, raw.data() + tpos, 4);
        std::int32_t rel = 0, bsz = 0;
        std::memcpy(&rel, raw.data() + tpos + 4, 4);
        std::memcpy(&bsz, raw.data() + tpos + 8, 4);
        std::size_t abs_off = tpos + 4 + static_cast<std::size_t>(rel);
        if (bsz > 0 && abs_off + static_cast<std::size_t>(bsz) <= raw.size()) {
            out.push_back({std::string(tag, 4), raw.subspan(abs_off, static_cast<std::size_t>(bsz))});
        }
        tpos += 12;
    }
    return out;
}

inline std::vector<std::string> ParseRerl(std::span<const std::uint8_t> rerl) {
    std::vector<std::string> out;
    if (rerl.size() < 8) return out;
    std::uint32_t off = 0, cnt = 0;
    std::memcpy(&off, rerl.data(), 4);
    std::memcpy(&cnt, rerl.data() + 4, 4);
    for (std::uint32_t i = 0; i < cnt; ++i) {
        std::size_t ep = static_cast<std::size_t>(off) + static_cast<std::size_t>(i) * 16;
        if (ep + 12 > rerl.size()) break;
        std::int32_t srel = 0;
        std::memcpy(&srel, rerl.data() + ep + 8, 4);
        std::size_t sp = ep + 8 + static_cast<std::size_t>(srel);
        if (sp < rerl.size()) {
            const char* s = reinterpret_cast<const char*>(rerl.data() + sp);
            std::size_t len = strnlen(s, rerl.size() - sp);
            out.emplace_back(s, len);
        }
    }
    return out;
}

inline bool DecompressKv3V5(std::span<const std::uint8_t> blk,
                             std::vector<std::uint8_t>& s1,
                             std::vector<std::uint8_t>& s2) {
    if (blk.size() < 120) return false;
    std::uint32_t magic = 0, comp = 0;
    std::memcpy(&magic, blk.data(), 4);
    std::memcpy(&comp, blk.data() + 0x14, 4);
    if (magic != 0x4B563305U) return false;

    std::uint32_t u1 = 0, c1 = 0, u2 = 0, c2 = 0;
    std::memcpy(&u1, blk.data() + 0x48, 4);
    std::memcpy(&c1, blk.data() + 0x4C, 4);
    std::memcpy(&u2, blk.data() + 0x50, 4);
    std::memcpy(&c2, blk.data() + 0x54, 4);
    if (u1 > 16 * 1024 * 1024 || u2 > 64 * 1024 * 1024) return false;

    if (comp == 0) {
        if (120 + u1 + u2 > blk.size()) return false;
        s1.assign(blk.begin() + 120, blk.begin() + 120 + u1);
        s2.assign(blk.begin() + 120 + u1, blk.begin() + 120 + u1 + u2);
        return true;
    } else if (comp == 1) {
        if (120 + c1 + c2 > blk.size()) return false;
        s1.resize(u1);
        s2.resize(u2);
        if (u1 > 0 && !CLZ4Codec::Decompress(blk.subspan(120, c1), s1)) return false;
        if (u2 > 0 && !CLZ4Codec::Decompress(blk.subspan(120 + c1, c2), s2)) return false;
        return true;
    } else if (comp == 2) {
        std::size_t used1 = 0;
        if (!zstd::DecompressFrame(blk.subspan(120), s1, &used1)) return false;
        if (u2 > 0 && 120 + used1 < blk.size()) {
            if (!zstd::DecompressFrame(blk.subspan(120 + used1), s2)) return false;
        }
        return true;
    }
    return false;
}

inline float HalfToFloat(std::uint16_t h) noexcept {
    std::uint32_t sign = (static_cast<std::uint32_t>(h & 0x8000U)) << 16;
    std::uint32_t exp = (h >> 10) & 0x1FU;
    std::uint32_t mant = h & 0x3FFU;
    std::uint32_t f = 0;
    if (exp == 0) {
        if (mant == 0) f = sign;
        else {
            while ((mant & 0x400U) == 0) { mant <<= 1; --exp; }
            ++exp;
            mant &= ~0x400U;
            f = sign | ((exp + 112U) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000U | (mant << 13);
    } else {
        f = sign | ((exp + 112U) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, 4);
    return out;
}

struct CtrlBufferDesc {
    std::uint32_t block_index{0};
    std::uint32_t elem_count{0};
    std::uint32_t elem_size{0};
    std::int32_t pos_offset{0};
    std::int32_t uv_offset{-1};
    std::int32_t uv_format{0};
    std::int32_t norm_offset{-1};
    std::int32_t blend_idx_offset{-1};
    std::int32_t blend_wt_offset{-1};
    std::int32_t slot{0};
    std::string mesh_name;
};

inline bool ParseCtrlBuffers(std::span<const std::uint8_t> ctrl_blk,
                             std::vector<CtrlBufferDesc>& out_vbs,
                             std::vector<CtrlBufferDesc>& out_ibs) {
    std::vector<std::uint8_t> s1, s2;
    if (!DecompressKv3V5(ctrl_blk, s1, s2)) return false;

    std::uint32_t str_bytes = 0, c1b = 0, c4b = 0;
    std::memcpy(&str_bytes, ctrl_blk.data() + 0x1C, 4);
    std::memcpy(&c1b, ctrl_blk.data() + 0x58, 4);
    std::memcpy(&c4b, ctrl_blk.data() + 0x60, 4);
    if (str_bytes > s1.size()) str_bytes = static_cast<std::uint32_t>(s1.size());

    std::vector<std::string> strs;
    for (std::size_t p = 0; p < str_bytes;) {
        std::size_t start = p;
        while (p < str_bytes && s1[p] != 0) ++p;
        strs.emplace_back(reinterpret_cast<const char*>(s1.data() + start), p - start);
        if (p < str_bytes) ++p;
    }

    auto findStr = [&](const char* name) -> std::int32_t {
        for (std::size_t i = 0; i < strs.size(); ++i) {
            if (strs[i] == name) return static_cast<std::int32_t>(i);
        }
        return -1;
    };

    const std::int32_t kName = findStr("m_Name");
    const std::int32_t kVB = findStr("m_vertexBuffers");
    const std::int32_t kIB = findStr("m_indexBuffers");
    const std::int32_t kTools = findStr("m_toolsBuffers");
    const std::int32_t kBlockIdx = findStr("m_nBlockIndex");
    const std::int32_t kElemCnt = findStr("m_nElementCount");
    const std::int32_t kElemSz = findStr("m_nElementSizeInBytes");
    const std::int32_t kPos = findStr("POSITION");
    const std::int32_t kUv = findStr("TEXCOORD");
    const std::int32_t kNorm = findStr("NORMAL");
    const std::int32_t kBlendIdx = findStr("BLENDINDICES");
    const std::int32_t kBlendWt = findStr("BLENDWEIGHT");
    const std::int32_t kOffset = findStr("m_nOffset");
    const std::int32_t kFormat = findStr("m_Format");
    const std::int32_t kSemIdx = findStr("m_nSemanticIndex");
    const std::int32_t kSlot = findStr("m_nSlot");
    const std::int32_t kSlotType = findStr("m_nSlotType");
    if (kElemCnt < 0 || kElemSz < 0) return false;

    std::uint32_t obj_hdr_cnt = 0;
    std::memcpy(&obj_hdr_cnt, ctrl_blk.data() + 0x6C, 4);
    std::size_t start_i = (obj_hdr_cnt < c4b) ? obj_hdr_cnt : 0;

    std::size_t p4 = (static_cast<std::size_t>(c1b) + 3) & ~std::size_t(3);
    if (p4 + static_cast<std::size_t>(c4b) * 4 > s2.size()) return false;
    const std::uint32_t* ints = reinterpret_cast<const std::uint32_t*>(s2.data() + p4);

    // Scan KV3 v5 int stream for m_vertexBuffers / m_indexBuffers entries
    enum class Mode { None, VB, IB } mode = Mode::None;
    CtrlBufferDesc cur{};
    bool has_cur = false;
    std::int32_t last_semantic = -1;
    std::string cur_mesh_name;

    auto flush = [&]() {
        if (!has_cur || cur.elem_count == 0 || cur.elem_size == 0) {
            cur = CtrlBufferDesc{};
            has_cur = false;
            return;
        }
        if (cur.pos_offset < 0 || static_cast<std::uint32_t>(cur.pos_offset) + 12 > cur.elem_size) cur.pos_offset = 0;
        cur.mesh_name = cur_mesh_name;
        if (mode == Mode::VB) out_vbs.push_back(cur);
        else if (mode == Mode::IB) out_ibs.push_back(cur);
        cur = CtrlBufferDesc{};
        has_cur = false;
    };

    auto isKnownKey = [&](std::int32_t k) -> bool {
        return k == kName || k == kVB || k == kIB || k == kTools || k == kBlockIdx || k == kElemCnt ||
               k == kElemSz || k == kPos || k == kUv || k == kNorm ||
               k == kBlendIdx || k == kBlendWt || k == kOffset ||
               k == kFormat || k == kSemIdx || k == kSlot || k == kSlotType;
    };

    for (std::size_t i = start_i; i + 1 < c4b; ++i) {
        std::int32_t key = static_cast<std::int32_t>(ints[i]);
        std::uint32_t val = ints[i + 1];
        if (key == kName && val < strs.size() && !isKnownKey(static_cast<std::int32_t>(val))) {
            flush();
            mode = Mode::None;
            cur_mesh_name = strs[val];
            ++i;
        } else if (key == kVB) {
            flush();
            mode = Mode::VB;
        } else if (key == kIB) {
            flush();
            mode = Mode::IB;
        } else if (key == kTools) {
            flush();
            mode = Mode::None;
        } else if (key == kBlockIdx) {
            flush();
            if (static_cast<std::int32_t>(val) != kElemCnt && val < 256) {
                cur.block_index = val;
                ++i;
            } else {
                cur.block_index = 0;
            }
            has_cur = true;
        } else if (key == kElemCnt) {
            cur.elem_count = val;
            has_cur = true;
            ++i;
        } else if (key == kElemSz) {
            if (val > 0 && val <= 128 && static_cast<std::int32_t>(val) != kBlockIdx) {
                cur.elem_size = val;
                ++i;
            } else {
                cur.elem_size = (mode == Mode::IB) ? 2U : 28U;
            }
            has_cur = true;
        } else if (key == kPos || key == kUv || key == kNorm || key == kBlendIdx || key == kBlendWt) {
            last_semantic = key;
        } else if (key == kSemIdx) {
            if (static_cast<std::int32_t>(val) != kFormat && val < 16) ++i;
        } else if (key == kFormat) {
            if (static_cast<std::int32_t>(val) != kOffset && val < 256) {
                if (last_semantic == kUv && cur.uv_format == 0) {
                    cur.uv_format = static_cast<std::int32_t>(val);
                }
                ++i;
            }
        } else if (key == kOffset && last_semantic >= 0) {
            if (static_cast<std::int32_t>(val) != kSlot && static_cast<std::int32_t>(val) != kSlotType && val < 128) {
                if (last_semantic == kPos) cur.pos_offset = static_cast<std::int32_t>(val);
                else if (last_semantic == kUv && cur.uv_offset < 0) cur.uv_offset = static_cast<std::int32_t>(val);
                else if (last_semantic == kNorm && cur.norm_offset < 0) cur.norm_offset = static_cast<std::int32_t>(val);
                else if (last_semantic == kBlendIdx && cur.blend_idx_offset < 0) cur.blend_idx_offset = static_cast<std::int32_t>(val);
                else if (last_semantic == kBlendWt && cur.blend_wt_offset < 0) cur.blend_wt_offset = static_cast<std::int32_t>(val);
                ++i;
            } else {
                if (last_semantic == kPos) cur.pos_offset = 0;
                else if (last_semantic == kUv && cur.uv_offset < 0) cur.uv_offset = 0;
                else if (last_semantic == kNorm && cur.norm_offset < 0) cur.norm_offset = 0;
                else if (last_semantic == kBlendIdx && cur.blend_idx_offset < 0) cur.blend_idx_offset = 0;
                else if (last_semantic == kBlendWt && cur.blend_wt_offset < 0) cur.blend_wt_offset = 0;
            }
            last_semantic = -1;
        } else if (key == kSlot) {
            if (static_cast<std::int32_t>(val) != kSlotType && val < 16) {
                cur.slot = static_cast<std::int32_t>(val);
                ++i;
            }
        }
    }
    flush();
    for (auto& vb : out_vbs) {
        if (vb.uv_offset < 0 && vb.elem_size >= 20) vb.uv_offset = 12;
    }
    return !out_vbs.empty() && !out_ibs.empty();
}

inline void ParseMdatDrawCalls(std::span<const std::uint8_t> mdat_blk,
                                std::uint32_t ib_index_count,
                                std::uint32_t base_out_index,
                                std::vector<VmdlSubmeshDrawCall>& out_calls) {
    std::vector<std::uint8_t> s1, s2;
    if (!DecompressKv3V5(mdat_blk, s1, s2)) return;
    std::uint32_t str_bytes = 0, c1b = 0, c4b = 0, obj_hdr_cnt = 0;
    std::memcpy(&str_bytes, mdat_blk.data() + 0x1C, 4);
    std::memcpy(&c1b, mdat_blk.data() + 0x58, 4);
    std::memcpy(&c4b, mdat_blk.data() + 0x60, 4);
    std::memcpy(&obj_hdr_cnt, mdat_blk.data() + 0x6C, 4);
    if (str_bytes > s1.size()) str_bytes = static_cast<std::uint32_t>(s1.size());

    std::vector<std::string> strs;
    for (std::size_t p = 0; p < str_bytes;) {
        std::size_t st = p;
        while (p < str_bytes && s1[p] != 0) ++p;
        strs.emplace_back(reinterpret_cast<const char*>(s1.data() + st), p - st);
        if (p < str_bytes) ++p;
    }
    auto findStr = [&](const char* name) -> std::int32_t {
        for (std::size_t i = 0; i < strs.size(); ++i) {
            if (strs[i] == name) return static_cast<std::int32_t>(i);
        }
        return -1;
    };

    const std::int32_t kDrawCalls = findStr("m_drawCalls");
    const std::int32_t kStartIdx = findStr("m_nStartIndex");
    const std::int32_t kIdxCnt = findStr("m_nIndexCount");
    const std::int32_t kMat = findStr("m_material");
    const std::int32_t kMat2 = findStr("m_pMaterial");
    const std::int32_t kBones = findStr("m_bones");
    if (kDrawCalls < 0 || kIdxCnt < 0) return;

    std::size_t p4 = (static_cast<std::size_t>(c1b) + 3) & ~std::size_t(3);
    if (p4 + static_cast<std::size_t>(c4b) * 4 > s2.size()) return;
    const std::uint32_t* ints = reinterpret_cast<const std::uint32_t*>(s2.data() + p4);
    std::size_t start_i = (obj_hdr_cnt < c4b) ? obj_hdr_cnt : 0;

    bool in_dc = false;
    std::vector<VmdlSubmeshDrawCall> local_calls;
    VmdlSubmeshDrawCall cur{};
    bool has_cur = false;
    std::uint32_t running_start = 0;

    for (std::size_t i = start_i; i + 1 < c4b; ++i) {
        std::int32_t key = static_cast<std::int32_t>(ints[i]);
        std::uint32_t val = ints[i + 1];
        if (key == kDrawCalls) {
            in_dc = true;
        } else if (in_dc && key == kBones) {
            if (has_cur && cur.index_count > 0) local_calls.push_back(cur);
            break;
        } else if (!in_dc) {
            continue;
        } else if (key == kStartIdx) {
            if (has_cur && cur.index_count > 0) {
                local_calls.push_back(cur);
                running_start += cur.index_count;
                cur = VmdlSubmeshDrawCall{};
            }
            if (static_cast<std::int32_t>(val) != kIdxCnt && val < 2000000) {
                cur.start_index = val;
                ++i;
            } else {
                cur.start_index = running_start;
            }
            has_cur = true;
        } else if (key == kIdxCnt) {
            if (val > 0 && val <= ib_index_count) {
                cur.index_count = val;
                has_cur = true;
                ++i;
            }
        } else if ((key == kMat || key == kMat2) && val < strs.size()) {
            const auto& ms = strs[val];
            if (ms.size() >= 5 && ms.substr(ms.size() - 5) == ".vmat") {
                cur.material_path = ms + "_c";
                has_cur = true;
                ++i;
            }
        }
    }
    if (has_cur && cur.index_count > 0) local_calls.push_back(cur);

    // Match contiguous slice of draw calls belonging to this IB (sum == ib_index_count)
    for (std::size_t s = 0; s < local_calls.size(); ++s) {
        std::uint32_t sum = 0;
        for (std::size_t e = s; e < local_calls.size(); ++e) {
            sum += local_calls[e].index_count;
            if (sum == ib_index_count) {
                std::uint32_t slice_off = 0;
                for (std::size_t k = s; k <= e; ++k) {
                    auto dc = local_calls[k];
                    dc.start_index = base_out_index + slice_off;
                    slice_off += dc.index_count;
                    out_calls.push_back(std::move(dc));
                }
                return;
            }
            if (sum > ib_index_count) break;
        }
    }

    // Prefer non-lenses/non-shadow .vmat if fallback is needed (prefer bodylegs for first part if available)
    std::string fallback_mat;
    for (const auto& s : strs) {
        if (s.size() >= 5 && s.substr(s.size() - 5) == ".vmat") {
            if (s.find("lenses") != std::string::npos || s.find("shadow") != std::string::npos) continue;
            if (fallback_mat.empty() || (base_out_index == 0 && s.find("bodylegs") != std::string::npos)) {
                fallback_mat = s + "_c";
            }
        }
    }
    if (fallback_mat.empty()) {
        for (const auto& s : strs) {
            if (s.size() >= 5 && s.substr(s.size() - 5) == ".vmat") { fallback_mat = s + "_c"; break; }
        }
    }
    out_calls.push_back({base_out_index, ib_index_count, fallback_mat});
}

inline void ParseMdatBones(std::span<const std::uint8_t> mdat_blk,
                           std::vector<VmdlBone>& out_local_bones) {
    out_local_bones.clear();
    std::vector<std::uint8_t> s1, s2;
    if (!DecompressKv3V5(mdat_blk, s1, s2)) return;
    std::uint32_t str_bytes = 0, c1b = 0, c4b = 0, obj_hdr_cnt = 0;
    std::memcpy(&str_bytes, mdat_blk.data() + 0x1C, 4);
    std::memcpy(&c1b, mdat_blk.data() + 0x58, 4);
    std::memcpy(&c4b, mdat_blk.data() + 0x60, 4);
    std::memcpy(&obj_hdr_cnt, mdat_blk.data() + 0x6C, 4);
    if (str_bytes > s1.size()) str_bytes = static_cast<std::uint32_t>(s1.size());

    std::vector<std::string> strs;
    for (std::size_t p = 0; p < str_bytes;) {
        std::size_t st = p;
        while (p < str_bytes && s1[p] != 0) ++p;
        strs.emplace_back(reinterpret_cast<const char*>(s1.data() + st), p - st);
        if (p < str_bytes) ++p;
    }
    auto findStr = [&](const char* name) -> std::int32_t {
        for (std::size_t i = 0; i < strs.size(); ++i) {
            if (strs[i] == name) return static_cast<std::int32_t>(i);
        }
        return -1;
    };

    const std::int32_t kBones = findStr("m_bones");
    const std::int32_t kBoneName = findStr("m_boneName");
    const std::int32_t kParentName = findStr("m_parentName");
    const std::int32_t kBoneParents = findStr("m_boneParents");
    if (kBones < 0 || kBoneName < 0) return;

    std::size_t p4 = (static_cast<std::size_t>(c1b) + 3) & ~std::size_t(3);
    if (p4 + static_cast<std::size_t>(c4b) * 4 > s2.size()) return;
    const std::uint32_t* ints = reinterpret_cast<const std::uint32_t*>(s2.data() + p4);
    std::size_t start_i = (obj_hdr_cnt < c4b) ? obj_hdr_cnt : 0;

    bool in_bones = false;
    std::vector<std::string> parent_names;
    for (std::size_t i = start_i; i + 1 < c4b; ++i) {
        std::int32_t key = static_cast<std::int32_t>(ints[i]);
        std::uint32_t val = ints[i + 1];
        if (key == kBones) {
            in_bones = true;
        } else if (in_bones && key == kBoneParents) {
            break;
        } else if (!in_bones) {
            continue;
        } else if (key == kBoneName && val < strs.size()) {
            VmdlBone b{};
            b.name = strs[val];
            out_local_bones.push_back(std::move(b));
            parent_names.emplace_back();
            ++i;
        } else if (key == kParentName && val < strs.size() && !parent_names.empty()) {
            parent_names.back() = strs[val];
            ++i;
        }
    }
    for (std::size_t bi = 0; bi < out_local_bones.size(); ++bi) {
        if (parent_names[bi].empty()) continue;
        for (std::size_t pi = 0; pi < out_local_bones.size(); ++pi) {
            if (out_local_bones[pi].name == parent_names[bi]) {
                out_local_bones[bi].parent = static_cast<std::int32_t>(pi);
                break;
            }
        }
    }
}

inline void ParseModelSkeletonFromData(std::span<const std::uint8_t> data_blk,
                                       std::vector<VmdlBone>& out_bones) {
    std::vector<std::uint8_t> s1, s2;
    if (!DecompressKv3V5(data_blk, s1, s2)) return;
    std::string_view txt(reinterpret_cast<const char*>(s1.data()), s1.size());
    auto skelPos = txt.find("m_modelSkeleton");
    if (skelPos == std::string_view::npos) return;
    txt = txt.substr(skelPos);

    auto parseStrArray = [&](std::string_view key) -> std::vector<std::string> {
        std::vector<std::string> res;
        auto p = txt.find(key);
        if (p == std::string_view::npos) return res;
        auto lb = txt.find('[', p);
        auto rb = txt.find(']', lb);
        if (lb == std::string_view::npos || rb == std::string_view::npos) return res;
        auto sub = txt.substr(lb + 1, rb - lb - 1);
        std::size_t i = 0;
        while (i < sub.size()) {
            auto q1 = sub.find('"', i);
            if (q1 == std::string_view::npos) break;
            auto q2 = sub.find('"', q1 + 1);
            if (q2 == std::string_view::npos) break;
            res.emplace_back(sub.substr(q1 + 1, q2 - q1 - 1));
            i = q2 + 1;
        }
        return res;
    };

    auto parseIntArray = [&](std::string_view key) -> std::vector<std::int32_t> {
        std::vector<std::int32_t> res;
        auto p = txt.find(key);
        if (p == std::string_view::npos) return res;
        auto lb = txt.find('[', p);
        auto rb = txt.find(']', lb);
        if (lb == std::string_view::npos || rb == std::string_view::npos) return res;
        std::string sub(txt.substr(lb + 1, rb - lb - 1));
        const char* cur = sub.c_str();
        while (*cur) {
            while (*cur && (*cur == ' ' || *cur == ',' || *cur == '\t' || *cur == '\r' || *cur == '\n')) ++cur;
            if (!*cur) break;
            char* endp = nullptr;
            long v = std::strtol(cur, &endp, 10);
            if (endp == cur) break;
            res.push_back(static_cast<std::int32_t>(v));
            cur = endp;
        }
        return res;
    };

    auto parseVecArray = [&](std::string_view key) -> std::vector<float> {
        std::vector<float> res;
        auto p = txt.find(key);
        if (p == std::string_view::npos) return res;
        auto lb = txt.find('[', p);
        if (lb == std::string_view::npos) return res;
        int depth = 0;
        std::size_t rb = lb;
        for (; rb < txt.size(); ++rb) {
            if (txt[rb] == '[') ++depth;
            else if (txt[rb] == ']') { --depth; if (depth == 0) break; }
        }
        if (depth != 0) return res;
        std::string sub(txt.substr(lb + 1, rb - lb - 1));
        const char* cur = sub.c_str();
        while (*cur) {
            while (*cur && (*cur == ' ' || *cur == ',' || *cur == '[' || *cur == ']' || *cur == '\t' || *cur == '\r' || *cur == '\n')) ++cur;
            if (!*cur) break;
            char* endp = nullptr;
            float v = std::strtof(cur, &endp);
            if (endp == cur) { ++cur; continue; }
            res.push_back(v);
            cur = endp;
        }
        return res;
    };

    auto names = parseStrArray("m_boneName");
    auto parents = parseIntArray("m_nParent");
    auto posArr = parseVecArray("m_bonePosParent");
    auto rotArr = parseVecArray("m_boneRotParent");
    if (names.empty()) {
        // Binary KV3 v5 fallback for m_modelSkeleton
        std::uint32_t str_bytes = 0, c1b = 0, c4b = 0, obj_hdr_cnt = 0;
        std::memcpy(&str_bytes, data_blk.data() + 0x1C, 4);
        std::memcpy(&c1b, data_blk.data() + 0x58, 4);
        std::memcpy(&c4b, data_blk.data() + 0x60, 4);
        std::memcpy(&obj_hdr_cnt, data_blk.data() + 0x6C, 4);
        if (str_bytes > s1.size()) str_bytes = static_cast<std::uint32_t>(s1.size());
        std::vector<std::string> strs;
        for (std::size_t p = 0; p < str_bytes;) {
            std::size_t st = p;
            while (p < str_bytes && s1[p] != 0) ++p;
            strs.emplace_back(reinterpret_cast<const char*>(s1.data() + st), p - st);
            if (p < str_bytes) ++p;
        }
        auto findStr = [&](const char* nm) -> std::int32_t {
            for (std::size_t i = 0; i < strs.size(); ++i) {
                if (strs[i] == nm) return static_cast<std::int32_t>(i);
            }
            return -1;
        };
        const std::int32_t kBoneName = findStr("m_boneName");
        const std::int32_t kParent = findStr("m_nParent");
        const std::int32_t kPos = findStr("m_bonePosParent");
        const std::int32_t kRot = findStr("m_boneRotParent");
        std::size_t p4 = (static_cast<std::size_t>(c1b) + 3) & ~std::size_t(3);
        if (kBoneName >= 0 && kParent >= 0 && p4 + static_cast<std::size_t>(c4b) * 4 <= s2.size()) {
            const std::uint32_t* ints = reinterpret_cast<const std::uint32_t*>(s2.data() + p4);
            std::size_t start_i = (obj_hdr_cnt < c4b) ? obj_hdr_cnt : 0;
            for (std::size_t i = start_i; i + 1 < c4b; ++i) {
                std::int32_t key = static_cast<std::int32_t>(ints[i]);
                if (key == kBoneName && names.empty()) {
                    for (std::size_t j = i + 1; j < c4b; ++j) {
                        if (static_cast<std::int32_t>(ints[j]) == kParent) break;
                        if (ints[j] < strs.size()) names.push_back(strs[ints[j]]);
                    }
                } else if (key == kParent && !names.empty() && parents.empty()) {
                    for (std::size_t j = 0; j < names.size() && i + 1 + j < c4b; ++j) {
                        parents.push_back(static_cast<std::int32_t>(ints[i + 1 + j]));
                    }
                } else if (key == kPos && !names.empty() && posArr.empty()) {
                    for (std::size_t j = 0; j < names.size() * 3 && i + 1 + j < c4b; ++j) {
                        float fv = 0.0f;
                        std::memcpy(&fv, &ints[i + 1 + j], 4);
                        posArr.push_back(fv);
                    }
                } else if (key == kRot && !names.empty() && rotArr.empty()) {
                    for (std::size_t j = 0; j < names.size() * 4 && i + 1 + j < c4b; ++j) {
                        float fv = 0.0f;
                        std::memcpy(&fv, &ints[i + 1 + j], 4);
                        rotArr.push_back(fv);
                    }
                }
            }
        }
    }
    out_bones.resize(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        out_bones[i].name = names[i];
        out_bones[i].parent = (i < parents.size()) ? parents[i] : -1;
        if (i * 3 + 2 < posArr.size()) {
            out_bones[i].pos[0] = posArr[i * 3 + 0];
            out_bones[i].pos[1] = posArr[i * 3 + 1];
            out_bones[i].pos[2] = posArr[i * 3 + 2];
        }
        if (i * 4 + 3 < rotArr.size()) {
            out_bones[i].rot[0] = rotArr[i * 4 + 0];
            out_bones[i].rot[1] = rotArr[i * 4 + 1];
            out_bones[i].rot[2] = rotArr[i * 4 + 2];
            out_bones[i].rot[3] = rotArr[i * 4 + 3];
        }
    }
}

} // namespace vmdl_detail

inline VmdlMeshData LoadVmdlMesh(std::span<const std::uint8_t> raw_vmdl, const std::string& name = "", bool firstperson_only = false) {
    VmdlMeshData out;
    out.model_name = name;
    auto blocks = vmdl_detail::ParseResourceBlocks(raw_vmdl);
    if (blocks.empty()) return out;

    std::span<const std::uint8_t> ctrl_blk;
    std::vector<std::pair<std::string, std::span<const std::uint8_t>>> mesh_blks;
    std::vector<std::span<const std::uint8_t>> mvtx_blks;
    std::vector<std::span<const std::uint8_t>> midx_blks;

    for (const auto& b : blocks) {
        if (b.tag == "CTRL") ctrl_blk = b.data;
        else if (b.tag == "MVTX") { mvtx_blks.push_back(b.data); mesh_blks.push_back({b.tag, b.data}); }
        else if (b.tag == "MIDX") { midx_blks.push_back(b.data); mesh_blks.push_back({b.tag, b.data}); }
        else if (b.tag == "DATA") {
            // Skeleton is extracted per-MDAT in MDAT order (matching BLENDINDICES)
        }
        else if (b.tag == "RERL") {
            auto refs = vmdl_detail::ParseRerl(b.data);
            for (const auto& r : refs) {
                if (r.size() >= 5 && r.substr(r.size() - 5) == ".vmat") {
                    out.material_paths.push_back(r + "_c");
                }
            }
        }
    }
    if (ctrl_blk.empty() || mvtx_blks.empty() || midx_blks.empty()) return out;

    std::vector<vmdl_detail::CtrlBufferDesc> vbs, ibs;
    if (!vmdl_detail::ParseCtrlBuffers(ctrl_blk, vbs, ibs)) return out;

    // Collect (vb, ib) pairs: pair every stream-0 VB with its corresponding IB.
    // For thirdperson agent models that also embed firstperson_arms/sleeves, filter by firstperson_only.
    bool has_thirdperson_mesh = false;
    bool has_firstperson_mesh = false;
    for (const auto& v : vbs) {
        if (v.mesh_name.rfind("thirdperson", 0) == 0) has_thirdperson_mesh = true;
        if (v.mesh_name.rfind("firstperson", 0) == 0) has_firstperson_mesh = true;
    }
    struct MeshPair {
        vmdl_detail::CtrlBufferDesc vb;
        vmdl_detail::CtrlBufferDesc ib;
        std::size_t group_start{0};
        std::size_t group_end{0};
    };
    std::vector<MeshPair> pairs;
    std::vector<bool> ib_used(ibs.size(), false);
    for (const auto& v : vbs) {
        if (v.elem_count < 30 || v.elem_size < 16 || v.slot != 0) continue;
        if (firstperson_only) {
            if (has_firstperson_mesh && v.mesh_name.rfind("firstperson", 0) != 0) continue;
        } else {
            if (has_thirdperson_mesh && v.mesh_name.rfind("firstperson", 0) == 0) continue;
        }
        std::size_t found_idx = ibs.size();
        // 1. Exact block_index == v.block_index + 1
        for (std::size_t ii = 0; ii < ibs.size(); ++ii) {
            if (ib_used[ii]) continue;
            const auto& id = ibs[ii];
            if (id.elem_count >= 30 && (id.elem_size == 2 || id.elem_size == 4) &&
                id.block_index == v.block_index + 1) {
                found_idx = ii;
                break;
            }
        }
        // 2. Fallback: same mesh_name and unused IB (handles KV3 v5 INT32_ONE omitted block_index == 1)
        if (found_idx == ibs.size()) {
            for (std::size_t ii = 0; ii < ibs.size(); ++ii) {
                if (ib_used[ii]) continue;
                const auto& id = ibs[ii];
                if (id.elem_count >= 30 && (id.elem_size == 2 || id.elem_size == 4) &&
                    id.mesh_name == v.mesh_name) {
                    auto resolved_id = id;
                    if (resolved_id.block_index == 0 && v.block_index + 1 < blocks.size() &&
                        blocks[v.block_index + 1].tag == "MIDX") {
                        resolved_id.block_index = v.block_index + 1;
                    }
                    ib_used[ii] = true;
                    pairs.push_back({v, resolved_id, 0, blocks.size()});
                    found_idx = ii;
                    break;
                }
            }
            if (found_idx < ibs.size()) continue;
        }
        if (found_idx < ibs.size()) {
            ib_used[found_idx] = true;
            pairs.push_back({v, ibs[found_idx], 0, blocks.size()});
        }
    }
    if (pairs.empty()) {
        pairs.push_back({vbs[0], ibs[0], 0, blocks.size()});
    }

    for (const auto& pair : pairs) {
        const auto& vb = pair.vb;
        const auto& ib = pair.ib;
        const std::size_t expected_bytes = static_cast<std::size_t>(vb.elem_count) * vb.elem_size;
        std::span<const std::uint8_t> mvtx = mvtx_blks[0];
        if (vb.block_index < blocks.size() && blocks[vb.block_index].tag == "MVTX" &&
            ((!blocks[vb.block_index].data.empty() && (blocks[vb.block_index].data[0] & 0xF0U) == 0xA0U) ||
             blocks[vb.block_index].data.size() >= expected_bytes)) {
            mvtx = blocks[vb.block_index].data;
        } else {
            bool matched = false;
            for (std::size_t bi = pair.group_start; bi < pair.group_end && bi < blocks.size(); ++bi) {
                if (blocks[bi].tag == "MVTX" && blocks[bi].data.size() == expected_bytes) {
                    mvtx = blocks[bi].data;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                for (const auto& m : mvtx_blks) {
                    if (m.size() == expected_bytes) { mvtx = m; break; }
                }
            }
        }
        std::span<const std::uint8_t> midx = midx_blks[0];
        if (ib.block_index < blocks.size() && blocks[ib.block_index].tag == "MIDX") {
            midx = blocks[ib.block_index].data;
        } else {
            for (std::size_t bi = pair.group_start; bi < pair.group_end && bi < blocks.size(); ++bi) {
                if (blocks[bi].tag == "MIDX") { midx = blocks[bi].data; break; }
            }
        }
        (void)mesh_blks;

        std::vector<std::uint8_t> raw_verts;
        std::uint32_t eff_vstride = vb.elem_size;
        if (!mvtx.empty() && (mvtx[0] & 0xF0U) == 0xA0U) {
            if (!meshopt::DecodeVertexBuffer(mvtx, vb.elem_count, eff_vstride, raw_verts)) continue;
        } else {
            if (vb.elem_count > 0 && (mvtx.size() % vb.elem_count) == 0) {
                eff_vstride = static_cast<std::uint32_t>(mvtx.size() / vb.elem_count);
            }
            if (mvtx.size() >= static_cast<std::size_t>(vb.elem_count) * eff_vstride) {
                raw_verts.assign(mvtx.begin(), mvtx.begin() + static_cast<std::size_t>(vb.elem_count) * eff_vstride);
            } else {
                continue;
            }
        }

        std::vector<std::uint32_t> part_indices;
        if (!midx.empty() && (midx[0] & 0xF0U) == 0xE0U) {
            if (!meshopt::DecodeIndexBuffer(midx, ib.elem_count, ib.elem_size, part_indices)) continue;
        } else if (ib.elem_size == 2 && midx.size() >= static_cast<std::size_t>(ib.elem_count) * 2) {
            part_indices.resize(ib.elem_count);
            for (std::uint32_t i = 0; i < ib.elem_count; ++i) {
                std::uint16_t idx16 = 0;
                std::memcpy(&idx16, midx.data() + i * 2, 2);
                part_indices[i] = idx16;
            }
        } else if (ib.elem_size == 4 && midx.size() >= static_cast<std::size_t>(ib.elem_count) * 4) {
            part_indices.resize(ib.elem_count);
            std::memcpy(part_indices.data(), midx.data(), static_cast<std::size_t>(ib.elem_count) * 4);
        } else {
            continue;
        }

        const std::uint32_t base_vert = static_cast<std::uint32_t>(out.vertices.size());
        out.vertices.resize(base_vert + vb.elem_count);
        for (std::uint32_t i = 0; i < vb.elem_count; ++i) {
            const std::uint8_t* vp = raw_verts.data() + static_cast<std::size_t>(i) * eff_vstride;
            VmdlVertex v{};
            if (vb.pos_offset >= 0 && static_cast<std::size_t>(vb.pos_offset) + 12 <= eff_vstride) {
                std::memcpy(&v.px, vp + vb.pos_offset, 4);
                std::memcpy(&v.py, vp + vb.pos_offset + 4, 4);
                std::memcpy(&v.pz, vp + vb.pos_offset + 8, 4);
            }
            if (vb.uv_offset >= 0 && static_cast<std::size_t>(vb.uv_offset) + 4 <= eff_vstride) {
                std::uint16_t u16 = 0, v16 = 0;
                std::memcpy(&u16, vp + vb.uv_offset, 2);
                std::memcpy(&v16, vp + vb.uv_offset + 2, 2);
                if (vb.uv_format == 35) { // DXGI_FORMAT_R16G16_UNORM
                    v.u = static_cast<float>(u16) / 65535.0f;
                    v.v = static_cast<float>(v16) / 65535.0f;
                } else if (vb.uv_format == 37) { // DXGI_FORMAT_R16G16_SNORM
                    std::int16_t su = static_cast<std::int16_t>(u16);
                    std::int16_t sv = static_cast<std::int16_t>(v16);
                    v.u = static_cast<float>(su) / 32767.0f;
                    v.v = static_cast<float>(sv) / 32767.0f;
                } else {
                    v.u = vmdl_detail::HalfToFloat(u16);
                    v.v = vmdl_detail::HalfToFloat(v16);
                }
                if (!std::isfinite(v.u) || !std::isfinite(v.v)) { v.u = 0.0f; v.v = 0.0f; }
            }
            // Only read skinning weights if BLENDINDICES is present in stream 0
            std::int32_t bwt_off = vb.blend_wt_offset;
            if (vb.blend_idx_offset >= 0 && bwt_off < 0 &&
                static_cast<std::uint32_t>(vb.blend_idx_offset) + 8 <= eff_vstride) {
                bwt_off = vb.blend_idx_offset + 4;
            }
            if (vb.blend_idx_offset >= 0 &&
                static_cast<std::size_t>(vb.blend_idx_offset) + 4 <= eff_vstride) {
                std::memcpy(v.bone_idx, vp + vb.blend_idx_offset, 4);
                if (bwt_off >= 0 && static_cast<std::size_t>(bwt_off) + 4 <= eff_vstride) {
                    float wsum = 0.0f;
                    for (int k = 0; k < 4; ++k) {
                        v.bone_wt[k] = static_cast<float>(vp[bwt_off + k]) / 255.0f;
                        wsum += v.bone_wt[k];
                    }
                    if (wsum > 1e-4f) {
                        for (int k = 0; k < 4; ++k) v.bone_wt[k] /= wsum;
                    } else {
                        v.bone_wt[0] = 1.0f;
                    }
                } else {
                    v.bone_wt[0] = 1.0f;
                }
                v.has_skinning = true;
            }
            out.vertices[base_vert + i] = v;
        }

        // Accumulate area-weighted smooth vertex normals for this part
        for (std::uint32_t vi = base_vert; vi < out.vertices.size(); ++vi) {
            out.vertices[vi].nx = 0.0f;
            out.vertices[vi].ny = 0.0f;
            out.vertices[vi].nz = 0.0f;
        }
        const std::uint32_t base_index = static_cast<std::uint32_t>(out.indices.size());
        for (std::size_t i = 0; i + 2 < part_indices.size(); i += 3) {
            std::uint32_t i0 = base_vert + part_indices[i];
            std::uint32_t i1 = base_vert + part_indices[i + 1];
            std::uint32_t i2 = base_vert + part_indices[i + 2];
            out.indices.push_back(i0);
            out.indices.push_back(i1);
            out.indices.push_back(i2);
            if (i0 >= out.vertices.size() || i1 >= out.vertices.size() || i2 >= out.vertices.size()) continue;
            auto& a = out.vertices[i0];
            auto& b = out.vertices[i1];
            auto& c = out.vertices[i2];
            float e1x = b.px - a.px, e1y = b.py - a.py, e1z = b.pz - a.pz;
            float e2x = c.px - a.px, e2y = c.py - a.py, e2z = c.pz - a.pz;
            float nx = e1y * e2z - e1z * e2y;
            float ny = e1z * e2x - e1x * e2z;
            float nz = e1x * e2y - e1y * e2x;
            a.nx += nx; a.ny += ny; a.nz += nz;
            b.nx += nx; b.ny += ny; b.nz += nz;
            c.nx += nx; c.ny += ny; c.nz += nz;
        }
        for (std::uint32_t vi = base_vert; vi < out.vertices.size(); ++vi) {
            auto& v = out.vertices[vi];
            float len = std::sqrt(v.nx * v.nx + v.ny * v.ny + v.nz * v.nz);
            if (len > 1e-6f) {
                v.nx /= len; v.ny /= len; v.nz /= len;
            } else {
                v.nz = 1.0f;
            }
        }
        // Find enclosing MDAT block after ib.block_index to extract per-draw-call materials & bone palette
        std::size_t mdat_bi = blocks.size();
        for (std::size_t bi = ib.block_index + 1; bi < blocks.size(); ++bi) {
            if (blocks[bi].tag == "MDAT") { mdat_bi = bi; break; }
        }
        if (mdat_bi < blocks.size()) {
            vmdl_detail::ParseMdatDrawCalls(blocks[mdat_bi].data,
                                            static_cast<std::uint32_t>(part_indices.size()),
                                            base_index,
                                            out.draw_calls);
            std::vector<VmdlBone> local_bones;
            vmdl_detail::ParseMdatBones(blocks[mdat_bi].data, local_bones);
            if (!local_bones.empty()) {
                std::vector<std::uint8_t> remap(local_bones.size(), 0);
                const std::size_t old_count = out.bones.size();
                if (out.bones.empty()) {
                    out.bones = local_bones;
                    for (std::size_t k = 0; k < remap.size(); ++k) {
                        remap[k] = static_cast<std::uint8_t>(std::min<std::size_t>(k, 127));
                    }
                } else {
                    for (std::size_t k = 0; k < local_bones.size(); ++k) {
                        int found = -1;
                        for (std::size_t g = 0; g < out.bones.size(); ++g) {
                            if (out.bones[g].name == local_bones[k].name) { found = static_cast<int>(g); break; }
                        }
                        if (found < 0 && out.bones.size() < 128) {
                            found = static_cast<int>(out.bones.size());
                            out.bones.push_back(local_bones[k]);
                        }
                        remap[k] = static_cast<std::uint8_t>(std::clamp(found, 0, 127));
                    }
                    // Remap parent indices of newly appended bones from local_bones space to out.bones space
                    for (std::size_t k = 0; k < local_bones.size(); ++k) {
                        std::size_t g = remap[k];
                        if (g >= old_count && g < out.bones.size()) {
                            std::int32_t lp = local_bones[k].parent;
                            out.bones[g].parent = (lp >= 0 && static_cast<std::size_t>(lp) < remap.size())
                                ? static_cast<std::int32_t>(remap[lp])
                                : -1;
                        }
                    }
                    for (std::uint32_t vi = base_vert; vi < out.vertices.size(); ++vi) {
                        auto& v = out.vertices[vi];
                        for (int k = 0; k < 4; ++k) {
                            if (v.bone_idx[k] < remap.size()) v.bone_idx[k] = remap[v.bone_idx[k]];
                        }
                    }
                }
            }
        } else {
            std::string mat = out.material_paths.empty() ? std::string{} : out.material_paths[0];
            out.draw_calls.push_back({base_index, static_cast<std::uint32_t>(part_indices.size()), mat});
        }
        ++out.submesh_count;
    }

    // Compute approximate bind-pose joint pivots from skinned vertex AABBs & centroids
    if (!out.bones.empty() && !out.vertices.empty()) {
        struct BAccum {
            float sx{0}, sy{0}, sz{0}, w{0};
            float minx{1e9f}, miny{1e9f}, minz{1e9f};
            float maxx{-1e9f}, maxy{-1e9f}, maxz{-1e9f};
        };
        std::vector<BAccum> acc(out.bones.size());
        for (const auto& v : out.vertices) {
            if (!v.has_skinning) continue;
            std::uint8_t bi = v.bone_idx[0];
            if (bi >= acc.size()) continue;
            auto& a = acc[bi];
            a.sx += v.px; a.sy += v.py; a.sz += v.pz; a.w += 1.0f;
            if (v.px < a.minx) a.minx = v.px; if (v.px > a.maxx) a.maxx = v.px;
            if (v.py < a.miny) a.miny = v.py; if (v.py > a.maxy) a.maxy = v.py;
            if (v.pz < a.minz) a.minz = v.pz; if (v.pz > a.maxz) a.maxz = v.pz;
        }
        for (std::size_t bi = 0; bi < out.bones.size(); ++bi) {
            const auto& a = acc[bi];
            const auto& nm = out.bones[bi].name;
            if (a.w > 0.5f) {
                float cx = a.sx / a.w, cy = a.sy / a.w, cz = a.sz / a.w;
                if (nm.find("leg_upper") != std::string::npos || nm.find("leg_lower") != std::string::npos ||
                    nm.find("ankle") != std::string::npos) {
                    cz = a.maxz - 1.5f;
                } else if (nm.find("arm_upper") != std::string::npos || nm.find("arm_lower") != std::string::npos ||
                           nm.find("hand_") != std::string::npos) {
                    // Shoulder/elbow/wrist pivot is the end closer to torso (smaller |y|)
                    cy = (std::abs(a.miny) < std::abs(a.maxy)) ? a.miny : a.maxy;
                    cz = a.maxz - (a.maxz - a.minz) * 0.25f;
                } else if (nm.find("spine") != std::string::npos || nm.find("neck") != std::string::npos ||
                           nm.find("head") != std::string::npos) {
                    cz = a.minz + 1.0f;
                }
                out.bones[bi].pos[0] = cx;
                out.bones[bi].pos[1] = cy;
                out.bones[bi].pos[2] = cz;
            }
        }
    }

    out.valid = !out.vertices.empty() && !out.indices.empty();
    return out;
}

inline std::string FindDiffuseVtexFromVmat(std::span<const std::uint8_t> raw_vmat) {
    auto blocks = vmdl_detail::ParseResourceBlocks(raw_vmat);
    for (const auto& b : blocks) {
        if (b.tag == "RERL") {
            auto refs = vmdl_detail::ParseRerl(b.data);
            // Prefer *_color* or *g_tcolor* .vtex
            for (const auto& r : refs) {
                if ((r.find("_color") != std::string::npos || r.find("g_tcolor") != std::string::npos) &&
                    r.size() >= 5 && r.substr(r.size() - 5) == ".vtex") {
                    return r + "_c";
                }
            }
        }
    }
    return {};
}

} // namespace cs2::resourcesystem
