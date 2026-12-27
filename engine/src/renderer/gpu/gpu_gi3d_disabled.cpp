// Native builds without the gi shader group. The regular lighting and reflection
// passes still bind their full set of samplers, just as on a device without GI.
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <kin/platform/log.hpp>

namespace kin::gpu {

void GpuRenderer3D::make_gi() {}
void GpuRenderer3D::release_gi_pipelines() {}
void GpuRenderer3D::release_gi(GpuView3D&) {}
void GpuRenderer3D::bake_gi_proxies(const Scene3D&) {}
void GpuRenderer3D::record_gi_scene(FrameCtx&) {}
void GpuRenderer3D::record_gi_probes(FrameCtx&) {}

bool GpuRenderer3D::ensure_gi_pipelines() {
    if (!_gi_warned) {
        KIN_LOG_INFO("render", "3D: global illumination is off because the gi shader group was omitted");
        _gi_warned = true;
    }
    return false;
}

std::array<SDL_GPUTextureSamplerBinding, 3> GpuRenderer3D::gi_bindings(const GpuView3D&, bool) const {
    const SDL_GPUTextureSamplerBinding flat{_owner->_white.handle(), _owner->_sampler_linear};
    return {flat, flat, flat};
}

bool GpuRenderer3D::gi_resolve(SDL_GPUCommandBuffer*, GpuView3D&, const GpuView3D*, const Scene3D&, const Mat4f&, bool,
                               RenderDebugStats3D&) {
    return false;
}
bool GpuRenderer3D::gi_area(SDL_GPUCommandBuffer*, GpuView3D&, const Scene3D&, const Mat4f&, RenderDebugStats3D&) {
    return false;
}
void GpuRenderer3D::draw_gi_view(SDL_GPUCommandBuffer*, SDL_GPURenderPass*, const GpuView3D&, const Scene3D&,
                                 const Mat4f&, SDL_GPUTextureFormat, u32, SDL_GPUTextureFormat, bool) {}
bool GpuRenderer3D::read_gi_scene(IViewBackend3D&, GiScene3D&) {
    return false;
}

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
void GpuRenderer3D::select_ray_gi(GpuView3D&, const Scene3D&, RenderDebugStats3D&) {}
const GpuRenderer3D::GiProxy* GpuRenderer3D::gi_proxy(const Material3D&) {
    return nullptr;
}
u64 GpuRenderer3D::gi_proxy_key(const Material3D&) {
    return 0;
}
std::array<SDL_GPUTextureSamplerBinding, 3> GpuRenderer3D::gi_atlases(const GpuView3D&, bool) const {
    const SDL_GPUTextureSamplerBinding none{_gi_none.handle(), _owner->_sampler_linear};
    return {none, none, none};
}
void GpuRenderer3D::gi_uniforms(const GpuView3D&, f32, bool, f32*, f32*) const {}
#endif

} // namespace kin::gpu
