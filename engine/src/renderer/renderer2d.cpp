#include <kin/renderer/renderer2d.hpp>
#include <kin/platform/window.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/build.hpp>

#include <kin/assets/texture_file.hpp>
#include <kin/platform/log.hpp>
#include <kin/renderer/color.hpp>
#include <kin/renderer/shader_reflect.hpp>

#include <cmath>

#if KIN_HAS_COMPACT_RENDERER
#include "compact_renderer2d_backend.hpp"
#endif
#if KIN_HAS_SDL_RENDERER
#include "sdl_renderer2d_backend.hpp"
#endif
#if KIN_HAS_WEBGL2_RENDERER
#include "webgl2_renderer2d_backend.hpp"
#endif
#if KIN_HAS_GPU_RENDERER
#include "embedded_gpu_shader.hpp"
#include "gpu/gpu_renderer2d_backend.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#ifdef KIN_ENABLE_RENDER_PROBE
#define KIN_TRACE_DRAW(...)                \
    do {                                   \
        if (active_draw_trace()) {         \
            trace_draw(__VA_ARGS__);       \
        }                                  \
    } while (false)
#else
#define KIN_TRACE_DRAW(...) \
    do {                    \
    } while (false)
#endif

namespace kin {

// An open layer (begin_layer). Defined before anything that needs its size
// (the unique_ptrs holding it).
struct Renderer2D::OpenLayer {
    PooledTarget target;
    LayerOptions options;
};

// An open clip or mask (push_clip, push_mask).
struct Renderer2D::OpenClip {
    enum class Kind : u8 {
        Scissor, // the backend's clip rectangle
        Mask,    // two layers: the mask, then what it masks
        Stencil, // the backend's stencil (a hard clip; `mask` kept while a mask layer is read)
        Through, // nothing to undo: drawn straight through
    };
    Kind kind = Kind::Scissor;
    MaskOptions options;
    PooledTarget mask;
    PooledTarget content;
    IRenderer2DBackend::LayerBounds mask_bounds;
    std::optional<Rectf> extent; // where the mask can be, when known (a backend may not say)
};


namespace {
std::mutex g_gpu_backend_error_mutex;
std::string g_gpu_backend_error;
} // namespace

void set_gpu_backend_error(std::string error) {
    const std::lock_guard lock{g_gpu_backend_error_mutex};
    g_gpu_backend_error = std::move(error);
}

std::string gpu_backend_error() {
    const std::lock_guard lock{g_gpu_backend_error_mutex};
    return g_gpu_backend_error;
}

std::unique_ptr<IRenderer2DBackend> make_render_backend(Window& window, bool vsync, bool allow_gpu
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    , bool native_ray_query
#endif
) {
    const auto choice = requested_renderer();
#if defined(__ANDROID__)
    // A phone draws at its display's rate, never faster: frames it cannot show
    // only drain the battery and heat it (App::set_max_fps lowers the rate).
    vsync = true;
#endif
#if KIN_HAS_WEBGL2_RENDERER
    return std::make_unique<WebGL2Renderer2DBackend>(window, vsync);
#elif KIN_HAS_COMPACT_RENDERER
    return std::make_unique<CompactRenderer2DBackend>(window, vsync);
#elif !KIN_HAS_GPU_RENDERER
    return std::make_unique<SdlRenderer2DBackend>(window, vsync);
#elif !KIN_HAS_SDL_RENDERER
    // No fallback is compiled into this profile. Propagate device errors.
    return std::make_unique<GpuRenderer2DBackend>(window, vsync
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                , native_ray_query
#endif
            );
#else
    if ((allow_gpu || choice == RendererRequest::Gpu) && choice != RendererRequest::Sdl) {
        try {
            auto backend = std::make_unique<GpuRenderer2DBackend>(window, vsync
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                , native_ray_query
#endif
            );
            set_gpu_backend_error({});
            return backend;
        } catch (const std::exception& e) {
            KIN_LOG_ERROR_F("render",
                            "SDL_GPU backend unavailable; falling back to SDL_Renderer",
                            (LogFields{{.name = "error", .value = e.what()}}));
            set_gpu_backend_error(e.what());
        }
    }
    return std::make_unique<SdlRenderer2DBackend>(window, vsync);
#endif
}

Texture::Texture(std::shared_ptr<ITextureBackend> backend)
    : _backend(std::move(backend)) {
}

Vec2i Texture::size() const {
    return _backend ? _backend->size() : Vec2i{};
}

u32 Texture::array_layers() const { return _backend ? _backend->array_layers() : 0; }

TextureFormat Texture::format() const {
    return _backend ? _backend->format() : TextureFormat::Rgba8;
}

namespace {

// Data textures hold numbers for shaders; sampling one as an image is invalid.
// Compressed ones are images.
bool drawable(const Texture& texture) {
    if (texture.format() == TextureFormat::Rgba8 || texture_format_compressed(texture.format())) {
        return true;
    }
    KIN_LOG_ERROR("render", "draw_texture: data textures can only be read by shaders");
    return false;
}

bool valid_params(const ShaderParams& params) {
    if (params.uniforms.size() <= MaxShaderUniformFloats) {
        return true;
    }
    KIN_LOG_ERROR_F("render", "shader params too large",
                    (LogFields{{.name = "floats", .value = std::to_string(params.uniforms.size())},
                               {.name = "max", .value = std::to_string(MaxShaderUniformFloats)}}));
    return false;
}

u64 next_renderer_id() {
    static std::atomic<u64> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

Renderer2D::ViewportGuard::ViewportGuard(Renderer2D& renderer, Rectf rect)
    : _renderer(&renderer) {
    _renderer->push_viewport(rect);
}

Renderer2D::ViewportGuard::~ViewportGuard() {
    if (_renderer) {
        _renderer->pop_viewport();
    }
}

Renderer2D::ViewportGuard::ViewportGuard(ViewportGuard&& other) noexcept
    : _renderer(other._renderer) {
    other._renderer = nullptr;
}

Renderer2D::NativeCoordinateGuard::NativeCoordinateGuard(Renderer2D& renderer)
    : _renderer(&renderer) {
#ifdef KIN_ENABLE_RENDER_PROBE
    ++_renderer->_trace_native;
#endif
    _renderer->_backend->push_native_coordinates();
    // Native pixels are drawn untransformed, like a render target.
    _renderer->_target_transforms.push_back(_renderer->_transform);
    _renderer->apply_transform({});
}

Renderer2D::NativeCoordinateGuard::~NativeCoordinateGuard() {
    if (_renderer) {
#ifdef KIN_ENABLE_RENDER_PROBE
        --_renderer->_trace_native;
#endif
        _renderer->_backend->pop_native_coordinates();
        _renderer->apply_transform(_renderer->_target_transforms.back());
        _renderer->_target_transforms.pop_back();
    }
}

Renderer2D::NativeCoordinateGuard::NativeCoordinateGuard(NativeCoordinateGuard&& other) noexcept
    : _renderer(other._renderer) {
    other._renderer = nullptr;
}

Renderer2D::BlendModeGuard::BlendModeGuard(Renderer2D& renderer, BlendMode mode)
    : _renderer(&renderer), _previous(renderer.blend_mode()) {
    _renderer->set_blend_mode(mode);
}

Renderer2D::BlendModeGuard::~BlendModeGuard() {
    if (_renderer) {
        _renderer->set_blend_mode(_previous);
    }
}

Renderer2D::BlendModeGuard::BlendModeGuard(BlendModeGuard&& other) noexcept
    : _renderer(other._renderer), _previous(other._previous) {
    other._renderer = nullptr;
}

void Renderer2D::set_blend_mode(BlendMode mode) {
    if (mode == _blend_mode) {
        return;
    }
    _blend_mode = mode;
    _backend->set_blend_mode(mode);
}

Renderer2D::BlendModeGuard Renderer2D::scoped_blend_mode(BlendMode mode) {
    return BlendModeGuard{*this, mode};
}

Renderer2D::RenderTargetGuard::RenderTargetGuard(Renderer2D& renderer, const RenderTarget& target)
    : _renderer(&renderer) {
    _renderer->push_render_target(target);
}

Renderer2D::RenderTargetGuard::~RenderTargetGuard() {
    if (_renderer) {
        _renderer->pop_render_target();
    }
}

Renderer2D::RenderTargetGuard::RenderTargetGuard(RenderTargetGuard&& other) noexcept
    : _renderer(other._renderer) {
    other._renderer = nullptr;
}

Renderer2D::Renderer2D(Window& window, bool vsync)
#if KIN_HAS_SDL_RENDERER
    : Renderer2D(std::make_unique<SdlRenderer2DBackend>(window, vsync)) {
#else
    : Renderer2D(make_render_backend(window, vsync, true)) {
#endif
}

Renderer2D::Renderer2D(std::unique_ptr<IRenderer2DBackend> backend)
    : _id(next_renderer_id()), _backend(std::move(backend)) {
    if (!_backend) {
        KIN_LOG_ERROR("render", "renderer backend missing");
        throw std::runtime_error("Renderer2D requires a backend");
    }
    KIN_LOG_INFO_F("render",
                   "renderer created",
                   (LogFields{{.name = "backend", .value = std::string{_backend->name()}}}));
}

Renderer2D::~Renderer2D() = default;

Renderer2D::Renderer2D(Renderer2D&&) noexcept = default;
Renderer2D& Renderer2D::operator=(Renderer2D&&) noexcept = default;

std::string_view Renderer2D::backend_name() const {
    return _backend->name();
}

IRendererBackend3D* Renderer2D::renderer_3d() {
    return _backend->renderer_3d();
}

void Renderer2D::set_overdraw_view(bool enabled) {
    _backend->set_overdraw_view(enabled);
}

bool Renderer2D::vsync() const {
    return _backend->vsync();
}

void Renderer2D::set_vsync(bool on) {
#if !defined(__ANDROID__)
    _backend->set_vsync(on);
#else
    (void)on;
#endif
}

std::string Renderer2D::pipeline_record() const {
    return _backend->pipeline_record();
}

void Renderer2D::prewarm_pipelines(std::string_view record) {
    _backend->prewarm_pipelines(record);
}

RendererBackendCapabilities Renderer2D::capabilities() const {
    RendererBackendCapabilities capabilities = _backend->capabilities();
    capabilities.queued_2d = true;
    return capabilities;
}

RendererBackendStats Renderer2D::backend_stats() const {
    return _backend->stats();
}

void Renderer2D::reset_backend_stats() {
    _backend->reset_stats();
}

void Renderer2D::trim_upload_staging() {
    _backend->trim_upload_staging();
}

Renderer2D::GpuScope::~GpuScope() {
    if (_renderer) {
        _renderer->_backend->end_gpu_scope();
    }
}

Renderer2D::GpuScope Renderer2D::gpu_scope(std::string_view name) {
    _backend->begin_gpu_scope(name);
    return GpuScope{this};
}

std::vector<GpuScopeTiming> Renderer2D::take_gpu_scope_timings() {
    return _backend->take_gpu_scope_timings();
}

void Renderer2D::set_gpu_timing_enabled(bool enabled) {
    _backend->set_gpu_timing_enabled(enabled);
}

void Renderer2D::set_texture_batching_enabled(bool enabled) {
    _backend->set_texture_batching_enabled(enabled);
}

bool Renderer2D::texture_batching_enabled() const {
    return _backend->texture_batching_enabled();
}

void Renderer2D::clear(Color color) {
    _backend->clear(color);
}

void Renderer2D::clear(u8 r, u8 g, u8 b, u8 a) {
    clear(Color{r, g, b, a});
}

void Renderer2D::present() {
    _backend->present();
}

bool Renderer2D::save_png(const std::string& path) {
    const bool ok = _backend->save_png(path.c_str());
    if (ok) {
        const Vec2i size = output_size();
        KIN_LOG_INFO_F("render",
                       "screenshot saved",
                       (LogFields{
                           {.name = "path", .value = path},
                           {.name = "width", .value = std::to_string(size.x)},
                           {.name = "height", .value = std::to_string(size.y)},
                       }));
    } else {
        KIN_LOG_WARN_F("render",
                       "screenshot failed",
                       (LogFields{{.name = "path", .value = path}}));
    }
    return ok;
}

bool Renderer2D::read_rgba(Rectf logical_region, std::vector<u8>& out, Vec2i& out_size) {
    return _backend->read_rgba(logical_region, out, out_size);
}

u64 Renderer2D::request_read_rgba(Rectf logical_region) {
    return request_read_rgba(logical_region, true);
}

u64 Renderer2D::request_read_rgba(Rectf logical_region, bool allow_wait_fallback) {
    if (const u64 ticket = _backend->request_read_rgba(logical_region)) {
        return ticket;
    }
    if (!allow_wait_fallback) {
        return 0;
    }
    WaitedRead read{.ticket = waited_read | _next_waited_read++};
    if (!_backend->read_rgba(logical_region, read.pixels, read.size)) {
        read.pixels.clear();
        read.size = {};
    }
    _waited_reads.push_back(std::move(read));
    return _waited_reads.back().ticket;
}

bool Renderer2D::take_read_rgba(u64 ticket, std::vector<u8>& out, Vec2i& out_size, bool wait) {
    if ((ticket & waited_read) == 0) {
        return _backend->take_read_rgba(ticket, out, out_size, wait);
    }
    out.clear();
    out_size = {};
    const auto it = std::find_if(_waited_reads.begin(), _waited_reads.end(),
                                 [ticket](const WaitedRead& r) { return r.ticket == ticket; });
    if (it != _waited_reads.end()) {
        out = std::move(it->pixels);
        out_size = it->size;
        _waited_reads.erase(it);
    }
    return true;
}

void Renderer2D::set_logical_size(i32 width, i32 height) {
    set_logical_size(Vec2i{width, height});
}

void Renderer2D::set_logical_size(Vec2i size) {
    _backend->set_logical_size(size);
    KIN_LOG_INFO_F("render",
                   "logical size set",
                   (LogFields{
                       {.name = "logical_width", .value = std::to_string(size.x)},
                       {.name = "logical_height", .value = std::to_string(size.y)},
                       {.name = "integer_scale", .value = "false"},
                   }));
}

void Renderer2D::set_integer_logical_size(i32 width, i32 height) {
    set_integer_logical_size(Vec2i{width, height});
}

void Renderer2D::set_integer_logical_size(Vec2i size) {
    _backend->set_integer_logical_size(size);
    KIN_LOG_INFO_F("render",
                   "logical size set",
                   (LogFields{
                       {.name = "logical_width", .value = std::to_string(size.x)},
                       {.name = "logical_height", .value = std::to_string(size.y)},
                       {.name = "integer_scale", .value = "true"},
                   }));
}

bool Renderer2D::set_content_scale(f32 scale) {
    if (!(scale >= 0.0f) || !std::isfinite(scale)) {
        return false;
    }
    if (scale == _backend->content_scale()) {
        return true;
    }
    const bool done = _backend->set_content_scale(scale);
    KIN_LOG_INFO_F("render",
                   "content scale set",
                   (LogFields{
                       {.name = "scale", .value = std::to_string(scale)},
                       {.name = "supported", .value = done ? "true" : "false"},
                   }));
    return done;
}

f32 Renderer2D::content_scale() const {
    return _backend->content_scale();
}

Vec2i Renderer2D::output_size() const {
    return _backend->output_size();
}

Vec2f Renderer2D::window_to_logical(Vec2f window_px) const {
    return _backend->window_to_logical(window_px);
}

Vec2f Renderer2D::logical_to_window(Vec2f logical) const {
    return _backend->logical_to_window(logical);
}

Rectf Renderer2D::window_rect_to_logical(Rectf window_rect) const {
    const Vec2f min = window_to_logical(Vec2f{window_rect.x, window_rect.y});
    const Vec2f max = window_to_logical(Vec2f{window_rect.x + window_rect.w, window_rect.y + window_rect.h});
    return {min.x, min.y, max.x - min.x, max.y - min.y};
}

Texture Renderer2D::create_texture_from_rgba(const u8* pixels, i32 width, i32 height) {
    return create_texture_from_rgba(pixels, Vec2i{width, height});
}

bool Renderer2D::update_texture(const Texture& texture, Vec2i at, Vec2i size, const u8* pixels) {
    const Vec2i whole = texture.size();
    if (!texture.valid() || !pixels || size.x <= 0 || size.y <= 0 || at.x < 0 || at.y < 0 || at.x + size.x > whole.x ||
        at.y + size.y > whole.y) {
        return false;
    }
    try {
        return _backend->update_texture(texture, at, size, pixels);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "texture update failed", (LogFields{{.name = "error", .value = std::string{error.what()}}}));
        return false;
    }
}

bool Renderer2D::write_texture(const Texture& texture, Vec2i at, Vec2i size,
                               const std::function<void(std::span<u8>)>& fill) {
    const Vec2i whole = texture.size();
    if (!texture.valid() || !fill || size.x <= 0 || size.y <= 0 || at.x < 0 || at.y < 0 || at.x + size.x > whole.x ||
        at.y + size.y > whole.y) {
        return false;
    }
    const std::size_t bytes = static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) *
                              texture_format_bytes(texture.format());
    try {
        return _backend->write_texture(texture, at, size, bytes, fill);
    } catch (const std::logic_error&) {
        throw; // a misused fill
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "texture write failed", (LogFields{{.name = "error", .value = std::string{error.what()}}}));
        return false;
    }
}

Texture Renderer2D::create_texture(Vec2i size, TextureFormat format, const void* pixels) {
    if (size.x <= 0 || size.y <= 0) {
        return {};
    }
    if (format != TextureFormat::Rgba8 && !capabilities().data_textures) {
        KIN_LOG_ERROR("render", "create_texture: this backend has no data texture formats");
        return {};
    }
    try {
        return _backend->create_texture(size, format, pixels);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "texture creation failed", (LogFields{{.name = "error", .value = error.what()}}));
        return {};
    }
}

