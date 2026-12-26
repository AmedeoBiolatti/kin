#pragma once
// Ported from v0 engine/renderer_gpu. SDL_GPU device + swapchain + upload ring,
// and a per-frame command-buffer wrapper. kin forces the SPIR-V/Vulkan driver.
#include <kin/core/types.hpp>
#include <kin/renderer/texture.hpp>

#include "gpu_buffer.hpp"
#include "gpu_texture.hpp"

#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
struct KinVkContext;
struct KinVkOutput;
struct KinVkTimestamp;
struct KinVkRayOutput;
using NativeGpuRecorder = bool (*)(const KinVkContext*, const KinVkOutput*, void*);
using NativeRayRecorder = bool (*)(const KinVkContext*, const KinVkRayOutput*, void*);
#endif

namespace kin {
class Window;
class JobSystem;
struct CompressedImage;
}

namespace kin::gpu {

struct ClearColor {
    f32 r = 0.0f;
    f32 g = 0.0f;
    f32 b = 0.0f;
    f32 a = 1.0f;
};

struct GpuDeviceOptions {
    bool debug = false;
    SDL_GPUPresentMode present_mode = SDL_GPU_PRESENTMODE_VSYNC;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    bool native_ray_query = false;
#endif
};

std::string gpu_support_report();

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
// Renderer-thread token: cleanup is noexcept/idempotent and runs on final release or device teardown.
class NativeGpuResource {
public:
    ~NativeGpuResource() { close(); }
    NativeGpuResource(const NativeGpuResource&) = delete;
    NativeGpuResource& operator=(const NativeGpuResource&) = delete;
    void* get() const { return _resource.get(); }

private:
    friend class GpuDevice;
    friend class GpuFrame;
    NativeGpuResource(SDL_GPUDevice* device, std::shared_ptr<void> resource, void (*release)(void*) noexcept,
                      void (*submitted)(void*) noexcept)
        : _device(device), _resource(std::move(resource)), _release(release), _submitted(submitted) {}
    SDL_GPUDevice* _device;
    void close() noexcept {
        if (_resource) {
            _release(_resource.get());
            _resource.reset();
        }
    }
    std::shared_ptr<void> _resource;
    void (*_release)(void*) noexcept;
    void (*_submitted)(void*) noexcept;
};
#endif

class GpuFrame;

class GpuDevice {
public:
    explicit GpuDevice(Window& window, bool debug = false);
    GpuDevice(Window& window, GpuDeviceOptions options);
    ~GpuDevice();

    GpuDevice(const GpuDevice&) = delete;
    GpuDevice& operator=(const GpuDevice&) = delete;
    GpuDevice(GpuDevice&& other) noexcept; // the upload state is moved, not the mutex
    GpuDevice& operator=(GpuDevice&& other) noexcept = delete;

