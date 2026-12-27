#include "texture_encode.hpp"

#include <algorithm>
#include <array>
#include <bc7decomp.h>
#include <bc7enc.h>
#include <cmath>
#include <cstring>
#include <kin/core/jobs.hpp>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace kin_pack {
namespace {

using kin::f32;
using kin::i32;
using kin::u32;
using kin::u64;
using kin::u8;
using kin::Vec2i;

// A mip level as it is averaged: four floats a texel (linear light, a direction, or the value itself).
struct Level {
    Vec2i size{};
    std::vector<f32> texels;
};

f32 to_linear(f32 v) {
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}
f32 to_srgb(f32 v) {
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}
u8 byte(f32 v) {
    return static_cast<u8>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

void parallel_rows(kin::JobSystem& jobs, i32 rows, const auto& row) {
    jobs.parallel_for(rows, [&](i32 y) { row(y); });
}

Level first_level(const kin::Image& image, TextureUse use, kin::JobSystem& jobs) {
    std::array<f32, 256> linear;
    for (std::size_t i = 0; i < linear.size(); ++i) {
        linear[i] = to_linear(static_cast<f32>(i) / 255.0f);
    }
    Level out{image.size, std::vector<f32>(image.rgba.size())};
    const std::size_t stride = static_cast<std::size_t>(image.size.x) * 4;
    parallel_rows(jobs, image.size.y, [&](i32 y) {
        const u8* in = image.rgba.data() + static_cast<std::size_t>(y) * stride;
        f32* to = out.texels.data() + static_cast<std::size_t>(y) * stride;
        for (std::size_t i = 0; i < stride; ++i) {
            const f32 v = static_cast<f32>(in[i]) / 255.0f;
            to[i] = use == TextureUse::Normal                 ? v * 2.0f - 1.0f
                    : use == TextureUse::Colour && i % 4 != 3 ? linear[in[i]]
                                                              : v;
        }
    });
    return out;
}

// Half as large (each side at least 1): each texel the average of those it covers, by how much of each it covers, so
// that an odd side loses none. Colour counts by its alpha, so that what is clear does not bleed into what shows.
Level next_level(const Level& from, TextureUse use, kin::JobSystem& jobs) {
    const Vec2i size{std::max(from.size.x / 2, 1), std::max(from.size.y / 2, 1)};
    Level out{size, std::vector<f32>(static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) * 4)};
    const f32 step_x = static_cast<f32>(from.size.x) / static_cast<f32>(size.x);
    const f32 step_y = static_cast<f32>(from.size.y) / static_cast<f32>(size.y);
    parallel_rows(jobs, size.y, [&](i32 y) {
        const f32 top = static_cast<f32>(y) * step_y, bottom = top + step_y;
        const i32 y1 = std::min(static_cast<i32>(std::ceil(bottom)), from.size.y);
        for (i32 x = 0; x < size.x; ++x) {
            const f32 left = static_cast<f32>(x) * step_x, right = left + step_x;
            const i32 x1 = std::min(static_cast<i32>(std::ceil(right)), from.size.x);
            std::array<f32, 4> sum{}, plain{};
            f32 total = 0.0f, shown = 0.0f;
            for (i32 sy = static_cast<i32>(top); sy < y1; ++sy) {
                const f32 share_y = std::min(bottom, static_cast<f32>(sy + 1)) - std::max(top, static_cast<f32>(sy));
                for (i32 sx = static_cast<i32>(left); sx < x1; ++sx) {
                    const f32 share =
                        share_y * (std::min(right, static_cast<f32>(sx + 1)) - std::max(left, static_cast<f32>(sx)));
                    const f32* t =
                        from.texels.data() + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(from.size.x) +
                                              static_cast<std::size_t>(sx)) *
                                                 4;
                    const f32 weight = use == TextureUse::Colour ? share * t[3] : share;
                    for (std::size_t c = 0; c < 3; ++c) {
                        sum[c] += t[c] * weight;
                        plain[c] += t[c] * share;
                    }
                    sum[3] += t[3] * share;
                    shown += weight;
                    total += share;
                }
            }
            f32* to =
                out.texels.data() +
                (static_cast<std::size_t>(y) * static_cast<std::size_t>(size.x) + static_cast<std::size_t>(x)) * 4;
            for (std::size_t c = 0; c < 3; ++c) {
                to[c] = shown > 0.0f ? sum[c] / shown : plain[c] / total; // (all clear: its colour as it is)
            }
            to[3] = sum[3] / total;
            if (use == TextureUse::Normal) {
                const f32 length = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
                if (length > 1e-6f) {
                    for (std::size_t c = 0; c < 3; ++c) {
                        to[c] /= length;
                    }
                } else {
                    to[0] = to[1] = 0.0f, to[2] = 1.0f;
                }
            }
        }
    });
    return out;
}