Texture Renderer2D::create_texture_compressed(const CompressedImage& image) {
    if (!image.valid()) {
        KIN_LOG_ERROR("render", "create_texture_compressed: levels that do not fit the image's size and format");
        return {};
    }
    Texture texture;
    try {
        texture = _backend->create_texture_compressed(image);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "texture creation failed", (LogFields{{.name = "error", .value = error.what()}}));
        return {};
    }
    // Said once a format: a game that falls back to another file asks for each of its textures.
    const u32 bit = 1u << static_cast<u32>(image.format);
    if (!texture && !(_compressed_refused & bit)) {
        _compressed_refused |= bit;
        static constexpr const char* names[] = {"BC1", "BC1 sRGB", "BC3", "BC3 sRGB", "BC4", "BC5",
                                                "BC7", "BC7 sRGB", "ASTC 4x4", "ASTC 4x4 sRGB"};
        const auto index = static_cast<std::size_t>(image.format) - static_cast<std::size_t>(TextureFormat::Bc1RgbaUnorm);
        KIN_LOG_WARN_F("render", "compressed textures of this format cannot be made here",
                       (LogFields{{.name = "format", .value = index < std::size(names) ? names[index] : "?"},
                                  {.name = "backend", .value = std::string{_backend->name()}}}));
    }
    return texture;
}

