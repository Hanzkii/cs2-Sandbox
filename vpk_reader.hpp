#pragma once

// ============================================================================
// Source 2 Clean-Room VPK v2 Archive Reader & World Physics / Nav Loader
// ============================================================================

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "../game/client/viewmatrix.h"
#include "../game/resourcesystem/kv3_parser.h"
#include "resources/kv3_v4_phys.hpp"

namespace cs2::sandbox {

struct VpkEntry {
    std::string path;
    std::uint32_t crc32{0};
    std::uint32_t size_bytes{0};
    std::uint16_t archive_index{0};
    std::uint32_t offset{0};
};

struct VpkSummary {
    bool valid{false};
    std::uint32_t version{0};
    std::uint32_t tree_size{0};
    std::uint32_t total_files{0};
    std::uint32_t nav_bytes{0};
    std::uint32_t world_bytes{0};
    std::uint32_t physics_bytes{0};
    std::uint32_t entities_bytes{0};
    std::vector<VpkEntry> key_entries;
};

struct MapTriangle {
    cs2::client::Vector3 v0;
    cs2::client::Vector3 v1;
    cs2::client::Vector3 v2;
    cs2::client::Vector3 normal;
};

struct MapHullBox {
    cs2::client::Vector3 min;
    cs2::client::Vector3 max;
};

struct LoadedMapGeometry {
    bool loaded_from_vpk{false};
    std::string map_name;
    std::string status_msg;
    cs2::client::Vector3 spawn_pos{-120.0f, 0.0f, 4.0f};
    std::vector<cs2::client::Vector3> ct_spawns;
    std::vector<cs2::client::Vector3> t_spawns;
    std::vector<MapTriangle> triangles;
    std::vector<MapHullBox> hulls;
};

inline std::string ReadNullStr(const std::vector<std::uint8_t>& buf, std::size_t& pos) {
    std::string out;
    while (pos < buf.size() && buf[pos] != 0) {
        out.push_back(static_cast<char>(buf[pos]));
        ++pos;
    }
    if (pos < buf.size()) ++pos;
    return out;
}

inline VpkSummary InspectVpkFile(const std::string& file_path) {
    VpkSummary sum;
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs) return sum;

    std::uint32_t hdr[3]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (!ifs || hdr[0] != 0x55AA1234U) return sum;

    sum.valid = true;
    sum.version = hdr[1];
    sum.tree_size = hdr[2];

    const std::size_t header_bytes = (sum.version == 2) ? 28 : 12;
    ifs.seekg(static_cast<std::streamoff>(header_bytes), std::ios::beg);

    std::vector<std::uint8_t> tree(sum.tree_size);
    ifs.read(reinterpret_cast<char*>(tree.data()), static_cast<std::streamsize>(tree.size()));
    if (!ifs) {
        sum.valid = false;
        return sum;
    }

    std::size_t pos = 0;
    while (pos < tree.size()) {
        std::string ext = ReadNullStr(tree, pos);
        if (ext.empty()) break;
        while (pos < tree.size()) {
            std::string dir = ReadNullStr(tree, pos);
            if (dir.empty()) break;
            while (pos < tree.size()) {
                std::string name = ReadNullStr(tree, pos);
                if (name.empty()) break;
                if (pos + 18 > tree.size()) return sum;

                std::uint32_t crc = 0, offset = 0, length = 0;
                std::uint16_t preload = 0, arch = 0;
                std::memcpy(&crc, &tree[pos], 4);
                std::memcpy(&preload, &tree[pos + 4], 2);
                std::memcpy(&arch, &tree[pos + 6], 2);
                std::memcpy(&offset, &tree[pos + 8], 4);
                std::memcpy(&length, &tree[pos + 12], 4);
                pos += 18 + preload;

                ++sum.total_files;
                std::string full = (dir == " ") ? (name + "." + ext) : (dir + "/" + name + "." + ext);
                const std::uint32_t total_sz = length + preload;

                if (ext == "nav") sum.nav_bytes += total_sz;
                else if (ext == "vwrld_c") sum.world_bytes += total_sz;
                else if (full.find("world_physics.vmdl_c") != std::string::npos) sum.physics_bytes += total_sz;
                else if (ext == "vents_c") sum.entities_bytes += total_sz;

                if (sum.key_entries.size() < 14 &&
                    (ext == "nav" || ext == "vwrld_c" || ext == "vents_c" ||
                     full.find("world_physics") != std::string::npos)) {
                    sum.key_entries.push_back({full, crc, total_sz, arch, offset});
                }
            }
        }
    }
    return sum;
}

