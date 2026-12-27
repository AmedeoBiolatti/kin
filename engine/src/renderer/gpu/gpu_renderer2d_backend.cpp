#include <kin/renderer/backend.hpp>
#include <kin/core/jobs.hpp>
#include "gpu_renderer2d_backend.hpp"
#if defined(KIN_EXPERIMENTAL_3D)
#include "gpu_renderer3d.hpp"
#endif
#include "../rounded_rect_loop.hpp"
#include "embedded_gpu_shader.hpp"
#if defined(KIN_EXPERIMENTAL_VULKAN_ACCESS) && defined(KIN_EXPERIMENTAL_3D)
#include "gpu_native_ray_scene.hpp"
#endif

#include <kin/assets/texture_file.hpp>
#include <kin/platform/log.hpp>

#if KIN_ENABLE_IMAGE_IO
#include <SDL3_image/SDL_image.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <sstream>
#include <string>
#include <stdexcept>
#include <utility>

namespace kin {

namespace {

// Tag-checked downcast — replaces dynamic_cast on the textured-draw hot path. The
// kind tag (set in GpuTextureBackend's ctor) guarantees the concrete type, so the
// static_cast is safe and the RTTI lookup is avoided. Returns null for foreign textures.
const gpu::GpuTextureBackend* as_gpu(const ITextureBackend* backend) {
    return (backend && backend->kind() == ITextureBackend::Kind::Gpu)
               ? static_cast<const gpu::GpuTextureBackend*>(backend)
               : nullptr;
}

// The swapchain's present mode as the log names it.
std::string_view present_mode_name(SDL_GPUPresentMode mode) {
    switch (mode) {
    case SDL_GPU_PRESENTMODE_IMMEDIATE:
        return "immediate";
    case SDL_GPU_PRESENTMODE_MAILBOX:
        return "mailbox";
    default:
        return "vsync";
    }
}

gpu::GpuDeviceOptions device_options(bool vsync) {
    gpu::GpuDeviceOptions options;
    options.present_mode = vsync ? SDL_GPU_PRESENTMODE_VSYNC : SDL_GPU_PRESENTMODE_IMMEDIATE;
    options.debug = std::getenv("KIN_GPU_DEBUG") != nullptr;
    return options;
}

SDL_FColor to_fcolor(Color color) {
    constexpr f32 inv = 1.0f / 255.0f;
    return {static_cast<f32>(color.r) * inv, static_cast<f32>(color.g) * inv,
            static_cast<f32>(color.b) * inv, static_cast<f32>(color.a) * inv};
}

SDL_Rect to_sdl_rect(Rectf rect) {
    const int x = static_cast<int>(std::floor(rect.x));
    const int y = static_cast<int>(std::floor(rect.y));
    const int w = static_cast<int>(std::ceil(rect.x + rect.w)) - x;
    const int h = static_cast<int>(std::ceil(rect.y + rect.h)) - y;
    return {x, y, std::max(0, w), std::max(0, h)};
}

SDL_Rect intersect(SDL_Rect a, SDL_Rect b) {
    const int x1 = std::max(a.x, b.x);
    const int y1 = std::max(a.y, b.y);
    const int x2 = std::min(a.x + a.w, b.x + b.w);
    const int y2 = std::min(a.y + a.h, b.y + b.h);
    return {x1, y1, std::max(0, x2 - x1), std::max(0, y2 - y1)};
}

Color alpha_scaled(Color color, f32 alpha) {
    color.a = static_cast<u8>(std::clamp(std::round(static_cast<f32>(color.a) * alpha), 0.0f, 255.0f));
    return color;
}

// Aspect-fit `scene` into `target`, centered (letterbox). With `integer`, snaps the
// scale to a whole multiple when upscaling. Returns the destination rect.
Rectf letterbox_rect(Vec2i scene, Vec2i target, bool integer) {
    if (scene.x <= 0 || scene.y <= 0 || target.x <= 0 || target.y <= 0) {
        return {0.0f, 0.0f, static_cast<f32>(std::max(0, target.x)), static_cast<f32>(std::max(0, target.y))};
    }
    f32 scale = std::min(static_cast<f32>(target.x) / static_cast<f32>(scene.x),
                         static_cast<f32>(target.y) / static_cast<f32>(scene.y));
    if (integer && scale >= 1.0f) {
        scale = std::floor(scale);
    }
    const f32 w = static_cast<f32>(scene.x) * scale;
    const f32 h = static_cast<f32>(scene.y) * scale;
    return {(static_cast<f32>(target.x) - w) * 0.5f, (static_cast<f32>(target.y) - h) * 0.5f, w, h};
}

Rectf inset_rect(Rectf rect, f32 inset) {
    return {rect.x + inset, rect.y + inset, std::max(0.0f, rect.w - inset * 2.0f),
            std::max(0.0f, rect.h - inset * 2.0f)};
}

gpu::GpuVertex gv(Vec2f p, Color c) {
    return gpu::GpuVertex{p.x, p.y, 0.0f, 0.0f, c.r, c.g, c.b, c.a};
}

// Triangle-fan a closed loop into `out` (target-pixel coords, solid color).
void append_filled_loop(std::vector<gpu::GpuVertex>& out, const std::vector<Vec2f>& loop, Color color) {
    if (loop.size() < 3 || color.a == 0) {
        return;
    }
    Vec2f center{};
    for (Vec2f p : loop) {
        center.x += p.x;
        center.y += p.y;
    }
    center.x /= static_cast<f32>(loop.size());
    center.y /= static_cast<f32>(loop.size());
    for (std::size_t i = 0; i < loop.size(); ++i) {
        const Vec2f a = loop[i];
        const Vec2f b = loop[(i + 1) % loop.size()];
        out.push_back(gv(center, color));
        out.push_back(gv(a, color));
        out.push_back(gv(b, color));
    }
}

// Emit a ring (quad strip) between two equal-length loops; per-loop colors enable
// the 1px alpha=0 feathered fringe (AA).
void append_loop_ring(std::vector<gpu::GpuVertex>& out, const std::vector<Vec2f>& outer, Color outer_color,
                      const std::vector<Vec2f>& inner, Color inner_color) {
    if (outer.size() < 3 || outer.size() != inner.size()) {
        return;
    }
    for (std::size_t i = 0; i < outer.size(); ++i) {
        const std::size_t j = (i + 1) % outer.size();
        out.push_back(gv(outer[i], outer_color));
        out.push_back(gv(inner[i], inner_color));
        out.push_back(gv(inner[j], inner_color));
        out.push_back(gv(outer[i], outer_color));
        out.push_back(gv(inner[j], inner_color));
        out.push_back(gv(outer[j], outer_color));
    }
}

} // namespace

GpuRenderer2DBackend::GpuRenderer2DBackend(Window& window, bool vsync
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                                         , bool native_ray_query
#endif
)
    : _window(&window), _device(window, [&] {
          auto options = device_options(vsync);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
          options.native_ray_query = native_ray_query;
#endif
          return options;
      }()) {
    _vertex_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_VERTEX,
                                               "textured_quad.vert.spv",
                                               /*uniform_buffers=*/1, /*samplers=*/0);
    _fragment_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                 "textured_quad.frag.spv",
                                                 /*uniform_buffers=*/0, /*samplers=*/1);
    try {
        _instance_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                     "sprite_instanced.vert.spv",
                                                     /*uniform_buffers=*/1, /*samplers=*/0);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "instanced sprites unavailable; drawing them quad by quad",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _shader_vertex_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                          "shader_geometry.vert.spv",
                                                          /*uniform_buffers=*/1, /*samplers=*/0);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "shader geometry unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _overdraw_count_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT, "overdraw_count.frag.spv",
                                                           /*uniform_buffers=*/0, /*samplers=*/1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "overdraw view unavailable", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _shape_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                  "shape.frag.spv", /*uniform_buffers=*/0, /*samplers=*/1);
        _shape_vertex_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                         "shape.vert.spv", /*uniform_buffers=*/1, /*samplers=*/0);
        _sdf_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                "sdf_shape.frag.spv", /*uniform_buffers=*/0, /*samplers=*/1);
        _sdf_vertex_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                       "sdf_shape.vert.spv", /*uniform_buffers=*/1, /*samplers=*/0);
        _distance_field_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                           "distance_field.frag.spv", /*uniform_buffers=*/1,
                                                           /*samplers=*/1);
        _mask_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                 "mask_composite.frag.spv", /*uniform_buffers=*/1,
                                                 /*samplers=*/2);
        _color_output_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT, "color_output.frag.spv",
                                                         /*uniform_buffers=*/1, /*samplers=*/3);
        _mask_stencil_shader = gpu::GpuShader::from_embedded(_device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mask_stencil.frag.spv",
                                                         /*uniform_buffers=*/1, /*samplers=*/1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "shapes drawn with soft edges only", (LogFields{{.name = "reason", .value = e.what()}}));
    }

    SDL_GPUSamplerCreateInfo sampler_info{};
    sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler_info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.min_filter = SDL_GPU_FILTER_LINEAR;
    sampler_info.mag_filter = SDL_GPU_FILTER_LINEAR;
    _sampler_linear = SDL_CreateGPUSampler(_device.handle(), &sampler_info);
    sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    sampler_info.max_lod = 1000.0f; // every level
    _sampler_mipmapped = SDL_CreateGPUSampler(_device.handle(), &sampler_info);
    sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler_info.max_lod = 0.0f;
    sampler_info.min_filter = SDL_GPU_FILTER_NEAREST;
    sampler_info.mag_filter = SDL_GPU_FILTER_NEAREST;
    _sampler_nearest = SDL_CreateGPUSampler(_device.handle(), &sampler_info);
    _data_textures = true;
    for (const SDL_GPUTextureFormat format :
         {SDL_GPU_TEXTUREFORMAT_R16_UINT, SDL_GPU_TEXTUREFORMAT_R16G16_UINT, SDL_GPU_TEXTUREFORMAT_R32_FLOAT}) {
        _data_textures = _data_textures && SDL_GPUTextureSupportsFormat(_device.handle(), format, SDL_GPU_TEXTURETYPE_2D,
                                                                        SDL_GPU_TEXTUREUSAGE_SAMPLER);
    }

    const std::array<u8, 4> white{255, 255, 255, 255};
    _white = _device.create_texture_from_rgba(white.data(), 1, 1);

    _pipelines.init(_device.handle());
    _stencil_format = _device.depth_stencil_format();
    warm_pipelines();
    ensure_scene();

    KIN_LOG_INFO_F(
        "render", "gpu backend created",
        (LogFields{{.name = "driver", .value = std::string{_device.driver_name()}},
                   {.name = "vsync", .value = vsync ? "true" : "false"},
                   {.name = "present_mode", .value = std::string{present_mode_name(_device.present_mode())}}}));
}

SDL_FColor GpuRenderer2DBackend::stored_color(Color color) const {
    if (_color_space == ColorSpace::Linear) {
        const LinearColor c = to_linear(color);
        return {c.r, c.g, c.b, c.a};
    }
    return to_fcolor(color);
}

