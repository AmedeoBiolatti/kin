// Native builds without the particles shader group still accept scenes with
// particle submissions. Leave the mesh and shadow passes usable in those scenes.
#include "gpu_frame3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer3d.hpp"

namespace kin::gpu {

std::shared_ptr<IGpuParticleBackend3D> GpuRenderer3D::create_gpu_particles(const ParticleDesc3D&, u32) {
    return {};
}

bool GpuRenderer3D::update_gpu_particles(const std::shared_ptr<IGpuParticleBackend3D>&, const GpuParticleUpdate3D&) {
    return false;
}

bool GpuRenderer3D::scene_has_soft_particles(const Scene3D&) {
    return false;
}

void GpuRenderer3D::prepare_particles(FrameCtx& ctx) {
    const auto& scene = ctx.scene;
    if (!scene.particle_draws().empty() || !scene.gpu_particle_draws().empty() || scene.weather.active())
        warn_once(_particles_warned, "3D: particle draws skipped because the particles shader group was omitted");
}

void GpuRenderer3D::prepare_particle_composition(FrameCtx&) {}
void GpuRenderer3D::order_particle_composition(FrameCtx&) {}
void GpuRenderer3D::draw_particle_composition(FrameCtx&, SDL_GPURenderPass*, bool, u32) {}
void GpuRenderer3D::draw_particles(FrameCtx&, SDL_GPURenderPass*, bool, u32, u32, u32) {}
void GpuRenderer3D::upload_particle_casts(FrameCtx&) {}

const GpuRenderer3D::ParticleCastView* GpuRenderer3D::particle_cast_view(const Mat4f&) const {
    return nullptr;
}

bool GpuRenderer3D::draw_particle_shadows(FrameCtx&, SDL_GPURenderPass*, const Mat4f&, bool, u32, Vec4f) {
    return true;
}

} // namespace kin::gpu
