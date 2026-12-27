// The textures kin_pack compresses (tools/kin_pack/texture_encode.hpp), decoded again and compared.
#include <algorithm>
#include <array>
#include <bc7decomp.h>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <kin/assets/content.hpp>
#include <kin/assets/image.hpp>
#include <kin/core/jobs.hpp>
#include <random>
#include <string>
#include <texture_encode.hpp>
using kin::f64;
using kin::i32;
using kin::u8;
using kin_pack::TextureUse;

namespace {

kin::Image make(kin::Vec2i size, const std::function<std::array<f64, 4>(f64, f64)>& texel) {
    kin::Image image{size, {}};
    for (i32 y = 0; y < size.y; ++y) {
        for (i32 x = 0; x < size.x; ++x) {
            for (const f64 v : texel((x + 0.5) / size.x, (y + 0.5) / size.y)) {
                image.rgba.push_back(static_cast<u8>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)));
            }
        }
    }
    return image;
}

// A BC4 block's channel, as the specification has it.
std::array<u8, 16> channel(const u8* block) {
    std::array<i32, 8> value{block[0], block[1]};
    for (i32 k = 1; k < 7; ++k) {
        value[static_cast<std::size_t>(k) + 1] =
            block[0] > block[1] ? static_cast<i32>(std::lround(((7 - k) * block[0] + k * block[1]) / 7.0))
            : k < 5             ? static_cast<i32>(std::lround(((5 - k) * block[0] + k * block[1]) / 5.0))
                                : (k == 5 ? 0 : 255);
    }
    kin::u64 bits = 0;
    for (int i = 0; i < 6; ++i) {
        bits |= static_cast<kin::u64>(block[2 + i]) << (8 * i);
    }
    std::array<u8, 16> out;
    for (std::size_t i = 0; i < 16; ++i) {
        out[i] = static_cast<u8>(value[bits >> (3 * i) & 7]);
    }
    return out;
}

kin::Image decode(const kin::CompressedImage& image, std::size_t index) {
    const kin::CompressedImage::Level& level = image.levels[index];
    kin::Image out{level.size, std::vector<u8>(static_cast<std::size_t>(level.size.x * level.size.y * 4))};
    const i32 across = (level.size.x + 3) / 4;
    for (i32 b = 0; b < static_cast<i32>(level.bytes.size() / 16); ++b) {
        const u8* block = level.bytes.data() + b * 16;
        std::array<bc7decomp::color_rgba, 16> texels{};
        if (image.format == kin::TextureFormat::Bc5RgUnorm) {
            const std::array<u8, 16> x = channel(block), y = channel(block + 8);
            for (std::size_t i = 0; i < 16; ++i) {
                texels[i].r = x[i], texels[i].g = y[i], texels[i].a = 255;
            }
        } else {
            [[maybe_unused]] const bool read = bc7decomp::unpack_bc7(block, texels.data());
            assert(read);
        }
        for (i32 i = 0; i < 16; ++i) {
            const i32 x = b % across * 4 + i % 4, y = b / across * 4 + i / 4;
            if (x < level.size.x && y < level.size.y) {
                const bc7decomp::color_rgba& t = texels[static_cast<std::size_t>(i)];
                const u8 rgba[4]{t.r, t.g, t.b, t.a};
                std::copy_n(rgba, 4, out.rgba.data() + (y * level.size.x + x) * 4);
            }
        }
    }
    return out;
}

// Peak signal to noise over the first `channels`, in dB: 40 is a difference nobody sees.
f64 psnr(const kin::Image& a, const kin::Image& b, std::size_t channels) {
    assert(a.size == b.size);
    f64 sum = 0.0;
    for (std::size_t i = 0; i < a.rgba.size(); ++i) {
        if (i % 4 < channels) {
            const f64 d = static_cast<f64>(a.rgba[i]) - b.rgba[i];
            sum += d * d;
        }
    }
    const f64 mean = sum / (static_cast<f64>(a.rgba.size()) / 4.0 * static_cast<f64>(channels));
    return mean > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mean) : 99.0;
}

std::array<f64, 4> bark(f64 x, f64 y) {
    const f64 n = 0.5 + 0.25 * std::sin(x * 40 + 6 * std::sin(y * 9)) + 0.15 * std::sin(y * 130 + x * 17);
    return {0.25 + 0.5 * n, 0.15 + 0.4 * n * n, 0.1 + 0.2 * n, 1.0};
}