Texture Renderer2D::create_texture(const TextureImage& image, bool srgb) {
    if (!image.compressed) {
        return !image.valid() ? Texture{}
               : srgb         ? create_texture_from_rgba(image.pixels.rgba.data(), image.pixels.size)
                              : create_texture(image.pixels.size, TextureFormat::Rgba8, image.pixels.rgba.data());
    }
    if (image.compressed->srgb() != srgb) {
        KIN_LOG_WARN("render", srgb ? "a colour texture's file holds linear (UNORM) texels: sampled as stored"
                                    : "a data texture's file holds sRGB colour: sampled decoded");
    }
    return create_texture_compressed(*image.compressed);
}

Texture Renderer2D::create_texture_from_rgba(const u8* pixels, Vec2i size) {
    try {
        return _backend->create_texture_from_rgba(pixels, size);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render",
                        "texture creation failed",
                        (LogFields{
                            {.name = "width", .value = std::to_string(size.x)},
                            {.name = "height", .value = std::to_string(size.y)},
                            {.name = "error", .value = error.what()},
                        }));
        throw;
    }
}

void Renderer2D::draw_texture(const Texture& texture, Rectf dest) {
    if (drawable(texture)) {
        KIN_TRACE_DRAW(DrawKind::Texture, dest, colors::white, &texture);
        _backend->draw_texture(texture, dest);
    }
}

void Renderer2D::draw_texture(const Texture& texture, Rectf source, Rectf dest) {
    if (drawable(texture)) {
        KIN_TRACE_DRAW(DrawKind::Texture, dest, colors::white, &texture, source);
        _backend->draw_texture(texture, source, dest);
    }
}

void Renderer2D::draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint) {
    if (drawable(texture)) {
        KIN_TRACE_DRAW(DrawKind::Texture, dest, tint, &texture, source);
        _backend->draw_texture(texture, source, dest, tint);
    }
}

void Renderer2D::draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint, f32 rotation, Vec2f pivot) {
    if (drawable(texture)) {
        KIN_TRACE_DRAW(DrawKind::Texture, dest, tint, &texture, source, rotation, pivot);
        _backend->draw_texture(texture, source, dest, tint, rotation, pivot);
    }
}

void Renderer2D::draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint, f32 rotation, Vec2f pivot,
                              Flip flip) {
    if (source.w <= 0.0f || source.h <= 0.0f) { // the whole texture, as for draw_sprites()
        const Vec2i size = texture.size();
        source = {0.0f, 0.0f, static_cast<f32>(size.x), static_cast<f32>(size.y)};
    }
    draw_texture(texture, mirrored(source, flip), dest, tint, rotation, pivot);
}

JobSystem* Renderer2D::set_job_system(JobSystem* jobs) {
    JobSystem* previous = _jobs;
    _jobs = jobs;
    _backend->set_job_system(jobs);
    return previous;
}

void Renderer2D::draw_sprites(const Texture& texture, std::span<const SpriteInstance> sprites) {
    if (!sprites.empty() && drawable(texture)) {
#ifdef KIN_ENABLE_RENDER_PROBE
        if (DrawTrace* trace = active_draw_trace()) {
            const std::span<const u32> sources = trace->instance_sources();
            for (std::size_t i = 0; i < sprites.size(); ++i) {
                const SpriteInstance& sprite = sprites[i];
                trace_draw(DrawKind::Texture, sprite.dest, sprite.tint, &texture, mirrored(sprite.source, sprite.flip), sprite.rotation,
                           sprite.pivot, i < sources.size() ? sources[i] : 0);
            }
            trace->clear_instance_sources();
        }
#endif
        _backend->draw_sprites(texture, sprites);
    }
}

void Renderer2D::draw_texture(const Texture& texture, Vec2f pos, Vec2f size) {
    draw_texture(texture, Rectf{pos.x, pos.y, size.x, size.y});
}

void Renderer2D::draw_texture(const Texture& texture, Vec2f pos) {
    const Vec2i size = texture.size();
    draw_texture(texture, Rectf{pos.x, pos.y, static_cast<f32>(size.x), static_cast<f32>(size.y)});
}

void Renderer2D::draw_sprite(const Sprite& sprite, Rectf dest) {
    if (!sprite.valid()) {
        return;
    }
    draw_texture(sprite.texture, sprite.source, dest);
}

void Renderer2D::draw_sprite(const Sprite& sprite, Rectf dest, Color tint, f32 rotation, Vec2f pivot) {
    if (!sprite.valid()) {
        return;
    }
    draw_texture(sprite.texture, sprite.source, dest, tint, rotation, pivot);
}

void Renderer2D::draw_sprite(const Sprite& sprite, Rectf dest, Color tint, f32 rotation, Vec2f pivot, Flip flip) {
    if (!sprite.valid()) {
        return;
    }
    draw_texture(sprite.texture, mirrored(sprite.source, flip), dest, tint, rotation, pivot);
}

void Renderer2D::draw_sprite(const Sprite& sprite, Vec2f pos, Vec2f size) {
    draw_sprite(sprite, Rectf{pos.x, pos.y, size.x, size.y});
}

void Renderer2D::draw_sprite(const Sprite& sprite, Vec2f pos) {
    draw_sprite(sprite, Rectf{pos.x, pos.y, sprite.source.w, sprite.source.h});
}

void Renderer2D::fill_rect(Rectf rect, Color color) {
    KIN_TRACE_DRAW(DrawKind::Fill, rect, color);
    _backend->fill_rect(rect, color);
}

void Renderer2D::fill_rect(Vec2f pos, Vec2f size, Color color) {
    fill_rect(Rectf{pos.x, pos.y, size.x, size.y}, color);
}

void Renderer2D::fill_rect(Vec2f pos, Vec2f size, u8 r, u8 g, u8 b, u8 a) {
    fill_rect(pos, size, Color{r, g, b, a});
}

void Renderer2D::draw_rect(Rectf rect, Color color) {
    KIN_TRACE_DRAW(DrawKind::Outline, rect, color);
    _backend->draw_rect(rect, color);
}

void Renderer2D::draw_rect(Vec2f pos, Vec2f size, Color color) {
    draw_rect(Rectf{pos.x, pos.y, size.x, size.y}, color);
}

void Renderer2D::draw_rect(Vec2f pos, Vec2f size, u8 r, u8 g, u8 b, u8 a) {
    draw_rect(pos, size, Color{r, g, b, a});
}

void Renderer2D::fill_rounded_rect(Rectf rect, f32 radius, Color color) {
    if (rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0) {
        return;
    }
    const ShapePrimitive primitive{.half_size = {rect.w * 0.5f, rect.h * 0.5f},
                                   .radius = std::max(0.0f, radius),
                                   .fill = color,
                                   .transform = Affine2::translation({rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f})};
    // Whole where the backend can, tessellated where it draws shapes, and its
    // own rounded rectangle on a backend that does neither.
    if (_backend->capabilities().shapes) {
        draw_primitives({&primitive, 1}, colors::white);
    } else {
        KIN_TRACE_DRAW(DrawKind::Fill, rect, color);
        _backend->fill_rounded_rect(rect, radius, color);
    }
}