    GpuTexture create_render_texture(u32 width, u32 height,
                                     SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID);
    GpuTexture create_texture_from_rgba(const u8* pixels, u32 width, u32 height);
    // A 2D texture of `format` for `usage`, `samples` a pixel (3D views'
    // colour, depth and resolve targets).
    // `levels` > 1 makes a mip chain (written level by level through storage bindings, read with texelFetch).
    GpuTexture create_target(u32 width, u32 height, SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage,
                             SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1, u32 levels = 1);
    // As create_target, but a 2D array of `layers` (one pass renders into a
    // layer; a shader samples the array): cascaded shadow maps.
    GpuTexture create_target_array(u32 width, u32 height, u32 layers, SDL_GPUTextureFormat format,
                                   SDL_GPUTextureUsageFlags usage);
    // A sampled RGBA8 (UNORM) 2D array of `layers.size()` width x height pictures (tightly packed, a layer each), with
    // a mip chain of complete_mip_levels() levels generated on the GPU with the uploads: a material graph's maps past
    // its five slots. Not pooled.
    GpuTexture create_texture_array(u32 width, u32 height, std::span<const u8* const> layers);
    // A sampled RGBA16F 2D array (`volume` false: `slices` layers) or 3D texture (`volume`: `slices` deep) of width x
    // height texels a slice, filled from `halves` (four a texel, slice by slice, rows from the top): baked lighting's
    // pages and probes. Not pooled.
    GpuTexture create_half_texture(u32 width, u32 height, u32 slices, bool volume, std::span<const u16> halves);
    // A 3D texture of `format`, width x height x depth (the GI scene's voxels); its texels are not set.
    GpuTexture create_volume(u32 width, u32 height, u32 depth, SDL_GPUTextureFormat format,
                             SDL_GPUTextureUsageFlags usage);
    // A depth-stencil target of depth_stencil_format() (stencil clips).
    GpuTexture create_depth_stencil(u32 width, u32 height);
    // The depth-stencil format this device draws into, INVALID if none.
    SDL_GPUTextureFormat depth_stencil_format() const;
    // A sampled texture of `format` (`texel_bytes` per texel) filled from `pixels`,
    // or with zeros when null. RGBA8 textures can also be render targets.
    GpuTexture create_texture(const void* pixels, u32 width, u32 height, SDL_GPUTextureFormat format,
                              u32 texel_bytes, SDL_GPUTextureUsageFlags extra_usage = 0);
    // A sampled texture of a block-compressed `image` (image.valid()) with its own
    // mip chain, every level uploaded through the staging buffer; never given
    // generated mips (a block format is no render target). Pooled apart from the
    // other kinds. Null when the device cannot sample the format (most desktop
    // GPUs have no ASTC, some phones no BC). `decode_srgb`: as compressed_format.
    GpuTexture create_texture_compressed(const CompressedImage& image, bool decode_srgb = true);
    // The SDL_GPU format of a compressed TextureFormat; INVALID for the others.
    // `decode_srgb` false: an sRGB format's UNORM twin, the same blocks read
    // without decoding (a gamma pipeline's colour textures, which its shaders
    // decode where they need linear light).
    static SDL_GPUTextureFormat compressed_format(TextureFormat format, bool decode_srgb = true);
    // Uploads `pixels` (tightly packed, `texel_bytes` per texel) over the w x h
    // region at (x, y), ordered after the frames submitted before it. `whole`:
    // the region is the whole texture, so its storage may be cycled (a frame
    // still reading the old texels doesn't hold the upload up).
    void update_texture(SDL_GPUTexture* texture, u32 x, u32 y, u32 w, u32 h, const u8* pixels,
                        u32 texel_bytes = 4, bool whole = false);
    // Uploads `bytes` (from `data`, zeros when null, or written by `fill`) to a
    // buffer at `offset`, with the texture uploads. `cycle`: the whole buffer is
    // replaced and may get fresh storage.
    void upload_storage_buffer(SDL_GPUBuffer* buffer, u32 offset, u32 bytes, const void* data, bool cycle,
                               const std::function<void(std::span<u8>)>* fill = nullptr);
    // Several ranges of a buffer in one staged write, never cycled (the rest of the buffer is kept): `ranges` are (offset,
    // bytes) in the buffer, and `fill` writes them one after another into a span of their total. Like any upload it lands
    // after the work submitted before it and before the next frame: a draw recorded already, not yet submitted, sees it.
    void upload_storage_ranges(SDL_GPUBuffer* buffer, std::span<const std::array<u32, 2>> ranges,
                               const std::function<void(std::span<u8>)>& fill);
    // As update_texture, but `fill` writes the texels straight into the upload
    // memory (no copy). It must not call back into the device.
    void write_texture(SDL_GPUTexture* texture, u32 x, u32 y, u32 w, u32 h, u32 texel_bytes, bool whole,
                       const std::function<void(std::span<u8>)>& fill);
    // Texture uploads (create_texture, update_texture) are not submitted one by
    // one: each is recorded at once into a shared upload command buffer, which
    // goes to the GPU before the next submission (a frame, a read-back), so the
    // frame sees them. Recording at once keeps the order of uploads and draws:
    // a draw recorded before a cycled upload reads the old texels.
    void flush_uploads();
    void trim_upload_staging();
    // A copy of `source` (RGBA8) with a mip chain of complete_mip_levels() levels, made on the GPU
    // with the uploads (the copies before the frame that draws it).
    GpuTexture make_mipmapped(const GpuTexture& source);
    // Remakes a mipmapped texture's smaller levels from level 0, with the uploads. The texture must
    // have complete_mip_levels() levels or fewer: see there.
    void generate_mipmaps(SDL_GPUTexture* texture);
    // How many levels (level 0 included) of a width x height texture generate_mipmaps and
    // make_mipmapped can fill: down to the level where the shorter side is 1 (a 1024 x 512 picture:
    // 10 levels, the last 2 x 1). SDL_GenerateMipmapsForGPUTexture blits each level into the next with
    // an extent of `size >> level`, which is 0 for the shorter side one level past that, so an empty
    // blit: a longer chain (the 1 x 1 level of a 2:1 picture, as `max(width, height)` counts) would
    // keep whatever its memory held, and sampling it, as far-off or very blurred reads do, would
    // show that. Never make a mipmapped texture with more levels than this.
    static u32 complete_mip_levels(u32 width, u32 height);
    // Debug tool for reads of unwritten memory: with KIN_POISON_TEXTURES set (1: NaN in float
    // texels, white in 8-bit ones; 2: the largest finite half / 3e4 in floats), every texture
    // made by create_target, create_target_array and create_depth_stencil, and the 3D
    // renderer's own (environment) ones, is filled with that before its first use, through the
    // upload command buffer, so a texel read before anything wrote it shows up the same in
    // every run instead of whatever the memory held. KIN_POISON_BUFFERS=1 does the same (0xFF
    // bytes) for the buffers made by create_buffer with no data. Read on each call; unset, they cost one getenv.
    // `first_level`: skip the levels before it (a mip chain whose level 0 is about to be uploaded: the
    // upload cycles the texture, to fresh memory, so poison put there first would be lost).
    void poison_texture(SDL_GPUTexture* texture, SDL_GPUTextureFormat format, u32 width, u32 height, u32 layers, u32 levels,
                        SDL_GPUTextureUsageFlags usage, SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1, u32 first_level = 0);
    void poison_buffer(SDL_GPUBuffer* buffer, u32 bytes);
    // Big uploads copy their texels on these workers too (null: none).
    void set_job_system(JobSystem* jobs) { _jobs = jobs; }
    // Texture uploads recorded and command buffers submitted for them so far.
    std::pair<u64, u64> upload_counts() const { return {_uploads_staged, _upload_batches}; }
    std::pair<u64, u64> staging_stats() const { return {_staging ? _staging_size : 0u, _staging_allocations}; }
    // wait_idle() calls so far (the 3D renderer reports those inside a render).
    u64 idle_waits() const { return _idle_waits; }