void test_quality(kin::JobSystem& jobs) {
    const kin::Image colour = make({256, 128}, bark);
    const kin::CompressedImage bc7 = kin_pack::encode_texture(colour, TextureUse::Colour, jobs);
    assert(bc7.valid() && bc7.format == kin::TextureFormat::Bc7RgbaSrgb && bc7.levels.size() == 9);
    const f64 colour_db = psnr(colour, decode(bc7, 0), 4);

    const kin::Image leaf = make({64, 64}, [](f64 x, f64 y) {
        const f64 d = std::hypot(x - 0.5, y - 0.5);
        return std::array<f64, 4>{0.2 + 0.3 * x, 0.6, 0.1, std::clamp((0.4 - d) * 12.0, 0.0, 1.0)};
    });
    const f64 leaf_db = psnr(leaf, decode(kin_pack::encode_texture(leaf, TextureUse::Colour, jobs), 0), 4);

    const auto bumps = [](f64 x, f64 y) {
        const f64 nx = 0.5 * std::sin(x * 50), ny = 0.5 * std::sin(y * 37 + x * 5);
        const f64 nz = std::sqrt(1.0 - nx * nx - ny * ny);
        return std::array<f64, 4>{nx * 0.5 + 0.5, ny * 0.5 + 0.5, nz * 0.5 + 0.5, 1.0};
    };
    const kin::Image normal = make({128, 128}, bumps);
    const kin::CompressedImage bc5 = kin_pack::encode_texture(normal, TextureUse::Normal, jobs);
    assert(bc5.valid() && bc5.format == kin::TextureFormat::Bc5RgUnorm);
    const f64 normal_db = psnr(normal, decode(bc5, 0), 2);

    const kin::CompressedImage data = kin_pack::encode_texture(colour, TextureUse::Data, jobs);
    assert(data.format == kin::TextureFormat::Bc7RgbaUnorm);
    std::printf("colour %.1f dB, with alpha %.1f dB, normals %.1f dB, data %.1f dB\n", colour_db, leaf_db, normal_db,
                psnr(colour, decode(data, 0), 4));
    assert(colour_db > 40.0 && leaf_db > 38.0 && normal_db > 42.0);
    // What kin_pack goes by says the same.
    assert(std::abs(kin_pack::texture_quality(colour, bc7, TextureUse::Colour) - colour_db) < 0.01);
    assert(std::abs(kin_pack::texture_quality(normal, bc5, TextureUse::Normal) - normal_db) < 0.2);
}

void test_mips(kin::JobSystem& jobs) {
    // Black and white average to half the light, which sRGB stores as 188, not 128; data does average to 128.
    const kin::Image checks = make({64, 64}, [](f64 x, f64 y) {
        const f64 v = (static_cast<int>(x * 64) + static_cast<int>(y * 64)) % 2;
        return std::array<f64, 4>{v, v, v, 1.0};
    });
    const auto first = [&](TextureUse use) {
        return static_cast<int>(decode(kin_pack::encode_texture(checks, use, jobs), 1).rgba[0]);
    };
    assert(std::abs(first(TextureUse::Colour) - 188) <= 1 && std::abs(first(TextureUse::Data) - 128) <= 1);

    // What is clear does not colour what shows: green leaves on clear black stay green, half as dense.
    const kin::Image cut = make({64, 64}, [](f64 x, f64) {
        const bool leaf = static_cast<int>(x * 64) % 2 == 0;
        return leaf ? std::array<f64, 4>{0.0, 1.0, 0.0, 1.0} : std::array<f64, 4>{0.0, 0.0, 0.0, 0.0};
    });
    const kin::Image half = decode(kin_pack::encode_texture(cut, TextureUse::Colour, jobs), 1);
    assert(half.rgba[1] >= 252 && std::abs(half.rgba[3] - 128) <= 2);

    // Opposite slopes average to flat, at full length.
    const kin::Image ridge = make({64, 64}, [](f64 x, f64) {
        return std::array<f64, 4>{static_cast<int>(x * 64) % 2 ? 0.9 : 0.1, 0.5, 0.8, 1.0};
    });
    const kin::Image flat = decode(kin_pack::encode_texture(ridge, TextureUse::Normal, jobs), 1);
    assert(std::abs(flat.rgba[0] - 128) <= 1 && std::abs(flat.rgba[1] - 128) <= 1);
}