void Renderer2D::draw_rounded_rect(Rectf rect, f32 radius, Color color, f32 width) {
    if (rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0 || width <= 0.0f) {
        return;
    }
    // The border lies inside `rect`: a stroke centred half its width in.
    const f32 inset = std::min(width, std::min(rect.w, rect.h)) * 0.5f;
    const ShapePrimitive primitive{.half_size = {rect.w * 0.5f - inset, rect.h * 0.5f - inset},
                                   .radius = std::max(0.0f, radius - inset),
                                   .stroke = color,
                                   .stroke_width = 2.0f * inset,
                                   .round_join = radius > 0.0f,
                                   .transform = Affine2::translation({rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f})};
    if (_backend->capabilities().shapes) {
        draw_primitives({&primitive, 1}, colors::white);
    } else {
        KIN_TRACE_DRAW(DrawKind::Outline, rect, color);
        _backend->draw_rounded_rect(rect, radius, color, width);
    }
}

void Renderer2D::fill_gradient_rect(Rectf rect, const Gradient& gradient) {
    KIN_TRACE_DRAW(DrawKind::Gradient, rect, mix(gradient.start, gradient.end, 0.5f));
    const ColorMix native = _color_space == ColorSpace::Linear ? ColorMix::Linear : ColorMix::Srgb;
    if (!gradient.mix || *gradient.mix == native) {
        _backend->fill_gradient_rect(rect, gradient);
        return;
    }
    // Mixed elsewhere than the pipeline blends: in bands, each a short gradient
    // between colours mixed as asked.
    constexpr int bands = 16;
    const bool vertical = gradient.direction == GradientDirection::Vertical;
    for (int i = 0; i < bands; ++i) {
        const f32 t0 = static_cast<f32>(i) / bands, t1 = static_cast<f32>(i + 1) / bands;
        const Rectf band = vertical ? Rectf{rect.x, rect.y + rect.h * t0, rect.w, rect.h * (t1 - t0)}
                                    : Rectf{rect.x + rect.w * t0, rect.y, rect.w * (t1 - t0), rect.h};
        _backend->fill_gradient_rect(band, {.start = mix(gradient.start, gradient.end, t0, *gradient.mix),
                                            .end = mix(gradient.start, gradient.end, t1, *gradient.mix),
                                            .direction = gradient.direction});
    }
}

bool Renderer2D::set_color_space(ColorSpace space, bool hdr) {
    if (space == _color_space && hdr == _hdr) {
        return true;
    }
    if (!_backend->set_color_space(space, hdr)) {
        KIN_LOG_WARN_F("render", "color space not supported here; unchanged",
                       (LogFields{{.name = "space", .value = space == ColorSpace::Linear ? "linear" : "gamma"},
                                  {.name = "hdr", .value = hdr ? "true" : "false"},
                                  {.name = "backend", .value = std::string{backend_name()}}}));
        return false;
    }
    _color_space = space;
    _hdr = hdr;
    trim_render_target_pool(); // pooled targets of the old format
    return true;
}

void Renderer2D::set_color_output(ColorOutput output) {
    // A LUT is uploaded as data (never decoded): a strip, read in the shader.
    const auto upload = [&](const std::shared_ptr<const ColorLut>& lut, const std::shared_ptr<const ColorLut>& was,
                            Texture& texture) {
        if (!lut) {
            texture = {};
        } else if (lut != was || !texture) {
            texture = create_texture({lut->size() * lut->size(), lut->size()}, TextureFormat::Rgba8, lut->strip().data());
        }
    };
    upload(output.lut, _color_output.lut, _lut_texture);
    upload(output.lut_to, _color_output.lut_to, _lut_to_texture);
    _color_output = std::move(output);
    const bool applied = _backend->set_color_output({
        .exposure = _color_output.exposure,
        .tonemap = _color_output.tonemap,
        .dither = _color_output.dither,
        .lut = _lut_texture,
        .lut_size = _color_output.lut ? _color_output.lut->size() : 0,
        .lut_to = _lut_to_texture,
        .lut_to_size = _color_output.lut_to ? _color_output.lut_to->size() : 0,
        .lut_mix = _color_output.lut_mix,
        .lut_strength = _color_output.lut_strength,
    });
    static std::atomic<bool> warned{false};
    if (!applied && !warned.exchange(true)) {
        KIN_LOG_WARN("render", "set_color_output: no colour output on this backend; not applied");
    }
}

bool Renderer2D::draw_color_output(const Texture& scene, Rectf source, Rectf dest, const ColorOutput& output, bool linear) {
    if (!scene || dest.w <= 0.0f || dest.h <= 0.0f) {
        return false;
    }
    if (output.lut != _preview_lut || (output.lut && !_preview_lut_texture)) {
        _preview_lut = output.lut;
        _preview_lut_texture = output.lut ? create_texture({output.lut->size() * output.lut->size(), output.lut->size()}, TextureFormat::Rgba8,
                                                           output.lut->strip().data())
                                          : Texture{};
    }
    return _backend->draw_color_output(scene, source, dest,
                                       {
                                           .exposure = output.exposure,
                                           .tonemap = output.tonemap,
                                           .dither = output.dither,
                                           .lut = _preview_lut_texture,
                                           .lut_size = output.lut ? output.lut->size() : 0,
                                           .lut_to = {},
                                           .lut_to_size = 0,
                                           .lut_mix = 0.0f,
                                           .lut_strength = output.lut_strength,
                                       },
                                       linear);
}

ShaderHandle Renderer2D::create_shader(const ShaderDesc& desc) {
#if KIN_HAS_GPU_RENDERER
    ShaderDesc used = desc;
    std::shared_ptr<const ShaderLayout> layout;
    if (desc.spirv.valid()) {
        std::string error;
        if (std::optional<ShaderLayout> read = reflect_spirv(desc.spirv, &error)) {
            const auto agree = [&](const char* what, u32 given, u32 declared, u32& into) {
                // The default of one sampler stands for a shader that samples none.
                if (given != declared && !(given == 1 && declared == 0 && std::string_view{what} == "samplers")) {
                    KIN_LOG_WARN_F("render", "create_shader: ShaderDesc disagrees with the shader; using the shader's",
                                   (LogFields{{.name = "what", .value = what},
                                              {.name = "desc", .value = std::to_string(given)},
                                              {.name = "shader", .value = std::to_string(declared)}}));
                    into = declared;
                }
            };
            agree("samplers", desc.num_samplers, read->samplers, used.num_samplers);
            agree("uniform_buffers", desc.num_uniform_buffers, read->uniform_buffers, used.num_uniform_buffers);
            agree("storage_buffers", desc.num_storage_buffers, read->storage_buffers, used.num_storage_buffers);
            layout = std::make_shared<const ShaderLayout>(std::move(*read));
        } else {
            KIN_LOG_WARN_F("render", "create_shader: SPIR-V not readable; trusting the ShaderDesc",
                           (LogFields{{.name = "error", .value = error}}));
        }
    }
    const ShaderHandle handle = _backend->create_shader(used);
    if (handle && layout) {
        _shader_layouts[handle.value] = std::move(layout);
    }
    return handle;
#else
    return {};
#endif
}

bool Renderer2D::reload_shader(ShaderHandle shader, const ShaderDesc& desc) {
#if KIN_HAS_GPU_RENDERER
    if (!shader || !desc.spirv.valid()) {
        return false;
    }
    std::string error;
    std::optional<ShaderLayout> layout = reflect_spirv(desc.spirv, &error);
    if (!layout) {
        KIN_LOG_ERROR_F("render", "reload_shader: SPIR-V not readable", (LogFields{{.name = "error", .value = error}}));
        return false;
    }
    ShaderDesc used = desc;
    used.num_samplers = std::max<u32>(layout->samplers, 1);
    used.num_uniform_buffers = layout->uniform_buffers;
    used.num_storage_buffers = layout->storage_buffers;
    if (!_backend->reload_shader(shader, used)) {
        return false;
    }
    _shader_layouts[shader.value] = std::make_shared<const ShaderLayout>(std::move(*layout));
    return true;
#else
    return false;
#endif
}

std::shared_ptr<const ShaderLayout> Renderer2D::shader_layout(ShaderHandle shader) const {
    const auto it = _shader_layouts.find(shader.value);
    return it == _shader_layouts.end() ? nullptr : it->second;
}

ShaderParams Renderer2D::shader_params(ShaderHandle shader) const {
    ShaderParams params;
    params.layout = shader_layout(shader);
    if (params.layout) {
        params.uniforms.assign(std::max<std::size_t>(16, (params.layout->uniform_bytes + 3) / 4), 0.0f);
    }
    return params;
}

void Renderer2D::draw_shader_surface(Rectf rect, ShaderHandle shader, const ShaderParams& params) {
    if (valid_params(params)) {
        KIN_TRACE_DRAW(DrawKind::Shader, rect, colors::white);
        _backend->draw_shader_surface(rect, shader, params);
    }
}

