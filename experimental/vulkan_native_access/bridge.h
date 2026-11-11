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
#define KIN_VK_BRIDGE_ABI 1
typedef struct KinVkContext {
    Uint32 abi;
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    PFN_vkGetInstanceProcAddr instance_proc;
    PFN_vkGetDeviceProcAddr device_proc;
} KinVkContext;
typedef struct KinVkOutput {
    VkCommandBuffer commands;
    VkImageView view; /* Resolved current backing; valid only during callback. GENERAL layout. */
    Uint32 width, height;
} KinVkOutput;
typedef bool (*KinVkRecorder)(const KinVkContext*, const KinVkOutput*, void*);
/* Try RT, then baseline; no RT capability is published on fallback. */
SDL_GPUDevice* kin_vk_create_device(bool debug, bool request_rt, const char* additional_extension);
bool kin_vk_context(SDL_GPUDevice* device, Uint32 abi, KinVkContext* out);
/* Caller owns native resources through the submission fence, or completed cancellation.
 * Output must belong to device. This bounded proof accepts one RGBA8 2D storage/sampler output.
 * No active SDL pass. False after callback invocation may leave partial commands recorded.
 * Callback must not throw, submit, mutate SDL state, or retain resolved backing handles. */
bool kin_vk_record(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands, SDL_GPUTexture* output, bool cycle,
                   KinVkRecorder recorder, void* user);
#ifdef __cplusplus
}
#endif