bool GpuRenderer2DBackend::set_color_space(ColorSpace space, bool hdr) {
    const bool linear = space == ColorSpace::Linear;
    if (hdr && !linear) {
        return false; // a gamma pipeline stores display values: nothing above white
    }
    const SDL_GPUTextureFormat target = !linear ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
                                        : hdr   ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT
                                                : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    const SDL_GPUTextureFormat textures = linear ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    const SDL_GPUTextureUsageFlags drawn = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    if (!SDL_GPUTextureSupportsFormat(_device.handle(), target, SDL_GPU_TEXTURETYPE_2D, drawn) ||
        !SDL_GPUTextureSupportsFormat(_device.handle(), textures, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
        return false;
    }
    if (target == _target_format && textures == _color_texture_format) {
        return true;
    }
    // Everything drawn so far goes; the scene and the post targets come back
    // in the new format.
    if (_frame) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    _device.wait_idle();
    _color_space = space;
    _hdr = hdr;
    _target_format = target;
    _color_texture_format = textures;
    _scene = {};
    _scene_size = {};
    _post_a = {};
    _post_b = {};
    _post_size = {};
    warm_pipelines();
    ensure_scene();
    KIN_LOG_INFO_F("render", "color space set",
                   (LogFields{{.name = "space", .value = linear ? "linear" : "gamma"},
                              {.name = "hdr", .value = hdr ? "true" : "false"}}));
    return true;
}

const gpu::GpuTexture* GpuRenderer2DBackend::readable(const gpu::GpuTexture* source, gpu::GpuTexture& scratch) {
    if (!source || source->format() != SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT) {
        return source;
    }
    scratch = _device.create_render_texture(source->width(), source->height(), SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB);
    const bool own_frame = !_frame;
    if (own_frame) {
        _frame.emplace(_device.begin_frame());
    }
    SDL_GPUBlitInfo blit{};
    blit.source.texture = source->handle();
    blit.source.w = source->width();
    blit.source.h = source->height();
    blit.destination.texture = scratch.handle();
    blit.destination.w = scratch.width();
    blit.destination.h = scratch.height();
    blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
    blit.filter = SDL_GPU_FILTER_NEAREST;
    SDL_BlitGPUTexture(_frame->command_buffer(), &blit);
    if (own_frame) {
        _frame->submit();
        end_frame();
    }
    return &scratch;
}

bool GpuRenderer2DBackend::set_color_output(const ColorOutputState& output) {
    if (!_color_output_shader.handle()) {
        return false;
    }
    _color_output = output;
    return true;
}

bool GpuRenderer2DBackend::draw_color_output(const Texture& scene, Rectf source_rect, Rectf dest, const ColorOutputState& output, bool linear) {
    const auto* source = as_gpu(scene.backend().get());
    if (!_color_output_shader.handle() || !source || !source->texture()) {
        return false;
    }
    ensure_frame();
    const auto* lut = as_gpu(output.lut.backend().get());
    const bool has_lut = lut && lut->texture() && output.lut_size > 1;
    struct Uniforms {
        f32 a[4];
        f32 b[4];
        f32 c[4];
    } uniforms{{output.exposure, static_cast<f32>(output.tonemap), output.dither ? 1.0f : 0.0f, linear ? 1.0f : 0.0f},
               {output.lut_strength, 0.0f, static_cast<f32>(output.lut_size), 0.0f},
               {has_lut ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f}};
    const f32 x0 = dest.x, y0 = dest.y, x1 = dest.x + dest.w, y1 = dest.y + dest.h;
    // The part of the picture `source_rect` (its pixels; empty: all of it) says.
    const f32 tw = static_cast<f32>(std::max(1u, source->texture().width())), th = static_cast<f32>(std::max(1u, source->texture().height()));
    const bool part = source_rect.w > 0.0f && source_rect.h > 0.0f;
    const f32 u0 = part ? source_rect.x / tw : 0.0f, v0 = part ? source_rect.y / th : 0.0f;
    const f32 u1 = part ? (source_rect.x + source_rect.w) / tw : 1.0f, v1 = part ? (source_rect.y + source_rect.h) / th : 1.0f;
    std::array<gpu::GpuVertex, 6> verts{{
        {x0, y0, u0, v0, 255, 255, 255, 255},
        {x1, y0, u1, v0, 255, 255, 255, 255},
        {x1, y1, u1, v1, 255, 255, 255, 255},
        {x0, y0, u0, v0, 255, 255, 255, 255},
        {x1, y1, u1, v1, 255, 255, 255, 255},
        {x0, y1, u0, v1, 255, 255, 255, 255},
    }};
    place(verts);
    const std::array<SDL_GPUTextureSamplerBinding, 2> extra{{
        {.texture = has_lut ? lut->texture().handle() : _white.handle(), .sampler = _sampler_linear},
        {.texture = _white.handle(), .sampler = _sampler_linear},
    }};
    retain(scene);
    if (has_lut) {
        retain(output.lut);
    }
    _batch.push(verts, _color_output_shader.handle(), source->texture().handle(), current_scissor(),
                resolve_blend(gpu::GpuBlendMode::Alpha), &uniforms, sizeof(uniforms), _sampler_linear, extra);
    return true;
}

const gpu::GpuTexture* GpuRenderer2DBackend::run_output_pass(const gpu::GpuTexture* source) {
    const bool linear = _color_space == ColorSpace::Linear;
    const bool lut = static_cast<bool>(_color_output.lut) || static_cast<bool>(_color_output.lut_to);
    if (!_color_output_shader.handle() || !_frame || !source || (!linear && !lut && !_color_output.dither) ||
        (_overdraw_view && _overdraw_count_shader)) {
        return source;
    }
    if (!_output || _output.width() != source->width() || _output.height() != source->height()) {
        _output = _device.create_render_texture(source->width(), source->height(), SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    }
    // The LUTs: a missing first one takes the second's place.
    const auto* lut_a = as_gpu((_color_output.lut ? _color_output.lut : _color_output.lut_to).backend().get());
    const auto* lut_b = _color_output.lut ? as_gpu(_color_output.lut_to.backend().get()) : nullptr;
    const f32 size_a = static_cast<f32>(_color_output.lut ? _color_output.lut_size : _color_output.lut_to_size);
    const f32 size_b = static_cast<f32>(_color_output.lut_to_size);
    struct Uniforms {
        f32 a[4];
        f32 b[4];
        f32 c[4];
    } uniforms{{_color_output.exposure, static_cast<f32>(_color_output.tonemap), _color_output.dither ? 1.0f : 0.0f,
                linear ? 1.0f : 0.0f},
               {_color_output.lut_strength, _color_output.lut_mix, size_a, size_b},
               {lut_a && lut_a->texture() ? 1.0f : 0.0f, lut_b && lut_b->texture() ? 1.0f : 0.0f, 0.0f, 0.0f}};
    const f32 w = static_cast<f32>(source->width()), h = static_cast<f32>(source->height());
    const std::array<gpu::GpuVertex, 6> verts{{
        {0.0f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255},
        {w, 0.0f, 1.0f, 0.0f, 255, 255, 255, 255},
        {w, h, 1.0f, 1.0f, 255, 255, 255, 255},
        {0.0f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255},
        {w, h, 1.0f, 1.0f, 255, 255, 255, 255},
        {0.0f, h, 0.0f, 1.0f, 255, 255, 255, 255},
    }};
    const std::array<SDL_GPUTextureSamplerBinding, 2> extra{{
        {.texture = lut_a && lut_a->texture() ? lut_a->texture().handle() : _white.handle(), .sampler = _sampler_linear},
        {.texture = lut_b && lut_b->texture() ? lut_b->texture().handle() : _white.handle(), .sampler = _sampler_linear},
    }};
    _batch.begin(_output, SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f}, /*do_clear=*/false);
    _batch.set_stencil(gpu::GpuStencilOp::None, 0);
    _batch.push(verts, _color_output_shader.handle(), source->handle(), SDL_Rect{0, 0, static_cast<int>(w), static_cast<int>(h)},
                gpu::GpuBlendMode::Replace, &uniforms, sizeof(uniforms), _sampler_linear, extra);
    gpu::GpuGeometryBatch::FlushContext ctx{};
    ctx.vertex_shader = _vertex_shader.handle();
    ctx.instance_shader = _instance_shader.handle();
    ctx.shader_vertex_shader = _shader_vertex_shader.handle();
    ctx.shape_vertex_shader = _shape_vertex_shader.handle();
    ctx.sdf_vertex_shader = _sdf_vertex_shader.handle();
    ctx.default_fragment = _fragment_shader.handle();
    ctx.white_texture = _white.handle();
    ctx.sampler = _sampler_linear;
    ctx.target_format = _output.format();
    ctx.view.scale[0] = 2.0f / std::max(1.0f, w);
    ctx.view.scale[1] = 2.0f / std::max(1.0f, h);
    ctx.view.translate[0] = -1.0f;
    ctx.view.translate[1] = -1.0f;
    if (!_rt_stack.empty() && _rt_stack.back().backend && _batch.has_writes())
        _rt_stack.back().backend->bump_version();
    _batch.flush(*_frame, _device, _pipelines, ctx);
    return &_output;
}

void GpuRenderer2DBackend::warm_pipelines() {
    if (_shape_shader.handle() && _shape_vertex_shader.handle()) {
        // Shapes' pipeline now rather than at the first one drawn.
        _pipelines.get(_shape_vertex_shader.handle(), _shape_shader.handle(), gpu::GpuBlendMode::Alpha, _target_format,
                       gpu::GpuVertexLayout::ShapeVertices);
    }
    if (_distance_field_shader.handle()) {
        _pipelines.get(_vertex_shader.handle(), _distance_field_shader.handle(), gpu::GpuBlendMode::Alpha, _target_format,
                       gpu::GpuVertexLayout::Triangles);
    }
    if (_sdf_shader.handle() && _sdf_vertex_shader.handle()) {
        _pipelines.get(_sdf_vertex_shader.handle(), _sdf_shader.handle(), gpu::GpuBlendMode::Alpha, _target_format,
                       gpu::GpuVertexLayout::SdfInstances);
    }
    if (_mask_shader.handle()) {
        _pipelines.get(_vertex_shader.handle(), _mask_shader.handle(), gpu::GpuBlendMode::Premultiplied, _target_format,
                       gpu::GpuVertexLayout::Triangles);
    }
}

GpuRenderer2DBackend::~GpuRenderer2DBackend() {
    // A lost device (a driver reset) fails these: the frame and the waits go with it, and the destructor must not
    // throw (it runs while the error that found the loss unwinds, and a second exception ends the process).
    try {
        if (_frame) {
            _frame->submit();
            end_frame();
        }
        _device.wait_idle();
    } catch (const std::exception& error) {
        KIN_LOG_WARN_F("render", "the GPU's last frame was not finished",
                       (LogFields{{.name = "error", .value = error.what()}}));
    }
    release_unshown_fences(true);
    std::vector<u8> dropped;
    for (PendingRgbaRead& pending : _pending_reads) {
        try {
            (void)_device.finish_read(pending.read, dropped, true);
        } catch (const std::exception&) {
            // (the read is dropped with the device)
        }
    }
    _gpu_timer.reset();
    _pipelines.destroy();
    for (const ComputePipeline& compute : _compute_pipelines) {
        SDL_ReleaseGPUComputePipeline(_device.handle(), compute.pipeline);
    }
    if (_sampler_linear) {
        SDL_ReleaseGPUSampler(_device.handle(), _sampler_linear);
    }
    if (_sampler_mipmapped) {
        SDL_ReleaseGPUSampler(_device.handle(), _sampler_mipmapped);
    }
    if (_sampler_nearest) {
        SDL_ReleaseGPUSampler(_device.handle(), _sampler_nearest);
    }
}

RendererBackendCapabilities GpuRenderer2DBackend::capabilities() const {
    return {
        .immediate_2d = true,
        .queued_2d = false,
        .render_targets = true,
        .blend_modes = true,
        .min_max_blend = true,
        .shader_geometry = static_cast<bool>(_shader_vertex_shader.handle()),
        .data_buffers = true,
        .compute = true,
        .transforms = true,
        .shapes = true,
        .shape_primitives = _sdf_shader.handle() && _sdf_vertex_shader.handle(),
        .distance_fields = static_cast<bool>(_distance_field_shader.handle()),
        .masks = static_cast<bool>(_mask_shader.handle()),
        .stencil_clips = _stencil_format != SDL_GPU_TEXTUREFORMAT_INVALID,
        .linear_color = SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB,
                                                     SDL_GPU_TEXTURETYPE_2D,
                                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET),
        .color_output = static_cast<bool>(_color_output_shader.handle()),
        .materials_2d = true, // G3: real SPIR-V fragment-shader materials
        .gradients = true,
        .text = false,
#if defined(KIN_EXPERIMENTAL_3D)
        .rendering_3d = !_renderer_3d_failed && gpu::GpuRenderer3D::supported(_device.handle()),
#else
        .rendering_3d = false,
#endif
        .data_textures = _data_textures,
        .render_attachments =
            SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
            SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
            SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                         SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER),
        .render_attachment_arrays =
            SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
            SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
            SDL_GPUTextureSupportsFormat(_device.handle(), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER),
        .texture_copies = true,
    };
}