void Renderer2D::draw_shader_surface(Rectf rect, ShaderHandle shader, const ShaderParams& params,
                                     const Texture& source) {
    if (valid_params(params)) {
        KIN_TRACE_DRAW(DrawKind::Shader, rect, colors::white, &source);
        _backend->draw_shader_surface(rect, shader, params, source);
    }
}

void Renderer2D::draw_shader_surface(Rectf rect, ShaderHandle shader, const ShaderParams& params,
                                     const Texture& source0, const Texture& source1) {
    if (valid_params(params)) {
        KIN_TRACE_DRAW(DrawKind::Shader, rect, colors::white, &source0);
        _backend->draw_shader_surface(rect, shader, params, source0, source1);
    }
}

void Renderer2D::draw_shader_surface(Rectf rect, ShaderHandle shader, const ShaderParams& params,
                                     std::span<const Texture> sources) {
    if (!valid_params(params)) {
        return;
    }
    if (sources.size() > MaxShaderSamplers) {
        KIN_LOG_ERROR_F("render", "draw_shader_surface: too many sources",
                        (LogFields{{.name = "sources", .value = std::to_string(sources.size())},
                                   {.name = "max", .value = std::to_string(MaxShaderSamplers)}}));
        return;
    }
    KIN_TRACE_DRAW(DrawKind::Shader, rect, colors::white, sources.empty() ? nullptr : &sources.front());
    _backend->draw_shader_surface(rect, shader, params, sources);
}

void Renderer2D::draw_shader_surface(Rectf rect, ShaderHandle shader, const ShaderParams& params,
                                     std::span<const Texture> sources, std::span<const DataBuffer> buffers) {
    if (!valid_params(params)) {
        return;
    }
    if (sources.size() > MaxShaderSamplers || buffers.size() > MaxShaderStorageBuffers) {
        KIN_LOG_ERROR("render", "draw_shader_surface: too many sources or buffers");
        return;
    }
    _backend->draw_shader_surface(rect, shader, params, sources, buffers);
}

Renderer2D::LayerGuard::~LayerGuard() {
    if (_renderer) {
        _renderer->end_layer();
    }
}

Renderer2D::LayerGuard Renderer2D::begin_layer(LayerOptions options) {
    auto layer = std::make_unique<OpenLayer>();
    layer->options = options;
    const Vec2i pixels = _backend->current_target_pixels();
    if (pixels.x > 0 && pixels.y > 0) {
        const f32 resolution = std::clamp(options.resolution, 0.05f, 1.0f);
        const Vec2i size{std::max(1, static_cast<i32>(std::ceil(static_cast<f32>(pixels.x) * resolution))),
                         std::max(1, static_cast<i32>(std::ceil(static_cast<f32>(pixels.y) * resolution)))};
        layer->target = acquire_render_target(size, ScaleMode::Linear);
        if (layer->target && !_backend->push_layer_target(layer->target.target())) {
            layer->target = PooledTarget{};
        }
    }
    if (!layer->target) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            KIN_LOG_WARN("render", "begin_layer: no layers on this backend; drawing straight through");
        }
    }
    _layers.push_back(std::move(layer));
    return LayerGuard{this};
}

void Renderer2D::end_layer() {
    if (_layers.empty()) {
        return;
    }
    std::unique_ptr<OpenLayer> layer = std::move(_layers.back());
    _layers.pop_back();
    if (!layer->target) {
        return;
    }
    const std::optional<IRenderer2DBackend::LayerBounds> bounds = _backend->pop_layer_target();
    if (!bounds || bounds->dest.w <= 0.0f || bounds->dest.h <= 0.0f) {
        return; // nothing drawn: nothing to lay over
    }
    // The target holds premultiplied colour: opacity scales all of it. Its
    // bounds are where the transformed draws landed: laid over untransformed.
    // (Colours are decoded in a linear pipeline, alpha is not: its colour
    // channels carry the opacity encoded, so they decode to it.)
    if (layer->options.grade) {
        const Affine2 transform = _transform;
        apply_transform({});
        const bool drawn = draw_color_output(layer->target.texture(), bounds->source, bounds->dest, *layer->options.grade,
                                             _color_space == ColorSpace::Linear);
        if (!drawn) {
            draw_texture(layer->target.texture(), bounds->source, bounds->dest);
        }
        apply_transform(transform);
        return;
    }
    const f32 opacity = std::clamp(layer->options.opacity, 0.0f, 1.0f);
    const auto o = static_cast<u8>(opacity * 255.0f + 0.5f);
    const auto c = _color_space == ColorSpace::Linear ? static_cast<u8>(linear_to_srgb(opacity) * 255.0f + 0.5f) : o;
    const auto blend = scoped_blend_mode(layer->options.blend);
    const Affine2 transform = _transform;
    apply_transform({});
    draw_texture(layer->target.texture(), bounds->source, bounds->dest, Color::rgba(c, c, c, o));
    apply_transform(transform);
}

ComputeShaderHandle Renderer2D::create_compute_shader(ShaderBlob spirv) {
#if KIN_HAS_GPU_RENDERER
    if (!capabilities().compute) {
        return {};
    }
    std::string error;
    const std::optional<ShaderLayout> layout = reflect_spirv(spirv, &error);
    if (!layout) {
        KIN_LOG_ERROR_F("render", "create_compute_shader: SPIR-V not readable", (LogFields{{.name = "error", .value = error}}));
        return {};
    }
    try {
        const ComputeShaderHandle handle = _backend->create_compute_shader(spirv, *layout);
        if (handle) {
            _compute_layouts[handle.value] = *layout;
        }
        return handle;
    } catch (const std::exception& e) {
        KIN_LOG_ERROR_F("render", "create_compute_shader failed", (LogFields{{.name = "error", .value = e.what()}}));
        return {};
    }
#else
    return {};
#endif
}

Texture Renderer2D::create_storage_texture(Vec2i size, TextureFormat format) {
    if (size.x <= 0 || size.y <= 0 || !capabilities().compute) {
        return {};
    }
    try {
        return _backend->create_storage_texture(size, format);
    } catch (const std::exception& e) {
        KIN_LOG_ERROR_F("render", "create_storage_texture failed", (LogFields{{.name = "error", .value = e.what()}}));
        return {};
    }
}

bool Renderer2D::dispatch_compute(ComputeShaderHandle shader, Vec2i size, const ComputeBindings& bindings) {
    const auto it = _compute_layouts.find(shader.value);
    if (it == _compute_layouts.end() || size.x <= 0 || size.y <= 0) {
        return false;
    }
    const ShaderLayout& layout = it->second;
    if (bindings.buffers.size() < layout.storage_buffers || bindings.outputs.size() < layout.readwrite_storage_textures ||
        bindings.output_buffers.size() < layout.readwrite_storage_buffers ||
        bindings.sources.size() > MaxShaderSamplers || (bindings.params && !valid_params(*bindings.params))) {
        KIN_LOG_ERROR("render", "dispatch_compute: the bindings fall short of what the shader declares");
        return false;
    }
    const Vec2i groups{(size.x + static_cast<i32>(layout.local_size[0]) - 1) / static_cast<i32>(layout.local_size[0]),
                       (size.y + static_cast<i32>(layout.local_size[1]) - 1) / static_cast<i32>(layout.local_size[1])};
    return _backend->dispatch_compute(shader, groups, bindings);
}

void Renderer2D::draw_shader_surface_scaled(f32 resolution, Rectf rect, ShaderHandle shader,
                                            const ShaderParams& params, std::span<const Texture> sources,
                                            std::span<const DataBuffer> buffers) {
    if (rect.w <= 0.0f || rect.h <= 0.0f) {
        return;
    }
    if (!(resolution > 0.0f && resolution < 1.0f) || !capabilities().render_targets) {
        draw_shader_surface(rect, shader, params, sources, buffers);
        return;
    }
    const Vec2i size{std::max(1, static_cast<i32>(std::ceil(rect.w * resolution))),
                     std::max(1, static_cast<i32>(std::ceil(rect.h * resolution)))};
    PooledTarget small = acquire_render_target(size, ScaleMode::Linear);
    if (!small) {
        draw_shader_surface(rect, shader, params, sources, buffers);
        return;
    }
    {
        // Straight alpha over transparent leaves premultiplied colour, which is
        // what a render target holds and how it is drawn back.
        const auto bind = scoped_render_target(small.target());
        const auto blend = scoped_blend_mode(BlendMode::Alpha);
        clear(Color::rgba(0, 0, 0, 0));
        draw_shader_surface(Rectf{0.0f, 0.0f, static_cast<f32>(size.x), static_cast<f32>(size.y)}, shader, params,
                            sources, buffers);
    }
    draw_texture(small.texture(), rect);
}

