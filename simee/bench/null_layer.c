// A Vulkan layer that drops command recording, graphics pipeline creation and descriptor updates.
// With it over lavapipe the renderer starts and allocates as usual, but the host driver's share of
// the work is close to nothing, so what is left is gfxstream's own transport and decoding.
#include <string.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define EXPORT __attribute__((visibility("default")))

// One layer sits between the loader's trampolines and terminators, so every instance and device
// has the same next functions.
static PFN_vkGetInstanceProcAddr next_gipa;
static PFN_vkGetDeviceProcAddr next_gdpa;

static void nop(void) {}

static VkResult null_pipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                               const VkGraphicsPipelineCreateInfo* infos,
                               const VkAllocationCallbacks* alloc, VkPipeline* out) {
    static uintptr_t handle = 0x1000;
    (void)device, (void)cache, (void)infos, (void)alloc;
    for (uint32_t i = 0; i < count; i++) {
        out[i] = (VkPipeline)__atomic_add_fetch(&handle, 16, __ATOMIC_RELAXED);
    }
    return VK_SUCCESS;
}

static PFN_vkVoidFunction get_device_proc(VkDevice device, const char* name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)get_device_proc;
    PFN_vkVoidFunction next = next_gdpa(device, name);
    if (!next) return NULL;
    if (!strcmp(name, "vkCreateGraphicsPipelines")) return (PFN_vkVoidFunction)null_pipelines;
    // Only pipelines made above exist: gfxstream's own compositor, which makes compute pipelines,
    // isn't used headless.
    if (!strncmp(name, "vkCmd", 5) || !strcmp(name, "vkDestroyPipeline") ||
        !strcmp(name, "vkUpdateDescriptorSets")) {
        return nop;
    }
    return next;
}

static VkResult create_instance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc,
                                VkInstance* instance) {
    VkLayerInstanceCreateInfo* link = (VkLayerInstanceCreateInfo*)info->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                     link->function == VK_LAYER_LINK_INFO)) {
        link = (VkLayerInstanceCreateInfo*)link->pNext;
    }
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    return ((PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance"))(info, alloc, instance);
}

static VkResult create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
                              const VkAllocationCallbacks* alloc, VkDevice* device) {
    VkLayerDeviceCreateInfo* link = (VkLayerDeviceCreateInfo*)info->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                     link->function == VK_LAYER_LINK_INFO)) {
        link = (VkLayerDeviceCreateInfo*)link->pNext;
    }
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    return ((PFN_vkCreateDevice)gipa(NULL, "vkCreateDevice"))(physical, info, alloc, device);
}

static PFN_vkVoidFunction get_instance_proc(VkInstance instance, const char* name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)get_instance_proc;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)create_instance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)create_device;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)get_device_proc;
    return next_gipa ? next_gipa(instance, name) : NULL;
}

EXPORT VkResult vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* version) {
    version->loaderLayerInterfaceVersion = 2;
    version->pfnGetInstanceProcAddr = get_instance_proc;
    version->pfnGetDeviceProcAddr = get_device_proc;
    version->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