#if defined(KIN_EXPERIMENTAL_3D)
IRendererBackend3D* GpuRenderer2DBackend::renderer_3d() {
    if (!_renderer_3d && !_renderer_3d_failed && gpu::GpuRenderer3D::supported(_device.handle())) {
        try {
            _renderer_3d = std::make_unique<gpu::GpuRenderer3D>(*this, _device);
        } catch (const std::exception& e) {
            _renderer_3d_failed = true;
            set_gpu_backend_error(e.what());
            KIN_LOG_ERROR_F("render", "3D renderer unavailable", (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    return _renderer_3d.get();
}
#endif

void GpuRenderer2DBackend::ensure_scene() {
    // Render at NATIVE resolution for crispness: under logical presentation the
    // scene texture is the logical size scaled up by the letterbox fit (so logical
    // draw coords rasterize at window resolution, then present is a ~1:1 blit). With
    // no logical size, the scene tracks the window 1:1.
    const Vec2i window = _window ? _window->pixel_size() : Vec2i{1280, 720};
    Vec2i wanted;
    if (_content_scale > 0.0f) {
        // The window's own pixels, with coordinates scaled: nothing to resample.
        _view_scale = _content_scale;
        wanted = {std::max(1, window.x), std::max(1, window.y)};
    } else if (_logical_size.x > 0 && _logical_size.y > 0) {
        f32 scale = std::min(static_cast<f32>(window.x) / static_cast<f32>(_logical_size.x),
                             static_cast<f32>(window.y) / static_cast<f32>(_logical_size.y));
        if (scale <= 0.0f) {
            scale = 1.0f;
        }
        if (_integer_scale && scale >= 1.0f) {
            scale = std::floor(scale);
        }
        _view_scale = scale;
        wanted = {std::max(1, static_cast<i32>(std::lround(_logical_size.x * scale))),
                  std::max(1, static_cast<i32>(std::lround(_logical_size.y * scale)))};
    } else {
        _view_scale = 1.0f;
        wanted = {std::max(1, window.x), std::max(1, window.y)};
    }
    if (_scene && wanted == _scene_size) {
        return;
    }
    _device.wait_idle();
    _scene = _device.create_render_texture(static_cast<u32>(wanted.x), static_cast<u32>(wanted.y), _target_format);
    _scene_size = wanted;
}

const gpu::GpuTexture& GpuRenderer2DBackend::current_target() const {
    return _rt_stack.empty() ? _scene : *_rt_stack.back().texture;
}

f32 GpuRenderer2DBackend::coordinates_to_pixels() const {
    return static_cast<f32>(current_size().x) / std::max(1.0f, coordinate_size().x);
}

Vec2i GpuRenderer2DBackend::coordinate_extent() const {
    const Vec2f size = coordinate_size();
    return {static_cast<i32>(std::ceil(size.x)), static_cast<i32>(std::ceil(size.y))};
}

Vec2f GpuRenderer2DBackend::coordinate_size() const {
    if (!_rt_stack.empty() && _rt_stack.back().coords.x > 0.0f) {
        return _rt_stack.back().coords;
    }
    if (scene_uses_logical_coordinates()) {
        if (_content_scale > 0.0f) {
            return {static_cast<f32>(_scene_size.x) / _content_scale, static_cast<f32>(_scene_size.y) / _content_scale};
        }
        return {static_cast<f32>(_logical_size.x), static_cast<f32>(_logical_size.y)};
    }
    const Vec2i size = current_size();
    return {static_cast<f32>(size.x), static_cast<f32>(size.y)};
}

Vec2i GpuRenderer2DBackend::current_size() const {
    const gpu::GpuTexture& t = current_target();
    return {static_cast<i32>(t.width()), static_cast<i32>(t.height())};
}

bool GpuRenderer2DBackend::scene_uses_logical_coordinates() const {
    return _rt_stack.empty() && _native_stack.empty() && (_content_scale > 0.0f || (_logical_size.x > 0 && _logical_size.y > 0));
}

void GpuRenderer2DBackend::ensure_frame() {
    if (_frame) {
        return;
    }
    ensure_scene();
    _frame.emplace(_device.begin_frame());
    _batch.begin(current_target(), _clear_color, /*do_clear=*/false);
}

void GpuRenderer2DBackend::end_frame() {
    _frame.reset();
    _retained.clear();
    _retained_buffers.clear();
    _retained_particles.clear();
    _retired_textures.clear();
    _last_retained = nullptr;
    ++_frame_serial;
#ifdef KIN_EXPERIMENTAL_3D
    if (_renderer_3d) _renderer_3d->on_frame_submitted();
#endif
}

void GpuRenderer2DBackend::retain(const Texture& texture) {
    const ITextureBackend* backend = texture.backend().get();
    if (backend != _last_retained) {
        _retained.push_back(texture.backend());
        _last_retained = backend;
        if (const auto* gpu = as_gpu(backend)) {
            gpu->mark_used(_frame_serial);
        }
    }
}

void GpuRenderer2DBackend::flush_to_frame() {
    // Draw coordinates are in "coordinate space": logical for the scene under logical
    // presentation, else the target's texture size. The uniform maps coord -> NDC so
    // logical coords fill the (native-res) scene texture; the rasterizer then renders
    // at native res. The batch sets the GPU viewport to the target's texture size.
    const Vec2f coord = coordinate_size();
    gpu::GpuGeometryBatch::FlushContext ctx{};
    ctx.vertex_shader = _vertex_shader.handle();
    ctx.instance_shader = _instance_shader.handle();
    ctx.shader_vertex_shader = _shader_vertex_shader.handle();
    ctx.shape_vertex_shader = _shape_vertex_shader.handle();
    ctx.sdf_vertex_shader = _sdf_vertex_shader.handle();
    ctx.default_fragment = _fragment_shader.handle();
    ctx.white_texture = _white.handle();
    ctx.sampler = _sampler_linear; // default for solids/white & null-sampler ranges
    ctx.target_format = current_target().format();
    if (_overdraw_view) {
        ctx.override_fragment = _overdraw_count_shader.handle();
    }
    ctx.view.scale[0] = 2.0f / std::max(1.0f, coord.x);
    ctx.view.scale[1] = 2.0f / std::max(1.0f, coord.y);
    ctx.view.translate[0] = -1.0f;
    ctx.view.translate[1] = -1.0f;
    ctx.linear_colors = _color_space == ColorSpace::Linear;
    // The stencil goes with the passes that use it, kept from one to the next.
    StencilState& stencil = current_stencil();
    if (stencil.texture && _batch.uses_stencil()) {
        ctx.depth_stencil = stencil.texture->handle();
        ctx.depth_stencil_format = _stencil_format;
        ctx.clear_stencil = !stencil.loaded;
    }
    if (!_rt_stack.empty() && _rt_stack.back().backend && _batch.has_writes())
        _rt_stack.back().backend->bump_version();
    _batch.flush(*_frame, _device, _pipelines, ctx);
    if (ctx.depth_stencil) {
        stencil.loaded = true;
    } else if (stencil.clips.empty()) {
        stencil.loaded = false; // all zero: the next pass to need it may clear it
    }
}

GpuRenderer2DBackend::StencilState& GpuRenderer2DBackend::current_stencil() {
    return _rt_stack.empty() ? _scene_stencil : _rt_stack.back().stencil;
}

void GpuRenderer2DBackend::sync_stencil() {
    const std::size_t depth = current_stencil().clips.size();
    _batch.set_stencil(depth > 0 ? gpu::GpuStencilOp::Equal : gpu::GpuStencilOp::None, static_cast<u8>(depth));
}

void GpuRenderer2DBackend::release_stencil(StencilState& state) {
    for (const std::unique_ptr<PooledStencil>& pooled : _stencil_pool) {
        if (&pooled->texture == state.texture) {
            pooled->in_use = false;
        }
    }
    state = {};
}

void GpuRenderer2DBackend::open_stencil_clip(StencilClip clip) {
    StencilState& state = current_stencil();
    const gpu::GpuTexture& target = current_target();
    if (!state.texture) {
        // A stencil the target's size: a free one, else a new one (dropping
        // free ones of other sizes, from before a resize).
        std::erase_if(_stencil_pool, [&](const std::unique_ptr<PooledStencil>& p) {
            return !p->in_use && (p->texture.width() != target.width() || p->texture.height() != target.height());
        });
        auto free = std::ranges::find_if(_stencil_pool, [](const auto& p) { return !p->in_use; });
        if (free == _stencil_pool.end()) {
            auto made = std::make_unique<PooledStencil>();
            made->texture = _device.create_depth_stencil(target.width(), target.height());
            _stencil_pool.push_back(std::move(made));
            free = std::prev(_stencil_pool.end());
        }
        (*free)->in_use = true;
        state.texture = &(*free)->texture;
        state.loaded = false;
    }
    // Inside it and the clips already open: one more.
    const SDL_Rect all{0, 0, static_cast<int>(target.width()), static_cast<int>(target.height())};
    const auto depth = static_cast<u8>(state.clips.size());
    _batch.push_stencil(clip.vertices, clip.quads, gpu::GpuStencilOp::Increment, depth,
                        clip.mask ? _mask_stencil_shader.handle() : nullptr, clip.mask, all,
                        clip.mask ? clip.params.data() : nullptr, clip.mask ? sizeof(clip.params) : 0,
                        clip.mask ? _sampler_linear : nullptr);
    state.clips.push_back(std::move(clip));
    sync_stencil();
}

bool GpuRenderer2DBackend::push_stencil_clip(std::span<const Vec2f> triangles) {
    if (_stencil_format == SDL_GPU_TEXTUREFORMAT_INVALID || current_stencil().clips.size() >= 255) {
        return false;
    }
    ensure_frame();
    StencilClip clip;
    clip.vertices.reserve(triangles.size());
    for (const Vec2f p : triangles) {
        clip.vertices.push_back({p.x, p.y, 0.0f, 0.0f, 255, 255, 255, 255});
    }
    place(clip.vertices);
    open_stencil_clip(std::move(clip));
    return true;
}

bool GpuRenderer2DBackend::push_stencil_mask(const Texture& mask, Rectf source, Rectf dest, const MaskOptions& options) {
    const auto* m = as_gpu(mask.backend().get());
    if (_stencil_format == SDL_GPU_TEXTUREFORMAT_INVALID || !_mask_stencil_shader.handle() || !m || !m->texture() ||
        current_stencil().clips.size() >= 255) {
        return false;
    }
    ensure_frame();
    retain(mask);
    StencilClip clip;
    clip.quads = true;
    clip.mask = m->texture().handle();
    clip.params = {options.source == MaskSource::Luminance ? 1.0f : 0.0f, 0.0f, options.threshold,
                   options.invert ? 1.0f : 0.0f};
    const Vec2i size = m->size();
    const f32 u0 = source.x / static_cast<f32>(size.x), v0 = source.y / static_cast<f32>(size.y);
    const f32 u1 = (source.x + source.w) / static_cast<f32>(size.x), v1 = (source.y + source.h) / static_cast<f32>(size.y);
    clip.vertices = {{dest.x, dest.y, u0, v0, 255, 255, 255, 255},
                     {dest.x + dest.w, dest.y, u1, v0, 255, 255, 255, 255},
                     {dest.x + dest.w, dest.y + dest.h, u1, v1, 255, 255, 255, 255},
                     {dest.x, dest.y + dest.h, u0, v1, 255, 255, 255, 255}};
    place(clip.vertices);
    open_stencil_clip(std::move(clip));
    return true;
}

void GpuRenderer2DBackend::pop_stencil_clip() {
    StencilState& state = current_stencil();
    if (state.clips.empty() || !_frame) {
        return;
    }
    // Drawn again, one fewer where it was in.
    const StencilClip clip = std::move(state.clips.back());
    state.clips.pop_back();
    const gpu::GpuTexture& target = current_target();
    const SDL_Rect all{0, 0, static_cast<int>(target.width()), static_cast<int>(target.height())};
    _batch.push_stencil(clip.vertices, clip.quads, gpu::GpuStencilOp::Decrement, static_cast<u8>(state.clips.size() + 1),
                        clip.mask ? _mask_stencil_shader.handle() : nullptr, clip.mask, all,
                        clip.mask ? clip.params.data() : nullptr, clip.mask ? sizeof(clip.params) : 0,
                        clip.mask ? _sampler_linear : nullptr);
    sync_stencil();
}

void GpuRenderer2DBackend::clear(Color color) {
    ensure_scene();
    // The overdraw view counts from nothing.
    _clear_color = _overdraw_view && _overdraw_count_shader ? SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f} : stored_color(color);
    if (!_frame) {
        _frame.emplace(_device.begin_frame());
    } else {
        flush_to_frame(); // unusual mid-frame clear: emit prior content first
    }
    _batch.begin(current_target(), _clear_color, /*do_clear=*/true);
    _clip_stack.clear();
}

SDL_GPUFence* GpuRenderer2DBackend::submit_for_scope() {
    ensure_frame();
    flush_to_frame();
    SDL_GPUFence* fence = _frame->submit_with_fence();
    end_frame();
    return fence;
}

std::string GpuRenderer2DBackend::pipeline_record() const {
    // One line a pipeline: fragment id, blend, target format, vertex layout.
    std::string out = "kin.pipelines/1\n";
    _pipelines.for_each([&](SDL_GPUShader*, SDL_GPUShader* fragment, gpu::GpuBlendMode blend,
                            SDL_GPUTextureFormat format, gpu::GpuVertexLayout layout) {
        u64 id = 0;
        if (fragment != _fragment_shader.handle()) {
            const auto it = _fragment_ids.find(fragment);
            if (it == _fragment_ids.end()) {
                return; // a shader made some other way: not known next run
            }
            id = it->second;
        }
        out += std::to_string(id) + ' ' + std::to_string(static_cast<int>(blend)) + ' ' +
               std::to_string(static_cast<int>(format)) + ' ' + std::to_string(static_cast<int>(layout)) + '\n';
    });
    return out;
}

void GpuRenderer2DBackend::prewarm_pipelines(std::string_view record) {
    if (!record.starts_with("kin.pipelines/1\n")) {
        return; // none, or from another version
    }
    std::istringstream in{std::string{record.substr(16)}};
    u64 id = 0;
    int blend = 0, format = 0, layout = 0;
    while (in >> id >> blend >> format >> layout) {
        if (blend < 0 || blend > static_cast<int>(gpu::GpuBlendMode::Min) || layout < 0 ||
            layout > static_cast<int>(gpu::GpuVertexLayout::SdfInstances)) {
            continue;
        }
        _pipeline_hints.push_back(PipelineHint{.fragment = id,
                                               .blend = static_cast<gpu::GpuBlendMode>(blend),
                                               .format = static_cast<SDL_GPUTextureFormat>(format),
                                               .layout = static_cast<gpu::GpuVertexLayout>(layout)});
    }
    make_hinted_pipelines(0, _fragment_shader.handle()); // the engine's own, now
    for (const auto& [fragment, fragment_id] : _fragment_ids) {
        make_hinted_pipelines(fragment_id, fragment); // shaders already made
    }
}

void GpuRenderer2DBackend::make_hinted_pipelines(u64 fragment_id, SDL_GPUShader* fragment) {
    for (const PipelineHint& hint : _pipeline_hints) {
        if (hint.fragment != fragment_id) {
            continue;
        }
        SDL_GPUShader* vertex = hint.layout == gpu::GpuVertexLayout::SpriteInstances ? _instance_shader.handle()
                              : hint.layout == gpu::GpuVertexLayout::ShaderVertices  ? _shader_vertex_shader.handle()
                              : hint.layout == gpu::GpuVertexLayout::ShapeVertices   ? _shape_vertex_shader.handle()
                              : hint.layout == gpu::GpuVertexLayout::SdfInstances    ? _sdf_vertex_shader.handle()
                                                                                     : _vertex_shader.handle();
        if (vertex) {
            _pipelines.get(vertex, fragment, hint.blend, hint.format, hint.layout);
        }
    }
}

void GpuRenderer2DBackend::begin_gpu_scope(std::string_view name) {
    if (!_gpu_timer || _scope) {
        return; // timing off, or inside a scope already
    }
    _scope = std::string{name};
    // Room for both its fences, or it goes untimed (a fence must never be
    // dropped unsignalled). Only the render thread adds fences, and present
    // ends the scope before adding the frame's.
    _scope_timed = !_gpu_timer->full(2);
    if (_scope_timed) {
        _gpu_timer->track_scope_start(submit_for_scope());
        _scope_pixels = _batch.pixels(); // flushed: everything before is counted
    }
}

void GpuRenderer2DBackend::end_gpu_scope() {
    if (!_scope) {
        return;
    }
    std::string name = std::move(*_scope);
    _scope.reset();
    if (!_scope_timed || !_gpu_timer) {
        return;
    }
    const u64 submit_ns = SDL_GetTicksNS();
    SDL_GPUFence* fence = submit_for_scope(); // flushes the scope's draws, counting their pixels
    _gpu_timer->track_scope_end(std::move(name), fence, submit_ns, _batch.pixels() - _scope_pixels);
}

void GpuRenderer2DBackend::hold_back_unshown_frame() {
    // Queued after the frame: its fence signals once the frame is done. Not
    // the frame's own fence, which the GPU timer may own.
    if (SDL_GPUCommandBuffer* marker = SDL_AcquireGPUCommandBuffer(_device.handle())) {
        if (SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(marker)) {
            _unshown_fences.push_back(fence);
        }
    }
    while (_unshown_fences.size() > max_unshown_in_flight) {
        SDL_GPUFence* oldest = _unshown_fences.front();
        SDL_WaitForGPUFences(_device.handle(), true, &oldest, 1);
        SDL_ReleaseGPUFence(_device.handle(), oldest); // signalled: safe to release
        _unshown_fences.pop_front();
    }
}

void GpuRenderer2DBackend::release_unshown_fences(bool wait) {
    // A fence is released only once signalled.
    while (!_unshown_fences.empty()) {
        SDL_GPUFence* oldest = _unshown_fences.front();
        if (wait) {
            SDL_WaitForGPUFences(_device.handle(), true, &oldest, 1);
        } else if (!SDL_QueryGPUFence(_device.handle(), oldest)) {
            return;
        }
        SDL_ReleaseGPUFence(_device.handle(), oldest);
        _unshown_fences.pop_front();
    }
}

void GpuRenderer2DBackend::trim_upload_staging() {
    _device.trim_upload_staging();
}

void GpuRenderer2DBackend::set_gpu_timing_enabled(bool enabled) {
    if (enabled && !_gpu_timer) {
        _gpu_timer = std::make_unique<gpu::GpuFrameTimer>(_device.handle());
    } else if (!enabled && _gpu_timer) {
        _scope.reset(); // its start fence goes with the timer
        _gpu_timer.reset();
        _stats.last_gpu_frame_ms = 0.0;
        _untimed_frames = 0;
    }
}

void GpuRenderer2DBackend::present() {
    const auto ms_between = [](u64 start_ns, u64 end_ns) {
        return static_cast<f64>(end_ns - start_ns) / 1'000'000.0;
    };
    end_gpu_scope(); // a scope ends with its frame, before the frame's fence

    const u64 flush_start = SDL_GetTicksNS();
    ensure_frame();
    flush_to_frame();
    release_stencil(_scene_stencil); // clips end with the frame
    _batch.set_stencil(gpu::GpuStencilOp::None, 0);
    // Full-scene post-processing: run the chain over the scene texture (ping-pong
    // scratch RTs); the result (scene-sized) is what gets blitted to the swapchain.
    const gpu::GpuTexture* presented = run_output_pass(run_post_chain());
    const u64 acquire_start = SDL_GetTicksNS();
    const bool acquired = _frame->acquire_swapchain();
    const u64 acquire_end = SDL_GetTicksNS();
    _stats.last_present_flush_ms = ms_between(flush_start, acquire_start);
    _stats.last_gpu_wait_ms = ms_between(acquire_start, acquire_end);
    if (acquired && _frame->swapchain_texture()) {
        const Vec2i target{static_cast<i32>(_frame->swapchain_width()),
                           static_cast<i32>(_frame->swapchain_height())};
        const Rectf d = letterbox_rect(_scene_size, target, _integer_scale);
        SDL_GPUBlitInfo blit{};
        blit.source.texture = presented->handle();
        blit.source.w = static_cast<u32>(_scene_size.x);
        blit.source.h = static_cast<u32>(_scene_size.y);
        blit.destination.texture = _frame->swapchain_texture();
        blit.destination.x = static_cast<u32>(std::max(0.0f, d.x));
        blit.destination.y = static_cast<u32>(std::max(0.0f, d.y));
        blit.destination.w = static_cast<u32>(std::max(1.0f, d.w));
        blit.destination.h = static_cast<u32>(std::max(1.0f, d.h));
        blit.load_op = SDL_GPU_LOADOP_CLEAR; // black bars
        blit.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        blit.filter = _integer_scale ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
        SDL_BlitGPUTexture(_frame->command_buffer(), &blit);
    }
    // Only the render thread adds frames to the timer, so it cannot fill up
    // between the check and track().
    if (_gpu_timer && !_gpu_timer->full()) {
        SDL_GPUFence* fence = _frame->submit_with_fence();
        _gpu_timer->track(fence, _device.take_first_submit_ns(), std::exchange(_untimed_frames, 0));
    } else {
        _frame->submit();
        _device.take_first_submit_ns();
        if (_gpu_timer) {
            ++_untimed_frames;
        }
    }
    if (acquired && _frame && _frame->swapchain_texture()) {
        release_unshown_fences(false); // shown again: SDL holds the CPU back
    } else {
        hold_back_unshown_frame();
    }
    if (_gpu_timer) {
        gpu::GpuTimerSamples samples = _gpu_timer->collect();
        if (const std::optional<gpu::GpuFrameSample>& sample = samples.frame) {
            // A span over untimed frames is shared out evenly.
            _stats.last_gpu_frame_ms = sample->ms / static_cast<f64>(sample->frames);
            _stats.last_gpu_frame_span = sample->frames;
            ++_stats.gpu_frames_sampled;
        }
        const f64 screen = static_cast<f64>(_scene_size.x) * _scene_size.y;
        for (gpu::GpuScopeSample& scope : samples.scopes) {
            _scope_timings.push_back(GpuScopeTiming{.name = std::move(scope.name), .ms = scope.ms,
                                                    .pixels = scope.pixels,
                                                    .overdraw = screen > 0.0 ? scope.pixels / screen : 0.0});
        }
    }
    end_frame();
    if (const std::optional<bool> on = std::exchange(_vsync_asked, std::nullopt); on && *on != vsync()) {
        _device.set_present_mode(*on ? SDL_GPU_PRESENTMODE_VSYNC : SDL_GPU_PRESENTMODE_IMMEDIATE);
    }
    // In the targets' own pixels, over the screen's: a scene drawn in logical
    // coordinates is shaded at its native size.
    _stats.last_pixels_drawn = _batch.take_pixels();
    _stats.last_overdraw = _scene_size.x > 0 && _scene_size.y > 0
                               ? _stats.last_pixels_drawn / (static_cast<f64>(_scene_size.x) * _scene_size.y)
                               : 0.0;
    _stats.last_present_backend_ms = ms_between(acquire_start, SDL_GetTicksNS());
}

SDL_Rect GpuRenderer2DBackend::current_scissor() const {
    // Clips are stored in coordinate space (logical for the scene under logical
    // presentation, target pixels otherwise). The GPU scissor needs native texture
    // pixels, so scale by the coord->texture factor (a logical scene's or a layer's;
    // 1 for plain render targets). Asked once a draw, it is kept until what it is
    // made from changes.
    const Vec2i tex = current_size();
    const f32 sc = coordinates_to_pixels();
    const SDL_Rect top = _clip_stack.empty() ? SDL_Rect{0, 0, -1, -1} : _clip_stack.back();
    ScissorKey key{top, sc, tex};
    if (_scissor_cache && _scissor_cache->first == key) {
        return _scissor_cache->second;
    }
    SDL_Rect c;
    if (!_clip_stack.empty()) {
        const SDL_Rect& r = _clip_stack.back();
        c = {static_cast<int>(std::floor(r.x * sc)), static_cast<int>(std::floor(r.y * sc)),
             static_cast<int>(std::ceil(r.w * sc)), static_cast<int>(std::ceil(r.h * sc))};
    } else {
        c = {0, 0, tex.x, tex.y};
    }
    const SDL_Rect scissor = intersect(c, SDL_Rect{0, 0, tex.x, tex.y});
    _scissor_cache.emplace(key, scissor);
    return scissor;
}

void GpuRenderer2DBackend::place(std::span<gpu::GpuVertex> verts) const {
    if (_transformed) {
        for (gpu::GpuVertex& v : verts) {
            const Vec2f p = place(Vec2f{v.x, v.y});
            v.x = p.x;
            v.y = p.y;
        }
        return;
    }
    if (_view_offset.x == 0.0f && _view_offset.y == 0.0f) {
        return;
    }
    for (gpu::GpuVertex& v : verts) {
        v.x += _view_offset.x;
        v.y += _view_offset.y;
    }
}

gpu::GpuBlendMode GpuRenderer2DBackend::resolve_blend(gpu::GpuBlendMode natural) const {
    switch (_blend) {
    case BlendMode::Additive: return gpu::GpuBlendMode::Additive;
    case BlendMode::Multiply: return gpu::GpuBlendMode::Multiply;
    case BlendMode::Replace: return gpu::GpuBlendMode::Replace;
    case BlendMode::Max: return gpu::GpuBlendMode::Max;
    case BlendMode::Min: return gpu::GpuBlendMode::Min;
    case BlendMode::Alpha: break;
    }
    return natural;
}

void GpuRenderer2DBackend::push_triangles(std::span<gpu::GpuVertex> tris,
                                          SDL_GPUTexture* texture, gpu::GpuBlendMode blend) {
    if (tris.empty()) {
        return;
    }
    ensure_frame();
    place(tris); // no-op without a transform or viewport offset
    _batch.push(tris, nullptr, texture, current_scissor(), resolve_blend(blend));
}

void GpuRenderer2DBackend::push_quad(
    Rectf dest,
    Rectf uv,
    Color color,
    SDL_GPUTexture* texture,
    gpu::GpuBlendMode blend,
    SDL_GPUSampler* sampler
) {
    ensure_frame();
    const f32 u0 = uv.x;
    const f32 v0 = uv.y;
    const f32 u1 = uv.x + uv.w;
    const f32 v1 = uv.y + uv.h;
    const u8 r = color.r, g = color.g, b = color.b, a = color.a;
    if (_transformed) {
        // One corner mapped, the others along the mapped edges.
        const Vec2f p = place(Vec2f{dest.x, dest.y});
        const Vec2f ex = _transform.apply_vector({dest.w, 0.0f});
        const Vec2f ey = _transform.apply_vector({0.0f, dest.h});
        std::array<gpu::GpuVertex, 4> corners{{
            {p.x, p.y, u0, v0, r, g, b, a},
            {p.x + ex.x, p.y + ex.y, u1, v0, r, g, b, a},
            {p.x + ex.x + ey.x, p.y + ex.y + ey.y, u1, v1, r, g, b, a},
            {p.x + ey.x, p.y + ey.y, u0, v1, r, g, b, a},
        }};
        _batch.push_quad(corners, texture, current_scissor(), resolve_blend(blend), sampler);
        return;
    }
    const f32 x0 = dest.x + _view_offset.x;
    const f32 y0 = dest.y + _view_offset.y;
    const f32 x1 = x0 + dest.w;
    const f32 y1 = y0 + dest.h;
    std::array<gpu::GpuVertex, 4> corners{{
        {x0, y0, u0, v0, r, g, b, a},
        {x1, y0, u1, v0, r, g, b, a},
        {x1, y1, u1, v1, r, g, b, a},
        {x0, y1, u0, v1, r, g, b, a},
    }};
    _batch.push_quad(corners, texture, current_scissor(), resolve_blend(blend), sampler);
}

void GpuRenderer2DBackend::fill_rect(Rectf rect, Color color) {
    if (rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0) {
        return;
    }
    push_quad(rect, {0.0f, 0.0f, 1.0f, 1.0f}, color, nullptr);
}

void GpuRenderer2DBackend::draw_rect(Rectf rect, Color color) {
    if (rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0) {
        return;
    }
    const f32 t = 1.0f;
    fill_rect({rect.x, rect.y, rect.w, t}, color);                       // top
    fill_rect({rect.x, rect.y + rect.h - t, rect.w, t}, color);          // bottom
    fill_rect({rect.x, rect.y, t, rect.h}, color);                       // left
    fill_rect({rect.x + rect.w - t, rect.y, t, rect.h}, color);          // right
}

void GpuRenderer2DBackend::draw_line(Vec2f a, Vec2f b, Color color) {
    if (color.a == 0) {
        return;
    }
    // The 1px quad is centered on the segment, which (with the top-left fill rule) lands a
    // pixel up-and-left of fill_rect / SDL_RenderLine. Shift onto pixel centers so an
    // integer-coord line fills the same pixel a fill_rect would (matches the SDL backend).
    a.x += 0.5f;
    a.y += 0.5f;
    b.x += 0.5f;
    b.y += 0.5f;
    const f32 dx = b.x - a.x;
    const f32 dy = b.y - a.y;
    const f32 len = std::sqrt(dx * dx + dy * dy);
    if (len <= 0.0001f) {
        return;
    }
    const f32 nx = -dy / len * 0.5f;
    const f32 ny = dx / len * 0.5f;
    const u8 r = color.r, g = color.g, bl = color.b, al = color.a;
    std::array<gpu::GpuVertex, 4> corners{{
        {a.x + nx, a.y + ny, 0.0f, 0.0f, r, g, bl, al},
        {b.x + nx, b.y + ny, 1.0f, 0.0f, r, g, bl, al},
        {b.x - nx, b.y - ny, 1.0f, 1.0f, r, g, bl, al},
        {a.x - nx, a.y - ny, 0.0f, 1.0f, r, g, bl, al},
    }};
    ensure_frame();
    place(corners);
    _batch.push_quads(corners, nullptr, nullptr, current_scissor(), resolve_blend(gpu::GpuBlendMode::Alpha));
}

bool GpuRenderer2DBackend::draw_textured_geometry(const Texture& texture, std::span<const ShaderVertex> vertices,
                                                  std::span<const u32> indices) {
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || !backend->texture()) {
        return false;
    }
    ensure_frame();
    retain(texture);
    _scratch_verts.clear();
    _scratch_verts.reserve(indices.size());
    for (const auto i : indices) {
        const auto& v = vertices[i];
        const auto p = place(v.position);
        // The triangle vertex shader decodes sRGB vertex colours, just as for quads.
        _scratch_verts.push_back({p.x, p.y, v.uv.x, v.uv.y, v.color.r, v.color.g, v.color.b, v.color.a});
    }
    const auto blend = backend->premultiplied() ? gpu::GpuBlendMode::Premultiplied : gpu::GpuBlendMode::Alpha;
    _batch.push(_scratch_verts, nullptr, backend->texture().handle(), current_scissor(), resolve_blend(blend), nullptr,
                0, sampler_for(*backend));
    return true;
}

void GpuRenderer2DBackend::draw_shape_mesh(std::span<const ShapeVertex> vertices, std::span<const u32> indices,
                                           u32 index_base, Color tint) {
    if (indices.empty() || tint.a == 0) {
        return;
    }
    ensure_frame();
    const auto shade = [&](Color c, f32 cover) {
        return Color{static_cast<u8>((c.r * tint.r + 127) / 255), static_cast<u8>((c.g * tint.g + 127) / 255),
                     static_cast<u8>((c.b * tint.b + 127) / 255),
                     static_cast<u8>(static_cast<f32>((c.a * tint.a + 127) / 255) * cover + 0.5f)};
    };
    if (!_shape_shader.handle() || !_shape_vertex_shader.handle()) {
        // Without the shape shader: the soft edge as vertex alpha, in pixels
        // from the transform's scale.
        // A soft edge wider than half a pixel is pulled in to half a pixel, along
        // `outward`, and faded across it: the outline's vertices are shared with
        // the inside, so the fade starts whole there rather than at half as the
        // shader's does (docs/rendering.md, "Shape edges").
        const f32 pixels_per_unit = coordinates_to_pixels() * std::sqrt(std::abs(_transform.determinant()));
        const f32 rim = -0.5f / std::max(pixels_per_unit, 1e-6f);
        _scratch_verts.clear();
        for (const u32 i : indices) {
            const ShapeVertex& v = vertices[i - index_base];
            Vec2f p = v.position;
            f32 edge = v.edge;
            if (edge < rim) {
                p = {p.x + v.outward.x * (edge - rim), p.y + v.outward.y * (edge - rim)};
                edge = rim;
            }
            _scratch_verts.push_back(
                gv(p, shade(v.color, std::clamp(1.0f + 2.0f * edge * pixels_per_unit, 0.0f, 1.0f))));
        }
        place(_scratch_verts);
        _batch.push(_scratch_verts, nullptr, nullptr, current_scissor(), resolve_blend(gpu::GpuBlendMode::Alpha));
        return;
    }
    // Each vertex once, placed and tinted; the indices go as they are.
    _shape_scratch.resize(vertices.size());
    const bool tinted = !(tint == colors::white);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const ShapeVertex& v = vertices[i];
        const Vec2f p = place(v.position);
        const Color c = tinted ? shade(v.color, 1.0f) : v.color;
        _shape_scratch[i] = gpu::GpuShapeVertex{p.x, p.y, c.r, c.g, c.b, c.a, v.edge};
    }
    _batch.push_shapes(_shape_scratch, indices, index_base, _shape_shader.handle(), current_scissor(),
                       resolve_blend(gpu::GpuBlendMode::Alpha));
}

bool GpuRenderer2DBackend::draw_distance_field(const Texture& texture, std::span<const SpriteInstance> quads,
                                               const DistanceFieldStyle& style) {
    if (!_distance_field_shader.handle()) {
        return false;
    }
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || !backend->texture() || quads.empty()) {
        return true;
    }
    const Vec2i size = backend->size();
    if (size.x <= 0 || size.y <= 0) {
        return true;
    }
    ensure_frame();
    retain(texture);
    const SDL_FColor outline = stored_color(style.outline_color);
    struct Uniforms {
        f32 outline_color[4];
        f32 params[4];
    } uniforms{{outline.r, outline.g, outline.b, outline.a}, {style.spread, style.outline, 0.0f, 0.0f}};
    const f32 tex_w = static_cast<f32>(size.x), tex_h = static_cast<f32>(size.y);
    constexpr f32 pi = 3.14159265358979323846f;
    _scratch_verts.clear();
    for (const SpriteInstance& q : quads) {
        if (q.dest.w <= 0.0f || q.dest.h <= 0.0f) {
            continue;
        }
        const Rectf src = q.source.w > 0.0f && q.source.h > 0.0f ? q.source : Rectf{0.0f, 0.0f, tex_w, tex_h};
        const f32 u0 = src.x / tex_w, v0 = src.y / tex_h, u1 = (src.x + src.w) / tex_w, v1 = (src.y + src.h) / tex_h;
        std::array<Vec2f, 4> p{{{q.dest.x, q.dest.y},
                                {q.dest.x + q.dest.w, q.dest.y},
                                {q.dest.x + q.dest.w, q.dest.y + q.dest.h},
                                {q.dest.x, q.dest.y + q.dest.h}}};
        if (q.rotation != 0.0f) {
            const f32 c = std::cos(q.rotation * pi / 180.0f), s = std::sin(q.rotation * pi / 180.0f);
            const Vec2f o{q.dest.x + q.dest.w * q.pivot.x, q.dest.y + q.dest.h * q.pivot.y};
            for (Vec2f& v : p) {
                const Vec2f d{v.x - o.x, v.y - o.y};
                v = {o.x + d.x * c - d.y * s, o.y + d.x * s + d.y * c};
            }
        }
        const Color t = q.tint;
        const std::array<Vec2f, 4> uv{{{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}}};
        for (std::size_t k = 0; k < 4; ++k) {
            const Vec2f at = place(p[k]);
            _scratch_verts.push_back({at.x, at.y, uv[k].x, uv[k].y, t.r, t.g, t.b, t.a});
        }
    }
    _batch.push_quads(_scratch_verts, _distance_field_shader.handle(), backend->texture().handle(), current_scissor(),
                      resolve_blend(gpu::GpuBlendMode::Alpha), &uniforms, sizeof(uniforms), _sampler_linear);
    return true;
}

