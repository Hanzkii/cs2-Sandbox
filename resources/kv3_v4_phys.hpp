#pragma once

// ============================================================================
// Source 2 Clean-Room KV3 v4 & VPhysXAggregateData_t (world_physics.vmdl_c) Parser
// Extracts m_meshes (m_Vertices + m_Triangles) from any CS2 map VPK.
// ============================================================================

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "../../game/client/viewmatrix.h"
#include "zstd_decoder.hpp"

namespace cs2::resourcesystem {

struct PhysTriangle {
    cs2::client::Vector3 v0;
    cs2::client::Vector3 v1;
    cs2::client::Vector3 v2;
    cs2::client::Vector3 normal;
};

struct PhysAABB {
    cs2::client::Vector3 min;
    cs2::client::Vector3 max;
};

struct PhysWorldData {
    bool valid{false};
    std::uint32_t mesh_count{0};
    std::uint32_t hull_count{0};
    std::vector<PhysTriangle> triangles;
    std::vector<PhysAABB> hull_bounds;
};

namespace detail {

struct Kv3V4Reader {
    std::span<const std::uint8_t> dec1;
    std::span<const std::uint8_t> dec2;
    std::size_t p1{0};
    std::size_t p4{0};
    std::size_t p8{0};
    std::size_t tp{0};
    std::vector<std::string> strings;
    std::vector<std::uint32_t> blob_sizes;
    std::size_t bi{0};
    std::size_t b_off{0};
    bool ok{true};

    // Output collected physics geometry
    PhysWorldData* out{nullptr};

    // Temporary per-object state while walking m_Mesh / m_Bounds
    std::vector<std::uint8_t> cur_verts;
    std::vector<std::uint8_t> cur_tris;
    cs2::client::Vector3 cur_min{};
    cs2::client::Vector3 cur_max{};
    int vec_idx{0};

    std::uint32_t ReadU32() noexcept {
        if (p4 + 4 > dec1.size()) { ok = false; return 0; }
        std::uint32_t v = 0;
        std::memcpy(&v, dec1.data() + p4, 4);
        p4 += 4;
        return v;
    }

    std::int32_t ReadI32() noexcept {
        return static_cast<std::int32_t>(ReadU32());
    }

    double ReadF64() noexcept {
        if (p8 + 8 > dec1.size()) { ok = false; return 0.0; }
        double v = 0.0;
        std::memcpy(&v, dec1.data() + p8, 8);
        p8 += 8;
        return v;
    }

    std::uint8_t ReadType() noexcept {
        if (tp >= dec1.size()) { ok = false; return 0; }
        std::uint8_t t = dec1[tp++];
        if (t & 0x80) {
            t &= 0x7F;
            if (tp < dec1.size()) ++tp; // subtype/flag byte
        }
        return t;
    }

