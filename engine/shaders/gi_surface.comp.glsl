#version 450 core
// Reconstruct visibility holes from nearby, connected parts of the receiver plane. Window/readiness coverage is
// retained: borrowing light cannot extend a GI window or make untraced probes ready. Raw resolve history stays raw.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D uDepth;
layout(set = 0, binding = 1) uniform sampler2D uNormals;
layout(set = 0, binding = 2) uniform sampler2D uLight;
layout(set = 0, binding = 3) uniform sampler2D uSlope;
layout(set = 0, binding = 4) uniform sampler2D uCoverage; // visible share, domain/readiness share
layout(set = 0, binding = 5) uniform sampler3D uAlbedo;
layout(set = 0, binding = 6) uniform sampler3D uNormal;
layout(set = 0, binding = 7) uniform sampler3D uRadiance;
#include "kin_gi.inc.glsl"
layout(set = 1, binding = 0, rgba16f) uniform writeonly image2D uSurfaceLight;
layout(set = 1, binding = 1, rgba16f) uniform writeonly image2D uSurfaceSlope;
layout(set = 1, binding = 2, rgba16f) uniform writeonly image2D uSurfaceCoverage; // support, shadow toward a ledge
layout(std140, set = 2, binding = 0) uniform Params {
    mat4 to_world;
    vec4 unproject_xy;
    vec4 unproject_zw;
    vec4 sizes;
    vec4 repair; // xyz: repair radius, plane tolerance, smoothing radius (world units), w: voxel light gain
    KinGiScene scene;
} params;
#include "kin_depth.inc.glsl"

bool receiver(ivec2 q, out vec3 p, out vec3 n) {
    if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(params.sizes.xy)))) return false;
    const ivec2 last = ivec2(params.sizes.zw) - 1;
    ivec2 at = min(q * 2, last);
    float depth = texelFetch(uDepth, at, 0).r;
    for (int i = 1; i < 4; ++i) {
        const ivec2 candidate = min(q * 2 + ivec2(i & 1, i >> 1), last);
        const float d = texelFetch(uDepth, candidate, 0).r;
        if (d > depth) { depth = d; at = candidate; }
    }
    if (depth <= 0.0) return false;
    p = (params.to_world * vec4(view_position(at, depth), 1.0)).xyz;
    n = decode_normal(texelFetch(uNormals, at, 0).rg);
    return true;
}

bool same_surface(ivec2 q, vec3 p, vec3 n, float radius) {
    vec3 there, normal;
    if (!receiver(q, there, normal)) return false;
    const vec3 offset = there - p;
    return dot(n, normal) > 0.98 && abs(dot(offset, n)) <= params.repair.y &&
           dot(offset, offset) <= radius * radius;
}

bool same_surface(ivec2 q, vec3 p, vec3 n) {
    return same_surface(q, p, n, params.repair.x);
}

const ivec2 directions[8] = ivec2[8](ivec2(1, 0), ivec2(1, 1), ivec2(0, 1), ivec2(-1, 1),
                                     ivec2(-1, 0), ivec2(-1, -1), ivec2(0, -1), ivec2(1, -1));