bool GpuRenderer2DBackend::draw_shape_primitives(std::span<const ShapePrimitive> primitives, Color tint) {
    if (!_sdf_shader.handle() || !_sdf_vertex_shader.handle()) {
        return false;
    }
    if (primitives.empty() || tint.a == 0) {
        return true;
    }
    ensure_frame();
    const auto shade = [&](Color c) {
        return std::array<u8, 4>{static_cast<u8>((c.r * tint.r + 127) / 255), static_cast<u8>((c.g * tint.g + 127) / 255),
                                 static_cast<u8>((c.b * tint.b + 127) / 255), static_cast<u8>((c.a * tint.a + 127) / 255)};
    };
    const f32 pixels = coordinates_to_pixels();
    _sdf_scratch.clear();
    for (const ShapePrimitive& p : primitives) {
        if (p.fill.a == 0 && (p.stroke.a == 0 || p.stroke_width <= 0.0f)) {
            continue;
        }
        Affine2 m = _transformed ? _transform * p.transform : p.transform;
        m.tx += _view_offset.x;
        m.ty += _view_offset.y;
        // The quad reaches a pixel and a half past the outline, in the
        // primitive's own units, so the soft edge fits whatever the scale.
        const f32 sx = std::sqrt(m.a * m.a + m.b * m.b), sy = std::sqrt(m.c * m.c + m.d * m.d);
        const f32 margin = 1.5f / std::max(pixels * std::min(sx, sy), 1e-6f);
        const bool stroked = p.stroke.a > 0 && p.stroke_width > 0.0f;
        const f32 radius = std::clamp(p.radius, 0.0f, std::min(p.half_size.x, p.half_size.y));
        const f32 kind = p.kind == PathPrimitive::Kind::Ellipse ? 2.0f
                       : radius <= 0.0f && !p.round_join      ? 1.0f
                                                               : 0.0f;
        const std::array<u8, 4> fill = shade(p.fill), stroke = shade(stroked ? p.stroke : colors::transparent);
        _sdf_scratch.push_back(gpu::GpuSdfInstance{
            .a = m.a, .b = m.b, .c = m.c, .d = m.d, .tx = m.tx, .ty = m.ty,
            .half_w = p.half_size.x, .half_h = p.half_size.y,
            .radius = radius, .half_stroke = stroked ? p.stroke_width * 0.5f : 0.0f, .margin = margin, .kind = kind,
            .fill_r = fill[0], .fill_g = fill[1], .fill_b = fill[2], .fill_a = fill[3],
            .stroke_r = stroke[0], .stroke_g = stroke[1], .stroke_b = stroke[2], .stroke_a = stroke[3]});
    }
    _batch.push_sdf(_sdf_scratch, _sdf_shader.handle(), current_scissor(), resolve_blend(gpu::GpuBlendMode::Alpha));
    return true;
}

void GpuRenderer2DBackend::fill_rounded_rect(Rectf rect, f32 radius, Color color) {
    if (rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0) {
        return;
    }

    std::vector<Vec2f>& core = _scratch_loop[0];
    std::vector<Vec2f>& outer = _scratch_loop[1];
    rounded_rect_loop(inset_rect(rect, 1.0f), std::max(0.0f, radius - 1.0f), core);
    rounded_rect_loop(rect, radius, outer);
    _scratch_verts.clear();
    append_filled_loop(_scratch_verts, core, color);
    append_loop_ring(_scratch_verts, outer, alpha_scaled(color, 0.0f), core, color);
    push_triangles(_scratch_verts, nullptr, gpu::GpuBlendMode::Alpha);
}

void GpuRenderer2DBackend::draw_rounded_rect(Rectf rect, f32 radius, Color color, f32 width) {
    if (rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0 || width <= 0.0f) {
        return;
    }

    const f32 fringe = 1.0f;
    std::vector<Vec2f>& outer = _scratch_loop[0];
    std::vector<Vec2f>& stroke_outer = _scratch_loop[1];
    std::vector<Vec2f>& stroke_inner = _scratch_loop[2];
    std::vector<Vec2f>& inner = _scratch_loop[3];
    const f32 inner_inset = fringe + width;
    rounded_rect_loop(rect, radius, outer);
    rounded_rect_loop(inset_rect(rect, fringe), std::max(0.0f, radius - fringe), stroke_outer);
    rounded_rect_loop(inset_rect(rect, inner_inset), std::max(0.0f, radius - inner_inset), stroke_inner);
    rounded_rect_loop(inset_rect(rect, inner_inset + fringe), std::max(0.0f, radius - inner_inset - fringe), inner);
    _scratch_verts.clear();
    append_loop_ring(_scratch_verts, outer, alpha_scaled(color, 0.0f), stroke_outer, color);
    append_loop_ring(_scratch_verts, stroke_outer, color, stroke_inner, color);
    append_loop_ring(_scratch_verts, stroke_inner, color, inner, alpha_scaled(color, 0.0f));
    push_triangles(_scratch_verts, nullptr, gpu::GpuBlendMode::Alpha);
}

void GpuRenderer2DBackend::fill_gradient_rect(Rectf rect, const Gradient& gradient) {
    if (rect.w <= 0.0f || rect.h <= 0.0f) {
        return;
    }

    const bool vertical = gradient.direction == GradientDirection::Vertical;
    const Color top_left = gradient.start;
    const Color top_right = vertical ? gradient.start : gradient.end;
    const Color bottom_right = gradient.end;
    const Color bottom_left = vertical ? gradient.end : gradient.start;
    const f32 x0 = rect.x;
    const f32 y0 = rect.y;
    const f32 x1 = rect.x + rect.w;
    const f32 y1 = rect.y + rect.h;
    _scratch_verts.clear();
    _scratch_verts.push_back(gv({x0, y0}, top_left));
    _scratch_verts.push_back(gv({x1, y0}, top_right));
    _scratch_verts.push_back(gv({x1, y1}, bottom_right));
    _scratch_verts.push_back(gv({x0, y0}, top_left));
    _scratch_verts.push_back(gv({x1, y1}, bottom_right));
    _scratch_verts.push_back(gv({x0, y1}, bottom_left));
    push_triangles(_scratch_verts, nullptr, gpu::GpuBlendMode::Alpha);
}

