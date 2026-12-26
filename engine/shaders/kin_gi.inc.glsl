// kin's global illumination (docs/3d_plan.md, G5): what its shaders share. The GI scene's walk (with KIN_GI_SCENE:
// the including shader declares uGiDistance, the scene's 3D distance texture) and the probes' light (with
// KIN_GI_PROBES: uGiIrradiance, uGiMoments and uGiProbes, the probes' 3D atlases).
//
// The GI scene is in levels (G5c), each a window of the same number of voxels, each level's voxels twice the last's,
// round the camera (or over the whole area where one level holds it). A window is stored wrapped round (toroidally): a
// voxel of world index w (in its level's voxels) is at w mod the window's size, so a window that moves keeps what it
// still covers and only the slab it gains is made. The levels are stacked along z in each texture.
//
// The probes (G5b; DDGI, Majercik et al. 2019) are a window of each level too: probe q (in probe steps from the world's
// origin) stands at q * spacing, plus its own offset (moved out of walls), and is stored at q mod the window's counts.
// Each holds, in a tile of the irradiance atlas, the light a surface facing each way receives (irradiance over pi, as
// kin's light colours are: a white surface shows it), 6 x 6 texels of an octahedral map with a border of one; and in a
// tile of the moments atlas the mean and mean square of its rays' distances each way, 14 x 14 with a border. A tile's
// layer is the probe's stored z (plus its level's), its place in the layer its stored x and y.

#define KIN_GI_MAX_LEVELS 4

// The GI scene's levels.
struct KinGiScene {
    vec4 size;      // xyz: voxels a window; w: levels
    vec4 level[4];  // xyz: the window's first voxel (whole numbers, in the level's voxels); w: the voxel's side (world)
};

// The probes' levels, as the frame's block and the compute shaders carry them.
struct KinGiProbes {
    vec4 counts;    // xyz: probes a window; w: 1 when they light the scene
    vec4 bias;      // x: the look-up moved out along the normal, y: toward the eye (in spacings); z: their light's
                    // strength; w: levels
    vec4 level[4];  // xyz: the window's first probe (whole numbers, in probe steps); w: the spacing (world)
    vec4 centre;    // xyz: unsnapped camera; abs(w): half a voxel block in probe steps; negative: last level is fixed
#if defined(KIN_GI_PROBES) && !defined(KIN_GI_SPLIT_FEEDBACK)
    vec4 emission_scale[2]; // surface reads only: RGB gains and matching lamp history generation
#endif
};

#include "kin_gi_address.inc.glsl"
#include "kin_features.inc.glsl"
#ifdef KIN_GI_PAIR
// For a caller that averages many look-ups (a rough reflection's rays): two of a point's eight probes are read, chosen
// as often as they count by the dice (in 0..1, new for each look-up).
bool kin_gi_pair = false;
float kin_gi_dice = 0.5;
#endif

vec2 kin_gi_sign(vec2 v) {
    return vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
}

// A unit direction to the square [-1, 1]^2 and back (the octahedron's faces unfolded).
vec2 kin_gi_octahedral(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * kin_gi_sign(n.xy);
}
vec3 kin_gi_direction(vec2 e) {
    vec3 v = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) {
        v.xy = (1.0 - abs(v.yx)) * kin_gi_sign(v.xy);
    }
    return normalize(v);
}

// Where window voxel `local` of level `k` is stored (the level's offset along z included).
ivec3 kin_gi_stored(KinGiScene g, int k, ivec3 local) {
    const ivec3 s = ivec3(g.size.xyz);
    const ivec3 st = kin_gi_wrap(local + ivec3(g.level[k].xyz), s);
    return ivec3(st.xy, st.z + k * s.z);
}

