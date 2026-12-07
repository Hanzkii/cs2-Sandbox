#pragma once

// ============================================================================
// Source 2 Clean-Room RFC 8878 Zstandard (ZSTD) Frame Decompressor
// Pure C++20, zero third-party dependencies.
// Supports Raw, RLE, and FSE/Huffman Compressed ZSTD frames & blocks.
// ============================================================================

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace cs2::resourcesystem::zstd {

inline constexpr std::uint32_t kZstdMagic = 0xFD2FB528U;

struct FseEntry {
    std::uint8_t symbol{0};
    std::uint8_t nb_bits{0};
    std::uint16_t new_state{0};
};

struct FseTable {
    std::uint8_t accuracy_log{0};
    std::vector<FseEntry> entries;
};

struct HuffEntry {
    std::uint8_t symbol{0};
    std::uint8_t nb_bits{0};
};

struct HuffTable {
    std::uint8_t max_bits{0};
    std::vector<HuffEntry> entries;
};

// Forward bitstream reader (little-endian, used for FSE table headers)
class FwdBitReader {
public:
    explicit FwdBitReader(std::span<const std::uint8_t> data) noexcept : data_(data) {}

    std::uint32_t ReadBits(std::uint32_t n) noexcept {
        while (bit_count_ < n && byte_pos_ < data_.size()) {
            bit_buf_ |= static_cast<std::uint64_t>(data_[byte_pos_++]) << bit_count_;
            bit_count_ += 8;
        }
        std::uint32_t val = static_cast<std::uint32_t>(bit_buf_ & ((1ULL << n) - 1ULL));
        bit_buf_ >>= n;
        bit_count_ = (bit_count_ >= n) ? (bit_count_ - n) : 0;
        return val;
    }

    std::size_t BytesConsumed() const noexcept {
        return byte_pos_ - (bit_count_ / 8);
    }

private:
    std::span<const std::uint8_t> data_;
    std::size_t byte_pos_{0};
    std::uint64_t bit_buf_{0};
    std::uint32_t bit_count_{0};
};

// Reverse bitstream reader (RFC 8878 Section 4.1.1 / 4.2.1)
class RevBitReader {
public:
    bool Init(std::span<const std::uint8_t> data) noexcept {
        if (data.empty()) return false;
        data_ = data;
        byte_pos_ = data.size();
        const std::uint8_t last = data_[--byte_pos_];
        if (last == 0) return false;
        int high = 7;
        while (high >= 0 && ((last >> high) & 1) == 0) --high;
        bit_buf_ = static_cast<std::uint64_t>(last & ((1U << high) - 1U));
        bit_count_ = static_cast<std::uint32_t>(high);
        Refill();
        return true;
    }

    void Refill() noexcept {
        while (bit_count_ <= 56 && byte_pos_ > 0) {
            bit_buf_ = (bit_buf_ << 8) | static_cast<std::uint64_t>(data_[--byte_pos_]);
            bit_count_ += 8;
        }
    }

    std::uint32_t PeekBits(std::uint32_t n) noexcept {
        if (n == 0) return 0;
        if (bit_count_ < n) Refill();
        if (bit_count_ >= n) {
            return static_cast<std::uint32_t>((bit_buf_ >> (bit_count_ - n)) & ((1ULL << n) - 1ULL));
        }
        return static_cast<std::uint32_t>((bit_buf_ << (n - bit_count_)) & ((1ULL << n) - 1ULL));
    }

    void ConsumeBits(std::uint32_t n) noexcept {
        if (bit_count_ >= n) {
            bit_count_ -= n;
            bit_buf_ &= (bit_count_ == 64) ? ~0ULL : ((1ULL << bit_count_) - 1ULL);
        } else {
            bit_count_ = 0;
            bit_buf_ = 0;
        }
    }

    std::uint32_t ReadBits(std::uint32_t n) noexcept {
        if (n == 0) return 0;
        std::uint32_t v = PeekBits(n);
        ConsumeBits(n);
        return v;
    }

    bool Empty() const noexcept { return byte_pos_ == 0 && bit_count_ == 0; }
    std::size_t BitsRemaining() const noexcept { return byte_pos_ * 8 + bit_count_; }

private:
    std::span<const std::uint8_t> data_{};
    std::size_t byte_pos_{0};
    std::uint64_t bit_buf_{0};
    std::uint32_t bit_count_{0};
};

inline int HighBit32(std::uint32_t v) noexcept {
    int r = 0;
    while (v >>= 1) ++r;
    return r;
}

inline bool BuildFseTableFromProbs(const std::int16_t* probs, std::size_t num_syms, std::uint8_t acc_log, FseTable& out) {
    const std::uint32_t table_size = 1U << acc_log;
    out.accuracy_log = acc_log;
    out.entries.assign(table_size, {});

    std::vector<std::uint8_t> sym_tmp(table_size, 0);
    std::vector<std::uint16_t> sym_next(num_syms, 0);
    std::uint32_t high_thresh = table_size - 1;

    for (std::size_t s = 0; s < num_syms; ++s) {
        if (probs[s] == -1) {
            sym_tmp[high_thresh--] = static_cast<std::uint8_t>(s);
            sym_next[s] = 1;
        } else {
            sym_next[s] = static_cast<std::uint16_t>(probs[s]);
        }
    }

    const std::uint32_t step = (table_size >> 1) + (table_size >> 3) + 3;
    const std::uint32_t mask = table_size - 1;
    std::uint32_t pos = 0;

    for (std::size_t s = 0; s < num_syms; ++s) {
        if (probs[s] <= 0) continue;
        for (int i = 0; i < probs[s]; ++i) {
            sym_tmp[pos] = static_cast<std::uint8_t>(s);
            do {
                pos = (pos + step) & mask;
            } while (pos > high_thresh);
        }
    }

    for (std::uint32_t u = 0; u < table_size; ++u) {
        std::uint8_t s = sym_tmp[u];
        std::uint16_t next_state = sym_next[s]++;
        int nb = acc_log - HighBit32(next_state);
        out.entries[u].symbol = s;
        out.entries[u].nb_bits = static_cast<std::uint8_t>(nb);
        out.entries[u].new_state = static_cast<std::uint16_t>((static_cast<std::uint32_t>(next_state) << nb) - table_size);
    }
    return true;
}

inline bool DecodeFseHeader(std::span<const std::uint8_t> src, std::uint32_t max_sym, std::uint8_t max_log,
                            FseTable& out, std::size_t& out_consumed) {
    if (src.empty()) return false;
    FwdBitReader br(src);
    std::uint8_t acc_log = static_cast<std::uint8_t>(br.ReadBits(4) + 5);
    if (acc_log > max_log) return false;

    int remaining = (1 << acc_log) + 1;
    std::vector<std::int16_t> probs(max_sym + 1, 0);
    std::uint32_t sym = 0;

    while (remaining > 1 && sym <= max_sym) {
        int max_bits = HighBit32(static_cast<std::uint32_t>(remaining)) + 1;
        int low_bits = (1 << (max_bits - 1));
        int thresh = (1 << max_bits) - 1 - remaining;
        std::uint32_t val = br.ReadBits(static_cast<std::uint32_t>(max_bits - 1));
        if (static_cast<int>(val) >= thresh) {
            val += br.ReadBits(1) << (max_bits - 1);
            if (static_cast<int>(val) >= low_bits) val -= thresh;
        }
        int prob = static_cast<int>(val) - 1;
        remaining -= (prob < 0) ? 1 : prob;
        probs[sym++] = static_cast<std::int16_t>(prob);
        if (prob == 0) {
            while (true) {
                std::uint32_t rep = br.ReadBits(2);
                sym += rep;
                if (rep < 3) break;
            }
        }
    }
    if (remaining != 1) return false;
    out_consumed = br.BytesConsumed();
    return BuildFseTableFromProbs(probs.data(), sym, acc_log, out);
}

inline const FseTable& PredefinedLLTable() {
    static const FseTable tbl = [] {
        static constexpr std::int16_t probs[36] = {
            4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2,
            2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1
        };
        FseTable t;
        BuildFseTableFromProbs(probs, 36, 6, t);
        return t;
    }();
    return tbl;
}

inline const FseTable& PredefinedOFTable() {
    static const FseTable tbl = [] {
        static constexpr std::int16_t probs[29] = {
            1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1,
            1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1
        };
        FseTable t;
        BuildFseTableFromProbs(probs, 29, 5, t);
        return t;
    }();
    return tbl;
}

inline const FseTable& PredefinedMLTable() {
    static const FseTable tbl = [] {
        static constexpr std::int16_t probs[53] = {
            1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1,
            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1
        };
        FseTable t;
        BuildFseTableFromProbs(probs, 53, 6, t);
        return t;
    }();
    return tbl;
}

inline bool DecodeHuffmanTable(std::span<const std::uint8_t> src, HuffTable& out, std::size_t& out_consumed) {
    if (src.empty()) return false;
    const std::uint8_t hdr = src[0];
    std::array<std::uint8_t, 256> weights{};
    std::size_t num_syms = 0;

    if (hdr >= 128) {
        num_syms = static_cast<std::size_t>(hdr) - 127;
        std::size_t nbytes = (num_syms + 1) / 2;
        if (1 + nbytes > src.size()) return false;
        for (std::size_t i = 0; i < num_syms; ++i) {
            std::uint8_t b = src[1 + i / 2];
            weights[i] = (i & 1) ? (b & 0x0F) : (b >> 4);
        }
        out_consumed = 1 + nbytes;
    } else {
        if (1 + hdr > src.size()) return false;
        FseTable wt_fse;
        std::size_t fse_hdr_sz = 0;
        if (!DecodeFseHeader(src.subspan(1, hdr), 12, 6, wt_fse, fse_hdr_sz)) return false;
        if (fse_hdr_sz > hdr) return false;
        RevBitReader br;
        if (!br.Init(src.subspan(1 + fse_hdr_sz, hdr - fse_hdr_sz))) return false;
        std::uint32_t s1 = br.ReadBits(wt_fse.accuracy_log);
        std::uint32_t s2 = br.ReadBits(wt_fse.accuracy_log);
        bool even = true;
        while (num_syms < 255) {
            const auto& e = even ? wt_fse.entries[s1] : wt_fse.entries[s2];
            weights[num_syms++] = e.symbol;
            if (br.BitsRemaining() < e.nb_bits) {
                weights[num_syms++] = (even ? wt_fse.entries[s2] : wt_fse.entries[s1]).symbol;
                break;
            }
            if (even) {
                s1 = e.new_state + br.ReadBits(e.nb_bits);
            } else {
                s2 = e.new_state + br.ReadBits(e.nb_bits);
            }
            even = !even;
        }
        out_consumed = 1 + hdr;
    }

    if (num_syms == 0 || num_syms > 255) return false;
    std::uint32_t weight_sum = 0;
    for (std::size_t i = 0; i < num_syms; ++i) {
        if (weights[i] > 0) weight_sum += 1U << (weights[i] - 1);
    }
    int max_bits = HighBit32(weight_sum) + 1;
    std::uint32_t total = 1U << max_bits;
    std::uint32_t rem = total - weight_sum;
    if (rem == 0 || (rem & (rem - 1)) != 0 || max_bits > 11) return false;
    weights[num_syms++] = static_cast<std::uint8_t>(HighBit32(rem) + 1);

    std::array<std::uint32_t, 16> rank_count{};
    for (std::size_t i = 0; i < num_syms; ++i) {
        if (weights[i] > 0) ++rank_count[weights[i]];
    }
    std::array<std::uint32_t, 16> rank_start{};
    std::uint32_t cur = 0;
    for (int w = 1; w <= max_bits; ++w) {
        rank_start[w] = cur;
        cur += rank_count[w] << (w - 1);
    }

    out.max_bits = static_cast<std::uint8_t>(max_bits);
    out.entries.assign(total, {});
    for (std::size_t s = 0; s < num_syms; ++s) {
        std::uint8_t w = weights[s];
        if (w == 0) continue;
        std::uint8_t nb = static_cast<std::uint8_t>(max_bits + 1 - w);
        std::uint32_t count = 1U << (w - 1);
        std::uint32_t start = rank_start[w];
        rank_start[w] += count;
        for (std::uint32_t i = 0; i < count; ++i) {
            out.entries[start + i] = {static_cast<std::uint8_t>(s), nb};
        }
    }
    return true;
}

inline bool DecodeHuffStream(std::span<const std::uint8_t> src, const HuffTable& tbl,
                             std::uint8_t* dst, std::size_t dst_len) {
    RevBitReader br;
    if (!br.Init(src)) return false;
    for (std::size_t i = 0; i < dst_len; ++i) {
        std::uint32_t idx = br.PeekBits(tbl.max_bits);
        const auto& e = tbl.entries[idx];
        br.ConsumeBits(e.nb_bits);
        dst[i] = e.symbol;
    }
    return true;
}

inline bool DecompressFrame(std::span<const std::uint8_t> src, std::vector<std::uint8_t>& dst, std::size_t* out_consumed = nullptr) {
    if (src.size() < 6) return false;
    std::uint32_t magic = 0;
    std::memcpy(&magic, src.data(), 4);
    if (magic != kZstdMagic) return false;

    std::size_t pos = 4;
    std::uint8_t fhd = src[pos++];
    bool single_seg = (fhd >> 5) & 1;
    bool content_csum = (fhd >> 2) & 1;
    std::uint32_t fcs_flag = (fhd >> 6) & 3;
    std::uint32_t did_flag = fhd & 3;
    if (!single_seg) {
        if (pos >= src.size()) return false;
        ++pos; // window descriptor
    }
    static constexpr std::size_t kDidSz[4] = {0, 1, 2, 4};
    pos += kDidSz[did_flag];

    std::uint64_t fcs = 0;
    std::size_t fcs_bytes = (fcs_flag == 0) ? (single_seg ? 1 : 0) : (1 << fcs_flag);
    if (pos + fcs_bytes > src.size()) return false;
    if (fcs_bytes > 0) {
        std::memcpy(&fcs, src.data() + pos, fcs_bytes);
        if (fcs_flag == 1) fcs += 256;
        pos += fcs_bytes;
    }

    dst.clear();
    if (fcs > 0 && fcs < 256ULL * 1024 * 1024) dst.reserve(static_cast<std::size_t>(fcs));

    HuffTable prev_huff;
    bool has_huff = false;
    FseTable prev_ll, prev_of, prev_ml;
    bool has_ll = false, has_of = false, has_ml = false;
    std::uint32_t rep_off[3] = {1, 4, 8};
    std::vector<std::uint8_t> lit_buf;

    bool last_block = false;
    while (!last_block) {
        if (pos + 3 > src.size()) return false;
        std::uint32_t bh = src[pos] | (src[pos + 1] << 8) | (src[pos + 2] << 16);
        pos += 3;
        last_block = (bh & 1) != 0;
        std::uint32_t btype = (bh >> 1) & 3;
        std::uint32_t bsize = bh >> 3;

        if (btype == 0) { // Raw
            if (pos + bsize > src.size()) return false;
            dst.insert(dst.end(), src.data() + pos, src.data() + pos + bsize);
            pos += bsize;
        } else if (btype == 1) { // RLE
            if (pos >= src.size()) return false;
            std::uint8_t val = src[pos++];
            dst.insert(dst.end(), bsize, val);
        } else if (btype == 2) { // Compressed
            if (pos + bsize > src.size()) return false;
            auto blk = src.subspan(pos, bsize);
            pos += bsize;
            std::size_t bp = 0;

            // 1. Literals section
            std::uint8_t lhdr = blk[bp];
            std::uint32_t ltype = lhdr & 3;
            std::uint32_t size_fmt = (lhdr >> 2) & 3;
            std::uint32_t lit_regen = 0, lit_comp = 0;
            std::size_t lhdr_sz = 0;
            if (ltype <= 1) {
                if (size_fmt == 0 || size_fmt == 2) { lit_regen = lhdr >> 3; lhdr_sz = 1; }
                else if (size_fmt == 1) { lit_regen = (lhdr >> 4) | (blk[bp + 1] << 4); lhdr_sz = 2; }
                else { lit_regen = (lhdr >> 4) | (blk[bp + 1] << 4) | (blk[bp + 2] << 12); lhdr_sz = 3; }
            } else {
                if (size_fmt <= 1) {
                    std::uint32_t v = blk[bp] | (blk[bp + 1] << 8) | (blk[bp + 2] << 16);
                    lit_regen = (v >> 4) & 0x3FF; lit_comp = (v >> 14) & 0x3FF; lhdr_sz = 3;
                } else if (size_fmt == 2) {
                    std::uint32_t v = blk[bp] | (blk[bp + 1] << 8) | (blk[bp + 2] << 16) | (blk[bp + 3] << 24);
                    lit_regen = (v >> 4) & 0x3FFF; lit_comp = (v >> 18) & 0x3FFF; lhdr_sz = 4;
                } else {
                    std::uint64_t v = 0;
                    std::memcpy(&v, blk.data() + bp, 5);
                    lit_regen = static_cast<std::uint32_t>((v >> 4) & 0x3FFFF);
                    lit_comp = static_cast<std::uint32_t>((v >> 22) & 0x3FFFF);
                    lhdr_sz = 5;
                }
            }
            bp += lhdr_sz;
            lit_buf.resize(lit_regen);

            if (ltype == 0) {
                if (bp + lit_regen > blk.size()) return false;
                std::memcpy(lit_buf.data(), blk.data() + bp, lit_regen);
                bp += lit_regen;
            } else if (ltype == 1) {
                if (bp >= blk.size()) return false;
                std::memset(lit_buf.data(), blk[bp++], lit_regen);
            } else {
                if (bp + lit_comp > blk.size()) return false;
                auto lpay = blk.subspan(bp, lit_comp);
                bp += lit_comp;
                std::size_t lpp = 0;
                if (ltype == 2) {
                    std::size_t hsz = 0;
                    if (!DecodeHuffmanTable(lpay, prev_huff, hsz)) return false;
                    has_huff = true;
                    lpp = hsz;
                } else if (!has_huff) {
                    return false;
                }
                auto streams = lpay.subspan(lpp);
                if (size_fmt == 0) {
                    if (!DecodeHuffStream(streams, prev_huff, lit_buf.data(), lit_regen)) return false;
                } else {
                    if (streams.size() < 6) return false;
                    std::uint16_t s1, s2, s3;
                    std::memcpy(&s1, streams.data(), 2);
                    std::memcpy(&s2, streams.data() + 2, 2);
                    std::memcpy(&s3, streams.data() + 4, 2);
                    if (6 + s1 + s2 + s3 > streams.size()) return false;
                    std::size_t s4 = streams.size() - 6 - s1 - s2 - s3;
                    std::size_t q = (lit_regen + 3) / 4;
                    if (!DecodeHuffStream(streams.subspan(6, s1), prev_huff, lit_buf.data(), q)) return false;
                    if (!DecodeHuffStream(streams.subspan(6 + s1, s2), prev_huff, lit_buf.data() + q, q)) return false;
                    if (!DecodeHuffStream(streams.subspan(6 + s1 + s2, s3), prev_huff, lit_buf.data() + 2 * q, q)) return false;
                    if (!DecodeHuffStream(streams.subspan(6 + s1 + s2 + s3, s4), prev_huff, lit_buf.data() + 3 * q, lit_regen - 3 * q)) return false;
                }
            }

            // 2. Sequences section
            std::uint32_t seq_cnt = blk[bp++];
            if (seq_cnt >= 128) {
                if (seq_cnt < 255) seq_cnt = ((seq_cnt - 128) << 8) + blk[bp++];
                else { seq_cnt = (blk[bp] | (blk[bp + 1] << 8)) + 0x7F00; bp += 2; }
            }
            if (seq_cnt == 0) {
                dst.insert(dst.end(), lit_buf.begin(), lit_buf.end());
                continue;
            }

            std::uint8_t modes = blk[bp++];
            auto pick_table = [&](std::uint32_t mode, const FseTable& def, FseTable& prev, bool& has_prev,
                                  std::uint32_t max_sym, std::uint8_t max_log) -> const FseTable* {
                if (mode == 0) return &def;
                if (mode == 1) {
                    prev.accuracy_log = 0;
                    prev.entries = {{blk[bp++], 0, 0}};
                    has_prev = true;
                    return &prev;
                }
                if (mode == 2) {
                    std::size_t hsz = 0;
                    if (!DecodeFseHeader(blk.subspan(bp), max_sym, max_log, prev, hsz)) return nullptr;
                    bp += hsz;
                    has_prev = true;
                    return &prev;
                }
                return has_prev ? &prev : nullptr;
            };

            const FseTable* tLL = pick_table((modes >> 6) & 3, PredefinedLLTable(), prev_ll, has_ll, 35, 9);
            const FseTable* tOF = pick_table((modes >> 4) & 3, PredefinedOFTable(), prev_of, has_of, 31, 8);
            const FseTable* tML = pick_table((modes >> 2) & 3, PredefinedMLTable(), prev_ml, has_ml, 52, 9);
            if (!tLL || !tOF || !tML || bp >= blk.size()) return false;

            RevBitReader sbr;
            if (!sbr.Init(blk.subspan(bp))) return false;
            std::uint32_t stLL = sbr.ReadBits(tLL->accuracy_log);
            std::uint32_t stOF = sbr.ReadBits(tOF->accuracy_log);
            std::uint32_t stML = sbr.ReadBits(tML->accuracy_log);

            static constexpr std::uint32_t kLLBase[36] = {
                0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,18,20,22,24,28,32,40,48,64,128,256,512,1024,2048,4096,8192,16384,32768,65536
            };
            static constexpr std::uint8_t kLLBits[36] = {
                0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,3,3,4,6,7,8,9,10,11,12,13,14,15,16
            };
            static constexpr std::uint32_t kMLBase[53] = {
                3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,
                37,39,41,43,47,51,59,67,83,99,131,259,515,1027,2051,4099,8195,16387,32771,65539
            };
            static constexpr std::uint8_t kMLBits[53] = {
                0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
                1,1,1,1,2,2,3,3,4,4,5,7,8,9,10,11,12,13,14,15,16
            };

            std::size_t lit_pos = 0;
            for (std::uint32_t si = 0; si < seq_cnt; ++si) {
                const auto& eLL = tLL->entries[stLL];
                const auto& eML = tML->entries[stML];
                const auto& eOF = tOF->entries[stOF];

                std::uint32_t of_val = (1U << eOF.symbol) + sbr.ReadBits(eOF.symbol);
                std::uint32_t ml = kMLBase[eML.symbol] + sbr.ReadBits(kMLBits[eML.symbol]);
                std::uint32_t ll = kLLBase[eLL.symbol] + sbr.ReadBits(kLLBits[eLL.symbol]);

                std::uint32_t offset = 0;
                if (of_val > 3) {
                    offset = of_val - 3;
                    rep_off[2] = rep_off[1];
                    rep_off[1] = rep_off[0];
                    rep_off[0] = offset;
                } else {
                    std::uint32_t idx = (ll == 0) ? of_val : (of_val - 1);
                    if (idx < 3) {
                        offset = rep_off[idx];
                        if (idx == 1) std::swap(rep_off[0], rep_off[1]);
                        else if (idx == 2) { std::uint32_t t = rep_off[2]; rep_off[2] = rep_off[1]; rep_off[1] = rep_off[0]; rep_off[0] = t; }
                    } else {
                        offset = rep_off[0] - 1;
                        rep_off[2] = rep_off[1];
                        rep_off[1] = rep_off[0];
                        rep_off[0] = offset;
                    }
                }

                if (lit_pos + ll > lit_buf.size()) return false;
                dst.insert(dst.end(), lit_buf.data() + lit_pos, lit_buf.data() + lit_pos + ll);
                lit_pos += ll;

                if (offset == 0 || offset > dst.size()) return false;
                for (std::uint32_t m = 0; m < ml; ++m) {
                    dst.push_back(dst[dst.size() - offset]);
                }

                if (si + 1 < seq_cnt) {
                    stLL = eLL.new_state + sbr.ReadBits(eLL.nb_bits);
                    stML = eML.new_state + sbr.ReadBits(eML.nb_bits);
                    stOF = eOF.new_state + sbr.ReadBits(eOF.nb_bits);
                }
            }
            if (lit_pos < lit_buf.size()) {
                dst.insert(dst.end(), lit_buf.begin() + static_cast<std::ptrdiff_t>(lit_pos), lit_buf.end());
            }
        } else {
            return false;
        }
    }

    if (content_csum) pos += 4;
    if (out_consumed) *out_consumed = pos;
    return true;
}

} // namespace cs2::resourcesystem::zstd