// The half-resolution irradiance is still a sparse probe estimate. Sample on eight spokes, stopping at
// discontinuities. The inner sample also checks the path to the outer one. A well-supported dark surface
// must stay dark even when it is on the same plane as a bright one.
void filter_light(ivec2 xy, vec3 p, vec3 n, float pixels, inout vec3 light, inout vec4 slope) {
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    const float centre = dot(light, luma);
    if (pixels < 3.0 || centre <= 1e-6) return;
    vec3 sum = light;
    vec4 gradient = slope * centre;
    float total = 1.0;
    vec2 moment = vec2(0.0);
    float spread = 0.0, farthest2 = 0.0;
    vec3 light_x = vec3(0.0), light_y = vec3(0.0);
    vec4 gradient_x = vec4(0.0), gradient_y = vec4(0.0);
    for (int i = 0; i < 8; ++i) {
        const vec2 direction = normalize(vec2(directions[i]));
        for (int j = 1; j <= 2; ++j) {
            // Leave room for rounding before the world-space cutoff, and check intervening geometry.
            const ivec2 step_xy = ivec2(round(direction * (pixels * (0.45 * float(j)))));
            const ivec2 q = xy + step_xy;
            if (!same_surface(q, p, n, params.repair.z)) break;
            if (pixels > 8.0 && !same_surface(xy + step_xy * (2 * j - 1) / (2 * j), p, n, params.repair.z)) break;
            const vec2 shares = texelFetch(uCoverage, q, 0).rg;
            if (shares.r < 0.98 * shares.g || shares.g <= 0.001) break;
            const vec4 sample_light = texelFetch(uLight, q, 0);
            if (sample_light.a <= 0.0) break;
            const float value = dot(sample_light.rgb, luma);
            // The outer taps cover more of the disk. Keep their smoothing reach when the footprint is
            // asymmetric, still giving partially traced donors only their available share.
            const float ring = j == 1 ? 1.0 : 1.5;
            const float weight = ring * shares.g * smoothstep(0.2, 0.6, min(centre, value) / max(centre, value));
            if (weight <= 0.0) break;
            // Each directional fit is relative to its own brightness. Combine the absolute gradients.
            const vec3 rgb = weight * sample_light.rgb;
            const vec4 grad = weight * value * texelFetch(uSlope, q, 0);
            sum += rgb;
            gradient += grad;
            total += weight;
            const vec2 offset = vec2(step_xy);
            const float r2 = dot(offset, offset);
            moment += weight * offset;
            spread += weight * r2;
            farthest2 = max(farthest2, r2);
            light_x += offset.x * rgb;
            light_y += offset.y * rgb;
            gradient_x += offset.x * grad;
            gradient_y += offset.y * grad;
        }
    }
    // At a silhouette the surviving taps pull the average away from the receiver. Multiply each weight by
    // (1 - dot(shift, offset)) using the accumulated moments, without fetching the taps again. For a round
    // footprint each axis has half the squared spread. Bound the shift by the inverse of the farthest
    // accepted radius. Then every multiplier stays in [0, 2], and the centre keeps its full weight.
    // This lets the far side of a clipped disk drop out without extrapolating beyond the samples.
    if (spread > 0.0) {
        const vec2 shift = moment / max(0.5 * spread, sqrt(farthest2 * dot(moment, moment)));
        sum -= shift.x * light_x + shift.y * light_y;
        gradient -= shift.x * gradient_x + shift.y * gradient_y;
        total -= dot(shift, moment);
    }
    light = sum / total;
    slope = gradient / dot(sum, luma);
}

// Diffuse view factor of one cell of a perpendicular ledge. Integrate h*z / (pi*r^4) along the
// ledge from x-0.5 to x+0.5 and out from the receiver from z=0 to depth, in units of one voxel.
float strip_weight(float h, float x, float depth) {
    const float r = sqrt(h * h + depth * depth);
    const float ends = x * x - 0.25;
    return max(0.0, atan(h, ends + h * h) - (h / r) * atan(r, ends + r * r)) / 6.28318531;
}

