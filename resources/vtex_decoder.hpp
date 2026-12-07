#pragma once

// ============================================================================
// Source 2 Clean-Room .vtex_c (Compiled Texture) Decoder
// Extracts width, height, DXGI_FORMAT (BC1/BC3/BC7/RGBA8), and mip-0 bytes.
// ============================================================================

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "../../game/resourcesystem/kv3_parser.h"
#include "zstd_decoder.hpp"

namespace cs2::resourcesystem {

enum class VtexPixelFormat : std::uint8_t {
    Unknown = 0,
    BC1 = 1,      // DXT1
    BC3 = 2,      // DXT5
    RGBA8888 = 4, // R8G8B8A8
    BC7 = 20      // BPTC
};

struct DecodedVtex {
    bool valid{false};
    std::uint16_t width{0};
    std::uint16_t height{0};
    std::uint8_t mip_count{1};
    VtexPixelFormat format{VtexPixelFormat::Unknown};
    std::uint32_t row_pitch{0};
    std::vector<std::uint8_t> mip0_bytes;
};

inline std::uint32_t CalcMipSizeBytes(std::uint32_t w, std::uint32_t h, VtexPixelFormat fmt) noexcept {
    w = std::max(1U, w);
    h = std::max(1U, h);
    switch (fmt) {
    case VtexPixelFormat::BC1: {
        std::uint32_t bw = (w + 3U) / 4U;
        std::uint32_t bh = (h + 3U) / 4U;
        return bw * bh * 8U;
    }
    case VtexPixelFormat::BC3:
    case VtexPixelFormat::BC7: {
        std::uint32_t bw = (w + 3U) / 4U;
        std::uint32_t bh = (h + 3U) / 4U;
        return bw * bh * 16U;
    }
    case VtexPixelFormat::RGBA8888:
        return w * h * 4U;
    default:
        return 0;
    }
}

inline std::uint32_t CalcRowPitch(std::uint32_t w, VtexPixelFormat fmt) noexcept {
    w = std::max(1U, w);
    switch (fmt) {
    case VtexPixelFormat::BC1:
        return ((w + 3U) / 4U) * 8U;
    case VtexPixelFormat::BC3:
    case VtexPixelFormat::BC7:
        return ((w + 3U) / 4U) * 16U;
    case VtexPixelFormat::RGBA8888:
        return w * 4U;
    default:
        return 0;
    }
}

inline DecodedVtex ParseVtexResource(std::span<const std::uint8_t> raw_vtex) {
    DecodedVtex out;
    if (raw_vtex.size() < 64) return out;

    std::uint32_t boff = 0, bcnt = 0;
    std::memcpy(&boff, raw_vtex.data() + 8, 4);
    std::memcpy(&bcnt, raw_vtex.data() + 12, 4);
    std::size_t tpos = 8 + boff;

    std::size_t data_off = 0, data_sz = 0;
    bool found_data = false;
    for (std::uint32_t i = 0; i < bcnt; ++i) {
        if (tpos + 12 > raw_vtex.size()) return out;
        std::int32_t rel = 0, bsz = 0;
        std::memcpy(&rel, raw_vtex.data() + tpos + 4, 4);
        std::memcpy(&bsz, raw_vtex.data() + tpos + 8, 4);
        if (std::memcmp(raw_vtex.data() + tpos, "DATA", 4) == 0) {
            data_off = tpos + 4 + static_cast<std::size_t>(rel);
            data_sz = static_cast<std::size_t>(bsz);
            found_data = true;
            break;
        }
        tpos += 12;
    }
    if (!found_data || data_off + data_sz > raw_vtex.size() || data_sz < 32) return out;

    const std::uint8_t* d = raw_vtex.data() + data_off;
    std::uint16_t w = 0, h = 0;
    std::memcpy(&w, d + 0x14, 2);
    std::memcpy(&h, d + 0x16, 2);
    std::uint8_t fmt_byte = d[0x1A];
    std::uint8_t mips = std::max<std::uint8_t>(1, d[0x1B]);

    VtexPixelFormat fmt = VtexPixelFormat::Unknown;
    if (fmt_byte == 1) fmt = VtexPixelFormat::BC1;
    else if (fmt_byte == 2) fmt = VtexPixelFormat::BC3;
    else if (fmt_byte == 4) fmt = VtexPixelFormat::RGBA8888;
    else if (fmt_byte == 20 || fmt_byte == 28) fmt = VtexPixelFormat::BC7;
    if (fmt == VtexPixelFormat::Unknown || w == 0 || h == 0) return out;

    const std::size_t pix_off = data_off + data_sz;
    if (pix_off >= raw_vtex.size()) return out;
    const std::size_t pix_len = raw_vtex.size() - pix_off;

    const std::uint32_t mip0_sz = CalcMipSizeBytes(w, h, fmt);
    if (mip0_sz == 0) return out;

    // Source 2 stores mips smallest -> largest, so mip0 sits at the tail of the stream.
    out.valid = true;
    out.width = w;
    out.height = h;
    out.mip_count = mips;
    out.format = fmt;
    out.row_pitch = CalcRowPitch(w, fmt);

    // 1. Check for EXTRA_DATA_COMPRESSED_MIP_SIZE table at end of DATA FIRST (uint32[mips], largest -> smallest)
    if (data_sz >= static_cast<std::size_t>(mips) * 4 + 44) {
        const std::uint8_t* tbl = d + data_sz - static_cast<std::size_t>(mips) * 4;
        std::uint32_t comp_method = 1; // 1 = LZ4, 2 = Zstd
        std::memcpy(&comp_method, tbl - 12, 4);
        std::uint64_t sum = 0;
        std::uint32_t mip0_comp_sz = 0;
        for (std::uint8_t m = 0; m < mips; ++m) {
            std::uint32_t msz = 0;
            std::memcpy(&msz, tbl + static_cast<std::size_t>(m) * 4, 4);
            if (m == 0) mip0_comp_sz = msz;
            sum += msz;
        }
        if (sum == pix_len && mip0_comp_sz > 0 && mip0_comp_sz <= pix_len) {
            const std::uint8_t* mip0_comp_ptr = raw_vtex.data() + raw_vtex.size() - mip0_comp_sz;
            if (mip0_comp_sz == mip0_sz) {
                out.mip0_bytes.assign(mip0_comp_ptr, mip0_comp_ptr + mip0_sz);
                return out;
            }
            if (comp_method == 2) {
                if (zstd::DecompressFrame(std::span<const std::uint8_t>(mip0_comp_ptr, mip0_comp_sz), out.mip0_bytes) &&
                    out.mip0_bytes.size() >= mip0_sz) {
                    out.mip0_bytes.resize(mip0_sz);
                    return out;
                }
            } else {
                out.mip0_bytes.resize(mip0_sz);
                if (CLZ4Codec::Decompress(std::span<const std::uint8_t>(mip0_comp_ptr, mip0_comp_sz), out.mip0_bytes)) {
                    return out;
                }
            }
        }
    }

    // 2. Uncompressed mip chain (smallest -> largest, so mip0 sits at tail)
    if (pix_len >= mip0_sz) {
        const std::uint8_t* mip0_ptr = raw_vtex.data() + raw_vtex.size() - mip0_sz;
        out.mip0_bytes.assign(mip0_ptr, mip0_ptr + mip0_sz);
        return out;
    }

    out.valid = false;
    out.mip0_bytes.clear();
    return out;
}

} // namespace cs2::resourcesystem