inline std::vector<VpkEntry> ListVpkEntries(const std::string& file_path, const std::string& suffix_filter = "") {
    std::vector<VpkEntry> out;
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs) return out;

    std::uint32_t hdr[3]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (!ifs || hdr[0] != 0x55AA1234U) return out;

    const std::size_t header_bytes = (hdr[1] == 2) ? 28 : 12;
    ifs.seekg(static_cast<std::streamoff>(header_bytes), std::ios::beg);
    std::vector<std::uint8_t> tree(hdr[2]);
    ifs.read(reinterpret_cast<char*>(tree.data()), static_cast<std::streamsize>(tree.size()));
    if (!ifs) return out;

    std::size_t pos = 0;
    while (pos < tree.size()) {
        std::string ext = ReadNullStr(tree, pos);
        if (ext.empty()) break;
        while (pos < tree.size()) {
            std::string dir = ReadNullStr(tree, pos);
            if (dir.empty()) break;
            while (pos < tree.size()) {
                std::string name = ReadNullStr(tree, pos);
                if (name.empty()) break;
                if (pos + 18 > tree.size()) return out;

                std::uint32_t crc = 0, offset = 0, length = 0;
                std::uint16_t preload = 0, arch = 0;
                std::memcpy(&crc, &tree[pos], 4);
                std::memcpy(&preload, &tree[pos + 4], 2);
                std::memcpy(&arch, &tree[pos + 6], 2);
                std::memcpy(&offset, &tree[pos + 8], 4);
                std::memcpy(&length, &tree[pos + 12], 4);
                pos += 18 + preload;

                std::string full = (dir == " ") ? (name + "." + ext) : (dir + "/" + name + "." + ext);
                if (suffix_filter.empty() ||
                    (full.size() >= suffix_filter.size() &&
                     full.compare(full.size() - suffix_filter.size(), suffix_filter.size(), suffix_filter) == 0)) {
                    out.push_back({full, crc, length + preload, arch, offset});
                }
            }
        }
    }
    return out;
}

inline std::vector<std::uint8_t> ExtractVpkEntry(const std::string& file_path, const std::string& target_rel_path) {
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs) return {};

    std::uint32_t hdr[3]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (!ifs || hdr[0] != 0x55AA1234U) return {};

    const std::size_t header_bytes = (hdr[1] == 2) ? 28 : 12;
    const std::size_t data_base = header_bytes + hdr[2];
    ifs.seekg(static_cast<std::streamoff>(header_bytes), std::ios::beg);

    std::vector<std::uint8_t> tree(hdr[2]);
    ifs.read(reinterpret_cast<char*>(tree.data()), static_cast<std::streamsize>(tree.size()));
    if (!ifs) return {};

    std::size_t pos = 0;
    while (pos < tree.size()) {
        std::string ext = ReadNullStr(tree, pos);
        if (ext.empty()) break;
        while (pos < tree.size()) {
            std::string dir = ReadNullStr(tree, pos);
            if (dir.empty()) break;
            while (pos < tree.size()) {
                std::string name = ReadNullStr(tree, pos);
                if (name.empty()) break;
                if (pos + 18 > tree.size()) return {};

                std::uint32_t offset = 0, length = 0;
                std::uint16_t preload = 0, arch = 0;
                std::memcpy(&preload, &tree[pos + 4], 2);
                std::memcpy(&arch, &tree[pos + 6], 2);
                std::memcpy(&offset, &tree[pos + 8], 4);
                std::memcpy(&length, &tree[pos + 12], 4);

                std::string full = (dir == " ") ? (name + "." + ext) : (dir + "/" + name + "." + ext);
                if (full == target_rel_path) {
                    std::vector<std::uint8_t> out(preload + length);
                    if (preload > 0) std::memcpy(out.data(), &tree[pos + 18], preload);
                    if (length > 0) {
                        if (arch == 0x7FFF) {
                            ifs.seekg(static_cast<std::streamoff>(data_base + offset), std::ios::beg);
                            ifs.read(reinterpret_cast<char*>(out.data() + preload), static_cast<std::streamsize>(length));
                        } else {
                            // Multi-chunk VPK (e.g. pak01_dir.vpk -> pak01_000.vpk)
                            std::string chunk_path = file_path;
                            auto dir_pos = chunk_path.rfind("_dir.vpk");
                            if (dir_pos != std::string::npos) {
                                char suffix[16];
                                std::snprintf(suffix, sizeof(suffix), "_%03u.vpk", static_cast<unsigned>(arch));
                                chunk_path.replace(dir_pos, 8, suffix);
                                std::ifstream cfs(chunk_path, std::ios::binary);
                                if (!cfs) return {};
                                cfs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
                                cfs.read(reinterpret_cast<char*>(out.data() + preload), static_cast<std::streamsize>(length));
                            }
                        }
                    }
                    return out;
                }
                pos += 18 + preload;
            }
        }
    }
    return {};
}