Texture GpuRenderer2DBackend::create_texture_from_rgba(const u8* pixels, Vec2i size) {
    if (!pixels || size.x <= 0 || size.y <= 0) {
        return {};
    }
    // Colour: sRGB in a linear pipeline, decoded to linear light as sampled.
    gpu::GpuTexture tex = _device.create_texture(pixels, static_cast<u32>(size.x), static_cast<u32>(size.y),
                                                 _color_texture_format, 4);
    return Texture{std::make_shared<gpu::GpuTextureBackend>(std::move(tex))};
}

namespace {

// A shader known across runs (pipeline records): FNV-1a of its SPIR-V, never 0
// (the default shader's).
u64 spirv_id(ShaderBlob spirv) {
    u64 id = 1469598103934665603ull;
    for (u32 i = 0; i < spirv.size; ++i) {
        id = (id ^ spirv.code[i]) * 1099511628211ull;
    }
    return id | 1;
}

SDL_GPUTextureFormat sdl_format(TextureFormat format) {
    switch (format) {
    case TextureFormat::Rgba8:
        return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    case TextureFormat::R16Uint:
        return SDL_GPU_TEXTUREFORMAT_R16_UINT;
    case TextureFormat::Rg16Uint:
        return SDL_GPU_TEXTUREFORMAT_R16G16_UINT;
    case TextureFormat::R32Float:
        return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    case TextureFormat::Rg16Float:
        return SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
    case TextureFormat::Rgba16Float:
        return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    case TextureFormat::Depth32Float:
        return SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    case TextureFormat::Depth24Unorm:
        return SDL_GPU_TEXTUREFORMAT_D24_UNORM;
    default:
        return SDL_GPU_TEXTUREFORMAT_INVALID;
    }
    return SDL_GPU_TEXTUREFORMAT_INVALID;
}

} // namespace

Texture GpuRenderer2DBackend::create_texture(Vec2i size, TextureFormat format, const void* pixels) {
    if (size.x <= 0 || size.y <= 0 || (format != TextureFormat::Rgba8 && !_data_textures) ||
        (texture_format_compressed(format) ||
         (format == TextureFormat::Depth32Float ||
          format == TextureFormat::Depth24Unorm))) { // compressed ones come whole: create_texture_compressed
        return {};
    }
    gpu::GpuTexture tex = _device.create_texture(pixels, static_cast<u32>(size.x), static_cast<u32>(size.y),
                                                 sdl_format(format), texture_format_bytes(format));
    return Texture{std::make_shared<gpu::GpuTextureBackend>(std::move(tex), false, ScaleMode::Nearest, format)};
}

#if defined(KIN_EXPERIMENTAL_VULKAN_ACCESS) && defined(KIN_EXPERIMENTAL_3D)
static u8 bc3_block_alpha_bound(const CompressedImage::Level& level) {
    // The last three mips fit in one block each. Interpolated alpha is bounded
    // by the endpoints except for selector 7 in the six-alpha palette (always 1).
    const auto& b = level.bytes;
    if (b[0] <= b[1]) {
        u64 indices = 0;
        for (int i = 0; i < 6; ++i)
            indices |= u64(b[2 + i]) << (8 * i);
        for (int y = 0; y < level.size.y; ++y)
            for (int x = 0; x < level.size.x; ++x)
                if (((indices >> (3 * (4 * y + x))) & 7) == 7)
                    return 255;
    }
    return std::max(b[0], b[1]);
}
#endif

Texture GpuRenderer2DBackend::create_texture_compressed(const CompressedImage& image) {
    // An sRGB file's colour is kept as create_texture_from_rgba keeps colour: decoded as sampled in a linear
    // pipeline, stored encoded in a gamma one (whose 3D shaders decode it, and whose 2D draws show it as it is).
    const bool decode = _color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    gpu::GpuTexture tex = _device.create_texture_compressed(image, decode);
    if (!tex) {
        return {}; // the device cannot sample the format (Renderer2D says so)
    }
    // Its levels are the file's: set_scale_mode(Mipmapped) only picks the sampler that reads them.
    auto backend = std::make_shared<gpu::GpuTextureBackend>(std::move(tex), false, ScaleMode::Nearest, image.format,
                                                           image.levels.size() > 1);
#if defined(KIN_EXPERIMENTAL_VULKAN_ACCESS) && defined(KIN_EXPERIMENTAL_3D)
    if ((image.format == TextureFormat::Bc3RgbaUnorm || image.format == TextureFormat::Bc3RgbaSrgb) &&
        image.size.x == image.size.y && std::has_single_bit(u32(image.size.x)) && image.levels.size() >= 2 &&
        image.levels.back().size.x == 1) {
        const auto n = image.levels.size();
        backend->native_tail_alpha = std::max(bc3_block_alpha_bound(image.levels[n - 2]),
                                              bc3_block_alpha_bound(image.levels[n - 1]));
        if (n >= 3)
            backend->native_4x4_alpha = bc3_block_alpha_bound(image.levels[n - 3]);
    }
#endif
    return Texture{std::move(backend)};
}

bool GpuRenderer2DBackend::update_texture(const Texture& texture, Vec2i at, Vec2i size, const u8* pixels) {
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || !backend->texture() || backend->array_layers() ||
        backend->format() == TextureFormat::Depth32Float || backend->format() == TextureFormat::Depth24Unorm ||
        texture_format_compressed(backend->format())) {
        return false;
    }
    if (_frame && backend->material_read_frame() == _frame_serial) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    _device.update_texture(backend->texture().handle(), static_cast<u32>(at.x), static_cast<u32>(at.y),
                           static_cast<u32>(size.x), static_cast<u32>(size.y), pixels,
                           texture_format_bytes(backend->format()), may_cycle(*backend, at, size));
    backend->bump_version();
    if (backend->mipmapped()) {
        _device.generate_mipmaps(backend->texture().handle());
    }
    return true;
}

bool GpuRenderer2DBackend::write_texture(const Texture& texture, Vec2i at, Vec2i size, std::size_t /*bytes*/,
                                         const std::function<void(std::span<u8>)>& fill) {
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || !backend->texture() || backend->array_layers() ||
        backend->format() == TextureFormat::Depth32Float || backend->format() == TextureFormat::Depth24Unorm ||
        texture_format_compressed(backend->format())) {
        return false;
    }
    if (_frame && backend->material_read_frame() == _frame_serial) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    _device.write_texture(backend->texture().handle(), static_cast<u32>(at.x), static_cast<u32>(at.y),
                          static_cast<u32>(size.x), static_cast<u32>(size.y), texture_format_bytes(backend->format()),
                          may_cycle(*backend, at, size), fill);
    backend->bump_version();
    if (backend->mipmapped()) {
        _device.generate_mipmaps(backend->texture().handle());
    }
    return true;
}

bool GpuRenderer2DBackend::may_cycle(const gpu::GpuTextureBackend& texture, Vec2i at, Vec2i size) const {
    // Replacing the whole texture lets its storage be cycled, so the upload does
    // not wait for earlier frames still reading it. Not when this frame already
    // draws it: its queued draws bind the texture only when flushed, and must see
    // the update as they would without cycling.
    return at == Vec2i{0, 0} && size == texture.size() && texture.used_in_frame() != _frame_serial;
}

void GpuRenderer2DBackend::draw_texture(const Texture& texture, Rectf dest) {
    draw_texture(texture, {0.0f, 0.0f, static_cast<f32>(texture.size().x), static_cast<f32>(texture.size().y)},
                 dest, Color{255, 255, 255, 255});
}

void GpuRenderer2DBackend::draw_texture(const Texture& texture, Rectf source, Rectf dest) {
    draw_texture(texture, source, dest, Color{255, 255, 255, 255});
}

void GpuRenderer2DBackend::draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint) {
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || dest.w <= 0.0f || dest.h <= 0.0f) {
        return;
    }
    const Vec2i size = backend->size();
    if (size.x <= 0 || size.y <= 0) {
        return;
    }
    const Rectf uv{source.x / static_cast<f32>(size.x), source.y / static_cast<f32>(size.y),
                   source.w / static_cast<f32>(size.x), source.h / static_cast<f32>(size.y)};
    // Render targets store premultiplied alpha — composite them with the
    // premultiplied blend (matches the SDL backend).
    const gpu::GpuBlendMode blend = backend->premultiplied() ? gpu::GpuBlendMode::Premultiplied
                                                             : gpu::GpuBlendMode::Alpha;
    SDL_GPUSampler* sampler =
        sampler_for(*backend);
    retain(texture);
    push_quad(dest, uv, tint, backend->texture().handle(), blend, sampler);
}

void GpuRenderer2DBackend::draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint,
                                        f32 rotation, Vec2f pivot) {
    if (rotation == 0.0f) {
        draw_texture(texture, source, dest, tint);
        return;
    }
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || dest.w <= 0.0f || dest.h <= 0.0f) {
        return;
    }
    const Vec2i size = backend->size();
    if (size.x <= 0 || size.y <= 0) {
        return;
    }
    const f32 u0 = source.x / static_cast<f32>(size.x);
    const f32 v0 = source.y / static_cast<f32>(size.y);
    const f32 u1 = (source.x + source.w) / static_cast<f32>(size.x);
    const f32 v1 = (source.y + source.h) / static_cast<f32>(size.y);
    // Rotate the four dest corners around the pivot. Matches SdlRenderer2DBackend::
    // append_quad: rotation in degrees (clockwise, y-down), pivot normalized in dest.
    constexpr f32 pi = 3.14159265358979323846f;
    const f32 radians = rotation * pi / 180.0f;
    const f32 c = std::cos(radians);
    const f32 s = std::sin(radians);
    const Vec2f center{dest.x + dest.w * pivot.x, dest.y + dest.h * pivot.y};
    const auto rot = [&](f32 x, f32 y) -> Vec2f {
        const f32 dx = x - center.x;
        const f32 dy = y - center.y;
        return {center.x + dx * c - dy * s, center.y + dx * s + dy * c};
    };
    const Vec2f p0 = rot(dest.x, dest.y);
    const Vec2f p1 = rot(dest.x + dest.w, dest.y);
    const Vec2f p2 = rot(dest.x + dest.w, dest.y + dest.h);
    const Vec2f p3 = rot(dest.x, dest.y + dest.h);
    const u8 r = tint.r, g = tint.g, b = tint.b, a = tint.a;
    std::array<gpu::GpuVertex, 4> corners{{
        {p0.x, p0.y, u0, v0, r, g, b, a},
        {p1.x, p1.y, u1, v0, r, g, b, a},
        {p2.x, p2.y, u1, v1, r, g, b, a},
        {p3.x, p3.y, u0, v1, r, g, b, a},
    }};
    place(corners);
    ensure_frame();
    const gpu::GpuBlendMode blend = backend->premultiplied() ? gpu::GpuBlendMode::Premultiplied
                                                             : gpu::GpuBlendMode::Alpha;
    SDL_GPUSampler* sampler =
        sampler_for(*backend);
    retain(texture);
    _batch.push_quads(corners, nullptr, backend->texture().handle(), current_scissor(), resolve_blend(blend), nullptr,
                      0, sampler);
}

void GpuRenderer2DBackend::draw_sprites(const Texture& texture, std::span<const SpriteInstance> sprites) {
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend || !_instance_shader.handle()) {
        IRenderer2DBackend::draw_sprites(texture, sprites);
        return;
    }
    const Vec2i size = backend->size();
    if (size.x <= 0 || size.y <= 0) {
        return;
    }
    // Under a transform that turns and scales evenly a sprite is still a sprite:
    // its pivot moves, its size scales and its angle adds up. Anything else
    // (mirrored, sheared, squashed when turned) is drawn quad by quad.
    if (_transformed && !_transform.is_similarity()) {
        IRenderer2DBackend::draw_sprites(texture, sprites);
        return;
    }
    const bool transformed = _transformed;
    const Affine2 transform = _transform;
    const f32 scale = transformed ? transform.uniform_scale() : 1.0f;
    const f32 angle = transformed ? transform.rotation_degrees() : 0.0f;
    // The same corners, texture coordinates and colours draw_texture() computes per
    // quad; the vertex shader expands each instance.
    const f32 tex_w = static_cast<f32>(size.x);
    const f32 tex_h = static_cast<f32>(size.y);
    constexpr f32 pi = 3.14159265358979323846f;
    // Each instance depends only on its sprite, so large batches are filled in
    // parallel chunks; a zero-sized sprite leaves a zero-width instance, removed
    // afterwards in order.
    const Vec2f offset = _view_offset;
    const auto fill = [&](std::size_t begin, std::size_t end) {
        bool dropped = false;
        // Sprites in a batch often share an angle (all of them, under a camera).
        f32 last_rotation = 0.0f, last_cos = 1.0f, last_sin = 0.0f;
        for (std::size_t i = begin; i < end; ++i) {
            const SpriteInstance& sprite = sprites[i];
            gpu::GpuSpriteInstance& out = _instance_scratch[i];
            Rectf dest = sprite.dest;
            if (dest.w <= 0.0f || dest.h <= 0.0f) {
                out = {};
                out.w = 0.0f;
                dropped = true;
                continue;
            }
            f32 rotation = sprite.rotation;
            if (transformed) {
                const Vec2f p = transform.apply({dest.x + dest.w * sprite.pivot.x, dest.y + dest.h * sprite.pivot.y});
                dest = {p.x - dest.w * scale * sprite.pivot.x, p.y - dest.h * scale * sprite.pivot.y, dest.w * scale,
                        dest.h * scale};
                rotation += angle;
            }
            const Rectf source = mirrored(
                sprite.source.w > 0.0f && sprite.source.h > 0.0f ? sprite.source : Rectf{0.0f, 0.0f, tex_w, tex_h},
                sprite.flip);
            out.x = dest.x + offset.x;
            out.y = dest.y + offset.y;
            out.w = dest.w;
            out.h = dest.h;
            out.r = sprite.tint.r;
            out.g = sprite.tint.g;
            out.b = sprite.tint.b;
            out.a = sprite.tint.a;
            out.u0 = source.x / tex_w;
            out.v0 = source.y / tex_h;
            if (rotation == 0.0f) {
                out.u1 = out.u0 + source.w / tex_w;
                out.v1 = out.v0 + source.h / tex_h;
                out.pivot_x = 0.0f;
                out.pivot_y = 0.0f;
                out.cos = 1.0f;
                out.sin = 0.0f;
            } else {
                out.u1 = (source.x + source.w) / tex_w;
                out.v1 = (source.y + source.h) / tex_h;
                if (rotation != last_rotation) {
                    const f32 radians = rotation * pi / 180.0f;
                    last_rotation = rotation;
                    last_cos = std::cos(radians);
                    last_sin = std::sin(radians);
                }
                out.cos = last_cos;
                out.sin = last_sin;
                out.pivot_x = dest.x + dest.w * sprite.pivot.x + offset.x;
                out.pivot_y = dest.y + dest.h * sprite.pivot.y + offset.y;
            }
        }
        return dropped;
    };
    _instance_scratch.resize(sprites.size());
    bool dropped = false;
    constexpr std::size_t parallel_min = 16384, chunk = 8192;
    if (_jobs && sprites.size() >= parallel_min) {
        const i32 chunks = static_cast<i32>((sprites.size() + chunk - 1) / chunk);
        std::vector<char> chunk_dropped(static_cast<std::size_t>(chunks), 0);
        _jobs->parallel_for(chunks, [&](i32 c) {
            const std::size_t begin = static_cast<std::size_t>(c) * chunk;
            chunk_dropped[static_cast<std::size_t>(c)] = fill(begin, std::min(sprites.size(), begin + chunk)) ? 1 : 0;
        });
        dropped = std::find(chunk_dropped.begin(), chunk_dropped.end(), 1) != chunk_dropped.end();
    } else {
        dropped = fill(0, sprites.size());
    }
    if (dropped) {
        std::erase_if(_instance_scratch, [](const gpu::GpuSpriteInstance& instance) { return instance.w <= 0.0f; });
    }
    if (_instance_scratch.empty()) {
        return;
    }
    ensure_frame();
    const gpu::GpuBlendMode blend = backend->premultiplied() ? gpu::GpuBlendMode::Premultiplied
                                                             : gpu::GpuBlendMode::Alpha;
    SDL_GPUSampler* sampler =
        sampler_for(*backend);
    retain(texture);
    _batch.push_instances(_instance_scratch, backend->texture().handle(), current_scissor(), resolve_blend(blend),
                          sampler);
}