namespace {
// A range of a data buffer that lies inside it.
bool within(const DataBuffer& buffer, std::size_t offset, std::size_t bytes) {
    return buffer.valid() && bytes > 0 && offset <= buffer.size() && bytes <= buffer.size() - offset;
}
} // namespace

DataBuffer Renderer2D::create_data_buffer(std::size_t bytes, const void* data) {
    if (bytes == 0 || bytes > 0xFFFFFFFFu || !capabilities().data_buffers) {
        return {};
    }
    try {
        return _backend->create_data_buffer(bytes, data);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "data buffer creation failed", (LogFields{{.name = "error", .value = error.what()}}));
        return {};
    }
}

bool Renderer2D::update_data_buffer(const DataBuffer& buffer, std::size_t offset, std::size_t bytes, const void* data) {
    if (!data || !within(buffer, offset, bytes)) {
        return false;
    }
    try {
        return _backend->update_data_buffer(buffer, offset, bytes, data);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "data buffer update failed", (LogFields{{.name = "error", .value = error.what()}}));
        return false;
    }
}

bool Renderer2D::write_data_buffer(const DataBuffer& buffer, std::size_t offset, std::size_t bytes,
                                   const std::function<void(std::span<u8>)>& fill) {
    if (!fill || !within(buffer, offset, bytes)) {
        return false;
    }
    try {
        return _backend->write_data_buffer(buffer, offset, bytes, fill);
    } catch (const std::logic_error&) {
        throw; // a misused fill
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "data buffer write failed", (LogFields{{.name = "error", .value = error.what()}}));
        return false;
    }
}

bool Renderer2D::draw_textured_geometry(const Texture& texture, std::span<const ShaderVertex> vertices,
                                        std::span<const u32> indices) {
    if (!texture || vertices.empty() || indices.empty() || indices.size() % 3 || vertices.size() > 1048576 ||
        indices.size() > 3145728) {
        return false;
    }
    if (texture.format() != TextureFormat::Rgba8 && !texture_format_compressed(texture.format())) {
        return false;
    }
    for (const ShaderVertex& v : vertices) {
        if (!std::isfinite(v.position.x) || !std::isfinite(v.position.y) || !std::isfinite(v.uv.x) ||
            !std::isfinite(v.uv.y)) {
            return false;
        }
    }
    for (const u32 i : indices) {
        if (i >= vertices.size()) {
            return false;
        }
    }
    return _backend->draw_textured_geometry(texture, vertices, indices);
}

void Renderer2D::draw_shader_geometry(std::span<const ShaderVertex> vertices, std::span<const u32> indices,
                                      ShaderHandle shader, const ShaderParams& params,
                                      std::span<const Texture> sources, std::span<const DataBuffer> buffers) {
    if (!valid_params(params) || vertices.empty()) {
        return;
    }
    const auto refuse = [](std::string_view why) {
        KIN_LOG_ERROR_F("render", "draw_shader_geometry: nothing drawn", (LogFields{{.name = "reason", .value = std::string{why}}}));
    };
    if (sources.size() > MaxShaderSamplers || buffers.size() > MaxShaderStorageBuffers) {
        refuse("more sources or buffers than a shader can take");
        return;
    }
    if (indices.empty() ? vertices.size() % 3 != 0 : indices.size() % 3 != 0) {
        refuse("not a whole number of triangles");
        return;
    }
    if (std::any_of(indices.begin(), indices.end(), [&](u32 i) { return i >= vertices.size(); })) {
        refuse("an index past the vertices");
        return;
    }
    _backend->draw_shader_geometry(vertices, indices, shader, params, sources, buffers);
}

void Renderer2D::set_post_process(std::span<const PostProcessPass> passes) {
    for (const PostProcessPass& pass : passes) {
        if (!valid_params(pass.params)) {
            return; // the previous chain stays
        }
    }
    _backend->set_post_process(passes);
}

void Renderer2D::clear_post_process() {
    _backend->set_post_process({});
}

ShaderHandle Renderer2D::builtin_shader(BuiltinShader id) {
#if KIN_HAS_GPU_RENDERER
    const int key = static_cast<int>(id);
    if (auto it = _builtin_shaders.find(key); it != _builtin_shaders.end()) {
        return it->second;
    }
    ShaderHandle handle{};
    if (capabilities().materials_2d) {
        // Map the built-in id to its compiled SPIR-V file + the sampler count its
        // descriptor declares (2 for the two-input combine/crossfade shaders).
        const char* file = nullptr;
        u32 samplers = 1;
        u32 buffers = 0;
        switch (id) {
        case BuiltinShader::Ascii: file = "pp_ascii.frag.spv"; break;
        case BuiltinShader::NormalSprite2D:
            file = "normal_sprite.frag.spv";
            samplers = 3;
            buffers = 1;
            break;
        case BuiltinShader::Vignette: file = "pp_vignette.frag.spv"; break;
        case BuiltinShader::ColorGrade: file = "pp_color_grade.frag.spv"; break;
        case BuiltinShader::Scanline: file = "pp_scanline.frag.spv"; break;
        case BuiltinShader::Chroma: file = "pp_chroma.frag.spv"; break;
        case BuiltinShader::BloomBright: file = "pp_bloom_bright.frag.spv"; break;
        case BuiltinShader::BloomBlur: file = "pp_bloom_blur.frag.spv"; break;
        case BuiltinShader::BloomCombine: file = "pp_bloom_combine.frag.spv"; samplers = 2; break;
        case BuiltinShader::TransitionDissolve: file = "transition_dissolve.frag.spv"; break;
        case BuiltinShader::TransitionPixelate: file = "transition_pixelate.frag.spv"; break;
        case BuiltinShader::TransitionWipe: file = "transition_wipe.frag.spv"; break;
        case BuiltinShader::TransitionIris: file = "transition_iris.frag.spv"; break;
        case BuiltinShader::TransitionCrossfade: file = "transition_crossfade.frag.spv"; samplers = 2; break;
        }
        if (file) {
            const std::span<const unsigned char> bytes = gpu::embedded_gpu_shader(file);
            if (!bytes.empty()) {
                ShaderDesc desc;
                desc.spirv = {bytes.data(), static_cast<u32>(bytes.size())};
                desc.num_samplers = samplers;
                desc.num_storage_buffers = buffers;
                desc.num_uniform_buffers = 1;
                handle = create_shader(desc);
            } else {
                KIN_LOG_ERROR_F("render", "builtin_shader: not built into this engine (glslc was not found)",
                                (LogFields{{.name = "shader", .value = file}}));
            }
        }
    }
    _builtin_shaders[key] = handle; // cache (incl. null on degrade) so we don't re-probe
    return handle;
#else
    return {};
#endif
}

void Renderer2D::draw_line(Vec2f a, Vec2f b, Color color) {
    KIN_TRACE_DRAW(DrawKind::Line,
                   Rectf{std::min(a.x, b.x), std::min(a.y, b.y), std::abs(a.x - b.x) + 1.0f, std::abs(a.y - b.y) + 1.0f},
                   color);
    _backend->draw_line(a, b, color);
}

void Renderer2D::draw_line(Vec2f a, Vec2f b, u8 r, u8 g, u8 b_color, u8 a_color) {
    draw_line(a, b, Color{r, g, b_color, a_color});
}

void Renderer2D::set_viewport(Rectf rect) {
#ifdef KIN_ENABLE_RENDER_PROBE
    _trace_viewport = rect;
#endif
    _backend->set_viewport(rect);
}

void Renderer2D::reset_viewport() {
#ifdef KIN_ENABLE_RENDER_PROBE
    _trace_viewport.reset();
#endif
    _backend->reset_viewport();
}

Renderer2D::ViewportGuard Renderer2D::scoped_viewport(Rectf rect) {
    return ViewportGuard{*this, rect};
}

Renderer2D::NativeCoordinateGuard Renderer2D::scoped_native_coordinates() {
    return NativeCoordinateGuard{*this};
}

void Renderer2D::push_viewport(Rectf rect) {
#ifdef KIN_ENABLE_RENDER_PROBE
    _trace_viewports.push_back(_trace_viewport);
    _trace_viewport = rect;
#endif
    _backend->push_viewport(rect);
}

void Renderer2D::pop_viewport() {
#ifdef KIN_ENABLE_RENDER_PROBE
    if (!_trace_viewports.empty()) {
        _trace_viewport = _trace_viewports.back();
        _trace_viewports.pop_back();
    }
#endif
    _backend->pop_viewport();
}

Renderer2D::ClipGuard::~ClipGuard() {
    if (_renderer) {
        _renderer->pop_clip();
    }
}

void Renderer2D::push_clip(Rectf rect) {
    _backend->push_clip(rect);
    _clips.push_back(std::make_unique<OpenClip>());
}

