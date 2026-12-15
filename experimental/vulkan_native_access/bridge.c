/* Modified by Kin: appended to the guarded SDL Vulkan translation unit.
 * Experimental internal entry points, deliberately outside SDL's dynamic API table. */
#include "bridge.h"

SDL_GPUDevice* kin_vk_create_device(bool debug, bool request_rt, const char* additional_extension) {
    /* A replacement SDL would have a different private ABI. Reject before accessing it. */
    const char* replacement = SDL_getenv("SDL_DYNAMIC_API");
    if (replacement && replacement[0]) {
        SDL_SetError("Kin Vulkan bridge cannot use SDL_DYNAMIC_API replacement");
        return NULL;
    }
    if (request_rt) {
        VkPhysicalDeviceVulkan12Features core = {0};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accel = {0};
        VkPhysicalDeviceRayQueryFeaturesKHR query = {0};
        core.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        core.bufferDeviceAddress = VK_TRUE;
        core.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        core.pNext = &accel;
        accel.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        accel.accelerationStructure = VK_TRUE;
        accel.pNext = &query;
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        query.rayQuery = VK_TRUE;
        const char* extensions[] = {"VK_KHR_acceleration_structure", "VK_KHR_ray_query",
                                    "VK_KHR_deferred_host_operations", additional_extension};
        SDL_GPUVulkanOptions options = {0};
        options.vulkan_api_version = VK_API_VERSION_1_2;
        options.feature_list = &core;
        options.device_extension_count = additional_extension ? 4 : 3;
        options.device_extension_names = extensions;
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, debug);
        SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan");
        SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &options);
        SDL_GPUDevice* device = SDL_CreateGPUDeviceWithProperties(props);
        /* Preserve the original untextured ray path on devices without descriptor indexing. */
        if (!device && !additional_extension) {
            SDL_ClearError();
            core.shaderSampledImageArrayNonUniformIndexing = VK_FALSE;
            device = SDL_CreateGPUDeviceWithProperties(props);
        }
        if (device)
            SDL_SetBooleanProperty(SDL_GetGPUDeviceProperties(device), "kin.vulkan.rt.maps",
                                   core.shaderSampledImageArrayNonUniformIndexing != VK_FALSE);
        SDL_DestroyProperties(props);
        if (device)
            return device;
        SDL_Log("Kin optional Vulkan RT initialization failed: %s; using baseline", SDL_GetError());
        SDL_ClearError();
    }
    return SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, debug, "vulkan");
}

bool kin_vk_context(SDL_GPUDevice* device, Uint32 abi, KinVkContext* out) {
    if (out)
        SDL_zero(*out);
    const char* replacement = SDL_getenv("SDL_DYNAMIC_API");
    if (replacement && replacement[0])
        return SDL_SetError("Kin Vulkan bridge cannot use SDL_DYNAMIC_API replacement");
    if (!device || !out || abi != KIN_VK_BRIDGE_ABI || SDL_strcmp(SDL_GetGPUDeviceDriver(device), "vulkan") != 0 ||
        !SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(device), "kin.vulkan.rt.enabled", false)) {
        return SDL_SetError("Kin Vulkan bridge unavailable or ABI mismatch");
    }
    VulkanRenderer* renderer = (VulkanRenderer*)device->driverData;
    out->abi = abi;
    out->instance = renderer->instance;
    out->physical_device = renderer->physicalDevice;
    out->device = renderer->logicalDevice;
    out->instance_proc = vkGetInstanceProcAddr;
    out->device_proc = renderer->vkGetDeviceProcAddr;
    out->queue_family_index = renderer->queueFamilyIndex;
    return true;
}