#ifdef KIN_GI_SCENE
#ifdef KIN_GI_SUBCELLS
// Single-sided, non-metallic faces can carry a tighter depth interval than the half-cell mask.
// Test the whole ray segment, including a margin for the walk's boundary step and plane roundoff.
bool kin_gi_outside_surface(ivec3 at, vec3 entry, vec3 segment) {
    const vec4 normal = texelFetch(uNormal, at, 0);
    const int code = int(round(normal.a * 255.0)) - 1;
    // Codes 1..96 cover 1..6 axial slices of 16. Codes 97..126 cover 1..3 diagonal slices of 10.
    if (code < 0 || code >= 126) return false;
    const vec3 n = normal.xyz * 2.0 - 1.0;
    const vec3 m = abs(n);
    float a, b, lo, hi;
    if (code < 96) {
        const int axis = m.x >= m.y && m.x >= m.z ? 0 : m.y >= m.z ? 1 : 2;
        lo = float(code & 15) / 16.0;
        hi = lo + float(1 + (code >> 4)) / 16.0;
        a = entry[axis];
        b = a + segment[axis];
    } else {
        const int k = m.x < m.y && m.x < m.z ? 0 : m.y < m.z ? 1 : 2;
        const int i = (k + 1) % 3, j = (k + 2) % 3;
        const float flip = n[i] * n[j] < 0.0 ? -1.0 : 1.0;
        lo = float((code - 96) % 10) / 10.0;
        hi = lo + float(1 + (code - 96) / 10) / 10.0;
        a = 0.5 + 0.5 * ((entry[i] - 0.5) + flip * (entry[j] - 0.5));
        b = a + 0.5 * (segment[i] + flip * segment[j]);
    }
    return max(a, b) < lo - 0.002 || min(a, b) > hi + 0.002;
}
#endif

bool kin_gi_inside(KinGiScene g, vec3 at) {
    const int last = int(g.size.w) - 1;
    const vec3 q = at / g.level[last].w - g.level[last].xyz;
    return all(greaterThanEqual(q, vec3(0.0))) && all(lessThan(q, g.size.xyz));
}