void Renderer2D::push_clip(const ClipRegion& clip) {
    switch (clip.kind) {
    case ClipRegion::Kind::Path:
        if (clip.path) {
            push_clip(*clip.path, clip.rule, clip.edge);
            return;
        }
        break;
    case ClipRegion::Kind::Mask:
        if (clip.mask) {
            push_mask(clip.mask, clip.options);
            if (clip.extent) {
                _clips.back()->extent = transformed_bounds(_transform, *clip.extent);
            }
            return;
        }
        break;
    case ClipRegion::Kind::None: break;
    }
    auto none = std::make_unique<OpenClip>();
    none->kind = OpenClip::Kind::Through;
    _clips.push_back(std::move(none));
}

void Renderer2D::push_clip(const Path& path, FillRule rule, ClipEdge edge) {
    // A rectangle that stays one under the transform is the scissor's.
    if (const std::optional<PathPrimitive>& primitive = path.primitive();
        primitive && primitive->kind == PathPrimitive::Kind::RoundedRect && primitive->radius <= 0.0f) {
        const Affine2 m = _transform * primitive->transform;
        if (m.b == 0.0f && m.c == 0.0f) {
            const Vec2f h = primitive->half_size;
            push_clip(transformed_bounds(m, {-h.x, -h.y, 2.0f * h.x, 2.0f * h.y}));
            return;
        }
    }
    if (edge == ClipEdge::Hard && capabilities().stencil_clips) {
        // Its triangles straight into the stencil: no layers.
        _contour_scratch.clear();
        path.flatten(_contour_scratch, shape_detail().tolerance);
        _shape_scratch.clear();
        tessellate_fill(_shape_scratch, _contour_scratch, rule, colors::white, 0.0f);
        _stencil_scratch.clear();
        for (const u32 i : _shape_scratch.indices) {
            _stencil_scratch.push_back(_shape_scratch.vertices[i].position);
        }
        if (_backend->push_stencil_clip(_stencil_scratch)) {
            auto clip = std::make_unique<OpenClip>();
            clip->kind = OpenClip::Kind::Stencil;
            _clips.push_back(std::move(clip));
            return;
        }
    }
    if (!capabilities().masks) {
        push_clip(transformed_bounds(_transform, path.bounds())); // no masks: the path's bounds
        return;
    }
    // A hard edge: where the anti-aliased fill covers at least half a pixel.
    const MaskOptions options = edge == ClipEdge::Hard ? MaskOptions{.mode = MaskMode::Stencil} : MaskOptions{};
    push_mask([&](Renderer2D& renderer) { renderer.fill_path(path, colors::white, rule); }, options);
    _clips.back()->extent = transformed_bounds(_transform, path.bounds());
}

void Renderer2D::push_mask(const Texture& mask, Rectf dest, MaskOptions options) {
    push_mask([&](Renderer2D& renderer) { renderer.draw_texture(mask, dest); }, options);
    _clips.back()->extent = transformed_bounds(_transform, dest);
}

void Renderer2D::push_mask(const std::function<void(Renderer2D&)>& draw_mask, MaskOptions options) {
    auto clip = std::make_unique<OpenClip>();
    clip->kind = OpenClip::Kind::Through;
    clip->options = options;
    const Vec2i pixels = _backend->current_target_pixels();
    if (capabilities().masks && pixels.x > 0 && pixels.y > 0) {
        const f32 resolution = std::clamp(options.resolution, 0.05f, 1.0f);
        const Vec2i size{std::max(1, static_cast<i32>(std::ceil(static_cast<f32>(pixels.x) * resolution))),
                         std::max(1, static_cast<i32>(std::ceil(static_cast<f32>(pixels.y) * resolution)))};
        clip->mask = acquire_render_target(size, ScaleMode::Linear);
        clip->content = acquire_render_target(size, ScaleMode::Linear);
    }
    if (clip->mask && clip->content && _backend->push_layer_target(clip->mask.target())) {
        {
            const auto blend = scoped_blend_mode(BlendMode::Alpha);
            draw_mask(*this);
        }
        clip->mask_bounds = _backend->pop_layer_target().value_or(IRenderer2DBackend::LayerBounds{});
        // A stencil mask with the backend's stencil: read into it where it was
        // drawn, and what it masks drawn straight on (no second layer).
        const IRenderer2DBackend::LayerBounds& m = clip->mask_bounds;
        if (options.mode == MaskMode::Stencil && !options.invert && capabilities().stencil_clips &&
            _backend->push_stencil_mask(clip->mask.texture(), m.source, m.dest, options)) {
            clip->kind = OpenClip::Kind::Stencil;
            clip->content = PooledTarget{};
        } else if (_backend->push_layer_target(clip->content.target())) {
            clip->kind = OpenClip::Kind::Mask;
        }
    }
    if (clip->kind == OpenClip::Kind::Through) {
        clip->mask = PooledTarget{};
        clip->content = PooledTarget{};
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            KIN_LOG_WARN("render", "push_mask: no masks on this backend; drawing unmasked");
        }
    }
    _clips.push_back(std::move(clip));
}

void Renderer2D::pop_clip() {
    if (_clips.empty()) {
        _backend->pop_clip(); // pushed straight to the backend
        return;
    }
    std::unique_ptr<OpenClip> clip = std::move(_clips.back());
    _clips.pop_back();
    switch (clip->kind) {
    case OpenClip::Kind::Scissor: _backend->pop_clip(); break;
    case OpenClip::Kind::Mask: end_mask(*clip); break;
    case OpenClip::Kind::Stencil: _backend->pop_stencil_clip(); break;
    case OpenClip::Kind::Through: break;
    }
}

void Renderer2D::end_mask(OpenClip& clip) {
    const std::optional<IRenderer2DBackend::LayerBounds> content = _backend->pop_layer_target();
    if (!content || content->dest.w <= 0.0f || content->dest.h <= 0.0f) {
        return; // nothing drawn
    }
    // Where the content shows: within the mask's drawing, unless inverted
    // (then outside it too, where the mask is clear).
    Rectf dest = content->dest;
    const auto within = [&dest](Rectf m) {
        const f32 x0 = std::max(dest.x, m.x), y0 = std::max(dest.y, m.y);
        const f32 x1 = std::min(dest.x + dest.w, m.x + m.w), y1 = std::min(dest.y + dest.h, m.y + m.h);
        dest = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    };
    if (!clip.options.invert) {
        within(clip.mask_bounds.dest);
        if (clip.extent) {
            // Whole pixels around it, and a pixel more for its soft edge.
            const Rectf e = *clip.extent;
            const f32 x0 = std::floor(e.x) - 1.0f, y0 = std::floor(e.y) - 1.0f;
            within({x0, y0, std::ceil(e.x + e.w) + 1.0f - x0, std::ceil(e.y + e.h) + 1.0f - y0});
        }
        if (dest.w <= 0.0f || dest.h <= 0.0f) {
            return; // nothing drawn where the mask is
        }
    }
    // Both layers map draw coordinates to their pixels alike.
    const f32 sx = content->source.w / content->dest.w, sy = content->source.h / content->dest.h;
    const Rectf source{content->source.x + (dest.x - content->dest.x) * sx,
                       content->source.y + (dest.y - content->dest.y) * sy, dest.w * sx, dest.h * sy};
    const auto blend = scoped_blend_mode(BlendMode::Alpha);
    const Affine2 transform = _transform;
    apply_transform({});
    _backend->draw_masked(clip.content.texture(), clip.mask.texture(), source, dest, colors::white, clip.options);
    apply_transform(transform);
}

Renderer2D::ClipGuard Renderer2D::scoped_clip(Rectf rect) {
    push_clip(rect);
    return ClipGuard{this};
}

Renderer2D::ClipGuard Renderer2D::scoped_clip(const Path& path, FillRule rule, ClipEdge edge) {
    push_clip(path, rule, edge);
    return ClipGuard{this};
}

Renderer2D::ClipGuard Renderer2D::scoped_clip(const ClipRegion& clip) {
    push_clip(clip);
    return ClipGuard{this};
}

Renderer2D::ClipGuard Renderer2D::scoped_mask(const std::function<void(Renderer2D&)>& draw_mask, MaskOptions options) {
    push_mask(draw_mask, options);
    return ClipGuard{this};
}

Renderer2D::ClipGuard Renderer2D::scoped_mask(const Texture& mask, Rectf dest, MaskOptions options) {
    push_mask(mask, dest, options);
    return ClipGuard{this};
}

Texture Renderer2D::create_render_attachment(Vec2i size, TextureFormat format, u32 array_layers) {
    if (size.x <= 0 || size.y <= 0)
        return {};
    try {
        return _backend->create_render_attachment(size, format, array_layers);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "create_render_attachment failed",
                        (LogFields{{.name = "error", .value = error.what()}}));
        return {};
    }
}

