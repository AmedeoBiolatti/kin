#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <kin/core/math3d.hpp>
#include <kin/core/types.hpp>
#include <limits>
#include <span>
#include <vector>

namespace kin::gpu {

// A light of the light grid (as gi_light.comp's): place and reach, colour and the square of the size, a spot's way and
// the cosine of its outer angle (a point light: -2), 1 / (cos inner - cos outer) and its shadow's layer (a point
// light's cube's first; -1: none).
struct GridLight {
    f32 at[4], colour[4], axis[4], cone[4];
};
static_assert(sizeof(GridLight) == 64);

// Where a sphere's part in front of a camera (clip w at least `near_w`) shows, along one axis: the least and the most
// of row . p / w . p over it, for a view-projection's `row` (its x or y one) and its `w` row, each with its translation
// in w. Exact for a sphere wholly in front; one the camera's plane cuts is bounded by its tangents that are in front
// and by the circle it meets the plane w = near_w in. False: none of it is in front.
inline bool sphere_extent(Vec4f row, Vec4f w, Vec3f c, f32 r, f32 near_w, f32& lo, f32& hi) {
    const Vec3f A{row.x, row.y, row.z}, B{w.x, w.y, w.z};
    const f32 a = dot(A, c) + row.w, b = dot(B, c) + w.w;
    const f32 AA = dot(A, A), AB = dot(A, B), BB = dot(B, B), rr = r * r;
    const f32 length_b = std::sqrt(BB);
    if (b + r * length_b < near_w)
        return false;
    lo = std::numeric_limits<f32>::max();
    hi = -lo;
    const auto add = [&](f32 x) {
        lo = std::min(lo, x);
        hi = std::max(hi, x);
    };
    // The planes row - x w through the eye that touch the sphere.
    const f32 q2 = b * b - rr * BB, q1 = a * b - rr * AB, q0 = a * a - rr * AA;
    const auto touch = [&](f32 x) {
        const Vec3f n{A.x - x * B.x, A.y - x * B.y, A.z - x * B.z};
        const f32 nn = dot(n, n);
        if (!(nn > 0.0f))
            return;
        const f32 d = (a - x * b) / nn; // the plane's foot from the centre: the point touched
        const Vec3f p{c.x - n.x * d, c.y - n.y * d, c.z - n.z * d};
        if (dot(B, p) + w.w >= near_w * 0.999f)
            add(x);
    };
    const f32 disc = q1 * q1 - q2 * q0;
    if (std::fabs(q2) > 1e-12f && disc >= 0.0f) {
        const f32 root = std::sqrt(disc);
        touch((q1 + root) / q2);
        touch((q1 - root) / q2);
    }
    // The circle in the plane w = near_w.
    if (BB > 0.0f) {
        const f32 h = (b - near_w) / length_b;
        if (std::fabs(h) < r) {
            const Vec3f on{c.x - B.x * h / length_b, c.y - B.y * h / length_b, c.z - B.z * h / length_b};
            const f32 mid = (dot(A, on) + row.w) / near_w;
            const f32 reach =
                std::sqrt(std::max(rr - h * h, 0.0f)) * std::sqrt(std::max(AA - AB * AB / BB, 0.0f)) / near_w;
            add(mid - reach);
            add(mid + reach);
        }
    }
    return lo <= hi;
}

struct LightGridBox {
    u32 x0 = 1, x1 = 0, y0 = 1, y1 = 0, z0 = 1, z1 = 0; // inclusive; x0 > x1 means empty
};

// Exact CPU construction of the shader's cell headers and ordered light IDs.
// Inputs are projected boxes inside the supplied nonzero grid dimensions, in
// point-then-spot order. One box per light; at most 256 of either kind.
struct LightGridLists {
    static constexpr u32 max_lights = 512, max_count = 0xfff, max_indices = 1u << 20;
    static_assert(max_lights <= max_count);
    std::vector<u32> data;
    std::vector<u64> axes; // X, Y, Z slabs, each with ceil(light count / 64) words
    std::vector<u32> runs; // where each run of X slabs with the same lights starts, and the end