bool GpuRenderer2DBackend::save_png(const char* path) {
#if KIN_ENABLE_IMAGE_IO
    // Scene screenshots should match presentation, including post-processing.
    // Bound render targets are captured directly at their own size.
    // Note: called after present() resets the frame, so `_scene` already holds the last
    // rendered frame — spin up a transient frame to run the chain over it.
    const bool scene_target = _rt_stack.empty();
    const gpu::GpuTexture* src = &current_target();
    Vec2i src_size = current_size();

    if (_frame) {
        flush_to_frame();
        if (scene_target) {
            src = run_output_pass(run_post_chain());
            src_size = {static_cast<i32>(src->width()), static_cast<i32>(src->height())};
        }
        _frame->submit();
        end_frame();
    } else if (scene_target && _scene &&
               (!_post_passes.empty() || (_overdraw_view && _overdraw_count_shader) ||
                _color_space == ColorSpace::Linear || _color_output.lut || _color_output.lut_to || _color_output.dither)) {
        _frame.emplace(_device.begin_frame());
        src = run_output_pass(run_post_chain());
        src_size = {static_cast<i32>(src->width()), static_cast<i32>(src->height())};
        _frame->submit();
        end_frame();
    }
    gpu::GpuTexture encoded;
    src = readable(src, encoded);
    std::vector<u8> rgba;
    if (!_device.read_texture_rgba(*src, rgba)) {
        return false;
    }
    SDL_Surface* surface = SDL_CreateSurfaceFrom(src_size.x, src_size.y, SDL_PIXELFORMAT_RGBA32,
                                                 rgba.data(), src_size.x * 4);
    if (!surface) {
        return false;
    }
    const bool ok = IMG_SavePNG(surface, path);
    SDL_DestroySurface(surface);
    return ok;
#else
    return false;
#endif
}

bool GpuRenderer2DBackend::read_rgba(Rectf logical_region, std::vector<u8>& out, Vec2i& out_size) {
    out.clear();
    out_size = {};
    if (logical_region.w <= 0.0f || logical_region.h <= 0.0f) {
        return false;
    }
    // Render everything so far, then download the current target.
    ensure_frame();
    const gpu::GpuTexture& target = current_target();
    const Vec2i target_size = current_size();
    flush_to_frame();
    gpu::GpuTexture encoded;
    const gpu::GpuTexture* read = readable(&target, encoded);
    _frame->submit();
    end_frame();

    std::vector<u8> full;
    if (!_device.read_texture_rgba(*read, full)) {
        return false;
    }
    const int sw = target_size.x;
    const SDL_Rect r = native_rect(logical_region, target_size);
    if (r.w <= 0 || r.h <= 0) {
        return false;
    }
    out_size = {r.w, r.h};
    out.resize(static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h) * 4u);
    const std::size_t src_pitch = static_cast<std::size_t>(sw) * 4u;
    const std::size_t dst_pitch = static_cast<std::size_t>(r.w) * 4u;
    for (int y = 0; y < r.h; ++y) {
        std::memcpy(out.data() + dst_pitch * static_cast<std::size_t>(y),
                    full.data() + src_pitch * static_cast<std::size_t>(r.y + y) +
                        static_cast<std::size_t>(r.x) * 4u,
                    dst_pitch);
    }
    return true;
}

SDL_Rect GpuRenderer2DBackend::native_rect(Rectf logical_region, Vec2i target_size) const {
    // Under logical presentation the scene texture is native-res; scale the
    // logical-space region up to native pixels before reading.
    const f32 sc = coordinates_to_pixels();
    const Rectf native_region{logical_region.x * sc, logical_region.y * sc, logical_region.w * sc,
                              logical_region.h * sc};
    return intersect(to_sdl_rect(native_region), SDL_Rect{0, 0, target_size.x, target_size.y});
}

u64 GpuRenderer2DBackend::request_read_rgba(Rectf logical_region) {
    if (logical_region.w <= 0.0f || logical_region.h <= 0.0f) {
        return 0;
    }
    // As read_rgba: render everything so far, then copy the region, here on a command buffer of its own that nothing
    // waits for.
    ensure_frame();
    const gpu::GpuTexture& target = current_target();
    const SDL_Rect r = native_rect(logical_region, current_size());
    if (r.w <= 0 || r.h <= 0) {
        return 0;
    }
    flush_to_frame();
    gpu::GpuTexture encoded;
    const gpu::GpuTexture* read = readable(&target, encoded);
    _frame->submit();
    end_frame();
    PendingRgbaRead pending{.ticket = _next_read_ticket, .size = {r.w, r.h}};
    if (!_device.begin_read_texture_region(*read, static_cast<u32>(r.x), static_cast<u32>(r.y), static_cast<u32>(r.w),
                                           static_cast<u32>(r.h), 4, pending.read)) {
        return 0;
    }
    _pending_reads.push_back(pending);
    return _next_read_ticket++;
}

bool GpuRenderer2DBackend::take_read_rgba(u64 ticket, std::vector<u8>& out, Vec2i& out_size, bool wait) {
    out.clear();
    out_size = {};
    const auto it = std::find_if(_pending_reads.begin(), _pending_reads.end(),
                                 [ticket](const PendingRgbaRead& r) { return r.ticket == ticket; });
    if (it == _pending_reads.end()) {
        return true; // spent, or never asked for: nothing will come
    }
    if (!_device.finish_read(it->read, out, wait)) {
        return false;
    }
    if (!out.empty()) {
        out_size = it->size;
    }
    _pending_reads.erase(it);
    return true;
}

bool GpuRenderer2DBackend::blit_region_to_target(Rectf region, const RenderTarget& dst) {
    if (region.w <= 0.0f || region.h <= 0.0f) {
        return false;
    }
    const auto* backend = as_gpu(dst.texture().backend().get());
    if (!backend || !backend->texture()) {
        return false;
    }
    ensure_frame();
    flush_to_frame(); // finalize the active target's content-so-far (ends the render pass)

    // Map the logical region to native target pixels (scene is native-res under logical
    // presentation; render targets are 1:1).
    const f32 sc = coordinates_to_pixels();
    const gpu::GpuTexture& src = current_target();

    SDL_GPUBlitInfo blit{};
    blit.source.texture = src.handle();
    blit.source.x = static_cast<u32>(std::max(0.0f, region.x * sc));
    blit.source.y = static_cast<u32>(std::max(0.0f, region.y * sc));
    blit.source.w = static_cast<u32>(std::max(1.0f, region.w * sc));
    blit.source.h = static_cast<u32>(std::max(1.0f, region.h * sc));
    blit.destination.texture = backend->texture().handle();
    blit.destination.w = backend->texture().width();
    blit.destination.h = backend->texture().height();
    blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
    blit.filter = SDL_GPU_FILTER_LINEAR;
    SDL_BlitGPUTexture(_frame->command_buffer(), &blit); // GPU->GPU copy, no CPU round-trip

    _batch.begin(current_target(), _clear_color, /*do_clear=*/false); // resume drawing
    return true;
}

Vec2i GpuRenderer2DBackend::region_pixel_size(Rectf region) const {
    // The scene is native-res under logical presentation; render targets are 1:1.
    const f32 sc = coordinates_to_pixels();
    return {static_cast<i32>(region.w * sc + 0.5f), static_cast<i32>(region.h * sc + 0.5f)};
}

void GpuRenderer2DBackend::set_logical_size(Vec2i size) {
    if (_frame) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    _logical_size = size; // scene renders at this size; present letterboxes to the window
    _integer_scale = false;
    _content_scale = 0.0f;
    ensure_scene();
}

bool GpuRenderer2DBackend::set_content_scale(f32 scale) {
    if (_frame) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    _content_scale = scale > 0.0f ? scale : 0.0f;
    _logical_size = {};
    _integer_scale = false;
    ensure_scene();
    return true;
}

void GpuRenderer2DBackend::set_integer_logical_size(Vec2i size) {
    if (_frame) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    _logical_size = size;
    _integer_scale = true;
    _content_scale = 0.0f;
    ensure_scene();
}

void GpuRenderer2DBackend::push_native_coordinates() {
    if (_frame) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }

    _native_stack.push_back(NativeState{
        .logical_size = _logical_size,
        .integer_scale = _integer_scale,
        .content_scale = _content_scale,
        .view_scale = _view_scale,
        .clip_stack = _clip_stack,
        .view_offset = _view_offset,
        .view_offset_stack = _view_offset_stack,
        .transform = _transform,
    });

    _clip_stack.clear();
    _view_offset = {0.0f, 0.0f};
    _view_offset_stack.clear();
    set_transform({});
}

void GpuRenderer2DBackend::pop_native_coordinates() {
    if (_frame) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }

    if (_native_stack.empty()) {
        _logical_size = {};
        _integer_scale = false;
        _content_scale = 0.0f;
        _view_scale = 1.0f;
        _clip_stack.clear();
        _view_offset = {0.0f, 0.0f};
        _view_offset_stack.clear();
    } else {
        NativeState state = std::move(_native_stack.back());
        _native_stack.pop_back();
        _logical_size = state.logical_size;
        _integer_scale = state.integer_scale;
        _content_scale = state.content_scale;
        _view_scale = state.view_scale;
        _clip_stack = std::move(state.clip_stack);
        _view_offset = state.view_offset;
        _view_offset_stack = std::move(state.view_offset_stack);
        set_transform(state.transform);
    }
    ensure_scene();
}

Vec2i GpuRenderer2DBackend::output_size() const {
    // Layout space is logical when presentation is active; native-coordinate scopes
    // and render targets expose the current texture's pixel size.
    if (scene_uses_logical_coordinates()) {
        if (_content_scale > 0.0f) {
            const Vec2f size = coordinate_size();
            return {static_cast<i32>(size.x), static_cast<i32>(size.y)}; // whole units that fit
        }
        return _logical_size;
    }
    return _scene_size;
}

Vec2f GpuRenderer2DBackend::window_to_logical(Vec2f window_px) const {
    const Vec2i win = _window ? _window->size() : _scene_size;
    const Vec2i pixels = _window ? _window->pixel_size() : _scene_size;
    if (win.x <= 0 || win.y <= 0 || pixels.x <= 0 || pixels.y <= 0) return window_px;
    const Vec2f physical{window_px.x * pixels.x / win.x, window_px.y * pixels.y / win.y};
    if (!scene_uses_logical_coordinates()) {
        return physical;
    }
    const Rectf d = letterbox_rect(_scene_size, pixels, _integer_scale);
    if (d.w <= 0.0f || d.h <= 0.0f) {
        return window_px;
    }
    const Vec2f coords = coordinate_size();
    // The raster projection fits each coordinate axis to the rounded scene extent.
    // A shared scale drifts on one axis at fractional DPI (e.g. 721 x 451).
    // Content scaling has fractional coordinates and no explicit _logical_size.
    return {(physical.x - d.x) * coords.x / d.w, (physical.y - d.y) * coords.y / d.h};
}

Vec2f GpuRenderer2DBackend::logical_to_window(Vec2f logical) const {
    const Vec2i win = _window ? _window->size() : _scene_size;
    const Vec2i pixels = _window ? _window->pixel_size() : _scene_size;
    if (win.x <= 0 || win.y <= 0 || pixels.x <= 0 || pixels.y <= 0) return logical;
    if (!scene_uses_logical_coordinates()) {
        return {logical.x * win.x / pixels.x, logical.y * win.y / pixels.y};
    }
    const Rectf d = letterbox_rect(_scene_size, pixels, _integer_scale);
    const Vec2f coords = coordinate_size();
    if (coords.x <= 0.0f || coords.y <= 0.0f) return logical;
    return {(d.x + logical.x * d.w / coords.x) * win.x / pixels.x,
            (d.y + logical.y * d.h / coords.y) * win.y / pixels.y};
}

RenderTarget GpuRenderer2DBackend::create_render_target(Vec2i size, ScaleMode mode) {
    if (size.x <= 0 || size.y <= 0) {
        throw std::runtime_error("create_render_target requires a positive size");
    }
    gpu::GpuTexture tex = _device.create_render_texture(static_cast<u32>(size.x), static_cast<u32>(size.y), _target_format);
    return RenderTarget{Texture{std::make_shared<gpu::GpuTextureBackend>(std::move(tex), true, mode)}};
}

void GpuRenderer2DBackend::push_render_target(const RenderTarget& target) {
    const auto* backend = as_gpu(target.texture().backend().get());
    if (!backend || !backend->texture()) {
        return;
    }
    retain(target.texture());
    if (_frame) {
        flush_to_frame();
    }
    _saved_clip_stacks.push_back(_clip_stack);
    _clip_stack.clear();
    _saved_view_offsets.push_back(_view_offset);
    _view_offset = {0.0f, 0.0f}; // RT-internal draws use the target's native origin
    _saved_transforms.push_back(_transform);
    set_transform({});
    _rt_stack.push_back(
        TargetEntry{.texture = &backend->texture(),
                    .backend = std::static_pointer_cast<const gpu::GpuTextureBackend>(target.texture().backend())});
    if (_frame) {
        _batch.begin(current_target(), _clear_color, /*do_clear=*/false);
    }
    sync_stencil();
}

bool GpuRenderer2DBackend::push_layer_target(const RenderTarget& target) {
    const auto* backend = as_gpu(target.texture().backend().get());
    if (!backend || !backend->texture()) {
        return false;
    }
    retain(target.texture());
    const Vec2f coords = coordinate_size(); // the layer keeps these, at its own resolution
    ensure_frame();
    flush_to_frame();
    // Clips, the viewport offset and the transform stay as they are: draws in
    // the layer land where they would have outside it.
    _saved_clip_stacks.push_back(_clip_stack);
    _saved_view_offsets.push_back(_view_offset);
    _saved_transforms.push_back(_transform);
    _rt_stack.push_back(
        TargetEntry{.texture = &backend->texture(),
                    .backend = std::static_pointer_cast<const gpu::GpuTextureBackend>(target.texture().backend()),
                    .coords = coords});
    _batch.begin(current_target(), SDL_FColor{0.0f, 0.0f, 0.0f, 0.0f}, /*do_clear=*/true);
    _batch.begin_bounds();
    sync_stencil();
    return true;
}

bool GpuRenderer2DBackend::draw_masked(const Texture& content, const Texture& mask, Rectf source, Rectf dest,
                                       Color tint, const MaskOptions& options) {
    const auto* c = as_gpu(content.backend().get());
    const auto* m = as_gpu(mask.backend().get());
    if (!_mask_shader.handle() || !c || !m || !c->texture() || !m->texture()) {
        return false;
    }
    if (dest.w <= 0.0f || dest.h <= 0.0f) {
        return true;
    }
    ensure_frame();
    retain(content);
    retain(mask);
    struct Uniforms {
        f32 params[4];
    } uniforms{{options.source == MaskSource::Luminance ? 1.0f : 0.0f, options.mode == MaskMode::Stencil ? 1.0f : 0.0f,
                options.threshold, options.invert ? 1.0f : 0.0f}};
    // The two layers are the same size: one set of coordinates reads both.
    const Vec2i size = c->size();
    const f32 u0 = source.x / static_cast<f32>(size.x), v0 = source.y / static_cast<f32>(size.y);
    const f32 u1 = (source.x + source.w) / static_cast<f32>(size.x), v1 = (source.y + source.h) / static_cast<f32>(size.y);
    std::array<gpu::GpuVertex, 4> corners{{
        {dest.x, dest.y, u0, v0, tint.r, tint.g, tint.b, tint.a},
        {dest.x + dest.w, dest.y, u1, v0, tint.r, tint.g, tint.b, tint.a},
        {dest.x + dest.w, dest.y + dest.h, u1, v1, tint.r, tint.g, tint.b, tint.a},
        {dest.x, dest.y + dest.h, u0, v1, tint.r, tint.g, tint.b, tint.a},
    }};
    place(corners);
    const std::array<SDL_GPUTextureSamplerBinding, 1> extra{{{.texture = m->texture().handle(), .sampler = _sampler_linear}}};
    _batch.push_quads(corners, _mask_shader.handle(), c->texture().handle(), current_scissor(),
                      resolve_blend(gpu::GpuBlendMode::Premultiplied), &uniforms, sizeof(uniforms), _sampler_linear,
                      extra);
    return true;
}

std::optional<IRenderer2DBackend::LayerBounds> GpuRenderer2DBackend::pop_layer_target() {
    if (_rt_stack.empty() || _rt_stack.back().coords.x <= 0.0f) {
        return std::nullopt;
    }
    const Vec2f coords = _rt_stack.back().coords;
    const Vec2f pixels{static_cast<f32>(current_size().x) / coords.x, static_cast<f32>(current_size().y) / coords.y};
    const std::optional<Rectf> drawn = _batch.end_bounds(); // in absolute draw coordinates
    pop_render_target();
    if (!drawn) {
        return LayerBounds{}; // nothing drawn
    }
    // Within the layer, and back to the coordinates draws are given in.
    const f32 x0 = std::max(0.0f, std::floor(drawn->x)), y0 = std::max(0.0f, std::floor(drawn->y));
    const f32 x1 = std::min(coords.x, std::ceil(drawn->x + drawn->w));
    const f32 y1 = std::min(coords.y, std::ceil(drawn->y + drawn->h));
    if (x1 <= x0 || y1 <= y0) {
        return LayerBounds{};
    }
    return LayerBounds{.dest = {x0 - _view_offset.x, y0 - _view_offset.y, x1 - x0, y1 - y0},
                       .source = {x0 * pixels.x, y0 * pixels.y, (x1 - x0) * pixels.x, (y1 - y0) * pixels.y}};
}