bool Renderer2D::copy_texture(const Texture& source, const Texture& destination) {
    if (!source || !destination || source == destination || source.size() != destination.size() ||
        source.format() != destination.format() || source.array_layers() != destination.array_layers() ||
        texture_format_compressed(source.format()) || !_backend->capabilities().texture_copies)
        return false;
    try {
        return _backend->copy_texture(source, destination);
    } catch (const std::exception& error) {
        KIN_LOG_ERROR_F("render", "copy_texture failed", (LogFields{{.name = "error", .value = error.what()}}));
        return false;
    }
}

RenderTarget Renderer2D::create_render_target(Vec2i size, ScaleMode mode) {
    return _backend->create_render_target(size, mode);
}

void Renderer2D::push_render_target(const RenderTarget& target) {
#ifdef KIN_ENABLE_RENDER_PROBE
    ++_trace_targets;
#endif
    _backend->push_render_target(target);
    _target_transforms.push_back(_transform);
    apply_transform({});
}

void Renderer2D::pop_render_target() {
#ifdef KIN_ENABLE_RENDER_PROBE
    _trace_targets = std::max(_trace_targets - 1, 0);
#endif
    _backend->pop_render_target();
    if (!_target_transforms.empty()) {
        apply_transform(_target_transforms.back());
        _target_transforms.pop_back();
    }
}

void Renderer2D::apply_transform(const Affine2& transform) {
    if (transform == _transform) {
        return;
    }
    _backend->set_transform(transform);
    _transform = transform;
}

void Renderer2D::push_transform(const Affine2& transform) {
    _transform_stack.push_back(_transform);
    try {
        apply_transform(_transform * transform);
    } catch (...) {
        _transform_stack.pop_back();
        throw;
    }
}

void Renderer2D::pop_transform() {
    if (_transform_stack.empty()) {
        return;
    }
    apply_transform(_transform_stack.back());
    _transform_stack.pop_back();
}

void Renderer2D::set_transform(const Affine2& transform) {
    apply_transform(transform);
}

Renderer2D::TransformGuard Renderer2D::scoped_transform(const Affine2& transform) {
    push_transform(transform);
    return TransformGuard{this};
}

Renderer2D::TransformGuard::~TransformGuard() {
    if (_renderer) {
        _renderer->pop_transform();
    }
}

void Renderer2D::set_scale_mode(const Texture& texture, ScaleMode mode) {
    _backend->set_scale_mode(texture, mode);
}

Renderer2D::RenderTargetGuard Renderer2D::scoped_render_target(const RenderTarget& target) {
    return RenderTargetGuard{*this, target};
}

PooledTarget Renderer2D::acquire_render_target(Vec2i size, ScaleMode mode) {
    // Reuse a free entry matching size + scale mode (format is always RGBA32).
    for (RenderTargetPoolEntry& entry : _rt_pool) {
        if (!entry.in_use && entry.target.valid() && entry.size == size && entry.mode == mode) {
            entry.in_use = true;
            PooledTarget pooled;
            pooled._pool = this;
            pooled._rt = entry.target; // shares the same SDL texture (shared_ptr)
            return pooled;
        }
    }

    RenderTarget target = create_render_target(size, mode);
    PooledTarget pooled;
    pooled._rt = target;
    if (!target.valid()) {
        // Backend without render-target support: nothing to pool; leave _pool null
        // so the empty PooledTarget releases nothing and callers degrade on !valid().
        return pooled;
    }
    pooled._pool = this;
    _rt_pool.push_back({.target = target, .size = size, .mode = mode, .in_use = true});
    return pooled;
}

PooledTarget Renderer2D::capture_backdrop(Rectf region) {
    if (region.w <= 0.0f || region.h <= 0.0f) {
        return {};
    }
    // Fast path: GPU-side copy into a native-resolution target (no CPU round-trip).
    const Vec2i px = _backend->region_pixel_size(region);
    if (px.x > 0 && px.y > 0) {
        PooledTarget rt = acquire_render_target(px, ScaleMode::Linear);
        if (rt.valid() && _backend->blit_region_to_target(region, rt.target())) {
            return rt;
        }
        // Blit unsupported (or RT alloc failed): rt releases here; fall through to readback.
    }
    // Fallback: read the region back (at its native size) and re-upload it into a target.
    std::vector<u8> pixels;
    Vec2i cap{};
    if (!read_rgba(region, pixels, cap) || cap.x <= 0 || cap.y <= 0) {
        return {};
    }
    PooledTarget rt = acquire_render_target(cap, ScaleMode::Linear);
    if (!rt.valid()) {
        return {};
    }
    const Texture captured = create_texture_from_rgba(pixels.data(), cap);
    if (!captured.valid()) {
        return {};
    }
    {
        const RenderTargetGuard guard = scoped_render_target(rt.target());
        clear(colors::transparent);
        const Rectf full{0.0f, 0.0f, static_cast<f32>(cap.x), static_cast<f32>(cap.y)};
        draw_texture(captured, full, full);
    }
    return rt;
}

void Renderer2D::release_render_target_(const RenderTarget& target) {
    if (!target.valid()) {
        return;
    }
    const ITextureBackend* key = target.texture().backend().get();
    for (RenderTargetPoolEntry& entry : _rt_pool) {
        if (entry.target.texture().backend().get() == key) {
            entry.in_use = false;
            return;
        }
    }
}

void Renderer2D::trim_render_target_pool() {
    std::erase_if(_rt_pool, [](const RenderTargetPoolEntry& entry) { return !entry.in_use; });
}

std::size_t Renderer2D::render_target_pool_size() const {
    return _rt_pool.size();
}

PooledTarget::~PooledTarget() {
    if (_pool) {
        _pool->release_render_target_(_rt);
    }
}

PooledTarget::PooledTarget(PooledTarget&& other) noexcept
    : _pool(other._pool), _rt(std::move(other._rt)) {
    other._pool = nullptr;
}

PooledTarget& PooledTarget::operator=(PooledTarget&& other) noexcept {
    if (this != &other) {
        if (_pool) {
            _pool->release_render_target_(_rt); // release what we currently hold first
        }
        _pool = other._pool;
        _rt = std::move(other._rt);
        other._pool = nullptr;
    }
    return *this;
}

#ifdef KIN_ENABLE_RENDER_PROBE
void Renderer2D::trace_draw(DrawKind kind, Rectf dest, Color color, const Texture* texture, Rectf region, f32 rotation,
                            Vec2f pivot, u32 source) {
    DrawTrace* trace = active_draw_trace();
    if (!trace || _trace_targets > 0) {
        return;
    }
    // The axis-aligned bounds of the quad turned about its pivot.
    f32 x0 = dest.x;
    f32 y0 = dest.y;
    f32 x1 = dest.x + dest.w;
    f32 y1 = dest.y + dest.h;
    if (rotation != 0.0f || !_transform.is_identity()) {
        // Turned about its pivot, then mapped by the current transform.
        constexpr f32 pi = 3.14159265358979323846f;
        const f32 c = std::cos(rotation * pi / 180.0f);
        const f32 s = std::sin(rotation * pi / 180.0f);
        const Vec2f center{dest.x + dest.w * pivot.x, dest.y + dest.h * pivot.y};
        x0 = y0 = std::numeric_limits<f32>::max();
        x1 = y1 = std::numeric_limits<f32>::lowest();
        for (const Vec2f corner : {Vec2f{dest.x, dest.y}, Vec2f{dest.x + dest.w, dest.y}, Vec2f{dest.x, dest.y + dest.h},
                                   Vec2f{dest.x + dest.w, dest.y + dest.h}}) {
            const Vec2f d{corner.x - center.x, corner.y - center.y};
            const Vec2f p = _transform.apply({center.x + d.x * c - d.y * s, center.y + d.x * s + d.y * c});
            x0 = std::min(x0, p.x);
            y0 = std::min(y0, p.y);
            x1 = std::max(x1, p.x);
            y1 = std::max(y1, p.y);
        }
    }
    if (_trace_native == 0) {
        if (_trace_viewport) {
            x0 += _trace_viewport->x;
            x1 += _trace_viewport->x;
            y0 += _trace_viewport->y;
            y1 += _trace_viewport->y;
        }
        const Vec2f a = _backend->logical_to_window({x0, y0});
        const Vec2f b = _backend->logical_to_window({x1, y1});
        x0 = std::min(a.x, b.x);
        y0 = std::min(a.y, b.y);
        x1 = std::max(a.x, b.x);
        y1 = std::max(a.y, b.y);
    }
    if (texture && region.w <= 0.0f && region.h <= 0.0f) {
        const Vec2i size = texture->size();
        region = {0.0f, 0.0f, static_cast<f32>(size.x), static_cast<f32>(size.y)};
    }
    trace->record({
        .bounds = {x0, y0, x1 - x0, y1 - y0},
        .region = region,
        .texture = texture ? static_cast<u64>(reinterpret_cast<std::uintptr_t>(texture->backend().get())) : 0,
        .color = color,
        .rotation = rotation,
        .source = source != 0 ? source : current_draw_source(),
        .kind = kind,
    });
}
#endif

} // namespace kin