bool kin_vk_timestamp(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands, const KinVkTimestamp* timestamp) {
    KinVkContext context;
    if (!kin_vk_context(device, KIN_VK_BRIDGE_ABI, &context))
        return false;
    if (!commands || !timestamp || !timestamp->pool || timestamp->reset_count > 16)
        return SDL_SetError("Kin Vulkan timestamp missing/invalid binding");
    VulkanCommandBuffer* cmd = (VulkanCommandBuffer*)commands;
    if (cmd->kinSubmitted || cmd->swapchainRequested || cmd->common.device != device ||
        cmd->renderer != (VulkanRenderer*)device->driverData || cmd->kinPass != 0)
        return SDL_SetError("Kin Vulkan timestamp invalid command state");
    PFN_vkCmdResetQueryPool reset = (PFN_vkCmdResetQueryPool)context.device_proc(context.device, "vkCmdResetQueryPool");
    PFN_vkCmdWriteTimestamp write = (PFN_vkCmdWriteTimestamp)context.device_proc(context.device, "vkCmdWriteTimestamp");
    if (!reset || !write)
        return SDL_SetError("Kin Vulkan timestamp functions unavailable");
    if (timestamp->reset_count)
        reset(cmd->commandBuffer, timestamp->pool, timestamp->reset_first, timestamp->reset_count);
    write(cmd->commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamp->pool, timestamp->query);
    return true;
}