// A BC4 block's eight values, as its ends give them where the first is the greater (the only blocks made here; equal
// ends: that one value).
std::array<i32, 8> channel_values(i32 a, i32 b) {
    std::array<i32, 8> value{a, b};
    for (i32 k = 1; k < 7; ++k) {
        value[static_cast<std::size_t>(k) + 1] = ((7 - k) * a + k * b + 3) / 7;
    }
    return value;
}

// One channel of a block (BC4): the two ends that, moved in from the channel's least and most, miss it by the least,
// with the six values between them.
void encode_channel(const std::array<u8, 64>& rgba, std::size_t channel, u8* out) {
    std::array<i32, 16> v;
    for (std::size_t i = 0; i < 16; ++i) {
        v[i] = rgba[i * 4 + channel];
    }
    const auto [low, high] = std::ranges::minmax(v);
    i32 best_a = high, best_b = low;
    u64 best_bits = 0;
    i32 best_error = INT32_MAX;
    const i32 reach = high > low ? std::min((high - low) / 16 + 1, 4) : 0;
    for (i32 a = high; a >= high - reach && best_error > 0; --a) {
        for (i32 b = low; b <= low + reach && best_error > 0; ++b) {
            if (a < b || (a == b && high != low)) {
                continue;
            }
            const std::array<i32, 8> value = channel_values(a, b);
            i32 error = 0;
            u64 bits = 0;
            for (std::size_t i = 0; i < 16; ++i) {
                std::size_t pick = 0;
                i32 miss = INT32_MAX;
                for (std::size_t k = 0; k < (a > b ? 8u : 1u); ++k) {
                    const i32 d = v[i] - value[k];
                    if (d * d < miss) {
                        miss = d * d;
                        pick = k;
                    }
                }
                error += miss;
                bits |= static_cast<u64>(pick) << (3 * i);
            }
            if (error < best_error) {
                best_error = error, best_a = a, best_b = b, best_bits = bits;
            }
        }
    }
    out[0] = static_cast<u8>(best_a);
    out[1] = static_cast<u8>(best_b);
    for (std::size_t i = 0; i < 6; ++i) {
        out[2 + i] = static_cast<u8>(best_bits >> (8 * i));
    }
}

kin::CompressedImage::Level encode_level(const Level& level, TextureUse use, kin::JobSystem& jobs) {
    bc7enc_compress_block_params params;
    bc7enc_compress_block_params_init(&params);
    if (use != TextureUse::Colour) {
        bc7enc_compress_block_params_init_linear_weights(&params);
    }
    params.m_uber_level = 1;
    const i32 across = (level.size.x + 3) / 4, down = (level.size.y + 3) / 4;
    kin::CompressedImage::Level out{
        level.size, std::vector<u8>(static_cast<std::size_t>(across) * static_cast<std::size_t>(down) * 16)};
    parallel_rows(jobs, down, [&](i32 by) {
        for (i32 bx = 0; bx < across; ++bx) {
            std::array<u8, 64> block; // the last texel repeated past an edge
            for (i32 i = 0; i < 16; ++i) {
                const i32 x = std::min(bx * 4 + i % 4, level.size.x - 1),
                          y = std::min(by * 4 + i / 4, level.size.y - 1);
                const f32* t =
                    level.texels.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(level.size.x) +
                                           static_cast<std::size_t>(x)) *
                                              4;
                for (std::size_t c = 0; c < 4; ++c) {
                    block[static_cast<std::size_t>(i) * 4 + c] =
                        byte(use == TextureUse::Normal            ? t[c] * 0.5f + 0.5f
                             : use == TextureUse::Colour && c < 3 ? to_srgb(t[c])
                                                                  : t[c]);
                }
            }
            u8* to =
                out.bytes.data() +
                (static_cast<std::size_t>(by) * static_cast<std::size_t>(across) + static_cast<std::size_t>(bx)) * 16;
            if (use == TextureUse::Normal) {
                encode_channel(block, 0, to);
                encode_channel(block, 1, to + 8);
            } else {
                bc7enc_compress_block(to, block.data(), &params);
            }
        }
    });
    return out;
}

} // namespace