// A probe moved away from a wall can see past a short lip on it. Replace the light from those directions
// with the lip's outgoing radiance. A surface that continues beyond the probe is already in its hemisphere.
void contact_light(vec3 p, vec3 n, vec4 slope, inout vec3 light, inout vec3 blocked) {
    const float cell = params.scene.level[0].w;
    const vec3 local = p / cell - params.scene.level[0].xyz;
    const vec3 size = params.scene.size.xyz;
    // Sample a slab across the dominant axis, fading out where the choice of axis or window is ambiguous.
    // Limit the reach to the maximum relocation (0.4 spacings) and the first two layers of voxels.
    const vec3 axis = abs(n);
    const int d = axis.x > max(axis.y, axis.z) ? 0 : axis.y > axis.z ? 1 : 2;
    const float reach = min(1.5, 0.2 * params.repair.x / cell);
    // The sample lies at the centre of the last cell. The one-cell-wide strip extends to its far edge.
    const float strip_area = reach + 0.5;
    const vec3 centre = local + n * reach;
    const vec3 edge = min(centre, size - centre);
    const float fade = smoothstep(0.71, 0.95, axis[d]) * smoothstep(3.0, 4.0, min(min(edge.x, edge.y), edge.z)) *
                       smoothstep(0.0, reach, params.repair.z / cell);
    if (fade <= 0.0) return;
    const ivec3 forward = ivec3(d == 0, d == 1, d == 2) * int(sign(n[d]));
    ivec3 base = ivec3(floor(centre + 0.5));
    base[d] = int(floor(centre[d] - 0.5));
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    const float brightness = dot(light, luma);
    // The dimmest irradiance in the fitted field for normals tangent to the receiver.
    // A strong sideways gradient lowers this bound even if one direction is very bright.
    const float horizon = (slope.w - length(cross(slope.xyz, n))) * brightness;
    vec3 correction = vec3(0.0);
    float total = 0.0, near_weight = 0.0;
    for (int layer = 0; layer < 2; ++layer) {
        // Interpolate between voxel centres so a moving receiver does not switch layers in a single frame.
        const float share = 1.0 - abs(float(base[d] + layer) + 0.5 - centre[d]);
        if (share <= 0.0) continue;
        for (int y = -3; y < 3; ++y) {
            for (int x = -3; x < 3; ++x) {
                const ivec3 offset = d == 0 ? ivec3(layer, x, y) : d == 1 ? ivec3(x, layer, y) : ivec3(x, y, layer);
                const ivec3 q = base + offset;
                const ivec3 at = kin_gi_stored(params.scene, 0, q);
                const vec4 normal = texelFetch(uNormal, at, 0);
                if (normal.a == 0.0) continue;
                const vec3 face = normalize(normal.xyz * 2.0 - 1.0);
                if (abs(dot(face, n)) > 0.85) continue;
                const vec4 next = texelFetch(uNormal, kin_gi_stored(params.scene, 0, q + forward), 0);
                if (next.a > 0.0 && dot(face, next.xyz * 2.0 - 1.0) > 0.85) continue;

                // Use the voxel owner's plane, as in gi_light. At grazing incidence a single point on
                // the outer edge misses the part of the strip closest to the receiver.
                const float plane = (texelFetch(uAlbedo, at, 0).a * 255.0 - 128.0) / 127.0;
                vec3 across = vec3(q) + 0.5 - centre;
                across[d] = 0.0;
                const vec3 delta = vec3(q) + 0.5 - local + face * plane;
                const float r2 = max(dot(delta, delta), 1.0);
                const float h = -dot(face, delta), z = dot(n, delta);
                if (h <= 0.0 || z <= 0.0) continue;
                const float disk = (z * h / r2) * strip_area / (3.14159265 * r2 + strip_area);
                const float perpendicular = 1.0 - smoothstep(0.01, 0.2, abs(dot(n, face)));
                const float disk_share = smoothstep(1.0, 1.5, h);
                const float near = (1.0 - disk_share) * perpendicular;
                float fraction = disk;
                if (near > 0.0) {
                    const float along = dot(delta, cross(n, face));
                    fraction = mix(disk, strip_weight(h, along, strip_area), near);
                }
                const float weight = share * (1.0 - smoothstep(4.0, 9.0, dot(across, across))) * fraction;
                if (weight <= 0.0) continue;
                // Cosine convolution scales the linear term in the directional fit by 2/3. Limit the
                // inverse fit and the change per channel, especially near small bright emitters.
                const float source = clamp(slope.w + 1.5 * dot(slope.xyz, delta) * inversesqrt(r2), 0.0, 1.5);
                const vec3 reflected = texelFetch(uRadiance, at, 0).rgb * params.repair.w;
                // The fit cannot reliably separate similar brightnesses. Fade in as the brighter estimate
                // rises from twice to four times the darker one, with a single weight for all channels.
                const float a = dot(reflected, luma), b = source * brightness;
                const float contrast = abs(a - b) / max(max(a, b), 1e-6);
                const vec3 change = clamp(reflected - source * light, -light, light);
                const float replaced = weight * smoothstep(0.5, 0.75, contrast);
                // Beyond the close strip, a ledge darker than the whole horizon can block light
                // even at moderate contrast. Keep the original weight for the GTAO horizon.
                const float dark = smoothstep(0.125, 0.25, (horizon - a) / max(horizon, 1e-6));
                const float extra = a < b ? disk_share * perpendicular * dark : 0.0;
                correction += mix(replaced, weight, extra) * change;
                if (a < b) blocked -= face * replaced * near;
                near_weight += weight * near;
                total += weight;
            }
        }
    }
    if (total <= 0.0) return;
    // Only the near, integrated footprint can replace more than the disk limit.
    const float disk_limit = 0.2, strip_limit = 1.0 / 3.0;
    const float limit = mix(disk_limit, strip_limit, near_weight / total);
    const float scale = fade * min(1.0, limit / total);
    light = min(light + correction * scale, vec3(65000.0));

    // Leave small contacts to GTAO. Opposing faces cancel before estimating the horizon of an
    // equivalent long strip. Its diffuse fraction f = (1 - cos(angle)) / 2, so the horizon rises
    // by sin(angle) = 2 * sqrt(f * (1 - f)) from the tangent. Fade in as the footprint grows.
    const float trust = smoothstep(disk_limit, strip_limit, total * scale);
    const float f = max(length(blocked) * scale, 1e-6);
    blocked *= 2.0 * scale * sqrt(1.0 / f - 1.0) * trust;
}

