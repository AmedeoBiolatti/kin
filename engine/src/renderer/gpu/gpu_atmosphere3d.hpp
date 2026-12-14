#pragma once

#include "gpu_renderer3d.hpp"

#include <cmath>

namespace kin::gpu {

// Whether Scene3D::clouds has anything to draw: on, some coverage and density, a layer. (Any camera: an orthographic
// one's rays are parallel, each from its pixel's point on the near plane.)
inline bool clouds_possible(const Clouds3D& c, const Camera3D&) {
    return c.enabled && c.coverage > 0.0f && c.density > 0.0f && std::isfinite(c.bottom) && std::isfinite(c.top) &&
           c.top != c.bottom;
}

// Whether Fog3D::volumetric has anything to do: the fog on with air in it, a perspective camera, a volume with depth.
inline bool fog_volume_possible(const Fog3D& fog, const Camera3D& camera) {
    const VolumetricFog3D& v = fog.volumetric;
    return fog.enabled && v.enabled && v.intensity > 0.0f && v.distance > 0.0f && fog.max_opacity > 0.0f &&
           (fog.density > 0.0f || fog.height_density > 0.0f) && camera.projection == Projection3D::Perspective;
}

} // namespace kin::gpu