// Walks from `o` along the unit `way` (world) through the GI scene, up to `far` (world): true at the first voxel a
// surface is in (its stored place `hit`, its level `level`, and `t` where the ray reached it, world). It starts in the
// finest level whose window holds `o` and goes on in the next one up when it leaves a window. In a level: one voxel at
// a time where a surface is near, else in jumps the distances allow (from a voxel whose centre is d voxels from the
// nearest surface voxel's, no surface voxel's box is nearer than d - 1.74 to any point of it; the distances are kept
// to 8). `steps` counts what it took.
bool kin_gi_march(KinGiScene g, vec3 o, vec3 way, float far, int max_steps, out ivec3 hit, out int level, out float t,
                  inout int steps) {
    hit = ivec3(0);
    level = 0;
    t = 0.0;
    const vec3 size = g.size.xyz;
    const int levels = int(g.size.w);
    const vec3 inv = 1.0 / way;
    int k = 0;
    for (; k < levels; ++k) {
        const vec3 local = o / g.level[k].w - g.level[k].xyz;
        if (all(greaterThanEqual(local, vec3(0.0))) && all(lessThan(local, size))) {
            break;
        }
    }
    k = min(k, levels - 1); // outside every window: from the outermost one, where the ray meets it
    for (; k < levels; ++k) {
        const float cell = g.level[k].w;
        // In the level's window voxels, from where the ray is now.
        const vec3 lo = o / cell - g.level[k].xyz;
        const vec3 t0 = -lo * inv, t1 = (size - lo) * inv;
        const float enter = max(max(max(min(t0.x, t1.x), min(t0.y, t1.y)), min(t0.z, t1.z)), t / cell);
        const float leave = min(min(min(max(t0.x, t1.x), max(t0.y, t1.y)), max(t0.z, t1.z)), far / cell);
        float tv = enter + 1e-4;
        const ivec3 last = ivec3(size) - 1;
        for (; steps < max_steps && tv < leave; ++steps) {
            const vec3 q = lo + way * tv;
            const ivec3 voxel = clamp(ivec3(floor(q)), ivec3(0), last);
            const ivec3 at = kin_gi_stored(g, k, voxel);
            // A surface keeps its own seed throughout the flood: its distance is exactly zero. Every empty
            // voxel is at least one voxel from a seed, so this also gives occupancy without reading albedo.
            const float d = texelFetch(uGiDistance, at, 0).r;
            if (d == 0.0) {
#ifdef KIN_GI_SUBCELLS
                // Check coverage before accepting either side of the voxel's owner. Its normal and
                // radiance only describe a hit if the ray crosses an occupied part of the voxel.
                const uint mask = uint(round(texelFetch(uGiSubcells, at, 0).r * 255.0));
                if (mask != 0u && mask != 255u) {
                    // A touched voxel is a broad-phase hit. Visit the at most four half-size cells crossed inside
                    // it; empty parts do not acquire its owner's normal/radiance. A zero mask retains the coarse
                    // hit conservatively rather than opening an uninitialized or numerically uncertain surface.
                    const vec3 end_times = (vec3(voxel) + step(vec3(0.0), way) - lo) * inv;
                    const float end = min(min(min(end_times.x, end_times.y), end_times.z), leave);
                    if (kin_gi_outside_surface(at, q - vec3(voxel), way * (end - tv))) {
                        tv = max(end, tv) + 1e-4;
                        continue;
                    }
                    float fine = tv;
                    for (int j = 0; j < 4 && fine < end; ++j) {
                        const vec3 point = lo + way * fine;
                        const ivec3 sub = clamp(ivec3(floor((point - vec3(voxel)) * 2.0)), ivec3(0), ivec3(1));
                        const uint bit = uint(sub.x + 2 * sub.y + 4 * sub.z);
                        if ((mask & (1u << bit)) != 0u) {
                            hit = at;
                            level = k;
                            // Coverage confirms a possible surface, not its exact intersection. Keep the coarse
                            // entry distance conservative for the probe visibility estimator.
                            t = tv * cell;
                            return true;
                        }
                        const vec3 next =
                            (vec3(voxel) + (vec3(sub) + step(vec3(0.0), way)) * 0.5 - lo) * inv;
                        fine = max(min(min(next.x, next.y), next.z), fine) + 1e-4;
                    }
                    tv = max(end, tv) + 1e-4;
                    continue;
                }
#endif
                hit = at;
                level = k;
                t = tv * cell;
                return true;
            }
            if (d >= 3.0) {
                tv += d - 1.74;
            } else {
                const vec3 exit = (vec3(voxel) + step(vec3(0.0), way) - lo) * inv;
                tv = max(min(min(exit.x, exit.y), exit.z), tv) + 1e-4;
            }
        }
        t = max(tv, leave) * cell;
        if (steps >= max_steps || t >= far) {
            return false;
        }
    }
    return false;
}
#endif

#ifdef KIN_GI_PROBES
// Where direction `n` reads in the tile of the probe stored at `stored` (its level's z included) of an atlas whose
// tiles are `tile` texels a side (the map inside a border of one), as the coordinates of a sampler3D over the atlas.
vec3 kin_gi_atlas(ivec3 stored, vec3 n, float tile, vec3 counts, float levels) {
    const vec2 e = kin_gi_octahedral(n) * 0.5 + 0.5;
    const vec2 texel = vec2(stored.xy) * tile + 1.0 + e * (tile - 2.0);
    return vec3(texel / (counts.xy * tile), (float(stored.z) + 0.5) / (counts.z * levels));
}