void GpuRenderer2DBackend::pop_render_target() {
    if (_rt_stack.empty()) {
        return;
    }
    if (_frame) {
        flush_to_frame();
    }
    release_stencil(_rt_stack.back().stencil);
    _rt_stack.pop_back();
    if (!_saved_clip_stacks.empty()) {
        _clip_stack = std::move(_saved_clip_stacks.back());
        _saved_clip_stacks.pop_back();
    } else {
        _clip_stack.clear();
    }
    if (!_saved_view_offsets.empty()) {
        _view_offset = _saved_view_offsets.back();
        _saved_view_offsets.pop_back();
    } else {
        _view_offset = {0.0f, 0.0f};
    }
    if (!_saved_transforms.empty()) {
        set_transform(_saved_transforms.back());
        _saved_transforms.pop_back();
    } else {
        set_transform({});
    }
    if (_frame) {
        _batch.begin(current_target(), _clear_color, /*do_clear=*/false);
    }
    sync_stencil();
}

void GpuRenderer2DBackend::set_scale_mode(const Texture& texture, ScaleMode mode) {
    // Per-texture sampling: draws pick their sampler from this (sampler_for).
    const auto* backend = as_gpu(texture.backend().get());
    if (!backend) {
        return;
    }
    backend->set_scale_mode(mode);
    // RGBA8 only: a compressed texture has the levels its file brought, and a
    // block format cannot be drawn into to make more.
    if (mode == ScaleMode::Mipmapped && !backend->mipmapped() && !backend->premultiplied() &&
        backend->format() == TextureFormat::Rgba8 && backend->texture()) {
        // Remade with room for its mips; the old one stays alive until the
        // frame's draws (which may name it) are submitted.
        _retired_textures.push_back(backend->replace_texture(_device.make_mipmapped(backend->texture())));
    }
}

SDL_GPUSampler* GpuRenderer2DBackend::sampler_for(const gpu::GpuTextureBackend& texture) const {
    switch (texture.scale_mode()) {
    case ScaleMode::Nearest: return _sampler_nearest;
    case ScaleMode::Linear: return _sampler_linear;
    case ScaleMode::Mipmapped: return texture.mipmapped() ? _sampler_mipmapped : _sampler_linear;
    }
    return _sampler_linear;
}

void GpuRenderer2DBackend::set_viewport(Rectf rect) {
    // Mirror SDL_SetRenderViewport: the viewport rect is absolute, it clips to that
    // rect, AND subsequent draw coords become viewport-relative (origin at rect.x/y).
    // Clips are kept in coordinate space (logical for the scene under logical
    // presentation, target pixels otherwise); current_scissor() scales them.
    const Vec2i coord = coordinate_extent();
    _clip_stack.clear();
    _clip_stack.push_back(intersect(to_sdl_rect(rect), SDL_Rect{0, 0, coord.x, coord.y}));
    _view_offset = {rect.x, rect.y};
}

void GpuRenderer2DBackend::reset_viewport() {
    _clip_stack.clear();
    _view_offset = {0.0f, 0.0f};
}

void GpuRenderer2DBackend::push_viewport(Rectf rect) {
    // Save + set both the clip (absolute viewport rect, intersected with parent) and
    // the origin offset, mirroring SdlRenderer2DBackend::push_viewport.
    const Vec2i coord = coordinate_extent();
    const SDL_Rect parent = _clip_stack.empty() ? SDL_Rect{0, 0, coord.x, coord.y} : _clip_stack.back();
    _view_offset_stack.push_back(_view_offset);
    _clip_stack.push_back(intersect(to_sdl_rect(rect), parent));
    _view_offset = {rect.x, rect.y};
}

void GpuRenderer2DBackend::pop_viewport() {
    if (!_clip_stack.empty()) {
        _clip_stack.pop_back();
    }
    if (!_view_offset_stack.empty()) {
        _view_offset = _view_offset_stack.back();
        _view_offset_stack.pop_back();
    } else {
        _view_offset = {0.0f, 0.0f};
    }
}

void GpuRenderer2DBackend::push_clip(Rectf rect) {
    // SDL clip rects are viewport-relative, so shift by the active viewport origin to
    // absolute coordinate space, then intersect with the parent clip (current_scissor()
    // scales the result to native texture pixels at draw time).
    const Vec2i coord = coordinate_extent();
    const SDL_Rect parent = _clip_stack.empty() ? SDL_Rect{0, 0, coord.x, coord.y} : _clip_stack.back();
    const Rectf shifted{rect.x + _view_offset.x, rect.y + _view_offset.y, rect.w, rect.h};
    _clip_stack.push_back(intersect(to_sdl_rect(shifted), parent));
}

void GpuRenderer2DBackend::pop_clip() {
    if (!_clip_stack.empty()) {
        _clip_stack.pop_back();
    }
}

ShaderHandle GpuRenderer2DBackend::create_shader(const ShaderDesc& desc) {
    // This backend is Vulkan/SPIR-V only; a SPIR-V blob is required (the SDL gpu
    // driver's DXIL path is a separate backend). Callers degrade on a null handle.
    if (!desc.spirv.valid()) {
        KIN_LOG_ERROR_F("render", "create_shader: GPU backend requires a SPIR-V blob",
                        (LogFields{{.name = "spirv_size", .value = std::to_string(desc.spirv.size)}}));
        return {};
    }
    if (desc.num_samplers > MaxShaderSamplers) {
        KIN_LOG_ERROR_F("render", "create_shader: too many samplers",
                        (LogFields{{.name = "samplers", .value = std::to_string(desc.num_samplers)},
                                   {.name = "max", .value = std::to_string(MaxShaderSamplers)}}));
        return {};
    }
    gpu::GpuShader shader = gpu::GpuShader::from_bytes(
        _device, SDL_GPU_SHADERSTAGE_FRAGMENT, SDL_GPU_SHADERFORMAT_SPIRV,
        std::span<const u8>{desc.spirv.code, desc.spirv.size},
        desc.num_uniform_buffers, desc.num_samplers, desc.num_storage_buffers);
    if (!shader) {
        KIN_LOG_ERROR_F("render", "create_shader: GpuShader::from_bytes failed",
                        (LogFields{{.name = "error", .value = SDL_GetError()}}));
        return {};
    }
    // Its usual pipeline now, while the game loads, rather than at its first
    // draw: on a cold driver cache that is a ~20 ms hitch. Every 2D target is
    // of one format, and shader surfaces blend as alpha unless a blend mode is set.
    _pipelines.get(_vertex_shader.handle(), shader.handle(), gpu::GpuBlendMode::Alpha, _target_format,
                   gpu::GpuVertexLayout::Triangles);
    // And whatever else an earlier run drew it with.
    const u64 id = spirv_id(desc.spirv);
    _fragment_ids[shader.handle()] = id;
    make_hinted_pipelines(id, shader.handle());
    _shaders.push_back(std::move(shader));
    KIN_LOG_INFO_F("render", "shader created",
                   (LogFields{{.name = "handle", .value = std::to_string(_shaders.size())}}));
    return ShaderHandle{static_cast<u64>(_shaders.size())}; // value == index + 1
}

void GpuRenderer2DBackend::draw_shader_surface(Rectf rect, ShaderHandle handle, const ShaderParams& params) {
    draw_shader_surface(rect, handle, params, std::span<const Texture>{});
}

void GpuRenderer2DBackend::draw_shader_surface(Rectf rect, ShaderHandle handle, const ShaderParams& params,
                                               const Texture& source) {
    draw_shader_surface(rect, handle, params, std::span<const Texture>{&source, 1});
}

void GpuRenderer2DBackend::draw_shader_surface(Rectf rect, ShaderHandle handle, const ShaderParams& params,
                                               const Texture& source0, const Texture& source1) {
    const std::array<Texture, 2> sources{source0, source1};
    draw_shader_surface(rect, handle, params, std::span<const Texture>{sources});
}

void GpuRenderer2DBackend::draw_shader_surface(Rectf rect, ShaderHandle handle, const ShaderParams& params,
                                               std::span<const Texture> sources) {
    draw_shader_surface(rect, handle, params, sources, std::span<const DataBuffer>{});
}

void GpuRenderer2DBackend::draw_shader_surface(Rectf rect, ShaderHandle handle, const ShaderParams& params,
                                               std::span<const Texture> sources,
                                               std::span<const DataBuffer> buffers) {
    if (handle.value == 0 || handle.value > _shaders.size() || rect.w <= 0.0f || rect.h <= 0.0f) {
        return;
    }
    const gpu::GpuShader& shader = _shaders[static_cast<std::size_t>(handle.value) - 1];
    if (!shader) {
        return;
    }
    const std::optional<std::span<SDL_GPUBuffer* const>> storage = bind_buffers(shader, buffers);
    if (!storage) {
        return;
    }
    ensure_frame();
    const SourceBindings bindings = bind_sources(shader, sources);
    // Quad over `rect` (uv 0..1, white vertex color) tagged with the material fragment
    // shader + the ShaderParams uniform (fragment slot 0).
    const f32 x0 = rect.x, y0 = rect.y, x1 = rect.x + rect.w, y1 = rect.y + rect.h;
    std::array<gpu::GpuVertex, 6> verts{{
        {x0, y0, 0.0f, 0.0f, 255, 255, 255, 255},
        {x1, y0, 1.0f, 0.0f, 255, 255, 255, 255},
        {x1, y1, 1.0f, 1.0f, 255, 255, 255, 255},
        {x0, y0, 0.0f, 0.0f, 255, 255, 255, 255},
        {x1, y1, 1.0f, 1.0f, 255, 255, 255, 255},
        {x0, y1, 0.0f, 1.0f, 255, 255, 255, 255},
    }};
    place(verts);
    _batch.push(verts, shader.handle(), bindings.slot0.texture, current_scissor(),
                resolve_blend(gpu::GpuBlendMode::Alpha), params.uniforms.data(),
                static_cast<u32>(params.uniforms.size() * sizeof(f32)), bindings.slot0.sampler,
                std::span<const SDL_GPUTextureSamplerBinding>{bindings.extra.data(), bindings.extra_count}, *storage);
}

std::optional<std::span<SDL_GPUBuffer* const>> GpuRenderer2DBackend::bind_buffers(const gpu::GpuShader& shader,
                                                                                std::span<const DataBuffer> buffers) {
    if (buffers.size() < shader.storage_buffers()) {
        // An unbound storage buffer is an error on the GPU: skip the draw.
        KIN_LOG_ERROR_F("render", "shader draw skipped: fewer data buffers than the shader reads",
                        (LogFields{{.name = "given", .value = std::to_string(buffers.size())},
                                   {.name = "shader", .value = std::to_string(shader.storage_buffers())}}));
        return std::nullopt;
    }
    _storage_scratch.clear();
    for (const DataBuffer& buffer : buffers.first(shader.storage_buffers())) {
        const auto* gpu = dynamic_cast<const gpu::GpuDataBuffer*>(buffer.backend().get());
        if (!gpu || !gpu->buffer() || !gpu->buffer().belongs_to(_device.handle())) {
            KIN_LOG_ERROR("render", "shader draw skipped: a data buffer from another backend or invalid");
            return std::nullopt;
        }
        gpu->mark_used(_frame_serial);
        _retained_buffers.push_back(buffer.backend());
        _storage_scratch.push_back(gpu->buffer().handle());
    }
    return std::span<SDL_GPUBuffer* const>{_storage_scratch};
}

bool GpuRenderer2DBackend::reload_shader(ShaderHandle handle, const ShaderDesc& desc) {
    if (handle.value == 0 || handle.value > _shaders.size() || !desc.spirv.valid()) {
        return false;
    }
    gpu::GpuShader shader;
    try {
        shader = gpu::GpuShader::from_bytes(_device, SDL_GPU_SHADERSTAGE_FRAGMENT, SDL_GPU_SHADERFORMAT_SPIRV,
                                            std::span<const u8>{desc.spirv.code, desc.spirv.size},
                                            desc.num_uniform_buffers, desc.num_samplers, desc.num_storage_buffers);
    } catch (const std::exception& e) {
        KIN_LOG_ERROR_F("render", "reload_shader failed", (LogFields{{.name = "error", .value = e.what()}}));
        return false;
    }
    // Queued draws name the old shader: record them before it goes.
    if (_frame) {
        flush_to_frame();
        _batch.begin(current_target(), _clear_color, /*do_clear=*/false);
    }
    gpu::GpuShader& slot = _shaders[static_cast<std::size_t>(handle.value) - 1];
    _pipelines.forget(slot.handle());
    _fragment_ids.erase(slot.handle());
    slot = std::move(shader);
    _pipelines.get(_vertex_shader.handle(), slot.handle(), gpu::GpuBlendMode::Alpha, _target_format,
                   gpu::GpuVertexLayout::Triangles);
    const u64 id = spirv_id(desc.spirv);
    _fragment_ids[slot.handle()] = id;
    make_hinted_pipelines(id, slot.handle());
    return true;
}

ComputeShaderHandle GpuRenderer2DBackend::create_compute_shader(ShaderBlob spirv, const ShaderLayout& layout) {
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = spirv.code;
    info.code_size = spirv.size;
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.num_samplers = layout.samplers;
    info.num_readonly_storage_textures = layout.storage_textures;
    info.num_readonly_storage_buffers = layout.storage_buffers;
    info.num_readwrite_storage_textures = layout.readwrite_storage_textures;
    info.num_readwrite_storage_buffers = layout.readwrite_storage_buffers;
    info.num_uniform_buffers = layout.uniform_buffers;
    info.threadcount_x = layout.local_size[0];
    info.threadcount_y = layout.local_size[1];
    info.threadcount_z = layout.local_size[2];
    SDL_GPUComputePipeline* pipeline = SDL_CreateGPUComputePipeline(_device.handle(), &info);
    if (!pipeline) {
        KIN_LOG_ERROR_F("render", "create_compute_shader: SDL_CreateGPUComputePipeline failed",
                        (LogFields{{.name = "error", .value = SDL_GetError()}}));
        return {};
    }
    _compute_pipelines.push_back(ComputePipeline{.pipeline = pipeline, .samplers = layout.samplers});
    return ComputeShaderHandle{static_cast<u64>(_compute_pipelines.size())};
}

bool GpuRenderer2DBackend::copy_texture(const Texture& source, const Texture& destination) {
    const auto* src = as_gpu(source.backend().get());
    const auto* dst = as_gpu(destination.backend().get());
    if (!src || !dst || !src->texture() || !dst->texture() || source == destination ||
        !src->texture().belongs_to(_device.handle()) || !dst->texture().belongs_to(_device.handle()) ||
        src->size() != dst->size() || src->texture().format() != dst->texture().format() ||
        source.array_layers() != destination.array_layers() || texture_format_compressed(source.format()) ||
        dst->mipmapped())
        return false;
    ensure_frame();
    flush_to_frame(); // order queued 2D draws/clears before reading or replacing either image
    auto* pass = SDL_BeginGPUCopyPass(_frame->command_buffer());
    if (!pass) {
        _batch.begin(current_target(), _clear_color, false);
        return false;
    }
    retain(source);
    retain(destination);
    src->mark_material_read(_frame_serial);
    dst->mark_material_read(_frame_serial); // subsequent CPU uploads must also respect pending writes
    const u32 layers = std::max(1u, source.array_layers());
    for (u32 layer = 0; layer < layers; ++layer) {
        const SDL_GPUTextureLocation from{.texture = src->texture().handle(), .layer = layer};
        const SDL_GPUTextureLocation to{.texture = dst->texture().handle(), .layer = layer};
        SDL_CopyGPUTextureToTexture(pass, &from, &to, src->texture().width(), src->texture().height(), 1,
                                    layer == 0); // cycle once for the entire destination, not once per layer
    }
    SDL_EndGPUCopyPass(pass);
    dst->bump_version();
    SDL_GPUTextureCreateInfo info{};
    info.type = source.array_layers() ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D;
    info.format = src->texture().format();
    info.width = src->texture().width();
    info.height = src->texture().height();
    info.layer_count_or_depth = layers;
    info.num_levels = 1;
    ++_stats.texture_copies;
    _stats.texture_copy_bytes += gpu::texture_payload_bytes(info);
    _batch.begin(current_target(), _clear_color, false);
    return true;
}

