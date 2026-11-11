"""Guarded experiment on Kin's generated SDL TU, never the dependency checkout."""
import hashlib
from pathlib import Path
import sys

original, generated = map(Path, sys.argv[1:])
raw = original.read_text().replace('\r\n', '\n')
if hashlib.sha256(raw.encode()).hexdigest() != 'c1bd7422338abac65a32290e9a235d3484716385eb6e0927f4d87adae0250a0c':
    raise SystemExit('Native bridge requires reviewed SDL release-3.4.10; review before upgrading')
code = generated.read_text()

def replace(before, after):
    global code
    if code.count(before) != 1:
        raise SystemExit(f'Native bridge patch expected one occurrence: {before[:100]}')
    code = code.replace(before, after)

replace('VkPhysicalDeviceVulkan13Features desiredVulkan13DeviceFeatures;', '''VkPhysicalDeviceVulkan13Features desiredVulkan13DeviceFeatures;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR kinAccel;
    VkPhysicalDeviceRayQueryFeaturesKHR kinQuery;''')
replace('features->additionalDeviceExtensionCount = options->device_extension_count;', '''
            features->kinAccel.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
            features->kinQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
            for (VkBaseOutStructure *next = options->feature_list; next; next = next->pNext) {
                if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR)
                    features->kinAccel.accelerationStructure = ((VkPhysicalDeviceAccelerationStructureFeaturesKHR *)next)->accelerationStructure;
                if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR)
                    features->kinQuery.rayQuery = ((VkPhysicalDeviceRayQueryFeaturesKHR *)next)->rayQuery;
            }
            features->additionalDeviceExtensionCount = options->device_extension_count;''')
replace('''    bool supportsAllFeatures = true;

    int minorVersion''', '''    bool supportsAllFeatures = true;
    if (features->kinAccel.accelerationStructure || features->kinQuery.rayQuery) {
        if (features->desiredApiVersion < VK_API_VERSION_1_2) return false;
        VkPhysicalDeviceFeatures2 root = {0};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accel = {0};
        VkPhysicalDeviceRayQueryFeaturesKHR query = {0};
        root.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        accel.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        root.pNext = &accel;
        accel.pNext = &query;
        renderer->vkGetPhysicalDeviceFeatures2(physicalDevice, &root);
        if ((features->kinAccel.accelerationStructure && !accel.accelerationStructure) ||
            (features->kinQuery.rayQuery && !query.rayQuery)) return false;
    }

    int minorVersion''')
replace('''deviceCreateInfo.enabledExtensionCount = GetDeviceExtensionCount(
        &renderer->supports);''', '''deviceCreateInfo.enabledExtensionCount = GetDeviceExtensionCount(
        &renderer->supports) + features->additionalDeviceExtensionCount;''')
replace('''    CreateDeviceExtensionArray(&renderer->supports, deviceExtensions);
    deviceCreateInfo.ppEnabledExtensionNames''', '''    CreateDeviceExtensionArray(&renderer->supports, deviceExtensions);
    Uint32 kinCount = GetDeviceExtensionCount(&renderer->supports);
    for (Uint32 i = 0; i < features->additionalDeviceExtensionCount; ++i) {
        bool duplicate = false;
        for (Uint32 j = 0; j < kinCount; ++j)
            duplicate |= SDL_strcmp(deviceExtensions[j], features->additionalDeviceExtensionNames[i]) == 0;
        if (!duplicate) deviceExtensions[kinCount++] = features->additionalDeviceExtensionNames[i];
    }
    deviceCreateInfo.enabledExtensionCount = kinCount;
    deviceCreateInfo.ppEnabledExtensionNames''')
replace('''            features->desiredVulkan13DeviceFeatures.pNext = NULL;''', '''            features->desiredVulkan13DeviceFeatures.pNext = NULL;
            if (features->kinAccel.accelerationStructure || features->kinQuery.rayQuery) {
                features->kinAccel.pNext = &features->kinQuery;
                features->kinQuery.pNext = NULL;
                if (minor > 2) features->desiredVulkan13DeviceFeatures.pNext = &features->kinAccel;
                else features->desiredVulkan12DeviceFeatures.pNext = &features->kinAccel;
            }''')
replace('''    // FIXME: just move this into this function
    result = (SDL_GPUDevice *)''', '''    SDL_SetBooleanProperty(renderer->props, "kin.vulkan.rt.enabled",
        features.kinAccel.accelerationStructure && features.kinQuery.rayQuery &&
        features.desiredVulkan12DeviceFeatures.bufferDeviceAddress);
    // FIXME: just move this into this function
    result = (SDL_GPUDevice *)''')
code += '\n/* Modified by Kin: experimental native Vulkan bridge. */\n#include "bridge.c"\n'
generated.write_text(code)
