#pragma once
// The GI's emitters' numbers (gpu_gi3d.cpp): each emissive draw's material (its strength left out) has one, kept in the
// voxels it makes, and its strength this render. Private to the engine; tests include it directly.

#include <kin/core/math3d.hpp>
#include <unordered_map>
#include <vector>

namespace kin::gpu {

constexpr u32 max_gi_emitters = 2048;
// A number not asked for in this many renders is given to another emitter when all are taken: by then no level's voxels
// hold it (the slowest is made again within 32 renders of a change).
constexpr u32 gi_emitter_rest = 256;

struct GiEmitterNumbers {
    std::unordered_map<u64, u32> of; // from 1
    std::vector<Vec4f> strength;
    std::vector<u32> tick; // when each was last asked for

    void clear() {
        of.clear();
        strength.clear();
        tick.clear();
    }

    // `key`'s number, its strength `wanted` in render `now`; 0 when another draw gave it another strength in this
    // render, or every number is in use.
    u32 number(u64 key, Vec4f wanted, u32 now) {
        if (const auto it = of.find(key); it != of.end()) {
            const u32 slot = it->second - 1;
            if (tick[slot] == now && strength[slot] != wanted)
                return 0u;
            strength[slot] = wanted;
            tick[slot] = now;
            return it->second;
        }
        if (strength.size() < max_gi_emitters) {
            strength.push_back(wanted);
            tick.push_back(now);
            of.emplace(key, static_cast<u32>(strength.size()));
            return static_cast<u32>(strength.size());
        }
        // All taken: the one left the longest, if long enough (a material whose colour changes every render leaves one
        // behind each time).
        if (now == full_at)
            return 0u;
        auto oldest = of.end();
        for (auto it = of.begin(); it != of.end(); ++it)
            if (oldest == of.end() || tick[it->second - 1] < tick[oldest->second - 1])
                oldest = it;
        if (oldest == of.end() || now - tick[oldest->second - 1] < gi_emitter_rest) {
            full_at = now; // (not looked for again this render)
            return 0u;
        }
        const u32 taken = oldest->second;
        of.erase(oldest);
        strength[taken - 1] = wanted;
        tick[taken - 1] = now;
        of.emplace(key, taken);
        return taken;
    }

private:
    u32 full_at = ~0u;
};

} // namespace kin::gpu