Texture GpuRenderer2DBackend::create_render_attachment(Vec2i size, TextureFormat format, u32 array_layers) {
    if (size.x <= 0 || size.y <= 0 ||
        (format != TextureFormat::Rg16Float && format != TextureFormat::Rgba16Float &&
         format != TextureFormat::Depth32Float && format != TextureFormat::Depth24Unorm))
        return {};
    const auto usage =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | ((format == TextureFormat::Depth32Float || format == TextureFormat::Depth24Unorm)
                                            ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
                                            : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
    const auto native = sdl_format(format);
    if (!SDL_GPUTextureSupportsFormat(_device.handle(), native,
                                      array_layers ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D, usage))
        return {};
    auto texture = array_layers
                       ? _device.create_target_array(static_cast<u32>(size.x), static_cast<u32>(size.y), array_layers,
                                                     native, usage)
                       : _device.create_target(static_cast<u32>(size.x), static_cast<u32>(size.y), native, usage);
    return Texture{std::make_shared<gpu::GpuTextureBackend>(std::move(texture), false, ScaleMode::Nearest, format,
                                                            false, array_layers)};
}

Texture GpuRenderer2DBackend::create_storage_texture(Vec2i size, TextureFormat format) {
    if (size.x <= 0 || size.y <= 0 || texture_format_compressed(format) ||
        (format == TextureFormat::Depth32Float || format == TextureFormat::Depth24Unorm)) {
        return {}; // shaders cannot write blocks or depth
    }
    gpu::GpuTexture tex =
        _device.create_texture(nullptr, static_cast<u32>(size.x), static_cast<u32>(size.y), sdl_format(format),
                               texture_format_bytes(format), SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    return Texture{std::make_shared<gpu::GpuTextureBackend>(std::move(tex), false, ScaleMode::Nearest, format)};
}

#if defined(KIN_EXPERIMENTAL_VULKAN_ACCESS) && defined(KIN_EXPERIMENTAL_3D)
bool GpuRenderer2DBackend::record_native_shadow(gpu::NativeRayScene& scene, const Texture& output,
                                               const GeometryTargets3D& geometry, const gpu::NativeRayShadow& shadow,
                                               std::string& error) {
    const auto* out = as_gpu(output.backend().get());
    const auto* depth = as_gpu(geometry.depth.backend().get());
    const auto* normals = as_gpu(geometry.normals.backend().get());
    if (!out || !depth || !normals) {
        error = "native shadow textures must belong to this GPU renderer";
        return false;
    }
    ensure_frame();
    flush_to_frame();
    if (!scene.record(*_frame, out->texture(), depth->texture(), normals->texture(), error, shadow))
        return false;
    for (const auto& texture : {output, geometry.depth, geometry.normals}) {
        retain(texture);
        as_gpu(texture.backend().get())->mark_material_read(_frame_serial);
    }
    out->bump_version();
    return true;
}
#endif

bool GpuRenderer2DBackend::dispatch_compute(ComputeShaderHandle handle, Vec2i groups, const ComputeBindings& bindings) {
    if (handle.value == 0 || handle.value > _compute_pipelines.size()) {
        return false;
    }
    const ComputePipeline& compute = _compute_pipelines[static_cast<std::size_t>(handle.value) - 1];
    std::vector<SDL_GPUStorageTextureReadWriteBinding> outputs;
    for (const Texture& output : bindings.outputs) {
        const auto* backend = as_gpu(output.backend().get());
        if (!backend || !backend->texture() || !backend->texture().belongs_to(_device.handle())) {
            KIN_LOG_ERROR("render", "dispatch_compute: an output is not a storage texture of this renderer");
            return false;
        }
        retain(output);
        backend->bump_version(); // a cut-out's texture the 3D shadow cache has seen is no longer the same
        outputs.push_back(SDL_GPUStorageTextureReadWriteBinding{.texture = backend->texture().handle()});
    }
    std::vector<SDL_GPUStorageBufferReadWriteBinding> output_buffers;
    std::vector<SDL_GPUBuffer*> buffers;
    for (const auto* list : {&bindings.output_buffers, &bindings.buffers}) {
        for (const DataBuffer& buffer : *list) {
            const auto* gpu = dynamic_cast<const gpu::GpuDataBuffer*>(buffer.backend().get());
            if (!gpu || !gpu->buffer() || !gpu->buffer().belongs_to(_device.handle())) {
                KIN_LOG_ERROR("render", "dispatch_compute: a data buffer is not of this renderer");
                return false;
            }
            gpu->mark_used(_frame_serial);
            _retained_buffers.push_back(buffer.backend());
            if (list == &bindings.output_buffers) {
                output_buffers.push_back(SDL_GPUStorageBufferReadWriteBinding{.buffer = gpu->buffer().handle()});
            } else {
                buffers.push_back(gpu->buffer().handle());
            }
        }
    }
    // Draws so far go first; the dispatch records between them and the next.
    ensure_frame();
    flush_to_frame();
    SDL_GPUCommandBuffer* commands = _frame->command_buffer();
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, outputs.data(), static_cast<u32>(outputs.size()),
                                                       output_buffers.data(), static_cast<u32>(output_buffers.size()));
    SDL_BindGPUComputePipeline(pass, compute.pipeline);
    if (compute.samplers > 0) {
        std::vector<SDL_GPUTextureSamplerBinding> samplers(compute.samplers);
        for (std::size_t i = 0; i < samplers.size(); ++i) {
            const auto* backend = i < bindings.sources.size() ? as_gpu(bindings.sources[i].backend().get()) : nullptr;
            if (backend && backend->texture()) {
                retain(bindings.sources[i]);
                samplers[i] = {.texture = backend->texture().handle(), .sampler = _sampler_nearest};
            } else {
                samplers[i] = {.texture = _white.handle(), .sampler = _sampler_nearest};
            }
        }
        SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), static_cast<u32>(samplers.size()));
    }
    if (!buffers.empty()) {
        SDL_BindGPUComputeStorageBuffers(pass, 0, buffers.data(), static_cast<u32>(buffers.size()));
    }
    if (bindings.params && !bindings.params->uniforms.empty()) {
        SDL_PushGPUComputeUniformData(commands, 0, bindings.params->uniforms.data(),
                                      static_cast<u32>(bindings.params->uniforms.size() * sizeof(f32)));
    }
    SDL_DispatchGPUCompute(pass, static_cast<u32>(groups.x), static_cast<u32>(groups.y), 1);
    SDL_EndGPUComputePass(pass);
    for (const auto& output : bindings.output_buffers)
        static_cast<const gpu::GpuDataBuffer*>(output.backend().get())->bump_version();
    _batch.begin(current_target(), _clear_color, /*do_clear=*/false);
    return true;
}

DataBuffer GpuRenderer2DBackend::create_data_buffer(std::size_t bytes, const void* data) {
    gpu::GpuBuffer buffer = _device.create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ |
                                                      SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                                                      SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                                                  nullptr, static_cast<u32>(bytes));
    _device.upload_storage_buffer(buffer.handle(), 0, static_cast<u32>(bytes), data, /*cycle=*/false);
    return DataBuffer{std::make_shared<gpu::GpuDataBuffer>(std::move(buffer))};
}

bool GpuRenderer2DBackend::update_data_buffer(const DataBuffer& buffer, std::size_t offset, std::size_t bytes,
                                              const void* data) {
    const auto* gpu = dynamic_cast<const gpu::GpuDataBuffer*>(buffer.backend().get());
    if (!gpu || !gpu->buffer() || !gpu->buffer().belongs_to(_device.handle())) {
        return false;
    }
    if (_frame && gpu->material_read_frame() == _frame_serial) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    // Replacing all of one this frame hasn't drawn with lets it cycle, as textures do.
    const bool whole = offset == 0 && bytes == gpu->size() && gpu->used_in_frame() != _frame_serial;
    _device.upload_storage_buffer(gpu->buffer().handle(), static_cast<u32>(offset), static_cast<u32>(bytes), data,
                                  whole);
    gpu->bump_version();
    return true;
}

bool GpuRenderer2DBackend::write_data_buffer(const DataBuffer& buffer, std::size_t offset, std::size_t bytes,
                                             const std::function<void(std::span<u8>)>& fill) {
    const auto* gpu = dynamic_cast<const gpu::GpuDataBuffer*>(buffer.backend().get());
    if (!gpu || !gpu->buffer() || !gpu->buffer().belongs_to(_device.handle())) {
        return false;
    }
    if (_frame && gpu->material_read_frame() == _frame_serial) {
        flush_to_frame();
        _frame->submit();
        end_frame();
    }
    const bool whole = offset == 0 && bytes == gpu->size() && gpu->used_in_frame() != _frame_serial;
    _device.upload_storage_buffer(gpu->buffer().handle(), static_cast<u32>(offset), static_cast<u32>(bytes), nullptr,
                                  whole, &fill);
    gpu->bump_version();
    return true;
}

GpuRenderer2DBackend::SourceBindings GpuRenderer2DBackend::bind_sources(const gpu::GpuShader& shader,
                                                                        std::span<const Texture> sources) {
    // `sources[i]` -> fragment sampler i. An invalid source leaves the binding null,
    // which the batch replaces with the white texture and default sampler. Slots the
    // shader declares beyond the sources are bound the same way, so it never samples
    // an unbound slot.
    const auto resolve = [this](const Texture& src) {
        SDL_GPUTextureSamplerBinding binding{};
        if (const auto* backend = as_gpu(src.backend().get());
            backend && backend->texture()) {
            retain(src);
            binding.texture = backend->texture().handle();
            // Integer textures cannot be filtered, and 32-bit floats may not be; compressed ones are colour.
            binding.sampler = backend->format() == TextureFormat::Rgba8 || texture_format_compressed(backend->format())
                                  ? sampler_for(*backend)
                                  : _sampler_nearest;
        }
        return binding;
    };
    const std::size_t slots = std::min<std::size_t>(
        std::max<std::size_t>({sources.size(), shader.samplers(), 1}), MaxShaderSamplers);
    SourceBindings out;
    out.slot0 = sources.empty() ? SDL_GPUTextureSamplerBinding{} : resolve(sources[0]);
    for (std::size_t i = 1; i < slots && i < sources.size(); ++i) {
        out.extra[i - 1] = resolve(sources[i]);
    }
    out.extra_count = slots - 1;
    return out;
}

void GpuRenderer2DBackend::draw_shader_geometry(std::span<const ShaderVertex> vertices, std::span<const u32> indices,
                                                ShaderHandle handle, const ShaderParams& params,
                                                std::span<const Texture> sources,
                                                std::span<const DataBuffer> buffers) {
    if (handle.value == 0 || handle.value > _shaders.size() || !_shader_vertex_shader.handle()) {
        return;
    }
    const gpu::GpuShader& shader = _shaders[static_cast<std::size_t>(handle.value) - 1];
    if (!shader) {
        return;
    }
    const std::optional<std::span<SDL_GPUBuffer* const>> storage = bind_buffers(shader, buffers);
    if (!storage) {
        return;
    }
    ensure_frame();
    const SourceBindings bindings = bind_sources(shader, sources);
    // The batch draws triangle lists: indices are expanded here.
    const auto convert = [this](const ShaderVertex& v) {
        gpu::GpuShaderVertex out{};
        const Vec2f p = place(v.position);
        out.x = p.x;
        out.y = p.y;
        out.u = v.uv.x;
        out.v = v.uv.y;
        out.r = v.color.r;
        out.g = v.color.g;
        out.b = v.color.b;
        out.a = v.color.a;
        std::copy(v.custom.begin(), v.custom.end(), out.custom);
        return out;
    };
    _shader_vertex_scratch.clear();
    if (indices.empty()) {
        _shader_vertex_scratch.reserve(vertices.size());
        for (const ShaderVertex& v : vertices) {
            _shader_vertex_scratch.push_back(convert(v));
        }
    } else {
        _shader_vertex_scratch.reserve(indices.size());
        for (const u32 i : indices) {
            _shader_vertex_scratch.push_back(convert(vertices[i]));
        }
    }
    _batch.push_shader_vertices(_shader_vertex_scratch, shader.handle(), bindings.slot0.texture, current_scissor(),
                                resolve_blend(gpu::GpuBlendMode::Alpha), params.uniforms.data(),
                                static_cast<u32>(params.uniforms.size() * sizeof(f32)), bindings.slot0.sampler,
                                std::span<const SDL_GPUTextureSamplerBinding>{bindings.extra.data(),
                                                                               bindings.extra_count},
                                *storage);
}

void GpuRenderer2DBackend::set_post_process(std::span<const PostProcessPass> passes) {
    _post_passes.assign(passes.begin(), passes.end());
}

const gpu::GpuTexture* GpuRenderer2DBackend::run_post_chain() {
    // The overdraw view's own last pass instead of the game's: counts to colours.
    std::vector<PostProcessPass> heat;
    if (_overdraw_view && _overdraw_count_shader) {
        if (!_overdraw_heat) {
            const std::span<const unsigned char> code = gpu::embedded_gpu_shader("overdraw_heat.frag.spv");
            ShaderDesc desc;
            desc.spirv = {code.data(), static_cast<u32>(code.size())};
            _overdraw_heat = create_shader(desc);
        }
        heat.push_back(PostProcessPass{.shader = _overdraw_heat});
    }
    const std::vector<PostProcessPass>& passes = heat.empty() ? _post_passes : heat;
    if (passes.empty() || !_frame || !_scene) {
        return &_scene;
    }
    // Scratch ping-pong targets sized to the scene (native resolution).
    if (!_post_a || _post_size != _scene_size) {
        _device.wait_idle();
        _post_a = _device.create_render_texture(static_cast<u32>(_scene_size.x), static_cast<u32>(_scene_size.y),
                                                _target_format);
        _post_b = _device.create_render_texture(static_cast<u32>(_scene_size.x), static_cast<u32>(_scene_size.y),
                                                _target_format);
        _post_size = _scene_size;
    }

    const f32 w = static_cast<f32>(_scene_size.x);
    const f32 h = static_cast<f32>(_scene_size.y);
    // Fullscreen quad in scratch-pixel space (0..size); the same vertex shader + Y-flip
    // as the scene render keeps sampling orientation consistent (top->top).
    std::array<gpu::GpuVertex, 6> verts{{
        {0.0f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255},
        {w, 0.0f, 1.0f, 0.0f, 255, 255, 255, 255},
        {w, h, 1.0f, 1.0f, 255, 255, 255, 255},
        {0.0f, 0.0f, 0.0f, 0.0f, 255, 255, 255, 255},
        {w, h, 1.0f, 1.0f, 255, 255, 255, 255},
        {0.0f, h, 0.0f, 1.0f, 255, 255, 255, 255},
    }};
    const SDL_Rect full{0, 0, _scene_size.x, _scene_size.y};

    const gpu::GpuTexture* read = &_scene;
    gpu::GpuTexture* write = &_post_a;
    for (const PostProcessPass& pass : passes) {
        if (pass.shader.value == 0 || pass.shader.value > _shaders.size()) {
            continue; // skip invalid pass (leaves `read` unchanged)
        }
        const gpu::GpuShader& sh = _shaders[static_cast<std::size_t>(pass.shader.value) - 1];
        if (!sh) {
            continue;
        }
        _batch.begin(*write, SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f}, /*do_clear=*/true);
        // Slot 1 is the original scene when requested; any other declared slots get
        // the white texture so the pass never samples an unbound slot.
        std::array<SDL_GPUTextureSamplerBinding, MaxShaderSamplers - 1> extra{};
        if (pass.sample_original) {
            extra[0] = {_scene.handle(), _sampler_linear};
        }
        const std::size_t extra_count = std::min<std::size_t>(
            std::max<std::size_t>(sh.samplers(), pass.sample_original ? 2u : 1u) - 1, extra.size());
        _batch.push(verts, sh.handle(), read->handle(), full, gpu::GpuBlendMode::Replace,
                    pass.params.uniforms.data(),
                    static_cast<u32>(pass.params.uniforms.size() * sizeof(f32)),
                    _sampler_linear, std::span<const SDL_GPUTextureSamplerBinding>{extra.data(), extra_count});

        gpu::GpuGeometryBatch::FlushContext ctx{};
        ctx.vertex_shader = _vertex_shader.handle();
        ctx.instance_shader = _instance_shader.handle();
        ctx.shader_vertex_shader = _shader_vertex_shader.handle();
        ctx.shape_vertex_shader = _shape_vertex_shader.handle();
        ctx.sdf_vertex_shader = _sdf_vertex_shader.handle();
        ctx.default_fragment = _fragment_shader.handle();
        ctx.white_texture = _white.handle();
        ctx.sampler = _sampler_linear;
        ctx.target_format = write->format();
        ctx.view.scale[0] = 2.0f / std::max(1.0f, w);
        ctx.view.scale[1] = 2.0f / std::max(1.0f, h);
        ctx.view.translate[0] = -1.0f;
        ctx.view.translate[1] = -1.0f;
        if (!_rt_stack.empty() && _rt_stack.back().backend && _batch.has_writes())
            _rt_stack.back().backend->bump_version();
        _batch.flush(*_frame, _device, _pipelines, ctx);

        read = write;
        write = (write == &_post_a) ? &_post_b : &_post_a;
    }
    return read;
}

} // namespace kin