// The probes' light of level `k` at `p` facing `n` (which the eight probes are weighted by), read the ways `ways`
// (`count` of them, up to 4) into `light`, the look-up moved to `biased` (world); false where none of the eight has
// light to give (asleep, in a wall, not yet traced).
bool kin_gi_level_light(KinGiProbes g, int k, vec3 p, vec3 biased, vec3 n, vec3 grid, vec3 ways[4], int count,
                        bool feedback, out vec3 light[4], out float coverage, out float support) {
    const ivec3 counts = ivec3(g.counts.xyz);
    const ivec2 extent = textureSize(uGiIrradiance, 0).xy;
    const bool split = KIN_HAS_GI_HISTORIES && extent.x == counts.x * 16;
    const bool groups = extent.y == counts.y * 16;
    const ivec3 base = clamp(ivec3(floor(grid)), ivec3(0), max(counts - 2, ivec3(0)));
    const vec3 alpha = clamp(grid - vec3(base), 0.0, 1.0);
    const float spacing = g.level[k].w;
    vec3 sum[4] = vec3[4](vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0));
    float total = 0.0;
#ifdef KIN_GI_RESOLVE_VISIBILITY
    float unoccluded_total = 0.0;
#endif
    float ready = 0.0, possible = 0.0;
#ifdef KIN_GI_PAIR
    // Two of the probes awake (one asleep gives no light), drawn by their shares, half a turn of the dice apart.
    int drawn[2] = int[2](0, 0);
    float awake = 0.0, asked = 0.0;
    if (kin_gi_pair) {
        float upto[8];
        for (int i = 0; i < 8; ++i) {
            const ivec3 offset = ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
            const ivec3 st = kin_gi_wrap(base + offset + ivec3(g.level[k].xyz), counts);
            const float state = texelFetch(uGiProbes, ivec3(st.xy, st.z + k * counts.z), 0).w;
            const vec3 trilinear = mix(1.0 - alpha, alpha, vec3(offset));
            const float share = trilinear.x * trilinear.y * trilinear.z;
            asked += state > 0.0 ? share : 0.0;
            awake += state < 0.5 ? 0.0 : share;
            upto[i] = awake;
        }
        for (int j = 0; j < 2; ++j) {
            const float at = fract(kin_gi_dice + 0.5 * float(j)) * awake;
            for (int i = 0; i < 7 && upto[i] <= at; ++i)
                drawn[j] = i + 1;
        }
    }
    const int reads = !kin_gi_pair ? 8 : awake > 0.0 ? 2 : 0;
#else
    const int reads = 8;
