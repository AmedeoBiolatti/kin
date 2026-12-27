#include <cmath>
#include <cstddef>
#include <kin/render3d/renderer3d.hpp>
#include <string>
#include <utility>

namespace kin {

Result3D<Environment3D> Renderer3D::create_environment(Vec2i size, std::span<const f32> rgb) {
    auto value = create_environment_operation(size, rgb);
    return result3d(std::move(value), _errors);
}

Environment3D Renderer3D::create_environment_operation(Vec2i size, std::span<const f32> rgb) {
    _errors.clear();
    if (!_backend || size.x < 8 || size.y < 4 ||
        rgb.size() != static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) * 3) {
        fail3d(_errors, "Renderer3D::create_environment",
               _backend ? "invalid environment dimensions/pixel count" : "3D is not available");
        return {};
    }
    std::shared_ptr<IEnvironmentBackend3D> backend = _backend->create_environment(size, rgb);
    if (!backend)
        fail3d(_errors, "Renderer3D::create_environment", "device refused environment textures");
    return backend ? Environment3D{std::move(backend), size} : Environment3D{};
}

bool Renderer3D::global_illumination_lit(const View3D& view) const {
    return _backend && view.valid() && _backend->global_illumination_lit(*view.backend());
}

Result3D<ReflectionCapture3D> Renderer3D::create_reflection_capture(u32 side) {
    _errors.clear();
    const auto fail = [&](const std::string& why) {
        fail3d(_errors, "Renderer3D::create_reflection_capture", why);
        return result3d(ReflectionCapture3D{}, _errors);
    };
    if (!_backend)
        return fail("3D is not available");
    if (side < 16 || side > 1024)
        return fail("a side of " + std::to_string(side) + " (16 to 1024)");
    auto backend = _backend->create_reflection_capture(side);
    if (!backend)
        return fail("not supported here (needs the GPU renderer and compute)");
    return result3d(ReflectionCapture3D{std::move(backend)}, _errors);
}

Status3D Renderer3D::capture_reflection(ReflectionCapture3D& capture, Scene3D& scene, Vec3f position,
                                        const ReflectionCaptureOptions3D& options) {
    _errors.clear();
    _stats = {};
    const auto fail = [&](const char* why) {
        fail3d(_errors, "Renderer3D::capture_reflection", why);
        return status3d(false, _errors);
    };
    if (!capture || !_backend)
        return fail("an empty capture");
    if (!scene.diagnostics().empty()) {
        _errors = scene.diagnostics();
        return status3d(false, _errors);
    }
    if (!(std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z)) ||
        !(options.z_near > 0.0f) || !(options.z_far >= 0.0f) ||
        (options.z_far > 0.0f && options.z_far <= options.z_near))
        return fail("a position, or near and far, that is not finite and in order");
    IViewBackend3D* lighting = options.global_illumination && options.global_illumination->valid()
                                   ? options.global_illumination->backend()
                                   : nullptr;
    if (!_backend->capture_reflection(*capture.backend(), scene, position, options, lighting, _stats))
        return fail("the device refused it");
    return status3d(true, _errors);
}

} // namespace kin
