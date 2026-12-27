#include <kin/render3d/baked_lighting3d.hpp>

namespace kin {

std::string_view light_bake_name(LightBake3D mode) {
    return mode == LightBake3D::Baked ? "baked" : mode == LightBake3D::Mixed ? "mixed" : "realtime";
}

std::optional<LightBake3D> light_bake_from_name(std::string_view name) {
    if (name == "realtime")
        return LightBake3D::Realtime;
    if (name == "mixed")
        return LightBake3D::Mixed;
    if (name == "baked")
        return LightBake3D::Baked;
    return std::nullopt;
}

} // namespace kin