#endif
    for (int i = 0; i < reads; ++i) {
        ivec3 offset = ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
#ifdef KIN_GI_PAIR
        if (kin_gi_pair)
            offset = ivec3(drawn[i] & 1, (drawn[i] >> 1) & 1, (drawn[i] >> 2) & 1);
#endif
        const ivec3 world = base + offset + ivec3(g.level[k].xyz);
        const ivec3 st = kin_gi_wrap(world, counts);
        const ivec3 stored = ivec3(st.xy, st.z + k * counts.z);
        const vec4 data = texelFetch(uGiProbes, stored, 0);
        const vec3 trilinear = mix(1.0 - alpha, alpha, vec3(offset));
        float share = trilinear.x * trilinear.y * trilinear.z;
#ifdef KIN_GI_PAIR
        if (kin_gi_pair)
            share = 0.5; // (the rest is in the choice)
#endif
        // Sleeping/inside probes intentionally give no light. An untraced probe, however, is missing support:
        // normalizing its first ready neighbour to full strength makes a newly exposed slab pop into view.
        if (data.w > 0.0) {
            possible += share;
        }
        if (data.w < 0.5) {
            continue;
        }
        ready += share;
        const vec3 at = vec3(world) * spacing + data.xyz;
        const vec3 to_probe = at - p;
        const float facing = (dot(to_probe * inversesqrt(max(dot(to_probe, to_probe), 1e-12)), n) + 1.0) * 0.5;
        float weight = facing * facing + 0.2;
#ifdef KIN_GI_RESOLVE_VISIBILITY
        const float base_weight = max(weight, 1e-6);
        const float base_crushed = base_weight < 0.2 ? base_weight * base_weight * base_weight / 0.04 : base_weight;
#endif
        const vec3 from_probe = biased - at;
        const float d = length(from_probe);
        const vec2 m = textureLod(uGiMoments, kin_gi_atlas(stored, from_probe / max(d, 1e-6), 16.0, g.counts.xyz,
                                                           g.bias.w), 0.0).rg;
        if (d > m.x) {
            const float variance = abs(m.y - m.x * m.x);
            const float away = d - m.x;
            float chebyshev = variance / (variance + away * away);
            chebyshev = chebyshev * chebyshev * chebyshev;
            weight *= max(0.05, chebyshev);
        }
        weight = max(weight, 1e-6);
        if (weight < 0.2) {
            weight *= weight * weight / 0.04; // the faintest lose more: a probe that barely sees leaks less
        }
        weight *= share;
#ifdef KIN_GI_RESOLVE_VISIBILITY
        unoccluded_total += base_crushed * share;
#endif
#ifdef KIN_GI_SPLIT_FEEDBACK
        // Native bounce feedback reads both histories in one direction, sharing visibility and coordinates.
        vec3 uv = kin_gi_atlas(stored, ways[0], 8.0, g.counts.xyz, g.bias.w);
        if (split) uv.x *= 0.5;
        if (groups) uv.y *= 0.5;
        vec3 combined = textureLod(uGiIrradiance, uv, 0.0).rgb;
        if (split) {
            vec4 other = textureLod(uGiIrradiance, uv + vec3(0.5, 0, 0), 0.0);
            // Negative alpha is an emitter estimate omitted from the displayed tile. Feed it
            // back only for the same source group. counts.w carries its ID in native queries.
            if (other.a < 0.0) {
                if (abs(other.a + g.counts.w) > 0.25) other.rgb = vec3(0);
                combined += other.rgb;
            }
            if (groups) {
                // Bounce each group's unscaled radiance, regardless of its current gain.
                for (int j = 0; j < 2; ++j) {
                    vec4 bank = textureLod(uGiIrradiance, uv + vec3(0.5 * j, 0.5, 0), 0.0);
                    if (abs(bank.a - g.counts.w) < 0.25)
                        sum[2 + j] += weight * bank.rgb;
                }
            }
            sum[1] += weight * other.rgb;
        }
        sum[0] += weight * combined;
#else
        // Compose groups at lookup so even unvisited probes respond on the current render.
        for (int j = 0; j < count; ++j) {
            vec3 uv = kin_gi_atlas(stored, ways[j], 8.0, g.counts.xyz, g.bias.w);
            if (split) uv.x *= 0.5;
            if (groups) uv.y *= 0.5;
            vec3 radiance = textureLod(uGiIrradiance, uv, 0.0).rgb;
            if (groups) {
                for (int bank = 0; bank < 2; ++bank) {
                    const vec4 gain = g.emission_scale[bank];
                    // Without groups this never runs, yet the reads cost every probe. Only they go: with the whole
                    // loop gone the sums around it round otherwise.
                    vec4 reference = vec4(1.0, 1.0, 1.0, uv.x);
                    if (KIN_HAS_GI_GROUPS) {
                        reference = textureLod(uGiIrradiance, uv + vec3(0.5 * bank, 0.5, 0), 0.0);
                    }
                    if (abs(reference.a - gain.w) < 0.25)
                        radiance += reference.rgb * gain.rgb;
                }
                radiance = min(radiance, vec3(65504));
            }
            sum[j] += weight * radiance;
#ifdef KIN_GI_LAMP_FEEDBACK
            // Voxel feedback asks for two histories in the same direction.
            // Reuse the coordinates and visibility for the lamp tile.
            if (count == 2) {
                sum[1] += weight * textureLod(uGiIrradiance, uv + vec3(0.5, 0, 0), 0.0).rgb;
                break;
            }
#endif
        }
#endif
        total += weight;
    }