inline bool ParseVec3Text(const char* s, cs2::client::Vector3& out) {
    char* e1 = nullptr;
    char* e2 = nullptr;
    char* e3 = nullptr;
    float x = std::strtof(s, &e1);
    if (e1 == s || *e1 != ' ') return false;
    float y = std::strtof(e1 + 1, &e2);
    if (e2 == e1 + 1 || *e2 != ' ') return false;
    float z = std::strtof(e2 + 1, &e3);
    if (e3 == e2 + 1) return false;
    out = {x, y, z};
    return true;
}

inline void LoadEntitySpawns(const std::string& vpk_path, const std::string& map_name, LoadedMapGeometry& out) {
    auto raw = ExtractVpkEntry(vpk_path, "maps/" + map_name + "/entities/default_ents.vents_c");
    if (raw.size() < 64) return;

    std::uint32_t boff = 0, bcnt = 0;
    std::memcpy(&boff, raw.data() + 8, 4);
    std::memcpy(&bcnt, raw.data() + 12, 4);
    std::size_t tpos = 8 + boff;
    std::span<const std::uint8_t> data_blk;
    for (std::uint32_t i = 0; i < bcnt; ++i) {
        if (tpos + 12 > raw.size()) return;
        std::int32_t rel = 0, bsz = 0;
        std::memcpy(&rel, raw.data() + tpos + 4, 4);
        std::memcpy(&bsz, raw.data() + tpos + 8, 4);
        if (std::memcmp(raw.data() + tpos, "DATA", 4) == 0) {
            std::size_t abs_off = tpos + 4 + static_cast<std::size_t>(rel);
            if (abs_off + static_cast<std::size_t>(bsz) <= raw.size()) {
                data_blk = std::span<const std::uint8_t>(raw.data() + abs_off, static_cast<std::size_t>(bsz));
            }
            break;
        }
        tpos += 12;
    }
    if (data_blk.size() < 76) return;

    std::uint32_t kv_magic = 0, comp = 0, uncomp_tot = 0, comp_sz = 0;
    std::memcpy(&kv_magic, data_blk.data(), 4);
    std::memcpy(&comp, data_blk.data() + 0x14, 4);
    std::memcpy(&uncomp_tot, data_blk.data() + 0x30, 4);
    std::memcpy(&comp_sz, data_blk.data() + 0x34, 4);
    if (kv_magic != 0x4B563304U) return;

    std::vector<std::uint8_t> dec;
    if (comp == 1) {
        if (72 + comp_sz > data_blk.size() || uncomp_tot == 0 || uncomp_tot > 64 * 1024 * 1024) return;
        dec.resize(uncomp_tot);
        if (!cs2::resourcesystem::CLZ4Codec::Decompress(data_blk.subspan(72, comp_sz), dec)) return;
    } else if (comp == 2) {
        if (!cs2::resourcesystem::zstd::DecompressFrame(data_blk.subspan(72), dec)) return;
    } else if (comp == 0) {
        dec.assign(data_blk.begin() + 72, data_blk.end());
    } else {
        return;
    }

    auto scanTag = [&](const char* tag, std::vector<cs2::client::Vector3>& dst) {
        const std::size_t tlen = std::strlen(tag);
        for (std::size_t i = 0; i + tlen + 8 < dec.size(); ++i) {
            if (std::memcmp(dec.data() + i, tag, tlen + 1) == 0) {
                const char* origin_str = reinterpret_cast<const char*>(dec.data() + i + tlen + 1);
                std::size_t max_rem = dec.size() - (i + tlen + 1);
                std::size_t slen = strnlen(origin_str, max_rem);
                if (slen > 4 && slen < max_rem) {
                    cs2::client::Vector3 pos{};
                    if (ParseVec3Text(origin_str, pos)) {
                        dst.push_back(pos);
                    }
                }
            }
        }
    };
    scanTag("info_player_counterterrorist", out.ct_spawns);
    scanTag("info_player_terrorist", out.t_spawns);
}