kin::CompressedImage encode_texture(const kin::Image& image, TextureUse use, kin::JobSystem& jobs) {
    if (!image.valid()) {
        throw std::invalid_argument("encode_texture: no image");
    }
    static std::once_flag once;
    std::call_once(once, bc7enc_compress_block_init);
    kin::CompressedImage out;
    out.format = use == TextureUse::Normal   ? kin::TextureFormat::Bc5RgUnorm
                 : use == TextureUse::Colour ? kin::TextureFormat::Bc7RgbaSrgb
                                             : kin::TextureFormat::Bc7RgbaUnorm;
    out.size = image.size;
    for (Level level = first_level(image, use, jobs);; level = next_level(level, use, jobs)) {
        out.levels.push_back(encode_level(level, use, jobs));
        if (level.size.x == 1 && level.size.y == 1) {
            return out;
        }
    }
}

kin::f64 texture_quality(const kin::Image& image, const kin::CompressedImage& encoded, TextureUse use) {
    const std::vector<u8>& blocks = encoded.levels.front().bytes;
    const i32 across = (image.size.x + 3) / 4;
    const std::size_t channels = use == TextureUse::Normal ? 2 : 4;
    u64 sum = 0;
    for (std::size_t b = 0; b < blocks.size() / 16; ++b) {
        const u8* block = blocks.data() + b * 16;
        std::array<std::array<u8, 4>, 16> texels{};
        if (use == TextureUse::Normal) {
            for (std::size_t c = 0; c < 2; ++c) {
                const std::array<i32, 8> value = channel_values(block[c * 8], block[c * 8 + 1]);
                u64 bits = 0;
                for (std::size_t i = 0; i < 6; ++i) {
                    bits |= static_cast<u64>(block[c * 8 + 2 + i]) << (8 * i);
                }
                for (std::size_t i = 0; i < 16; ++i) {
                    texels[i][c] = static_cast<u8>(value[bits >> (3 * i) & 7]);
                }
            }
        } else {
            std::array<bc7decomp::color_rgba, 16> out;
            bc7decomp::unpack_bc7(block, out.data());
            for (std::size_t i = 0; i < 16; ++i) {
                texels[i] = {out[i].r, out[i].g, out[i].b, out[i].a};
            }
        }
        const i32 bx = static_cast<i32>(b) % across * 4, by = static_cast<i32>(b) / across * 4;
        for (i32 i = 0; i < 16; ++i) {
            const i32 x = bx + i % 4, y = by + i / 4;
            if (x >= image.size.x || y >= image.size.y) {
                continue;
            }
            const std::size_t at =
                (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.size.x) + static_cast<std::size_t>(x)) *
                4;
            for (std::size_t c = 0; c < channels; ++c) {
                const i32 d = static_cast<i32>(image.rgba[at + c]) - texels[static_cast<std::size_t>(i)][c];
                sum += static_cast<u64>(d * d);
            }
        }
    }
    const kin::f64 mean = static_cast<kin::f64>(sum) / (static_cast<kin::f64>(image.rgba.size() / 4 * channels));
    return mean > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mean) : 99.0;
}

std::vector<u8> write_dds(const kin::CompressedImage& image) {
    if (!image.valid()) {
        throw std::invalid_argument("write_dds: no image");
    }
    u32 dxgi = 0;
    switch (image.format) {
    case kin::TextureFormat::Bc5RgUnorm:
        dxgi = 83;
        break;
    case kin::TextureFormat::Bc7RgbaUnorm:
        dxgi = 98;
        break;
    case kin::TextureFormat::Bc7RgbaSrgb:
        dxgi = 99;
        break;
    default:
        throw std::invalid_argument("write_dds: a format encode_texture does not make");
    }
    std::array<u32, 37> header{}; // the magic, DDS_HEADER (31 words) and DDS_HEADER_DXT10 (5)
    header[0] = 0x20534444;       // "DDS "
    header[1] = 124;
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000; // caps, height, width, format, mips, linear size
    header[3] = static_cast<u32>(image.size.y);
    header[4] = static_cast<u32>(image.size.x);
    header[5] = static_cast<u32>(image.levels.front().bytes.size());
    header[7] = static_cast<u32>(image.levels.size());
    header[19] = 32;                                   // DDS_PIXELFORMAT
    header[20] = 0x4;                                  // a four-character code,
    header[21] = 0x30315844;                           // "DX10": the format is in the second header
    header[27] = 0x1000 | 0x400000 | 0x8;              // a texture with mips
    header[32] = dxgi, header[33] = 3, header[35] = 1; // a 2D texture, one of it
    std::vector<u8> out(sizeof(header));
    for (std::size_t i = 0; i < header.size(); ++i) {
        for (std::size_t b = 0; b < 4; ++b) {
            out[i * 4 + b] = static_cast<u8>(header[i] >> (8 * b));
        }
    }
    for (const kin::CompressedImage::Level& level : image.levels) {
        out.insert(out.end(), level.bytes.begin(), level.bytes.end());
    }
    return out;
}

} // namespace kin_pack