    void SkipOrCapture(const std::string& key, int forced_type = -1) {
        if (!ok) return;
        std::uint8_t t = (forced_type >= 0) ? static_cast<std::uint8_t>(forced_type) : ReadType();

        switch (t) {
        case 1: case 13: case 14: case 15: case 16: case 17: case 18:
            if (key == "m_vMinBounds" || key == "m_vMaxBounds") {
                double val = (t == 18) ? 1.0 : 0.0;
                if (key == "m_vMinBounds" && vec_idx < 3) (&cur_min.x)[vec_idx++] = static_cast<float>(val);
                if (key == "m_vMaxBounds" && vec_idx < 3) (&cur_max.x)[vec_idx++] = static_cast<float>(val);
            }
            break;
        case 2:
            if (p1 < dec1.size()) ++p1;
            break;
        case 3: case 4:
            if (p8 + 8 <= dec1.size()) p8 += 8; else ok = false;
            break;
        case 5: {
            double v = ReadF64();
            if (key == "m_vMinBounds" && vec_idx < 3) (&cur_min.x)[vec_idx++] = static_cast<float>(v);
            if (key == "m_vMaxBounds" && vec_idx < 3) (&cur_max.x)[vec_idx++] = static_cast<float>(v);
            break;
        }
        case 6:
            ReadI32();
            break;
        case 7: { // BINARY_BLOB
            if (bi >= blob_sizes.size()) { ok = false; return; }
            std::uint32_t sz = blob_sizes[bi++];
            if (b_off + sz > dec2.size()) { ok = false; return; }
            if (key == "m_Vertices") {
                cur_verts.assign(dec2.data() + b_off, dec2.data() + b_off + sz);
            } else if (key == "m_Triangles") {
                cur_tris.assign(dec2.data() + b_off, dec2.data() + b_off + sz);
            }
            b_off += sz;
            break;
        }
        case 8: { // ARRAY
            std::uint32_t cnt = ReadU32();
            if (key == "m_vMinBounds" || key == "m_vMaxBounds") vec_idx = 0;
            for (std::uint32_t i = 0; i < cnt && ok; ++i) {
                SkipOrCapture(key);
            }
            break;
        }
        case 9: { // OBJECT
            std::uint32_t cnt = ReadU32();
            bool is_mesh = (key == "m_Mesh");
            bool is_bounds = (key == "m_Bounds");
            if (is_mesh) {
                cur_verts.clear();
                cur_tris.clear();
                ++out->mesh_count;
            }
            if (is_bounds) {
                cur_min = {};
                cur_max = {};
                ++out->hull_count;
            }
            for (std::uint32_t i = 0; i < cnt && ok; ++i) {
                std::int32_t kid = ReadI32();
                std::string k = (kid >= 0 && static_cast<std::size_t>(kid) < strings.size()) ? strings[kid] : "";
                SkipOrCapture(k);
            }
            if (is_mesh && cur_verts.size() >= 36 && cur_tris.size() >= 12) {
                std::size_t nverts = cur_verts.size() / 12;
                std::size_t ntris = cur_tris.size() / 12;
                const auto* vf = reinterpret_cast<const cs2::client::Vector3*>(cur_verts.data());
                const auto* ti = reinterpret_cast<const std::uint32_t*>(cur_tris.data());
                for (std::size_t ti_idx = 0; ti_idx < ntris; ++ti_idx) {
                    std::uint32_t i0 = ti[ti_idx * 3 + 0];
                    std::uint32_t i1 = ti[ti_idx * 3 + 1];
                    std::uint32_t i2 = ti[ti_idx * 3 + 2];
                    if (i0 >= nverts || i1 >= nverts || i2 >= nverts) continue;
                    auto a = vf[i0], b = vf[i1], c = vf[i2];
                    auto e1 = b - a, e2 = c - a;
                    cs2::client::Vector3 n{
                        e1.y * e2.z - e1.z * e2.y,
                        e1.z * e2.x - e1.x * e2.z,
                        e1.x * e2.y - e1.y * e2.x
                    };
                    float nl = n.Length();
                    if (nl < 1e-4f) continue;
                    n = n * (1.0f / nl);
                    out->triangles.push_back({a, b, c, n});
                }
            }
            if (is_bounds) {
                out->hull_bounds.push_back({cur_min, cur_max});
            }
            break;
        }
        case 10: { // ARRAY_TYPED
            std::uint32_t cnt = ReadU32();
            std::uint8_t et = ReadType();
            if (key == "m_vMinBounds" || key == "m_vMaxBounds") vec_idx = 0;
            for (std::uint32_t i = 0; i < cnt && ok; ++i) {
                SkipOrCapture(key, et);
            }
            break;
        }
        case 11: case 12:
            ReadU32();
            break;
        case 24: { // ARRAY_TYPE_BYTE_LENGTH
            if (p1 >= dec1.size()) { ok = false; return; }
            std::uint8_t cnt = dec1[p1++];
            std::uint8_t et = ReadType();
            if (key == "m_vMinBounds" || key == "m_vMaxBounds") vec_idx = 0;
            for (std::uint8_t i = 0; i < cnt && ok; ++i) {
                SkipOrCapture(key, et);
            }
            break;
        }
        default:
            ok = false;
            break;
        }
    }
};

} // namespace detail

inline PhysWorldData ParseWorldPhysicsVmdl(std::span<const std::uint8_t> raw_vmdl) {
    PhysWorldData out;
    if (raw_vmdl.size() < 64) return out;

    std::uint32_t boff = 0, bcnt = 0;
    std::memcpy(&boff, raw_vmdl.data() + 8, 4);
    std::memcpy(&bcnt, raw_vmdl.data() + 12, 4);
    std::size_t tpos = 8 + boff;

    std::span<const std::uint8_t> phys_blk;
    for (std::uint32_t i = 0; i < bcnt; ++i) {
        if (tpos + 12 > raw_vmdl.size()) return out;
        std::int32_t rel = 0, bsz = 0;
        std::memcpy(&rel, raw_vmdl.data() + tpos + 4, 4);
        std::memcpy(&bsz, raw_vmdl.data() + tpos + 8, 4);
        if (std::memcmp(raw_vmdl.data() + tpos, "PHYS", 4) == 0) {
            std::size_t abs_off = tpos + 4 + static_cast<std::size_t>(rel);
            if (abs_off + static_cast<std::size_t>(bsz) <= raw_vmdl.size()) {
                phys_blk = raw_vmdl.subspan(abs_off, static_cast<std::size_t>(bsz));
            }
            break;
        }
        tpos += 12;
    }
    if (phys_blk.size() < 76) return out;

    std::uint32_t kv_magic = 0, comp = 0, c1b = 0, c4b = 0, c8b = 0, blob_cnt = 0;
    std::memcpy(&kv_magic, phys_blk.data(), 4);
    std::memcpy(&comp, phys_blk.data() + 0x14, 4);
    std::memcpy(&c1b, phys_blk.data() + 0x1c, 4);
    std::memcpy(&c4b, phys_blk.data() + 0x20, 4);
    std::memcpy(&c8b, phys_blk.data() + 0x24, 4);
    std::memcpy(&blob_cnt, phys_blk.data() + 0x38, 4);
    if (kv_magic != 0x4B563304U || comp != 2) return out;

    std::vector<std::uint8_t> dec1, dec2;
    std::size_t consumed1 = 0;
    if (!zstd::DecompressFrame(phys_blk.subspan(72), dec1, &consumed1)) return out;
    if (blob_cnt > 0) {
        if (!zstd::DecompressFrame(phys_blk.subspan(72 + consumed1), dec2)) return out;
    }

    std::size_t p4 = (c1b + 3) & ~std::size_t(3);
    std::size_t p8 = (p4 + static_cast<std::size_t>(c4b) * 4 + 7) & ~std::size_t(7);
    std::size_t str_off = p8 + static_cast<std::size_t>(c8b) * 8;
    if (p4 + 4 > dec1.size() || str_off > dec1.size()) return out;

    std::uint32_t num_strs = 0;
    std::memcpy(&num_strs, dec1.data() + p4, 4);
    p4 += 4;

    detail::Kv3V4Reader rd;
    rd.dec1 = dec1;
    rd.dec2 = dec2;
    rd.p1 = 0;
    rd.p4 = p4;
    rd.p8 = p8;
    rd.out = &out;

    std::size_t sp = str_off;
    rd.strings.reserve(num_strs);
    for (std::uint32_t i = 0; i < num_strs && sp < dec1.size(); ++i) {
        std::size_t start = sp;
        while (sp < dec1.size() && dec1[sp] != 0) ++sp;
        rd.strings.emplace_back(reinterpret_cast<const char*>(dec1.data() + start), sp - start);
        if (sp < dec1.size()) ++sp;
    }
    rd.tp = sp;

    if (dec1.size() < 4 + static_cast<std::size_t>(blob_cnt) * 4) return out;
    std::size_t bsz_off = dec1.size() - 4 - static_cast<std::size_t>(blob_cnt) * 4;
    rd.blob_sizes.resize(blob_cnt);
    if (blob_cnt > 0) {
        std::memcpy(rd.blob_sizes.data(), dec1.data() + bsz_off, static_cast<std::size_t>(blob_cnt) * 4);
    }

    rd.SkipOrCapture("");
    out.valid = rd.ok && !out.triangles.empty();
    return out;
}

} // namespace cs2::resourcesystem