#ifdef KIN_GI_PAIR
    if (kin_gi_pair) {
        ready = awake;
        possible = asked;
    }
#endif
    for (int j = 0; j < 4; ++j) {
        light[j] = total > 0.0 ? sum[j] / total : vec3(0.0);
    }
    support = possible > 0.0 ? clamp(ready / possible, 0.0, 1.0) : 0.0;
    // Missing corners would darken each successive bounce. For feedback, use the full
    // estimate once the visible weight reaches one eighth (one of eight equal corners).
    // A barely visible corner adds little weight. Preserve the usual display coverage.
    coverage = feedback ? max(support, min(8.0 * total, 1.0)) : support;
#ifdef KIN_GI_RESOLVE_VISIBILITY
    // Forced visibility-floor weights retain at most .0045 after crushing: every probe round the point is hidden from
    // it (a tight spot the probes are too far apart for: under a ball on a plinth, a crease). Normalizing those tiny
    // weights must not restore the probes' full light there (filtered with a neighbour's, it would leak in): it goes
    // with the confidence. Keep that loss separate from domain/readiness support: gi_surface uses it to reconstruct
    // the receiver from nearby reliable lighting. The display's ambient replacement uses support alone; a failed or
    // partial repair must not admit unoccluded sky.
    const float retained = total / max(unoccluded_total, 1e-30);
    const float confidence = smoothstep(0.0045, 0.05, retained);
    for (int j = 0; j < 4; ++j) {
        light[j] *= confidence;
    }
    coverage *= 0.3 + 0.7 * confidence;
#endif
    return total > 0.0;
}

// The light a surface at `p` facing `n` receives from the probes (irradiance over pi), read the ways `ways` (`count` of
// them, up to 4: `n` for its diffuse light), seen from `to_eye` (unit, toward the camera; zero where there is none):
// from the finest level whose probes surround it, blended into the next one up over the last three probe cells of its
// window (over one, the step from one level's light to the next showed as a seam where the windows end). Each level's: the eight probes round it, each weighted by how near it is (trilinear), by whether it is in
// front of the surface (a wrapped cosine) and by whether it can see the surface (Chebyshev's inequality on its
// distances that way: a wall between them keeps its light out). A probe asleep, in a wall or not yet traced (its
// data's w under 0.5) gives nothing; a level none of whose eight gives anything leaves it to the next. False where no
// level's probes have anything for `p`. `coverage` is their share of the lighting: the rest must come from the
// caller's ambient/environment fallback, including at the outermost window. `light` is not premultiplied by it.
bool kin_gi_blended_light(KinGiProbes g, vec3 p, vec3 n, vec3 to_eye, vec3 ways[4], int count, bool fade_outer,
                          out vec3 light[4], out float coverage, out float support) {
    light = vec3[4](vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0));
    coverage = 0.0;
    support = 0.0;
    const int levels = int(g.bias.w);
    const vec3 last = g.counts.xyz - 1.0;
    for (int k = 0; k < levels; ++k) {
        const float spacing = g.level[k].w;
        const vec3 biased = p + (n * g.bias.x + to_eye * g.bias.y) * spacing;
        const vec3 domain_grid = biased / spacing - g.level[k].xyz;
        if (any(lessThan(domain_grid, vec3(0.0))) || any(greaterThan(domain_grid, last))) {
            continue;
        }
        // The normal offset selects probes on the free side of the surface. The eye offset only protects
        // visibility: including it in interpolation makes the irradiance field follow the camera.
        const vec3 grid = (p + n * (g.bias.x * spacing)) / spacing - g.level[k].xyz;
        vec3 here[4];
        float ready, available;
        // Preserve the usual blend with coarser levels. Only the last level has no
        // other source to supply the missing part of the next bounce.
        const bool feedback = !fade_outer && k == levels - 1;
        if (!kin_gi_level_light(g, k, p, biased, n, grid, ways, count, feedback, here, ready, available)) {
            continue;
        }
        // Storage scrolls a whole voxel block at a time. The fade follows the camera continuously, inset by half
        // a block so it reaches zero before *either* storage position runs out of probes. A fixed window uses its
        // actual bounds instead. Without this guard a smooth spatial ramp still jumps whenever storage scrolls.
        const bool stationary = k == levels - 1 && g.centre.w < 0.0;
        const float guard = stationary ? 0.0 : abs(g.centre.w);
        // A window kept over the area stops following the camera. Its far side then fades from where it really is.
        // Its near side is the area's own edge, with no light missing beyond it: that keeps the fade it would have
        // round the camera, past the edge, so that the light does not jump when the window lets go.
        const vec3 middle = (g.level[k].xyz + g.counts.xyz * 0.5) * spacing;
        const vec3 held = clamp(g.centre.xyz, middle - guard * spacing, middle + guard * spacing);
        const vec3 low = stationary ? domain_grid
                                    : (biased - min(g.centre.xyz, held)) / spacing + g.counts.xyz * 0.5;
        const vec3 high = stationary ? domain_grid
                                     : (biased - max(g.centre.xyz, held)) / spacing + g.counts.xyz * 0.5;
        const vec3 edge = min(low, last - high) - vec3(guard);
        const float width = max(0.25, min(3.0, min(min(last.x, last.y), last.z) * 0.5 - guard));
        // A fixed outer level contains the whole requested scene: do not fade its floor/roof toward unoccluded
        // ambient. Feedback likewise keeps its outer light (the output fallback is not lost bounce energy).
        const float inside = stationary || (!fade_outer && k == levels - 1)
                                 ? 1.0 : smoothstep(0.0, width, min(min(edge.x, edge.y), edge.z));
        support += (1.0 - support) * inside * available;
        const float share = (1.0 - coverage) * inside * ready;
        for (int j = 0; j < count; ++j) {
            light[j] += share * here[j];
        }
        coverage += share;
        if (coverage >= 1.0) {
            return true;
        }
    }
    if (coverage > 0.0) {
        for (int j = 0; j < count; ++j) {
            light[j] /= coverage;
        }
    }
    return coverage > 0.0;
}