    GpuBuffer create_buffer(SDL_GPUBufferUsageFlags usage, const void* data, u32 size);
    void upload_buffer(GpuBuffer& buffer, const void* data, u32 size);
    void upload_buffer(GpuFrame& frame, GpuBuffer& buffer, const void* data, u32 size);

    // Download `src` to tightly-packed RGBA8 (waits for the GPU). Returns false on
    // failure. Used by the backend's read_rgba.
    bool read_texture_rgba(const GpuTexture& src, std::vector<u8>& out_rgba);
    // A region of `src` (`texel_bytes` a texel), tightly packed (waits for the GPU).
    bool read_texture_region(const GpuTexture& src, u32 x, u32 y, u32 w, u32 h, u32 texel_bytes, std::vector<u8>& out);
    // A read under way (begin_read_texture_region): a command buffer of its own copies the region into `transfer` once
    // the GPU has done the work submitted before it, and `fence` signals when it has.
    struct PendingRead {
        SDL_GPUTransferBuffer* transfer = nullptr;
        SDL_GPUFence* fence = nullptr;
        u32 bytes = 0;
    };
    // Starts reading a region of `src`, as read_texture_region does, without waiting. False when it could not start.
    bool begin_read_texture_region(const GpuTexture& src, u32 x, u32 y, u32 w, u32 h, u32 texel_bytes,
                                   PendingRead& read);
    // Whether `read` has finished (`wait`: waits until it has): its pixels are then in `out` (empty when the GPU could
    // not copy them) and it is released. False while the GPU has yet to copy them.
    bool finish_read(PendingRead& read, std::vector<u8>& out, bool wait);
    // All of a 3D texture made by create_volume, `depth` slices of its width x height, tightly packed (waits for the GPU).
    bool read_volume(const GpuTexture& src, u32 depth, u32 texel_bytes, std::vector<u8>& out);
    // `bytes` of `src` from `offset` (waits for the GPU, on a fence of its own that it releases once signalled).
    bool read_buffer(SDL_GPUBuffer* src, u32 offset, u32 bytes, std::vector<u8>& out);

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    std::shared_ptr<NativeGpuResource> own_native(std::shared_ptr<void> resource, void (*release)(void*) noexcept,
                                                  void (*submitted)(void*) noexcept = nullptr);
    void retire_native(bool wait = false);
#endif
    GpuFrame begin_frame(bool acquire_swapchain = false);
    void clear_render_target(GpuFrame& frame, const GpuTexture& target, ClearColor color);
    void present_texture(GpuFrame& frame, const GpuTexture& texture,
                         SDL_GPUFilter filter = SDL_GPU_FILTER_NEAREST);
    void wait_idle();
    // When the first command buffer since the last call was submitted
    // (SDL_GetTicksNS), or 0 if none was; GPU frame timing starts frames there.
    u64 take_first_submit_ns() { return std::exchange(_first_submit_ns, 0); }