    // False only on index overflow. Empty input produces the existing one-word
    // dummy binding; nonempty input with no covered cells keeps zero headers.
    bool build(std::span<const LightGridBox> boxes, u32 across, u32 down, u32 slices) {
        assert(across && down && slices && boxes.size() <= max_lights);
        u64 total = 0;
        for (const auto& b : boxes)
            if (b.x0 <= b.x1) {
                assert(b.x1 < across && b.y0 <= b.y1 && b.y1 < down && b.z0 <= b.z1 && b.z1 < slices);
                total += u64(b.x1 - b.x0 + 1) * (b.y1 - b.y0 + 1) * (b.z1 - b.z0 + 1);
            }
        if (boxes.empty() || total >= max_indices) {
            data.assign(1, 0);
            return total < max_indices;
        }
        const u32 words = static_cast<u32>((boxes.size() + 63) / 64);
        axes.assign(std::size_t(across + down + slices) * words, 0);
        u64* xs = axes.data();
        u64* ys = xs + std::size_t(across) * words;
        u64* zs = ys + std::size_t(down) * words;
        for (u32 i = 0; i < boxes.size(); ++i) {
            const auto& b = boxes[i];
            if (b.x0 > b.x1)
                continue;
            const u32 word = i / 64;
            const u64 bit = u64{1} << (i % 64);
            for (u32 x = b.x0; x <= b.x1; ++x)
                xs[std::size_t(x) * words + word] |= bit;
            for (u32 y = b.y0; y <= b.y1; ++y)
                ys[std::size_t(y) * words + word] |= bit;
            for (u32 z = b.z0; z <= b.z1; ++z)
                zs[std::size_t(z) * words + word] |= bit;
        }
        runs.assign(1, 0);
        for (u32 x = 1; x < across; ++x)
            if (!std::equal(xs + std::size_t(x) * words, xs + std::size_t(x + 1) * words,
                            xs + std::size_t(x - 1) * words))
                runs.push_back(x);
        runs.push_back(across);
        const u32 cells = across * down * slices;
        // Resize without first shrinking to the headers: retained index words
        // are overwritten once, rather than zeroed before being filled.
        data.resize(cells + static_cast<std::size_t>(total));
        const auto emit = [&]<bool single_word>() {
            const u32 n = single_word ? 1u : words;
            u32* row = data.data(); // this row of cells' headers
            u32* const indices = row + cells;
            u32* out = indices;
            u32 before = 0; // the IDs of the row before
            std::array<u64, max_lights / 64> yz{};
            for (u32 z = 0; z < slices; ++z)
                for (u32 y = 0; y < down; ++y, row += across) {
                    bool same = z + y != 0;
                    for (u32 w = 0; w < n; ++w) {
                        const u64 lights = ys[std::size_t(y) * words + w] & zs[std::size_t(z) * words + w];
                        same = same && lights == yz[w];
                        yz[w] = lights;
                    }
                    if (same) { // the row before's lists again, after them
                        const u32* const above = row - across;
                        if (before == 0) {
                            std::copy_n(above, across, row);
                            continue;
                        }
                        for (u32 x = 0; x < across; ++x)
                            row[x] = above[x] + (before << 12);
                        std::copy_n(out - before, before, out);
                        out += before;
                        continue;
                    }
                    const u32* const from = out;
                    for (std::size_t k = 0; k + 1 < runs.size(); ++k) {
                        const u32 begin = runs[k], end = runs[k + 1];
                        u32 header = static_cast<u32>(out - indices) << 12;
                        const u32* const list = out;
                        for (u32 w = 0; w < n; ++w) {
                            u64 bits = xs[std::size_t(begin) * words + w] & yz[w];
                            while (bits) {
                                *out++ = 64 * w + std::countr_zero(bits);
                                bits &= bits - 1;
                            }
                        }
                        // The run's first list, and the same for each cell after it.
                        const u32 count = static_cast<u32>(out - list);
                        header |= count;
                        if (end - begin == 1) {
                            row[begin] = header;
                            continue;
                        }
                        for (u32 x = begin; x < end; ++x, header += count << 12)
                            row[x] = header;
                        for (const u32* const stop = out + std::size_t(end - begin - 1) * count; out != stop; ++out)
                            *out = *(out - count);
                    }
                    before = static_cast<u32>(out - from);
                }
            assert(static_cast<u64>(out - indices) == total);
        };
        if (words == 1)
            emit.template operator()<true>();
        else
            emit.template operator()<false>();
        return true;
    }
};

// The light grid (the light variants'): at most this many point and as many spot lights a frame, each fragment looping
// over those of its cell only, a tile of grid_tile pixels by one of grid_slices slices of view depth (a slice farther
// than the last by a constant ratio, from grid_near). The fixed blocks (frame.lights, locals.spots: the plain and
// custom shaders, the overlay, particles) keep the 16 strongest of each.
inline constexpr u32 max_grid_lights = 256;
inline constexpr u32 grid_tile = 64;
inline constexpr u32 grid_slices = 32;
inline constexpr f32 grid_near = 0.1f;
static_assert(2 * max_grid_lights == LightGridLists::max_lights);

} // namespace kin::gpu
