#include <cmath>
#include <kin/render3d/renderer3d.hpp>
#include <kin/scene/scene_frame3d.hpp>
#include <stdexcept>
#include <utility>

namespace kin {

#if !KIN_ENABLE_PHYSICS3D
SceneFrameOptions3D::Bodies::Bodies(WorldPhysicsState3D* state) : _state(state) {}
#endif
#if !KIN_ENABLE_AUDIO
SceneFrameOptions3D::Audio::Audio(AudioEngine* engine) : _engine(engine) {}
#endif

SceneFrame3D::SceneFrame3D(EcsWorld& world, WorldRenderState3D& rendering, SceneFrameOptions3D options)
    : _world(world), _rendering(rendering), _options(std::move(options)) {
    if (bool(_options.audio) != bool(_options.audio_catalog))
        throw std::invalid_argument("scene frame audio requires both an engine and a catalog");
    if (_options.audio && !_options.audio._update)
        throw std::invalid_argument("scene frame audio requires KIN_ENABLE_AUDIO");
    if (_options.bodies && !_options.bodies._step)
        throw std::invalid_argument("scene frame bodies require KIN_ENABLE_PHYSICS3D");
    if (_options.bodies && _options.physics_step)
        throw std::invalid_argument("scene frame requires one physics step owner");
}

bool SceneFrame3D::validate() {
    const u64 revision = _rendering.particle_configuration_revision();
    const bool reused = _rendering.mutation_mode() == SceneMutationMode3D::Tracked && revision == _particle_revision;
    _rendering.note_particle_validation(reused);
    if (!reused) {
        _particle_diagnostics = validate_particles3d(_world, _options.particles).diagnostics;
        _particle_revision = revision;
    }
    _errors = _particle_diagnostics;
    return _errors.empty();
}

Status3D SceneFrame3D::after_phase(SystemPhase phase, f32 dt) {
    const bool accepted = after_phase_operation(phase, dt);
    return status3d(accepted, _errors);
}

bool SceneFrame3D::after_phase_operation(SystemPhase phase, f32 dt) {
    _errors.clear();
    if (!std::isfinite(dt) || dt <= 0) {
        _errors = {"scene frame requires finite positive dt"};
        return false;
    }
    try {
        switch (phase) {
        case SystemPhase::Physics:
            if (!validate())
                return false;
            if (_options.physics_step)
                _options.physics_step(dt);
            else if (_options.bodies)
                _options.bodies._step(*_options.bodies, dt);
            _rendering.propagate_transforms();
            break;
        case SystemPhase::Animation:
            if (!validate())
                return false;
            // Animators' tracks first (resolve_animators3d bound them): they place entities the models' clips are
            // then played on.
            if (_options.animate_properties)
                _options.animate_properties(_world, dt, true);
            _rendering.animate(dt);
            _rendering.advance_time_of_day(dt);
            _rendering.advance_weather(dt);
            _rendering.propagate_transforms();
            _rendering.simulate_particles(dt);
            break;
        case SystemPhase::Audio:
            if (_options.audio)
                _options.audio._update(_world, *_options.audio, *_options.audio_catalog);
            break;
        case SystemPhase::Editor:
            if (!validate())
                return false;
            _rendering.propagate_transforms();
            break;
        default:
            break;
        }
        return _errors.empty();
    } catch (const std::exception& error) {
        _errors = {"scene frame stage: " + std::string(error.what())};
        return false;
    }
}

Status3D SceneFrame3D::step(f32 dt, const SystemPhaseHooks& hooks) {
    const bool accepted = step_operation(dt, hooks);
    return status3d(accepted, _errors);
}

bool SceneFrame3D::step_operation(f32 dt, const SystemPhaseHooks& hooks) {
    if (_running) {
        _errors = {"recursive scene frame step"};
        return false;
    }
    _errors.clear();
    if (!std::isfinite(dt) || dt <= 0) {
        _errors = {"scene frame requires finite positive dt"};
        return false;
    }
    struct Guard {
        bool& running;
        ~Guard() { running = false; }
    } guard{_running};
    _running = true;
    SystemPhaseHooks stages;
    stages.before = hooks.before;
    stages.after = [&](SystemPhase phase, std::string& error) {
        if (hooks.after && !hooks.after(phase, error))
            return false;
        if (after_phase_operation(phase, dt))
            return true;
        for (const auto& message : _errors) {
            if (!error.empty())
                error += '\n';
            error += message;
        }
        return false;
    };
    if (_world.run_frame(dt, stages))
        return true;
    _errors = {_world.systems().last_error()};
    return false;
}

Status3D SceneFrame3D::collect(Scene3D& scene, ViewOptions3D* view, f32 alpha) {
    const bool accepted = collect_operation(scene, view, alpha);
    return status3d(accepted, _errors);
}

bool SceneFrame3D::collect_operation(Scene3D& scene, ViewOptions3D* view, f32 alpha) {
    if (_running) {
        _errors = {"recursive scene frame collection"};
        return false;
    }
    struct Guard {
        bool& running;
        ~Guard() { running = false; }
    } guard{_running};
    _running = true;
    _errors.clear();
    try {
        if (!std::isfinite(alpha)) {
            _errors = {"render interpolation alpha must be finite"};
            return false;
        }
        alpha = std::clamp(alpha, 0.f, 1.f);
        if (!validate())
            return false;
        scene.clear();
        scene.camera = {};
        scene.lights = {};
        scene.sky = {};
        scene.fog = {};
        scene.clouds = {};
        scene.weather = {};
        scene.debug = {};
        scene.ambient_occlusion = {};
        scene.contact_shadows = {};
        scene.taa = {};
        scene.ssr = {};
        scene.camera_effects = {};
        scene.anisotropy = 1;
        scene.texture_lod_bias = 0.0f;
        scene.specular_aa = 0.0f;
        scene.lod = {};
        scene.global_illumination = {};
        scene.cull = true;
        _rendering.propagate_transforms();
        WorldRenderState3D::Presentation3D presentation;
        WorldRenderState3D::PosePresentation3D poses;
        WorldRenderState3D::IKPresentation3D ik;
        if (_options.bodies)
            _options.bodies._present(*_options.bodies, alpha, presentation, poses, ik);
        _errors = apply_scene3d_settings(_world, scene, view, {}, presentation).diagnostics;
        if (!_errors.empty())
            return false;
        _rendering.apply_time_of_day(scene);
        const auto fog = scene.fog;
        _rendering.apply_weather(scene, fog);
        // The entities' morph target weights (MorphWeights3D), onto their own meshes, before they are collected.
        if (_options.renderer && _options.renderer->available())
            _rendering.apply_morphs(*_options.renderer);
        _rendering.collect(scene, presentation, poses, ik, alpha);
        if (_options.bodies && _options.renderer && _options.renderer->available())
            _options.bodies._ropes(*_options.bodies, *_options.renderer, scene, alpha);
        _errors = scene.diagnostics();
        if (_errors.empty())
            if (const auto* overlay = scene.overlay_if_any())
                _errors = overlay->diagnostics();
        return _errors.empty();
    } catch (const std::exception& error) {
        _errors = {"scene frame collection: " + std::string(error.what())};
        return false;
    }
}

} // namespace kin
