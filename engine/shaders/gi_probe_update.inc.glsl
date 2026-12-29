// kin's GI probes (docs/3d_plan.md, G5b): each probe of the batch takes its rays into its tiles, a workgroup a probe
// and a thread a texel inside a tile (the borders copied after). Irradiance (8 x 8): each texel's direction, the
// cosine-weighted mean of the rays' light (the light a surface facing that way receives, over pi). Moments (16 x 16):
// the mean of the rays' distances and their squares, weighted by the cosine to the 50th (each texel sees a narrow
// cone). Each update retains at most `hysteresis` of the previous result. Young probes limit that share by age,
// with a shorter lighting history while bounce feedback builds up across batches. The irradiance's alpha counts
// the updates (1 once traced). A full lighting check can restart a probe whose change exceeds its usual noise
// (kept in its data's w, past 1). A separate lamp check adjusts only the lamp estimate, preserving the probe age.
// The border texels hold their octahedral neighbours, so that filtering across a tile's edge reads the other side of
// the sphere. A probe whose rays meet more than a quarter backs is inside something: it gives nothing until that
// changes.
layout(local_size_x = 16, local_size_y = 16) in;

#ifdef KIN_GI_ADAPTIVE
layout(std430, set = 1, binding = 3) buffer Answers { uvec4 answers[]; };
layout(std430, set = 0, binding = 0) readonly buffer List {
#else
layout(std430, set = 0, binding = 0) readonly buffer Rays {
    vec4 rays[];
};
layout(std430, set = 0, binding = 1) readonly buffer List {
#endif
    uint list[]; // the batch: a probe's stored index in its level, its level in the top 8
};
layout(set = 1, binding = 0, rgba16f) uniform image3D uIrradiance; // a: 1 once the probe has had an update
layout(set = 1, binding = 1, rg16f) uniform image3D uMoments;
layout(set = 1, binding = 2, rgba16f) uniform image3D uProbeData;

#include "kin_gi.inc.glsl"
#include "kin_gi_rays.inc.glsl"

struct Opening {
    vec4 area; // xyz: receiving opening, w: lamp reach
    vec4 history; // irradiance history cap per level
    vec4 channels; // affected RGB components
};
layout(std140, set = 2, binding = 0) uniform Params {
    KinGiProbes probes;
    uvec4 batch; // x: levels checking all light (bits 0..3) or lamps only (4..7), y: probes, z: rays per probe,
                 // w: optional second answer offset in vec4s
    mat4 rotation;
    vec4 misc;   // x: hysteresis, y: distance cap (spacings), z: signed emission reference, w: changing openings
    vec4 light_history;    // per-level sunlight cap, leaving visibility and probe age intact
    vec4 emission_history; // independent cap for emission and sky feedback
    Opening openings[16];
#ifdef KIN_GI_ADAPTIVE
    uvec4 adaptive; // state offset (vec4s), wake epoch, force updates, reserved
#endif
} p;

shared vec4 found[256];
shared vec3 non_solar[256];
shared vec3 ways[256];
shared uint backs;
shared vec3 irradiance_history;
#ifdef KIN_GI_ADAPTIVE
shared uint unstable;
shared uvec4 scheduling;
#endif
shared float updates; // the probe's updates so far
shared float age;     // its lighting history's: the same, or 0 where that starts again
shared float noise;   // how much one update's light usually differs from the history (a share of it)
shared vec2 moments_inside[196];   // the moments' tile inside its border, after this update
shared vec4 irradiance_inside[36]; // the irradiance's

shared vec4 non_solar_inside[36];
shared vec4 group_inside[2][36];

vec4 answer(uint index) {
#ifdef KIN_GI_ADAPTIVE
    return uintBitsToFloat(answers[index]);
#else
    return rays[index];
#endif
}

#ifdef KIN_GI_ADAPTIVE
bool changed(vec3 target, vec3 previous) {
    vec3 tolerance = vec3(1e-4) + .01 * max(abs(target), abs(previous));
    return any(greaterThan(abs(target - previous), tolerance));
}
#endif

// The most of its lighting history a probe keeps after `count` updates. When the grid takes several batches to
// fill, the first visits see incomplete bounce feedback. Weight the first three lighting samples 1:2:3, then use the
// ordinary history limit. Distances are available immediately.
float lighting_history(float count, bool partial_grid) {
    const float keep = min(p.misc.x, count / (count + 1.0));
    return partial_grid && count < 3.0 ? min(keep, count / (count + 2.0)) : keep;
}

// The texel of an n x n tile (a map inside a border of one) whose value texel `t` holds: itself inside, its octahedral
// neighbour on the border.
ivec2 source_of(ivec2 t, int n) {
    const int last = n - 1;
    const bool left = t.x == 0, right = t.x == last, top = t.y == 0, bottom = t.y == last;
    if ((left || right) && (top || bottom)) {
        return ivec2(left ? n - 2 : 1, top ? n - 2 : 1);
    }
    if (top) {
        return ivec2(last - t.x, 1);
    }
    if (bottom) {
        return ivec2(last - t.x, n - 2);
    }
    if (left) {
        return ivec2(1, last - t.y);
    }
    if (right) {
        return ivec2(n - 2, last - t.y);
    }
    return t;
}

// Border texel `i` of an n x n tile (4 (n - 1) of them): the top row, the bottom row, then the left and right columns
// between them.
ivec2 border_texel(int i, int n) {
    if (i < n) {
        return ivec2(i, 0);
    }
    if (i < 2 * n) {
        return ivec2(i - n, n - 1);
    }
    const int j = i - 2 * n;
    return j < n - 2 ? ivec2(0, 1 + j) : ivec2(n - 1, 1 + j - (n - 2));
}

vec3 direction_of(ivec2 texel, int n) {
    return kin_gi_direction((vec2(texel) - 0.5) / float(n - 2) * 2.0 - 1.0);
}

void main() {
    const uint b = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x;
    if (b >= p.batch.y) {
        return;
    }
    const uint entry = list[b];
    const int k = int(entry >> 24u), index = int(entry & 0x7fffffu);
    const ivec3 counts = ivec3(p.probes.counts.xyz);
#ifdef KIN_GI_ADAPTIVE
    if (k >= int(p.probes.bias.w) || index >= counts.x * counts.y * counts.z) return;
#endif
    const ivec3 st = ivec3(index % counts.x, (index / counts.x) % counts.y, index / (counts.x * counts.y));
    const ivec3 probe = ivec3(st.xy, st.z + k * counts.z);
    const float farthest = p.misc.y * p.probes.level[k].w;
    const vec4 data = imageLoad(uProbeData, probe);
    if (data.w == 0.0) {
        return; // asleep (the whole workgroup)
    }
    const uint local = gl_LocalInvocationIndex;
    const uint n = p.batch.z;
    const bool split = KIN_HAS_GI_HISTORIES && p.batch.w != 0u;
    const ivec3 non_solar_delta = ivec3(counts.x * 8, 0, 0);
    const bool groups = split && imageSize(uIrradiance).y == counts.y * 16;
    const ivec3 group_delta = ivec3(0, counts.y * 8, 0);
#ifdef KIN_GI_ADAPTIVE
    const uint state_at = p.adaptive.x + uint(k * counts.x * counts.y * counts.z + index);
    const uint base = b * (n + 16u);
    uvec4 state = answers[state_at];
    if (state.x == p.adaptive.y && (state.w & 0x80000000u) != 0u) return;
#endif
    if (local == 0u) {
        backs = 0u;
        irradiance_history = vec3(p.misc.x);
        if (KIN_HAS_GI_CHANGES && p.misc.w > 0.0) {
            const ivec3 first = ivec3(p.probes.level[k].xyz);
            const float spacing = p.probes.level[k].w;
            const vec3 at = vec3(first + kin_gi_wrap(st - first, counts)) * spacing + data.xyz;
            for (int i = 0; i < int(p.misc.w); ++i) {
                const vec4 area = p.openings[i].area;
                // A separate lamp history can respond across the full beam. For
                // combined estimates narrow the fade to protect distant bounce.
                const float d = distance(at, area.xyz) - spacing;
                if (d < area.w) {
                    const float range = split ? area.w : min(area.w, sqrt(2.0 * spacing * area.w));
                    const float fade = smoothstep(0.0, range, d);
                    const float limit = mix(p.openings[i].history[k], 1.0, fade);
                    const vec3 cap = mix(vec3(1.0), vec3(limit), p.openings[i].channels.rgb);
                    irradiance_history = min(irradiance_history, cap);
                }
            }
        }
        updates = imageLoad(uIrradiance, ivec3(probe.xy * 8 + 1, probe.z)).a;
#ifdef KIN_GI_ADAPTIVE
        scheduling = state.x == p.adaptive.y ? state : uvec4(p.adaptive.y, 0, 0, 0);
        unstable = 0u;
        if (data.w < 0.0) {
            updates = 0.0;
            scheduling.yz = uvec2(0);
        }
#endif
    }
    barrier();
#ifdef KIN_GI_ADAPTIVE
    if (local < 16u && uintBitsToFloat(answers[base + local]).w < 0.0) atomicAdd(backs, 1u);
    barrier();
    if (backs > 4u) {
        if (local == 0u) {
            imageStore(uProbeData, probe, vec4(data.xyz, -1.0));
            answers[state_at] = uvec4(p.adaptive.y, 0, 0, scheduling.w & 0x7fffffffu);
        }
        return; // classification-only: retain inaccessible history, clear it on recovery
    }
#endif
    for (uint r = local; r < n; r += 256u) {
#ifdef KIN_GI_ADAPTIVE
        const vec4 v = answer(base + 16u + r);
#else
        const vec4 v = answer(b * n + r);
#endif
        found[r] = v;
        if (split) non_solar[r] = answer(p.batch.w + b * n + r).rgb;
        ways[r] = normalize(mat3(p.rotation) * kin_gi_fibonacci(r, n, uint(index)));
#ifndef KIN_GI_ADAPTIVE
        if (v.w < 0.0) {
            atomicAdd(backs, 1u);
        }
#endif
    }
    memoryBarrierShared();
    barrier();
    const float keep = min(p.misc.x, updates / (updates + 1.0));
    const bool partial_grid = int(p.batch.y) < counts.x * counts.y * counts.z * int(p.probes.bias.w);

    // Each thread one texel inside a tile: the moments' 14 x 14 first, then the irradiance's 6 x 6, each one walk over
    // the rays; then the borders copy them.
    if (local < 196u) {
        const ivec2 t = ivec2(1 + int(local % 14u), 1 + int(local / 14u));
        const vec3 dir = direction_of(t, 16);
        vec2 sum = vec2(0.0);
        float total = 0.0;
        for (uint r = 0u; r < n; ++r) {
            // The cosine to the 50th, as e^(50 (c - 1)) (the same near 1, where it is not nothing).
            const float w = exp2(72.13475 * (dot(dir, ways[r]) - 1.0));
            const float d = min(abs(found[r].w), farthest);
            sum += w * vec2(d, d * d);
            total += w;
        }
        const ivec3 at = ivec3(probe.xy * 16 + t, probe.z);
        vec2 value = imageLoad(uMoments, at).rg;
#ifdef KIN_GI_ADAPTIVE
        if (data.w < 0.0) value = vec2(0);
#endif
        if (total > 1e-6) {
            value = mix(sum / total, value, keep);
            imageStore(uMoments, at, vec4(value, 0.0, 0.0));
        }
#ifdef KIN_GI_ADAPTIVE
        if (data.w < 0.0 && total <= 1e-6) imageStore(uMoments, at, vec4(0));
#endif
        moments_inside[local] = value;
    }
    memoryBarrierShared();
    barrier();
    // The light each direction receives this update, before it joins the history.
    ivec3 at = ivec3(0);
    vec4 value = vec4(0.0), steady = vec4(0.0);
    vec3 sum = vec3(0.0), non_solar_sum = vec3(0.0);
    float total = 0.0;
    if (local < 36u) {
        const uint i = local;
        const ivec2 t = ivec2(1 + int(i % 6u), 1 + int(i / 6u));
        const vec3 dir = direction_of(t, 8);
        vec3 group_sum[2] = vec3[2](vec3(0), vec3(0));
        // A probe sits in front of the receiver by the lookup bias plus its relocation along this
        // direction. A nearby blocker then covers too much of the hemisphere. Only compensate forward
        // offsets, where moving back toward the receiver cannot bring a hit closer.
        const float spacing = p.probes.level[k].w;
        const float setback = max(p.probes.bias.x * spacing + dot(data.xyz, dir), 0.0);
        // Bias plus relocation can put the estimated receiver behind a wall. For nearby hits
        // bound the offset by the mean distance in the opposite direction. Read the nearest
        // interior texel of the 14 x 14 distance map that this workgroup just updated.
        const ivec2 rear = clamp(ivec2((kin_gi_octahedral(-dir) + 1.0) * 7.0), ivec2(0), ivec2(13));
        const float gap = moments_inside[rear.y * 14 + rear.x].x;
        const float local_setback = min(setback, gap);
        for (uint r = 0u; r < n; ++r) {
            // A one-sided back hit is invalid lighting, not a black surface. Keep it in moments/classification,
            // but exclude its weight here so it cannot darken a probe that remains active.
            if (found[r].w < 0.0) {
                continue;
            }
            // Approximate a hit as a small patch facing the probe. In units of the hit distance,
            // the receiver sees it along way + a*dir. Its solid angle scales by (1+a*c)/length^3
            // (inverse square times foreshortening). Keep the sampled cosine so grazing rays still
            // fade to zero. Clamp the distance to one spacing to bound the sub-grid correction.
            const float c = max(0.0, dot(dir, ways[r]));
            // Fade out the local constraint over the range of the visibility moments.
            const float offset = mix(local_setback, setback, smoothstep(spacing, farthest, found[r].w));
            const float a = offset / max(found[r].w, spacing);
            const float d2 = 1.0 + a * (2.0 * c + a);
            const float w = c * (1.0 + a * c) * inversesqrt(d2) / d2;
            sum += w * found[r].rgb;
            if (split) non_solar_sum += w * non_solar[r];
            if (groups) {
                // All 36 directions read the same two slots. Keep these out of shared
                // memory so the 256-ray case still fits the 16 KiB workgroup budget.
                const uint slot = p.batch.w + (p.batch.y + b) * n + r;
                group_sum[0] += w * answer(slot).rgb;
                group_sum[1] += w * answer(slot + p.batch.y * n).rgb;
            }
            total += w;
        }
        at = ivec3(probe.xy * 8 + t, probe.z);
        value = imageLoad(uIrradiance, at);
        steady = split ? imageLoad(uIrradiance, at + non_solar_delta) : vec4(0);
#ifdef KIN_GI_ADAPTIVE
        if (data.w < 0.0) {
            value = steady = vec4(0);
            if (total <= 1e-6) {
                imageStore(uIrradiance, at, value);
                if (split) imageStore(uIrradiance, at + non_solar_delta, steady);
            }
        }
        if (total <= 1e-6) atomicOr(unstable, 1u);
#endif
        // These two tiles are independent of the current emission gains. The base tile
        // above them contains only the sun, sky and untagged lamps.
        if (groups) {
            for (int j = 0; j < 2; ++j) {
                const ivec3 pos = at + group_delta + j * non_solar_delta;
                vec4 bank = imageLoad(uIrradiance, pos);
#ifdef KIN_GI_ADAPTIVE
                if (data.w < 0.0) bank = vec4(0);
#endif
                if (total > 1e-6) {
                    const bool stale = bank.a != p.misc.z;
                    const vec3 sample_light = group_sum[j] / total;
#ifdef KIN_GI_ADAPTIVE
                    if (changed(sample_light, bank.rgb)) atomicOr(unstable, 1u);
#endif
                    const float bank_keep = min(lighting_history(updates, partial_grid), p.emission_history[k]);
                    bank.rgb = mix(sample_light, bank.rgb, stale ? 0.0 : bank_keep);
                    bank.a = p.misc.z;
                }
                imageStore(uIrradiance, pos, bank);
                group_inside[j][i] = bank;
            }
        }
        const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
        const float then = dot(value.rgb, luma);
        irradiance_inside[i] = vec4(total > 1e-6 ? dot(sum / total, luma) : then, then, 0.0, 0.0);
    }
    memoryBarrierShared();
    barrier();
    if (local == 0u) {
        float difference = 0.0, light = 1e-4;
        for (int i = 0; i < 36; ++i) {
            const vec2 v = irradiance_inside[i].xy;
            difference += abs(v.x - v.y);
            light += max(v.x, v.y);
        }
        difference /= light;
        age = updates;
        noise = max(data.w - 1.0, 0.0);
        if ((p.batch.x >> k & 1u) != 0u && noise > 0.0 && difference > 0.05 + 1.5 * noise) {
            age = 0.0;
        } else if (updates >= 2.0) {
            // (At least 0.002: less is lost in the data's half floats, and 0 is a probe that has not found it yet.)
            noise = max(noise > 0.0 ? mix(noise, min(difference, 2.0 * noise + 0.02), 0.1) : difference, 0.002);
        }
    }
    memoryBarrierShared();
    barrier();
    const float lighting_keep = lighting_history(age, partial_grid);
    const float counted = min(age + 1.0, 1024.0);
    if (local < 36u) {
        const uint i = local;
        if (total > 1e-6) {
            const vec3 target = sum / total;
            const float light_keep = min(lighting_keep, p.light_history[k]);
            vec3 combined = mix(target, value.rgb, min(irradiance_history, light_keep));
            vec3 visible = target;
            if (split) {
                const vec3 other = non_solar_sum / total;
#ifdef KIN_GI_ADAPTIVE
                if (changed(other, steady.rgb)) atomicOr(unstable, 1u);
#endif
                const bool muted = p.misc.z < 0.0;
                const bool was_muted = steady.a < 0.0;
                const bool stale = was_muted && -steady.a != abs(p.misc.z);
                // Native rays store non-solar light here. Voxel rays store lamp
                // light, so an opening can cut its history without cutting the sky.
                const float keep_other = stale ? 0.0 : min(lighting_keep, p.emission_history[k]);
                vec3 other_keep = min(irradiance_history, keep_other);
                if ((p.batch.x >> (KIN_GI_MAX_LEVELS + k) & 1u) != 0u) {
                    // Track lamp motion per channel. A disappearing beam leaves at most 4% after two
                    // visits. Small fluctuations keep more history. A shutter can still respond faster.
                    const vec3 peak = max(other, steady.rgb);
                    const vec3 change = abs(other - steady.rgb) / max(peak, vec3(1e-5));
                    other_keep = min(other_keep, mix(vec3(0.9), vec3(0.2), change));
                }
                const vec3 filtered = mix(other, steady.rgb, other_keep);
                // The displayed tile excludes any muted estimate. Never subtract it a second
                // time or let an old, incompatible group contribute when a different lamp returns.
                if (muted || was_muted || vec3(light_keep) != other_keep) {
                    const vec3 base_light = max(target - other, vec3(0));
                    const vec3 old_base = was_muted ? value.rgb : max(value.rgb - steady.rgb, vec3(0));
                    const vec3 base_filtered = mix(base_light, old_base, light_keep);
                    combined = muted ? base_filtered : min(base_filtered + filtered, vec3(65504));
                    if (muted) visible = base_light;
                }
                steady = vec4(filtered, muted ? p.misc.z : counted);
                imageStore(uIrradiance, at + non_solar_delta, steady);
            }
#ifdef KIN_GI_ADAPTIVE
            if (changed(visible, value.rgb)) atomicOr(unstable, 1u);
#endif
            value = vec4(combined, counted);
            imageStore(uIrradiance, at, value);
        }
        irradiance_inside[i] = value;
        if (split) non_solar_inside[i] = steady;
    }
    memoryBarrierShared();
    barrier();
    // The borders: 60 of the moments' tile, 28 of the irradiance's.
    if (local < 60u) {
        const ivec2 t = border_texel(int(local), 16);
        const ivec2 from = source_of(t, 16) - 1;
        imageStore(uMoments, ivec3(probe.xy * 16 + t, probe.z), vec4(moments_inside[from.y * 14 + from.x], 0.0, 0.0));
    } else if (local < 88u) {
        const ivec2 t = border_texel(int(local - 60u), 8);
        const ivec2 from = source_of(t, 8) - 1;
        const ivec3 at = ivec3(probe.xy * 8 + t, probe.z);
        imageStore(uIrradiance, at, irradiance_inside[from.y * 6 + from.x]);
        if (split) imageStore(uIrradiance, at + non_solar_delta, non_solar_inside[from.y * 6 + from.x]);
        if (groups) {
            for (int j = 0; j < 2; ++j)
                imageStore(uIrradiance, at + group_delta + j * non_solar_delta, group_inside[j][from.y * 6 + from.x]);
        }
    }
    if (local == 0u) {
#ifdef KIN_GI_ADAPTIVE
        scheduling.z = min(scheduling.z + 1u, 1024u);
        scheduling.y = unstable == 0u && scheduling.z >= 64u ? min(scheduling.y + 1u, 8u) : 0u;
        scheduling.w &= 0x7fffffffu;
        answers[state_at] = scheduling;
        imageStore(uProbeData, probe, vec4(data.xyz, 1.0));
#else
        imageStore(uProbeData, probe, vec4(data.xyz, float(backs) > 0.25 * float(n) ? -1.0 : 1.0 + noise));
#endif
    }
}