void test_sizes_and_files(kin::JobSystem& jobs) {
    kin::JobSystem one{{.workers = 1}};
    for (const kin::Vec2i size : {kin::Vec2i{1, 1}, {5, 3}, {37, 200}, {100, 1}}) {
        const kin::Image image = make(size, bark);
        for (const TextureUse use : {TextureUse::Colour, TextureUse::Normal, TextureUse::Data}) {
            const kin::CompressedImage encoded = kin_pack::encode_texture(image, use, jobs);
            assert(encoded.valid() && encoded.size == size);
            assert(encoded.levels.back().size == (kin::Vec2i{1, 1}));
            const std::vector<u8> file = kin_pack::write_dds(encoded);
            assert(file == kin_pack::write_dds(kin_pack::encode_texture(image, use, one))); // whatever the threads
            std::string error;
            const auto read = kin::decode_dds(file, &error);
            assert(read && error.empty());
            assert(read->format == encoded.format && read->size == size &&
                   read->levels.size() == encoded.levels.size());
            for (std::size_t i = 0; i < encoded.levels.size(); ++i) {
                assert(read->levels[i].bytes == encoded.levels[i].bytes);
            }
        }
    }
}

// kin_pack --texture: images compressed under their own names, those it would harm and those no pattern names as they
// are.
void test_pack_tool() {
    namespace fs = std::filesystem;
    const fs::path work = fs::temp_directory_path() / "kin_pack_texture_test", dir = work / "content";
    fs::remove_all(work);
    fs::create_directories(dir / "maps");
    const auto read = [](const fs::path& path) {
        std::ifstream in{path, std::ios::binary};
        return std::string{std::istreambuf_iterator<char>(in), {}};
    };
    kin::save_image(make({64, 64}, bark), dir / "rock_albedo.png");
    kin::save_image(make({64, 64}, bark), dir / "maps/keep_albedo.png");
    kin::save_image(make({64, 64}, bark), dir / "icon.png");
    std::minstd_rand random{7}; // four channels that have nothing to do with each other
    kin::save_image(make({64, 64},
                         [&](f64, f64) {
                             const auto any = [&] { return static_cast<f64>(random() % 256) / 255.0; };
                             return std::array<f64, 4>{any(), any(), any(), 0.1 + 0.9 * any()};
                         }),
                    dir / "noise_albedo.png");
    std::ofstream{dir / "rock_albedo.txt"} << "words";
    const auto pack = [&](const std::string& options) {
        const std::string command = std::string{"\""} + KIN_PACK_TOOL + "\" create \"" + dir.string() + "\" \"" +
                                    (work / "game.kinpak").string() + "\" " + options + " > \"" +
                                    (work / "said.txt").string() + "\"";
#if defined(_WIN32)
        const int code = std::system(("\"" + command + "\"").c_str()); // (cmd takes the outer quotes off)
#else
        const int code = std::system(command.c_str());
#endif
        return code == 0 ? read(work / "said.txt") : "failed";
    };
    const std::string rules = R"(--texture "maps/*=keep" --texture "*_albedo.png=colour")";
    const std::string said = pack(rules);
    assert(said.find("noise_albedo.png kept as it is") != std::string::npos);
    assert(said.find("1 textures compressed, 1 of them now") != std::string::npos);
    const auto check = [&](bool compressed) {
        const auto made = kin::ContentPack::open(work / "game.kinpak");
        assert(made && made->verify(nullptr) && made->entries().size() == 5);
        for (const kin::ContentPack::Entry& entry : made->entries()) {
            const std::span<const std::byte> bytes = made->bytes(entry);
            const std::string held{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
            if (entry.path == "rock_albedo.png" && compressed) {
                const auto image =
                    kin::decode_compressed_image({reinterpret_cast<const u8*>(held.data()), held.size()});
                assert(image && image->format == kin::TextureFormat::Bc7RgbaSrgb && image->levels.size() == 7);
            } else {
                assert(held == read(dir / entry.path));
            }
        }
    };
    check(true);
    assert(pack(rules).find("is up to date") != std::string::npos);
    assert(pack(rules + " --force").find("1 textures compressed, 0 of them now") !=
           std::string::npos); // from the cache
    check(true);
    assert(pack("").find("5 files") != std::string::npos); // other rules, another pack
    check(false);
    assert(!fs::exists(work / "game.kinpak.textures"));
    assert(pack("--texture \"*.png=blue\"") == "failed");
    fs::remove_all(work);
}

} // namespace

int main() {
    kin::JobSystem jobs{{.workers = 3}};
    test_pack_tool();
    test_quality(jobs);
    test_mips(jobs);
    test_sizes_and_files(jobs);
    std::puts("texture encode tests passed");
}
