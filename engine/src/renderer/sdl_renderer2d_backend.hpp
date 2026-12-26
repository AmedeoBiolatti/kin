#pragma once

#include <kin/platform/window.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/texture.hpp>

#include <SDL3/SDL.h>

#include <array>
#include <memory>
#include <vector>

namespace kin {

class SdlRenderer2DBackend final : public IRenderer2DBackend {
public:
    explicit SdlRenderer2DBackend(Window& window, bool vsync = false);
    ~SdlRenderer2DBackend() override;

    SdlRenderer2DBackend(const SdlRenderer2DBackend&) = delete;
    SdlRenderer2DBackend& operator=(const SdlRenderer2DBackend&) = delete;

    std::string_view name() const override;
    RendererBackendCapabilities capabilities() const override;
    RendererBackendStats stats() const override;
    void reset_stats() override;
    bool vsync() const override { return _vsync; }
    void set_vsync(bool on) override;
    void set_texture_batching_enabled(bool enabled) override;
    bool texture_batching_enabled() const override;

    void clear(Color color) override;
    void present() override;
    bool save_png(const char* path) override;
    bool read_rgba(Rectf logical_region, std::vector<u8>& out, Vec2i& out_size) override;

    void set_logical_size(Vec2i size) override;
    void set_integer_logical_size(Vec2i size) override;
    void push_native_coordinates() override;
    void pop_native_coordinates() override;
    Vec2i output_size() const override;
    Vec2f window_to_logical(Vec2f window_px) const override;
    Vec2f logical_to_window(Vec2f logical) const override;

    Texture create_texture_from_rgba(const u8* pixels, Vec2i size) override;
    bool update_texture(const Texture& texture, Vec2i at, Vec2i size, const u8* pixels) override;
    void draw_texture(const Texture& texture, Rectf dest) override;
    void draw_texture(const Texture& texture, Rectf source, Rectf dest) override;
    void draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint) override;
    void draw_texture(const Texture& texture, Rectf source, Rectf dest, Color tint, f32 rotation, Vec2f pivot) override;
    bool draw_textured_geometry(const Texture&, std::span<const ShaderVertex>, std::span<const u32>) override;

    void fill_rect(Rectf rect, Color color) override;
    void draw_rect(Rectf rect, Color color) override;
    void fill_rounded_rect(Rectf rect, f32 radius, Color color) override;
    void draw_rounded_rect(Rectf rect, f32 radius, Color color, f32 width = 1.0f) override;
    void fill_gradient_rect(Rectf rect, const Gradient& gradient) override;
#if KIN_HAS_GPU_RENDERER
    ShaderHandle create_shader(const ShaderDesc& desc) override;
    void draw_shader_surface(Rectf rect, ShaderHandle shader, const ShaderParams& params) override;
#endif
    void draw_line(Vec2f a, Vec2f b, Color color) override;

    RenderTarget create_render_target(Vec2i size, ScaleMode mode) override;
    void push_render_target(const RenderTarget& target) override;
    void pop_render_target() override;
    void set_scale_mode(const Texture& texture, ScaleMode mode) override;

    void set_blend_mode(BlendMode mode) override;
    void draw_shape_mesh(std::span<const ShapeVertex> vertices, std::span<const u32> indices, u32 index_base,
                         Color tint) override;
    void set_transform(const Affine2& transform) override {
        _transform = transform;
        _transformed = !transform.is_identity();
    }
    void set_viewport(Rectf rect) override;
    void reset_viewport() override;
    void push_viewport(Rectf rect) override;
    void pop_viewport() override;
    void push_clip(Rectf rect) override;
    void pop_clip() override;

    // Layers draw into a target set up as the current one is (presentation,
    // viewport, clip); SDL keeps no bounds, so all of it is laid over.
    bool push_layer_target(const RenderTarget& target) override;
    std::optional<LayerBounds> pop_layer_target() override;
    Vec2i current_target_pixels() const override;
    // On the CPU: both layers read back, multiplied, uploaded and drawn.
    bool draw_masked(const Texture& content, const Texture& mask, Rectf source, Rectf dest, Color tint,
                     const MaskOptions& options) override;

private:
    enum class BatchKind {
        None,
        Texture,
        Color,
    };

    struct GeometryBatch {
        BatchKind kind = BatchKind::None;
        bool opaque = true; // every color appended so far has alpha 255
        Texture retained_texture;
        SDL_Texture* texture = nullptr;
        std::vector<SDL_Vertex> vertices;
        std::vector<int> indices;
    };