    SDL_GPUDevice* handle() const { return _device; }
    // The handle as textures hold it: null once the device is gone.
    const SharedDevice& shared() const { return _shared; }
    SDL_GPUTextureFormat swapchain_format() const { return _swapchain_format; }
    SDL_GPUPresentMode present_mode() const { return _present_mode; }
    // Not while a frame holds a swapchain image. Kept as it is if the window takes neither `asked` nor what stands in
    // for it.
    void set_present_mode(SDL_GPUPresentMode asked);
    const char* driver_name() const;

private:
    friend class GpuFrame;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    struct NativeSubmission {
        SDL_GPUFence* fence = nullptr;
        std::vector<std::shared_ptr<NativeGpuResource>> owners;
    };
    std::vector<NativeSubmission> _native_submissions;
    std::vector<std::weak_ptr<NativeGpuResource>> _native_resources;
#endif

    struct UploadSlice {
        SDL_GPUTransferBuffer* transfer = nullptr;
        u32 offset = 0;
    };

    UploadSlice stage_upload_data(const void* data, u32 size, u32 alignment);
    void release_upload_ring();

    // Copies `pixels` (or zeros, when null) to a transfer buffer and records the
    // upload to `texture`; or, with `fill`, lets it write the texels there.
    void stage_texture_upload(SDL_GPUTexture* texture, u32 x, u32 y, u32 w, u32 h, const void* pixels,
                              u32 texel_bytes, bool cycle,
                              const std::function<void(std::span<u8>)>* fill = nullptr);
    // Where an upload goes: a texture's region (of mip `level`), or a range of a buffer.
    struct UploadDestination {
        SDL_GPUTexture* texture = nullptr;
        u32 x = 0, y = 0, w = 0, h = 0;
        u32 level = 0;
        u32 layer = 0; // of a 2D array
        u32 z = 0;     // of a 3D texture
        bool blocks = false; // block-compressed texels, tightly packed: Vulkan wants a row length of 0 (or whole blocks)
        SDL_GPUBuffer* buffer = nullptr;
        u32 buffer_offset = 0;
        std::span<const std::array<u32, 2>> ranges; // upload_storage_ranges: the buffer's ranges, from consecutive staging
    };
    void stage_upload(const UploadDestination& to, u32 bytes, const void* pixels, bool cycle,
                      const std::function<void(std::span<u8>)>* fill);