inline LoadedMapGeometry LoadMapWorldGeometry(const std::string& vpk_path, const std::string& map_name) {
    LoadedMapGeometry out;
    out.map_name = map_name;
    LoadEntitySpawns(vpk_path, map_name, out);

    // 1. Primary source: world_physics.vmdl_c (full 3D walls, floors, stairs, hulls)
    auto phys_raw = ExtractVpkEntry(vpk_path, "maps/" + map_name + "/world_physics.vmdl_c");
    if (!phys_raw.empty()) {
        auto phys = cs2::resourcesystem::ParseWorldPhysicsVmdl(phys_raw);
        if (phys.valid) {
            out.triangles.reserve(phys.triangles.size());
            for (const auto& t : phys.triangles) {
                out.triangles.push_back({t.v0, t.v1, t.v2, t.normal});
            }
            out.hulls.reserve(phys.hull_bounds.size());
            for (const auto& hb : phys.hull_bounds) {
                out.hulls.push_back({hb.min, hb.max});
            }
            // Pick a flat walkable floor triangle near (0,0) for spawn
            float bestDist = 1e18f;
            cs2::client::Vector3 bestPos{0.0f, 0.0f, 64.0f};
            for (const auto& t : out.triangles) {
                if (t.normal.z < 0.95f) continue;
                auto c = (t.v0 + t.v1 + t.v2) * (1.0f / 3.0f);
                if (c.z < -256.0f || c.z > 512.0f) continue;
                float d2 = c.x * c.x + c.y * c.y;
                if (d2 < bestDist) {
                    bestDist = d2;
                    bestPos = c;
                }
            }
            if (!out.ct_spawns.empty()) {
                out.spawn_pos = out.ct_spawns[0];
            } else if (!out.t_spawns.empty()) {
                out.spawn_pos = out.t_spawns[0];
            } else {
                out.spawn_pos = bestPos;
            }
            out.spawn_pos.z += 4.0f;
            out.loaded_from_vpk = true;
            out.status_msg = "Loaded " + map_name + " (" + std::to_string(out.triangles.size()) +
                             " tris, " + std::to_string(out.hulls.size()) + " hulls)";
            return out;
        }
    }

    // 2. Fallback: raw .nav (ver <= 35)
    auto nav = ExtractVpkEntry(vpk_path, "maps/" + map_name + ".nav");
    if (nav.size() >= 20) {
        std::uint32_t magic = 0, ver = 0;
        std::memcpy(&magic, nav.data(), 4);
        std::memcpy(&ver, nav.data() + 4, 4);
        if (magic == 0xFEEDFACEU && ver <= 35) {
            std::uint32_t vcnt = 0;
            std::memcpy(&vcnt, nav.data() + 0x10, 4);
            std::size_t verts_end = 0x14 + static_cast<std::size_t>(vcnt) * 12;
            if (verts_end + 4 <= nav.size()) {
                std::vector<cs2::client::Vector3> verts(vcnt);
                std::memcpy(verts.data(), nav.data() + 0x14, static_cast<std::size_t>(vcnt) * 12);
                std::uint32_t acnt = 0;
                std::memcpy(&acnt, nav.data() + verts_end, 4);
                std::size_t cur = verts_end + 4;
                for (std::uint32_t i = 0; i < acnt && cur < nav.size(); ++i) {
                    std::uint8_t cc = nav[cur++];
                    if (cc < 3 || cur + static_cast<std::size_t>(cc) * 4 + 4 > nav.size()) break;
                    std::vector<std::uint32_t> idx(cc);
                    std::memcpy(idx.data(), nav.data() + cur, static_cast<std::size_t>(cc) * 4);
                    cur += static_cast<std::size_t>(cc) * 4 + 4;
                    for (std::uint8_t k = 1; k + 1 < cc; ++k) {
                        if (idx[0] >= vcnt || idx[k] >= vcnt || idx[k + 1] >= vcnt) continue;
                        auto a = verts[idx[0]], b = verts[idx[k]], c = verts[idx[k + 1]];
                        auto e1 = b - a, e2 = c - a;
                        cs2::client::Vector3 n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                        float nl = n.Length();
                        if (nl < 1e-4f) continue;
                        n = n * (1.0f / nl);
                        if (n.z < 0.0f) { std::swap(b, c); n = n * -1.0f; }
                        out.triangles.push_back({a, b, c, n});
                    }
                }
                if (!out.triangles.empty()) {
                    out.spawn_pos = (out.triangles[0].v0 + out.triangles[0].v1 + out.triangles[0].v2) * (1.0f / 3.0f);
                    out.spawn_pos.z += 4.0f;
                    out.loaded_from_vpk = true;
                    out.status_msg = "Loaded " + map_name + ".nav (" + std::to_string(out.triangles.size()) + " tris)";
                    return out;
                }
            }
        }
    }

    out.status_msg = "Fallback practice arena (" + map_name + " physics not parsed)";
    return out;
}

} // namespace cs2::sandbox