bool kin_vk_record(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands, SDL_GPUTexture* output, SDL_GPUTexture* depth,
                   SDL_GPUTexture* normals, bool cycle, KinVkRecorder recorder, void* user) {
    KinVkContext context;
    if (!kin_vk_context(device, KIN_VK_BRIDGE_ABI, &context))
        return false;
    if (!commands || !output || !depth || !normals || !recorder)
        return SDL_SetError("Kin Vulkan bridge missing binding");
    VulkanCommandBuffer* cmd = (VulkanCommandBuffer*)commands;
    VulkanTextureContainer* texture = (VulkanTextureContainer*)output;
    const SDL_GPUTextureCreateInfo* info = &texture->header.info;
    if (cmd->kinSubmitted || cmd->swapchainRequested || cmd->common.device != device ||
        cmd->renderer != (VulkanRenderer*)device->driverData || cmd->kinPass != 0 ||
        info->type != SDL_GPU_TEXTURETYPE_2D || info->format != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ||
        info->num_levels != 1 || info->layer_count_or_depth != 1 || info->sample_count != SDL_GPU_SAMPLECOUNT_1 ||
        !(info->usage & SDL_GPU_TEXTUREUSAGE_SAMPLER) || !(info->usage & SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
        return SDL_SetError("Kin Vulkan bridge invalid pass or output descriptor");
    }
    VulkanTextureContainer* inputs[2] = {(VulkanTextureContainer*)depth, (VulkanTextureContainer*)normals};
    const SDL_GPUTextureFormat formats[2] = {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT};
    for (Uint32 i = 0; i < 2; ++i) {
        const SDL_GPUTextureCreateInfo* input = &inputs[i]->header.info;
        if ((SDL_GPUTexture*)inputs[i] == output || input->format != formats[i] ||
            input->type != SDL_GPU_TEXTURETYPE_2D || input->num_levels != 1 || input->layer_count_or_depth != 1 ||
            input->sample_count != SDL_GPU_SAMPLECOUNT_1 || input->width != info->width ||
            input->height != info->height || !(input->usage & SDL_GPU_TEXTUREUSAGE_SAMPLER))
            return SDL_SetError("Kin Vulkan bridge invalid depth/normal input");
    }
    /* Raster/transfer passes return sampled images to their default shader-read layout.
     * Resolve and pin each backing now; never cache the container's active native view. */
    for (Uint32 i = 0; i < 2; ++i)
        VULKAN_INTERNAL_TrackTexture(cmd, inputs[i]->activeTexture);
    /* Reuse SDL's prepare/cycle/track/transition implementation. No SDL compute pipeline is bound. */
    SDL_GPUStorageTextureReadWriteBinding binding = {0};
    binding.texture = output;
    binding.cycle = cycle;
    VULKAN_BeginComputePass(commands, &binding, 1, NULL, 0);
    KinVkOutput resolved = {cmd->commandBuffer,
                            cmd->readWriteComputeStorageTextureViewBindings[0],
                            info->width,
                            info->height,
                            inputs[0]->activeTexture->fullView,
                            inputs[1]->activeTexture->fullView};
    bool result = recorder(&context, &resolved, user);
    /* This also clears SDL's compute pipeline/descriptor caches. The next raster pass rebinds state. */
    VULKAN_EndComputePass(commands);
    return result;
}

void kin_vk_retain_fence(SDL_GPUFence* fence) {
    SDL_AtomicIncRef(&((VulkanFenceHandle*)fence)->referenceCount);
}

bool kin_vk_record_rays(SDL_GPUDevice* device, SDL_GPUCommandBuffer* commands, SDL_GPUBuffer* rays,
                        SDL_GPUBuffer* list, SDL_GPUTexture* first, SDL_GPUTexture* second,
                        SDL_GPUTexture* moments, bool cycle, const SDL_GPUTextureSamplerBinding* maps,
                        Uint32 map_count, const SDL_GPUTextureSamplerBinding* lighting, SDL_GPUBuffer* const* area,
                        KinVkRayRecorder recorder, void* user) {
    KinVkContext context;
    if (!kin_vk_context(device, KIN_VK_BRIDGE_ABI, &context))
        return false;
    const bool reflection = !list;
    if (!commands || !rays || rays == list || !first || !second || !recorder || (list && !moments))
        return SDL_SetError("Kin ray bridge missing/aliased binding");
    VulkanCommandBuffer* cmd = (VulkanCommandBuffer*)commands;
    if (cmd->kinSubmitted || cmd->swapchainRequested || cmd->kinPass != 0 || cmd->common.device != device ||
        cmd->renderer != (VulkanRenderer*)device->driverData)
        return SDL_SetError("Kin ray bridge invalid command state");
    VulkanBufferContainer* output = (VulkanBufferContainer*)rays;
    VulkanBufferContainer* input = (VulkanBufferContainer*)list;
    if (!(output->activeBuffer->usage & SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE) ||
        (!cycle && !(output->activeBuffer->usage & SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ)) ||
        (input && !(input->activeBuffer->usage & SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ)) ||
        (reflection && (cycle || !(output->activeBuffer->usage & SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ))))
        return SDL_SetError("Kin ray bridge invalid buffer usage");
    VulkanTextureContainer* textures[3] = {(VulkanTextureContainer*)first, (VulkanTextureContainer*)second,
                                           (VulkanTextureContainer*)moments};
    const SDL_GPUTextureCreateInfo* p = &textures[0]->header.info;
    const Uint32 count = moments ? 3 : 2;
    for (Uint32 i = 0; i < count; ++i) {
        const SDL_GPUTextureCreateInfo* info = &textures[i]->header.info;
        const SDL_GPUTextureFormat format = reflection
            ? (i == 0 ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT :
               i == 2 ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM : SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT)
            : (i == 2 ? SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT : SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        // TAA packs velocity after the same two octahedral normal channels.
        const bool velocity = reflection && i == 1 && info->format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        if (info->type != (reflection ? SDL_GPU_TEXTURETYPE_2D : SDL_GPU_TEXTURETYPE_3D) || info->num_levels != 1 ||
            info->sample_count != SDL_GPU_SAMPLECOUNT_1 || !(info->usage & SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
            (info->format != format && !velocity) || (reflection && moments && i == 1 && !velocity) ||
            (reflection && (info->layer_count_or_depth != 1 || info->width != p->width || info->height != p->height)))
            return SDL_SetError("Kin ray bridge invalid sampled input");
    }
    VkDescriptorBufferInfo area_buffers[2];
    if (area) {
        if (!reflection || area[0] == area[1])
            return SDL_SetError("Kin ray bridge unexpected or aliased area buffers");
        for (Uint32 i = 0; i < 2; ++i) {
            VulkanBufferContainer* buffer = (VulkanBufferContainer*)area[i];
            if (!buffer || area[i] == rays || !(buffer->activeBuffer->usage & SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ))
                return SDL_SetError("Kin ray bridge invalid area buffer");
        }
    }
    VkDescriptorImageInfo light_images[KIN_VK_REFLECTION_TEXTURES];
    if (reflection != (lighting != NULL))
        return SDL_SetError("Kin ray bridge missing or unexpected reflection lighting");
    for (Uint32 i = 0; reflection && i < KIN_VK_REFLECTION_TEXTURES; ++i) {
        VulkanTextureContainer* t = (VulkanTextureContainer*)lighting[i].texture;
        VulkanSampler* s = (VulkanSampler*)lighting[i].sampler;
        const SDL_GPUTextureType type = i < 3 ? SDL_GPU_TEXTURETYPE_3D :
                                        i == 3 ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D;
        if (!t || !s || t->header.info.type != type || t->header.info.sample_count != SDL_GPU_SAMPLECOUNT_1 ||
            !(t->header.info.usage & SDL_GPU_TEXTUREUSAGE_SAMPLER))
            return SDL_SetError("Kin ray bridge invalid reflection lighting texture");
        light_images[i] = (VkDescriptorImageInfo){s->sampler, t->activeTexture->fullView,
                                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    VkDescriptorImageInfo images[KIN_VK_PROBE_MAPS];
    if (map_count > KIN_VK_PROBE_MAPS || (map_count && !maps))
        return SDL_SetError("Kin probe material binding limit");
    for (Uint32 i = 0; i < map_count; ++i) {
        VulkanTextureContainer* t = (VulkanTextureContainer*)maps[i].texture;
        VulkanSampler* s = (VulkanSampler*)maps[i].sampler;
        if (!t || !s || t->header.info.type != SDL_GPU_TEXTURETYPE_2D ||
            t->header.info.sample_count != SDL_GPU_SAMPLECOUNT_1 ||
            !(t->header.info.usage & SDL_GPU_TEXTUREUSAGE_SAMPLER))
            return SDL_SetError("Kin ray bridge invalid material map");
        images[i] = (VkDescriptorImageInfo){s->sampler, t->activeTexture->fullView,
                                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    for (Uint32 i = 1; !reflection && i < count; ++i) {
        const SDL_GPUTextureCreateInfo* a = &textures[i]->header.info;
        const Uint32 tile = i == 1 ? 8 : 16;
        // Irradiance has one, two (steady light), or four (two lamp groups) 8x8 tiles.
        const bool split = i == 1 && a->width == p->width * 16;
        const bool valid_height = a->height == p->height * tile || (split && a->height == p->height * 16);
        if ((SDL_GPUTexture*)textures[i] == first || second == moments ||
            (!split && a->width != p->width * tile) || !valid_height ||
            a->layer_count_or_depth != p->layer_count_or_depth)
            return SDL_SetError("Kin ray bridge atlas extent mismatch");
    }
    for (Uint32 i = 0; i < count; ++i)
        VULKAN_INTERNAL_TrackTexture(cmd, textures[i]->activeTexture);
    for (Uint32 i = 0; i < map_count; ++i) {
        VULKAN_INTERNAL_TrackTexture(cmd, ((VulkanTextureContainer*)maps[i].texture)->activeTexture);
        VULKAN_INTERNAL_TrackSampler(cmd, (VulkanSampler*)maps[i].sampler);
    }
    for (Uint32 i = 0; reflection && i < KIN_VK_REFLECTION_TEXTURES; ++i) {
        VULKAN_INTERNAL_TrackTexture(cmd, ((VulkanTextureContainer*)lighting[i].texture)->activeTexture);
        VULKAN_INTERNAL_TrackSampler(cmd, (VulkanSampler*)lighting[i].sampler);
    }
    const SDL_GPUStorageBufferReadWriteBinding binding = {rays, cycle};
    VULKAN_BeginComputePass(commands, NULL, 0, &binding, 1);
    if (list)
        VULKAN_BindComputeStorageBuffers(commands, 0, &list, 1);
    if (area) {
        VULKAN_BindComputeStorageBuffers(commands, 0, area, 2);
        for (Uint32 i = 0; i < 2; ++i)
            area_buffers[i] = (VkDescriptorBufferInfo){cmd->readOnlyComputeStorageBufferBindings[i], 0,
                                                       cmd->readOnlyComputeStorageBuffers[i]->size};
    }
    const KinVkRayOutput resolved = {cmd->commandBuffer,
                                     cmd->readWriteComputeStorageBufferBindings[0],
                                     list ? cmd->readOnlyComputeStorageBufferBindings[0] : VK_NULL_HANDLE,
                                     cmd->readWriteComputeStorageBuffers[0]->size,
                                     input ? input->activeBuffer->size : 0,
                                     textures[0]->activeTexture->fullView,
                                     textures[1]->activeTexture->fullView,
                                     moments ? textures[2]->activeTexture->fullView : VK_NULL_HANDLE,
                                     p->width,
                                     p->height,
                                     p->layer_count_or_depth, images, map_count, reflection ? light_images : NULL,
                                     area ? area_buffers : NULL};
    const bool result = recorder(&context, &resolved, user);
    VULKAN_EndComputePass(commands);
    return result;
}