    SDL_GPUDevice* _device = nullptr;
    SharedDevice _shared; // handed to textures; nulled on destruction
    SDL_Window* _window = nullptr;
    SDL_GPUTextureFormat _swapchain_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUPresentMode _present_mode = SDL_GPU_PRESENTMODE_VSYNC;
    SDL_GPUTransferBuffer* _upload_ring = nullptr;
    u32 _upload_ring_size = 0;
    u32 _upload_ring_offset = 0;
    u64 _first_submit_ns = 0;
    // Texture uploads: the command buffer and copy pass they are recorded into
    // (open until flush_uploads), and the staging buffer they share.
    std::mutex _uploads_mutex;
    // The thread inside a write_texture fill, which holds the mutex: an upload
    // from it would deadlock, so it is refused instead.
    std::atomic<std::thread::id> _filling{};
    void refuse_upload_inside_fill() const;
    void begin_upload_commands(); // the upload command buffer, acquired if needed
    void end_upload_pass();       // ends its copy pass (reopened by the next upload)
    // Clears `texture` (a render target) to zeros in the upload command buffer.
    void clear_texture(SDL_GPUTexture* texture, bool cycle);
    SDL_GPUCommandBuffer* _upload_commands = nullptr;
    SDL_GPUCopyPass* _upload_pass = nullptr;
    SDL_GPUTransferBuffer* _staging = nullptr;
    u32 _staging_used = 0;
    u32 _staging_size = 0;     // current or next capacity; initially uses the bulk-upload floor
    u32 _staging_recent_peak = 0, _staging_recent_batches = 0;
    u32 _staging_trim_target = 0;
    // A batch that filled the staging buffer is sent in parts: `_staging_overflow` marks the flush that sends one, and
    // `_staging_spilled` adds up the parts sent so far, so that the batch's whole need is known at its last flush.
    bool _staging_overflow = false;
    u64 _staging_spilled = 0;
    u64 _staging_allocations = 0;
    JobSystem* _jobs = nullptr;
    std::shared_ptr<GpuTexturePool> _texture_pool; // released sampled textures, for create_texture
    u64 _uploads_staged = 0;
    u64 _upload_batches = 0;
    u64 _idle_waits = 0;
};

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
// The same two read-only buffers used for raster area highlights. Empty for views without an exact area pass.
struct NativeRayArea {
    const GpuBuffer* ltc = nullptr;
    const GpuBuffer* emitters = nullptr;
    u32 count = 0;
};
#endif

class GpuFrame {
public:
    GpuFrame() = default;
    explicit GpuFrame(GpuDevice& device, bool acquire_swapchain = false);
    ~GpuFrame();

    GpuFrame(const GpuFrame&) = delete;
    GpuFrame& operator=(const GpuFrame&) = delete;
    GpuFrame(GpuFrame&& other) noexcept;
    GpuFrame& operator=(GpuFrame&& other) noexcept = delete;

    bool acquire_swapchain();
    void submit();
    // Submits and returns a fence that signals when the GPU has finished this
    // frame; release it with SDL_ReleaseGPUFence.
    SDL_GPUFence* submit_with_fence();
    void upload_buffer(GpuBuffer& buffer, const void* data, u32 size);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    bool record_timestamp(const std::shared_ptr<NativeGpuResource>& owner, const KinVkTimestamp&);
    bool record_native(const GpuTexture& output, const GpuTexture& depth, const GpuTexture& normals,
                       const std::shared_ptr<NativeGpuResource>& owner, NativeGpuRecorder recorder, bool cycle = true);
    bool retains_native(const std::shared_ptr<NativeGpuResource>& owner) const;
    // A probe list selects the three atlases. Without it, use depth, normals, optional glossy material, GI and
    // environment.
    bool record_native_rays(const GpuBuffer& rays, const GpuBuffer* list, const GpuTexture& first,
                            const GpuTexture& second, const GpuTexture* moments,
                            const std::shared_ptr<NativeGpuResource>& owner, NativeRayRecorder, bool cycle = true,
                            std::span<const SDL_GPUTextureSamplerBinding> maps = {},
                            std::span<const SDL_GPUTextureSamplerBinding> lighting = {}, NativeRayArea area = {});
#endif

    SDL_GPUCommandBuffer* command_buffer() const { return _command_buffer; }
    SDL_GPUTexture* swapchain_texture() const { return _swapchain_texture; }
    u32 swapchain_width() const { return _swapchain_width; }
    u32 swapchain_height() const { return _swapchain_height; }

private:
    GpuDevice* _device = nullptr;
    SDL_GPUCommandBuffer* _command_buffer = nullptr;
    SDL_GPUTexture* _swapchain_texture = nullptr;
    u32 _swapchain_width = 0;
    u32 _swapchain_height = 0;
    bool _submitted = false;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    bool _native_failed = false;
    std::vector<std::shared_ptr<NativeGpuResource>> _native_owners;
#endif
};

} // namespace kin::gpu