    struct ViewportState {
        SDL_Rect viewport = {};
        SDL_Rect clip = {};
        bool viewport_set = false;
        bool clip_enabled = false;
    };

    struct LogicalPresentationState {
        int width = 0;
        int height = 0;
        SDL_RendererLogicalPresentation mode = SDL_LOGICAL_PRESENTATION_DISABLED;
    };

    ViewportState capture_viewport() const;
    void restore_viewport(const ViewportState& state);
    void apply_logical_presentation();
    // draw_masked() as a blend, where the renderer has it and the options allow.
    bool draw_masked_by_blending(SDL_Texture* content, SDL_Texture* mask, Rectf source, Rectf dest, Color tint,
                                 const MaskOptions& options);
    void flush_batch();
    void begin_batch(BatchKind kind, SDL_Texture* texture, Texture retained_texture = {});
    void append_quad(Rectf dest, Rectf source, Vec2i texture_size, Color color, f32 rotation = 0.0f, Vec2f pivot = {0.5f, 0.5f});
    // Four corners (already placed) with their texture coordinates {u0, v0, u1, v1}.
    void append_corners(const std::array<Vec2f, 4>& positions, const std::array<f32, 4>& uv, Color color);
    // `loop` mapped by the transform.
    std::vector<Vec2f> mapped(std::vector<Vec2f> loop) const;

    struct ShaderEntry {
        SDL_GPUShader* shader = nullptr;
        SDL_GPURenderState* state = nullptr;
        u32 num_uniform_buffers = 0;
    };

    SDL_Renderer* _handle = nullptr;
    // Cleared as the renderer goes: SDL frees its textures with it, so a
    // Texture that outlives it (in a static cache, say) must not free its own.
    std::shared_ptr<bool> _alive = std::make_shared<bool>(true);
    SDL_GPUDevice* _gpu_device = nullptr; // non-null when the renderer is on the "gpu" driver
    std::vector<ShaderEntry> _shaders;    // ShaderHandle.value == index + 1
    Texture _white_texture;               // 1x1 white, for shader-surface quads (lazy)
    std::vector<ViewportState> _viewport_stack;
    std::vector<ViewportState> _clip_stack;
    std::vector<LogicalPresentationState> _logical_presentation_stack;
    LogicalPresentationState _logical;         // what the game asked for
    LogicalPresentationState _applied_logical; // what SDL has; may differ at 1:1
    std::vector<SDL_Texture*> _render_target_stack;
    std::vector<bool> _layer_stack; // for each pushed target, whether a layer's
    SDL_Texture* _mask_scratch = nullptr; // draw_masked's result, streamed
    Vec2i _mask_scratch_size{};
    GeometryBatch _batch;
    BlendMode _blend = BlendMode::Alpha;
    bool _min_max_blend = false;  // the driver takes BlendMode::Max and Min
    // How wide shapes' soft edges fade, in pixels: half a pixel (docs/rendering.md,
    // "Shape edges"), a whole one on SDL's software driver, whose triangles snap
    // their corners to half pixels (a half pixel band would come and go).
    f32 _soft_edge_pixels = 0.5f;
    bool _vsync = false;
    bool _warned_min_max = false;
    RendererBackendStats _stats;
    bool _texture_batching_enabled = true;
    Affine2 _transform{};          // set_transform's; geometry is mapped by it on the CPU
    bool _transformed = false;     // _transform is not the identity
    std::vector<Affine2> _saved_transforms; // outside each pushed render target / native scope
    std::vector<SDL_Vertex> _shape_vertices; // draw_shape_mesh's, reused
    std::vector<int> _shape_indices;
};

class SdlTextureBackend final : public ITextureBackend {
public:
    SdlTextureBackend(SDL_Texture* texture, Vec2i size, std::shared_ptr<const bool> renderer_alive);
    ~SdlTextureBackend() override;

    SdlTextureBackend(const SdlTextureBackend&) = delete;
    SdlTextureBackend& operator=(const SdlTextureBackend&) = delete;

    Vec2i size() const override { return _size; }
    // Null once the renderer that made it is gone.
    SDL_Texture* handle() const { return *_renderer_alive ? _texture : nullptr; }

private:
    SDL_Texture* _texture = nullptr;
    Vec2i _size{};
    std::shared_ptr<const bool> _renderer_alive;
};

} // namespace kin