bool kin_gi_light(KinGiProbes g, vec3 p, vec3 n, vec3 to_eye, vec3 ways[4], int count, out vec3 light[4],
                  out float coverage) {
    float support;
    return kin_gi_blended_light(g, p, n, to_eye, ways, count, true, light, coverage, support);
}

// Display reconstruction needs domain/readiness separately from visibility confidence: a visibility hole must not
// acquire the unoccluded sky lighting used outside a probe window.
bool kin_gi_light(KinGiProbes g, vec3 p, vec3 n, vec3 to_eye, vec3 ways[4], int count, out vec3 light[4],
                  out float coverage, out float support) {
    return kin_gi_blended_light(g, p, n, to_eye, ways, count, true, light, coverage, support);
}

// Feedback lighting has no ambient replacement here (the voxel shader already adds the sky's direct light).
// Keep the original helpers for shader users, returning the probes' weighted contribution.
bool kin_gi_light(KinGiProbes g, vec3 p, vec3 n, vec3 to_eye, vec3 ways[4], int count, out vec3 light[4]) {
    float coverage, support;
    const bool have = kin_gi_blended_light(g, p, n, to_eye, ways, count, false, light, coverage, support);
    for (int j = 0; j < count; ++j) {
        light[j] *= coverage;
    }
    return have;
}

// kin_gi_light read the one way `n`.
bool kin_gi_irradiance(KinGiProbes g, vec3 p, vec3 n, vec3 to_eye, out vec3 light) {
    vec3 got[4];
    const bool have = kin_gi_light(g, p, n, to_eye, vec3[4](n, n, n, n), 1, got);
    light = got[0];
    return have;
}
#endif