void main() {
    const ivec2 xy = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(xy, ivec2(params.sizes.xy)))) return;
    vec4 light = texelFetch(uLight, xy, 0), slope = texelFetch(uSlope, xy, 0);
    const vec2 shares = texelFetch(uCoverage, xy, 0).rg;
    // Low visibility is evidence of occlusion, not missing sky coverage. Even when no safe donor exists, keep the
    // conservative probe estimate rather than admitting unoccluded environment light. Only domain/readiness fades.
    const float coverage = shares.g;
    const float confidence = shares.g > 0.001 ? clamp(shares.r / shares.g, 0.0, 1.0) : 1.0;
    vec3 blocked = vec3(0.0);
    vec3 p, n;
    if (params.repair.z > 0.0 && light.a > 0.0 && coverage > 0.001 && confidence >= 0.98 && receiver(xy, p, n)) {
        // Project a world radius to half-size texels. Linear depth scales the footprint only in perspective.
        const float scale = params.unproject_zw.z == 0.0 ? 1.0 : light.a;
        const float pixels = params.repair.z * params.sizes.z / (4.0 * abs(params.unproject_xy.x) * scale);
        filter_light(xy, p, n, min(pixels, 64.0), light.rgb, slope);
        if (params.repair.w > 0.0) contact_light(p, n, slope, light.rgb, blocked);
    } else if (light.a > 0.0 && confidence < 0.98 && receiver(xy, p, n)) {
        // Stop at the nearest ring with reliable lighting. The world-space bound keeps this local at every FOV and
        // resolution; intermediate receivers reject a shortcut across a silhouette or a gap between objects.
        for (int radius = 1; radius <= 64; radius *= 2) {
            vec3 sum = vec3(0.0);
            vec4 sum_slope = vec4(0.0);
            float total = 0.0;
            for (int i = 0; i < 8; ++i) {
                const ivec2 offset = directions[i] * radius, q = xy + offset;
                if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(params.sizes.xy)))) continue;
                const vec2 its = texelFetch(uCoverage, q, 0).rg;
                if (its.g <= 0.001 || its.r < 0.98 * its.g || !same_surface(q, p, n)) continue;
                if (radius > 1 && !same_surface(xy + offset / 2, p, n)) continue;
                if (radius > 3 && (!same_surface(xy + offset / 4, p, n) ||
                                  !same_surface(xy + offset * 3 / 4, p, n))) continue;
                const vec4 value = texelFetch(uLight, q, 0);
                if (value.a <= 0.0) continue;
                const float weight = ((i & 1) == 0 ? 1.0 : 0.5);
                sum += weight * value.rgb;
                sum_slope += weight * texelFetch(uSlope, q, 0);
                total += weight;
            }
            if (total > 0.0) {
                const float amount = 1.0 - smoothstep(0.85, 0.98, confidence);
                light.rgb = mix(light.rgb, sum / total, amount);
                slope = mix(slope, sum_slope / total, amount);
                break;
            }
        }
    }
    imageStore(uSurfaceLight, xy, light);
    imageStore(uSurfaceSlope, xy, slope);
    imageStore(uSurfaceCoverage, xy, vec4(coverage, blocked));
}
