#pragma once
/* Internal experiment ABI. Only bridge.c may inspect SDL private structures. */
#include <SDL3/SDL.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#ifdef __cplusplus
extern "C" {
#endif
#define KIN_VK_BRIDGE_ABI 12
#define KIN_VK_REFLECTION_TEXTURES 5
#define KIN_VK_PROBE_MAPS 255
typedef struct KinVkContext {
    Uint32 abi;
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    PFN_vkGetInstanceProcAddr instance_proc;
    PFN_vkGetDeviceProcAddr device_proc;
    Uint32 queue_family_index;
} KinVkContext;
typedef struct KinVkTimestamp {
    VkQueryPool pool;
    Uint32 query, reset_count, reset_first; /* Optional slice reset before its first timestamp. */
} KinVkTimestamp;
/* Internal timestamp-only recording, outside SDL passes and before swapchain acquisition.
 * Caller pins the query pool through submission/cancellation using GpuFrame ownership. */
bool kin_vk_timestamp(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands, const KinVkTimestamp* timestamp);
typedef struct KinVkOutput {
    VkCommandBuffer commands;
    VkImageView view; /* Resolved current backing; valid only during callback. GENERAL layout. */
    Uint32 width, height;
    VkImageView depth_view, normals_view; /* SHADER_READ_ONLY_OPTIMAL; current backings. */
} KinVkOutput;
typedef bool (*KinVkRecorder)(const KinVkContext*, const KinVkOutput*, void*);
typedef struct KinVkRayOutput {
    VkCommandBuffer commands;
    VkBuffer rays, list;
    VkDeviceSize ray_bytes, list_bytes;
    VkImageView first, second, moments; /* probe atlases or depth, normals and optional material, callback-only */
    Uint32 width, height, depth;
    const VkDescriptorImageInfo* maps; /* callback-only sampler/image pairs */
    Uint32 map_count;
    /* Reflections only, in binding order: three GI volumes, specular array and irradiance. */
    const VkDescriptorImageInfo* lighting;
    const VkDescriptorBufferInfo* area; /* Optional reflection LTC tables and current emitters, callback only. */
} KinVkRayOutput;
typedef bool (*KinVkRayRecorder)(const KinVkContext*, const KinVkRayOutput*, void*);
/* Storage output with either three sampled GI atlases and list, or D32F/RG16F prepass
 * inputs with list null for reflections. Glossy reflections have RGBA16F normals with velocity
 * and use moments for an RGBA8 material attachment. No cycling for reflections.
 * Adaptive state shares an uncycled output buffer; SDL tracks its read/write dependencies.
 * Every resolved backing is pinned through submission. */
bool kin_vk_record_rays(SDL_GPUDevice*, SDL_GPUCommandBuffer*, SDL_GPUBuffer* rays, SDL_GPUBuffer* list,
                          SDL_GPUTexture* first, SDL_GPUTexture* second, SDL_GPUTexture* moments, bool cycle,
                          const SDL_GPUTextureSamplerBinding* maps, Uint32 map_count,
                          const SDL_GPUTextureSamplerBinding* lighting, SDL_GPUBuffer* const* area, KinVkRayRecorder, void*);
/* Try RT, then baseline; no RT capability is published on fallback. */
SDL_GPUDevice* kin_vk_create_device(bool debug, bool request_rt, const char* additional_extension);
bool kin_vk_context(SDL_GPUDevice* device, Uint32 abi, KinVkContext* out);
/* Caller owns native resources through the submission fence, or completed cancellation.
 * Output must belong to device. This bounded proof accepts one RGBA8 2D storage/sampler output.
 * Depth/normals are matching sampled D32F/RG16F, single-level 2D inputs; no aliasing.
 * No active SDL pass or acquired swapchain image. False after callback invocation may leave partial commands recorded.
 * Callback must not throw, submit, mutate SDL state, or retain resolved backing handles. */
bool kin_vk_record(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands, SDL_GPUTexture* output, SDL_GPUTexture* depth,
                   SDL_GPUTexture* normals, bool cycle, KinVkRecorder recorder, void* user);
/* Internal: additional caller reference to a fence produced by this bridge device. */
void kin_vk_retain_fence(SDL_GPUFence* fence);
#ifdef __cplusplus
}
#endif
