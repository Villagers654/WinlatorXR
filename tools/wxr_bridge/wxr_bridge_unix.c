/*
 * Copyright (C) 2024-2026 WinlatorXR
 *
 * This file is part of WinlatorXR.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/* Native half of the bridge, loaded by Wine into the game's process.
 *
 * Wine 11 exports a D3D11 shared texture as a DxgkSharedResource NT handle,
 * whose wineserver object has no fd of its own; the D3DKMT resource behind it
 * does. d3dkmt_object_open is the request win32u itself uses to reach that
 * resource, so the fd comes from there. This ties the bridge to one wineserver
 * protocol (the installed Proton 11.0-2 build) -- deliberate, since PC VR pins
 * the Proton build.
 *
 * The fd is the driver's opaque fd, importable only by the same driver, so a
 * relay device on the same Turnip imports it and copies it into an
 * AHardwareBuffer, which the app process can import on any driver.
 * When the Windows driver cannot share that texture (notably WoW64), the
 * guest maps a staging texture and UPLOAD writes the same kind of buffer.
 */

#include <dlfcn.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <android/hardware_buffer.h>

#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "winternl.h"
#undef WIN32_NO_STATUS
#include "ntstatus.h"
#include "wine/server.h"
#include "wine/unixlib.h"

#include "wxr_bridge.h"
#include "direct.h"   /* app/src/main/cpp/xr: the app side of the socket */

#define MAX_LAYERS WXR_DIRECT_MAX_LAYERS
#define MAX_SLOTS WXR_DIRECT_MAX_SLOTS
_Static_assert(WXR_BRIDGE_MAX_VIEWS == WXR_DIRECT_MAX_VIEWS && WXR_BRIDGE_MAX_QUADS == WXR_DIRECT_MAX_QUADS,
               "bridge and socket layer counts must agree");

static struct {
    void* library;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkFormatFeatureFlags rgba_features;
    VkCommandPool pool;
    int sock;                   /* connection to the app, or -1 */
    bool initialized;
    bool async_copy;
    bool format_list;
} g = { .sock = -1 };

struct destination {
    AHardwareBuffer* buffer;
    VkImage image;
    VkDeviceMemory memory;
};

static struct slot {
    VkImage src;
    VkDeviceMemory src_memory;
    struct destination dst[MAX_LAYERS];   /* one per eye */
    uint32_t id, width, height, layers;
    uint32_t row_bytes;                  /* unpadded size of a guest upload row */
    uint32_t uploaded, in_use, orphaned;  /* layer masks for upload and consumer ownership */
    bool retired;                         /* waiting on a final GPU copy */
    VkFormat format;
    VkSemaphore done[MAX_LAYERS];      /* PRESENT's copy signals it; exported to the app as a sync fd */
} g_slots[MAX_SLOTS];

/* The ID includes a generation. Reusing an index can never silently retarget
 * a frame that was queued before the old swapchain was destroyed. */
static struct slot* find_slot(uint32_t id)
{
    struct slot* s = &g_slots[id % MAX_SLOTS];
    return s->layers && !s->retired && s->id == id ? s : NULL;
}

#define VK_FN(name) static PFN_##name p##name
VK_FN(vkGetInstanceProcAddr);
VK_FN(vkCreateInstance);
VK_FN(vkEnumeratePhysicalDevices);
VK_FN(vkDestroyInstance);
VK_FN(vkGetPhysicalDeviceExternalSemaphoreProperties);
VK_FN(vkGetPhysicalDeviceFormatProperties);
VK_FN(vkGetPhysicalDeviceProperties);
VK_FN(vkGetPhysicalDeviceQueueFamilyProperties);
VK_FN(vkGetPhysicalDeviceMemoryProperties);
VK_FN(vkEnumerateDeviceExtensionProperties);
VK_FN(vkCreateDevice);
VK_FN(vkGetDeviceProcAddr);
VK_FN(vkDestroyDevice);
VK_FN(vkDestroySemaphore);
VK_FN(vkDestroyImage);
VK_FN(vkFreeMemory);
VK_FN(vkGetDeviceQueue);
VK_FN(vkCreateCommandPool);
VK_FN(vkAllocateCommandBuffers);
VK_FN(vkFreeCommandBuffers);
VK_FN(vkBeginCommandBuffer);
VK_FN(vkEndCommandBuffer);
VK_FN(vkCmdPipelineBarrier);
VK_FN(vkCmdCopyImage);
VK_FN(vkCmdBlitImage);
VK_FN(vkResetFences);
VK_FN(vkResetCommandBuffer);
VK_FN(vkQueueSubmit);
VK_FN(vkCreateFence);
VK_FN(vkCreateSemaphore);
VK_FN(vkGetSemaphoreFdKHR);
VK_FN(vkWaitForFences);
VK_FN(vkDestroyFence);
VK_FN(vkCreateImage);
VK_FN(vkGetImageMemoryRequirements);
VK_FN(vkAllocateMemory);
VK_FN(vkBindImageMemory);
VK_FN(vkGetAndroidHardwareBufferPropertiesANDROID);

static int fail(char* message, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, 256, fmt, args);
    va_end(args);
    return -1;
}

static int app_send_buffer(struct slot* s, uint32_t layer);
static int app_send(const void* data, size_t size, const int* fds, int fd_count);

/* ------------------------------------------------ NT handle -> host fd */

static int shared_handle_to_fd(HANDLE shared, char* message)
{
    NTSTATUS status;
    HANDLE object = 0;
    unsigned int global = 0, runtime_size = 0;
    int fd = -1;

    SERVER_START_REQ( d3dkmt_object_open )
    {
        req->type = D3DKMT_RESOURCE;
        req->global = 0;
        req->handle = wine_server_obj_handle( shared );
        status = wine_server_call( req );
        object = wine_server_ptr_handle( reply->handle );
        global = reply->global;
        runtime_size = reply->runtime_size;
    }
    SERVER_END_REQ;
    if (status) {
        fail(message, "d3dkmt_object_open failed, status %#x", (unsigned)status);
        return -1;
    }

    status = wine_server_handle_to_fd( object, GENERIC_ALL, &fd, NULL );
    NtClose( object );
    if (status) {
        /* An all-zero reply here means the request number does not match the installed wineserver. */
        fail(message, "wine_server_handle_to_fd failed, status %#x (open gave handle %p global %#x runtime %u)",
             (unsigned)status, object, global, runtime_size);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------- relay device */

static uint32_t pick_memory_type(uint32_t bits, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties props;
    uint32_t i;
    pvkGetPhysicalDeviceMemoryProperties(g.gpu, &props);
    for (i = 0; i < props.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    for (i = 0; i < props.memoryTypeCount; i++)
        if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

static int init_gpu(char* message)
{
    const char* extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
    };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo instance_info = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkPhysicalDeviceProperties props;
    VkFormatProperties rgba;
    VkQueueFamilyProperties* families;
    VkExtensionProperties* available;
    uint32_t count = 1, family_count = 0, available_count = 0, i, j;
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo device_info = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkCommandPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkResult result;

    /* The same loader winevulkan resolves, so the same Turnip DXVK runs on. */
    g.library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g.library) g.library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!g.library) return fail(message, "dlopen libvulkan: %s", dlerror());
    pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g.library, "vkGetInstanceProcAddr");
    if (!pvkGetInstanceProcAddr) return fail(message, "vkGetInstanceProcAddr missing");

#define LOAD(inst, name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(inst, #name))) return fail(message, #name " missing")
    LOAD(NULL, vkCreateInstance);
    app.apiVersion = VK_API_VERSION_1_1;
    app.pApplicationName = "wxr_bridge";
    instance_info.pApplicationInfo = &app;
    if ((result = pvkCreateInstance(&instance_info, NULL, &g.instance)))
        return fail(message, "vkCreateInstance: %d", result);
    LOAD(g.instance, vkDestroyInstance);
    pvkGetPhysicalDeviceExternalSemaphoreProperties = (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties)
        pvkGetInstanceProcAddr(g.instance, "vkGetPhysicalDeviceExternalSemaphoreProperties");
    LOAD(g.instance, vkEnumeratePhysicalDevices);
    LOAD(g.instance, vkGetPhysicalDeviceProperties);
    LOAD(g.instance, vkGetPhysicalDeviceFormatProperties);
    LOAD(g.instance, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(g.instance, vkGetPhysicalDeviceMemoryProperties);
    LOAD(g.instance, vkEnumerateDeviceExtensionProperties);
    LOAD(g.instance, vkCreateDevice);
    LOAD(g.instance, vkGetDeviceProcAddr);

    result = pvkEnumeratePhysicalDevices(g.instance, &count, &g.gpu);
    if (result < 0 || !count) return fail(message, "no physical device");
    pvkGetPhysicalDeviceProperties(g.gpu, &props);
    pvkGetPhysicalDeviceFormatProperties(g.gpu, VK_FORMAT_R8G8B8A8_UNORM, &rgba);
    g.rgba_features = rgba.optimalTilingFeatures;
    if (!(g.rgba_features & (VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)))
        return fail(message, "%s cannot transfer to RGBA8", props.deviceName);

    /* Keep the GPU copy even on ICDs without sync-file export. They wait on
     * the relay fence before sending, instead of exporting a semaphore. */
    result = pvkEnumerateDeviceExtensionProperties(g.gpu, NULL, &available_count, NULL);
    if (result || !available_count) return fail(message, "device extensions: %d", result);
    available = calloc(available_count, sizeof(*available));
    if (!available) return fail(message, "no memory for device extensions");
    result = pvkEnumerateDeviceExtensionProperties(g.gpu, NULL, &available_count, available);
    if (result) {
        free(available);
        return fail(message, "device extensions: %d", result);
    }
    for (i = 0; i < sizeof(extensions) / sizeof(*extensions); i++) {
        for (j = 0; j < available_count; j++)
            if (!strcmp(available[j].extensionName, extensions[i])) break;
        if (!strcmp(extensions[i], VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
            VkPhysicalDeviceExternalSemaphoreInfo info = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO };
            VkExternalSemaphoreProperties support = { VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
            info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            if (j < available_count && pvkGetPhysicalDeviceExternalSemaphoreProperties)
                pvkGetPhysicalDeviceExternalSemaphoreProperties(g.gpu, &info, &support);
            g.async_copy = !!(support.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT);
            if (!g.async_copy) continue;
        } else if (!strcmp(extensions[i], VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) {
            g.format_list = j < available_count;
            if (!g.format_list) continue;
        } else if (j == available_count) {
            free(available);
            return fail(message, "%s lacks %s", props.deviceName, extensions[i]);
        }
        extensions[device_info.enabledExtensionCount++] = extensions[i];
    }
    free(available);

    pvkGetPhysicalDeviceQueueFamilyProperties(g.gpu, &family_count, NULL);
    families = calloc(family_count, sizeof(*families));
    if (!families) return fail(message, "no memory for queue families");
    pvkGetPhysicalDeviceQueueFamilyProperties(g.gpu, &family_count, families);
    for (g.family = 0; g.family < family_count; g.family++)
        if (families[g.family].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    free(families);

    if (g.family == family_count) return fail(message, "no graphics queue for blits");
    queue_info.queueFamilyIndex = g.family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.ppEnabledExtensionNames = extensions;
    if ((result = pvkCreateDevice(g.gpu, &device_info, NULL, &g.device)))
        return fail(message, "vkCreateDevice on %s: %d", props.deviceName, result);

#define LOADD(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(g.device, #name))) return fail(message, #name " missing")
    LOADD(vkDestroyDevice);
    LOADD(vkDestroySemaphore);
    LOADD(vkDestroyImage);
    LOADD(vkFreeMemory);
    LOADD(vkGetDeviceQueue);
    LOADD(vkCreateCommandPool);
    LOADD(vkAllocateCommandBuffers);
    LOADD(vkFreeCommandBuffers);
    LOADD(vkBeginCommandBuffer);
    LOADD(vkEndCommandBuffer);
    LOADD(vkCmdPipelineBarrier);
    LOADD(vkCmdCopyImage);
    LOADD(vkCmdBlitImage);
    LOADD(vkResetFences);
    LOADD(vkResetCommandBuffer);
    LOADD(vkQueueSubmit);
    LOADD(vkCreateFence);
    LOADD(vkCreateSemaphore);
    if (g.async_copy) {
        pvkGetSemaphoreFdKHR = (PFN_vkGetSemaphoreFdKHR)pvkGetDeviceProcAddr(g.device, "vkGetSemaphoreFdKHR");
        if (!pvkGetSemaphoreFdKHR) g.async_copy = false;
    }
    LOADD(vkWaitForFences);
    LOADD(vkDestroyFence);
    LOADD(vkCreateImage);
    LOADD(vkGetImageMemoryRequirements);
    LOADD(vkAllocateMemory);
    LOADD(vkBindImageMemory);
    LOADD(vkGetAndroidHardwareBufferPropertiesANDROID);

    pvkGetDeviceQueue(g.device, g.family, 0, &g.queue);
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = g.family;
    if ((result = pvkCreateCommandPool(g.device, &pool_info, NULL, &g.pool)))
        return fail(message, "vkCreateCommandPool: %d", result);

    snprintf(message, 256, "%s (%s)", props.deviceName, g.async_copy ? "sync fd" : "relay fence");
    return 0;
}

static NTSTATUS bridge_init(void* data)
{
    struct wxr_bridge_init_args* args = data;
    static char device[256];
    args->result = -1;
    if (args->abi != WXR_BRIDGE_ABI && args->abi != WXR_BRIDGE_ABI_LEGACY)
        return fail(args->message, "ABI %u, bridge is %u", args->abi, WXR_BRIDGE_ABI), STATUS_SUCCESS;
    /* A per-game compatibility override must skip the relay driver probe
     * altogether, including on drivers that fail inside device creation. */
    const bool upload_only = args->abi == WXR_BRIDGE_ABI && args->capabilities == WXR_BRIDGE_CAP_UPLOAD;
    if (!g.initialized) {
        if (upload_only) {
            snprintf(device, sizeof(device), "compatibility mode");
        } else if (init_gpu(device)) {
            if (g.device && pvkDestroyDevice) pvkDestroyDevice(g.device, NULL);
            if (g.instance && pvkDestroyInstance) pvkDestroyInstance(g.instance, NULL);
            if (g.library) dlclose(g.library);
            g.device = VK_NULL_HANDLE;
        }
        g.initialized = true;
    }
    snprintf(args->message, sizeof(args->message), "%s%s", g.device ? "" : "CPU upload: ", device);
    if (args->abi == WXR_BRIDGE_ABI) {
        args->capabilities = WXR_BRIDGE_CAP_UPLOAD;
        if (g.device && !upload_only) args->capabilities |= WXR_BRIDGE_CAP_GPU | WXR_BRIDGE_CAP_WAIT;
        args->result = 0;
    } else if (g.device) {
        args->result = 0;
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------ import */

/* All of one frame's copies share a command buffer and fence. Track the
 * live slot indices so WAIT and RELEASE only wait for work using that image. */
#define PRESENT_RING 4
#define COPY_TIMEOUT_NS 100000000ull
_Static_assert(MAX_SLOTS <= 64, "copy batch slot mask");
static struct copy_batch {
    VkCommandBuffer cmd;
    VkFence fence;
    uint64_t slots;
} g_present[PRESENT_RING];

static VkResult wait_slot(const struct slot* s, uint64_t timeout)
{
    VkFence fences[PRESENT_RING];
    uint32_t count = 0;
    uint64_t bit = 1ull << (s->id % MAX_SLOTS);
    for (unsigned i = 0; i < PRESENT_RING; i++)
        if (g_present[i].slots & bit) fences[count++] = g_present[i].fence;
    if (!count) return VK_SUCCESS;
    VkResult result = pvkWaitForFences(g.device, count, fences, VK_TRUE, timeout);
    /* One fence retires both eyes and any overlays in the same batch. */
    if (result == VK_SUCCESS)
        for (unsigned i = 0; i < PRESENT_RING; i++)
            if (g_present[i].slots & bit) g_present[i].slots = 0;
    return result;
}

static NTSTATUS bridge_wait(void* data)
{
    struct wxr_bridge_wait_args* args = data;
    struct slot* s = find_slot(args->id);
    args->result = s ? wait_slot(s, args->timeout_ns) : VK_ERROR_UNKNOWN;
    return STATUS_SUCCESS;
}

static void free_destination(struct destination* dst)
{
    if (dst->image) pvkDestroyImage(g.device, dst->image, NULL);
    if (dst->memory) pvkFreeMemory(g.device, dst->memory, NULL);
    if (dst->buffer) AHardwareBuffer_release(dst->buffer);
}

static void free_slot(struct slot* s)
{
    uint32_t next_id = s->id + MAX_SLOTS;
    if (next_id == UINT32_MAX) next_id = s->id % MAX_SLOTS;
    for (uint32_t layer = 0; layer < s->layers; layer++) {
        if (s->done[layer]) pvkDestroySemaphore(g.device, s->done[layer], NULL);
        free_destination(&s->dst[layer]);
    }
    if (s->src) pvkDestroyImage(g.device, s->src, NULL);
    if (s->src_memory) pvkFreeMemory(g.device, s->src_memory, NULL);
    memset(s, 0, sizeof(*s));
    s->id = next_id;
}

static NTSTATUS bridge_release(void* data)
{
    struct wxr_bridge_release_args* args = data;
    struct wxr_direct_access release = { { WXR_DIRECT_RELEASE, sizeof(release) }, args->id };
    struct slot* s = find_slot(args->id);
    args->result = -1;
    if (!s) return STATUS_SUCCESS;
    if (g.sock >= 0) app_send(&release, sizeof(release), NULL, 0);
    /* Never destroy in-flight command resources or block indefinitely on
     * a stalled GPU. A later import can reclaim the index when it is idle. */
    s->retired = true;
    if (wait_slot(s, COPY_TIMEOUT_NS) == VK_SUCCESS) free_slot(s);
    args->result = 0;
    return STATUS_SUCCESS;
}

/* Both transports use single-layer RGBA8 buffers. Recreate the Vulkan
 * import along with its buffer if a disconnect lost the last read fence. */
static VkResult create_destination(const struct slot* s, struct destination* dst)
{
    AHardwareBuffer_Desc desc = { 0 };
    desc.width = s->width;
    desc.height = s->height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    if (!s->src) desc.usage |= AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    if (AHardwareBuffer_allocate(&desc, &dst->buffer)) {
        /* Gralloc may reject a buffer that is both CPU-writable and a GPU
         * render target. The upload path can use ordinary mappable rows
         * without GPU usage. A relay image still requires GPU access. */
        if (s->src) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        if (AHardwareBuffer_allocate(&desc, &dst->buffer)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (!s->src) return VK_SUCCESS;

    VkResult result;
    VkExternalMemoryImageCreateInfo external = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    VkImageCreateInfo image = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryDedicatedAllocateInfo dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkAndroidHardwareBufferFormatPropertiesANDROID format_props = { VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID };
    VkAndroidHardwareBufferPropertiesANDROID buffer_props = { VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
    VkImportAndroidHardwareBufferInfoANDROID import_buffer = { VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID };

    buffer_props.pNext = &format_props;
    if ((result = pvkGetAndroidHardwareBufferPropertiesANDROID(g.device, dst->buffer, &buffer_props))) return result;

    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    image.pNext = &external;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = (VkExtent3D){ s->width, s->height, 1 };
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((result = pvkCreateImage(g.device, &image, NULL, &dst->image))) return result;

    dedicated.image = dst->image;
    import_buffer.pNext = &dedicated;
    import_buffer.buffer = dst->buffer;
    allocation.pNext = &import_buffer;
    allocation.allocationSize = buffer_props.allocationSize;
    allocation.memoryTypeIndex = pick_memory_type(buffer_props.memoryTypeBits, 0);
    if ((result = pvkAllocateMemory(g.device, &allocation, NULL, &dst->memory))) return result;
    return pvkBindImageMemory(g.device, dst->image, dst->memory, 0);
}

static int import_gpu(struct slot* s, const struct wxr_bridge_import_args* args, char* message)
{
    int fd;
    off_t fd_size;
    uint32_t layer;
    VkResult result;
    VkExternalMemoryImageCreateInfo external = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    VkImageFormatListCreateInfo format_list = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
    VkImageCreateInfo image = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements requirements;
    VkFormatProperties source;
    VkMemoryDedicatedAllocateInfo dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    VkImportMemoryFdInfoKHR import_fd = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR };
    VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };

    if (!g.device) return fail(message, "GPU import unavailable");
    pvkGetPhysicalDeviceFormatProperties(g.gpu, s->format, &source);
    if (s->format == VK_FORMAT_R8G8B8A8_SRGB) {
        if (!(source.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) ||
            !(g.rgba_features & VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
            return fail(message, "cannot copy sRGB to RGBA8");
    } else if (!(source.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
               !(g.rgba_features & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        return fail(message, "cannot blit format %u to RGBA8", s->format);
    }
    if ((args->flags & WXR_BRIDGE_IMPORT_MUTABLE_FORMAT) &&
        s->format != VK_FORMAT_R8G8B8A8_UNORM && s->format != VK_FORMAT_B8G8R8A8_UNORM)
        return fail(message, "unknown mutable view list for format %u", s->format);
    fd = shared_handle_to_fd((HANDLE)(uintptr_t)args->nt_handle, message);
    if (fd < 0) return -1;
    fd_size = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);

    /* Matches what DXVK creates for a render target / shader resource of this format. */
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    image.pNext = &external;
    if (args->flags & WXR_BRIDGE_IMPORT_MUTABLE_FORMAT) {
        /* DXVK 2.6.2's view formats for the typeless families. Turnip keeps UBWC for
         * a mutable image only when told these, so without them the layouts differ. */
        static const VkFormat rgba[] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_SRGB,
                                         VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT };
        static const VkFormat bgra[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB };
        int is_bgra = s->format == VK_FORMAT_B8G8R8A8_UNORM;
        format_list.viewFormatCount = is_bgra ? 2 : 5;
        format_list.pViewFormats = is_bgra ? bgra : rgba;
        if (g.format_list) external.pNext = &format_list;
        image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = s->format;
    image.extent.width = args->width;
    image.extent.height = args->height;
    image.extent.depth = 1;
    image.mipLevels = 1;
    image.arrayLayers = s->layers;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (args->flags & WXR_BRIDGE_IMPORT_STORAGE) image.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if ((result = pvkCreateImage(g.device, &image, NULL, &s->src))) {
        close(fd);
        return fail(message, "source vkCreateImage: %d", result);
    }
    pvkGetImageMemoryRequirements(g.device, s->src, &requirements);

    dedicated.image = s->src;
    import_fd.pNext = &dedicated;
    import_fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    import_fd.fd = fd;
    allocation.pNext = &import_fd;
    /* A shared allocation can be padded beyond the dedicated image size.
     * An unaligned file length can include the driver's metadata trailer,
     * so use the image's Vulkan size in that case. */
    allocation.allocationSize = requirements.size;
    if (fd_size > 0 && (VkDeviceSize)fd_size > requirements.size &&
        (VkDeviceSize)fd_size % requirements.alignment == 0)
        allocation.allocationSize = (VkDeviceSize)fd_size;
    allocation.memoryTypeIndex = pick_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if ((result = pvkAllocateMemory(g.device, &allocation, NULL, &s->src_memory))) {
        close(fd);
        return fail(message, "opaque-fd import: %d (fd size %lld, image needs %llu)", result,
                    (long long)fd_size, (unsigned long long)requirements.size);
    }
    if ((result = pvkBindImageMemory(g.device, s->src, s->src_memory, 0)))
        return fail(message, "source vkBindImageMemory: %d", result);

    for (layer = 0; g.async_copy && layer < s->layers; layer++) {
        VkExportSemaphoreCreateInfo export_info = { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
        VkSemaphoreCreateInfo semaphore_info = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        export_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        semaphore_info.pNext = &export_info;
        if (pvkCreateSemaphore(g.device, &semaphore_info, NULL, &s->done[layer])) g.async_copy = false;
    }
    snprintf(message, 256, "GPU %ux%u x%u, format %d", s->width, s->height, s->layers, s->format);
    return 0;
}

static NTSTATUS bridge_import(void* data)
{
    struct wxr_bridge_import_args* args = data;
    struct slot* s;
    uint32_t index;
    args->result = -1;
    if (!g.initialized || !args->width || !args->height || args->layers > MAX_LAYERS ||
        args->width > WXR_DIRECT_MAX_DIMENSION || args->height > WXR_DIRECT_MAX_DIMENSION)
        return fail(args->message, "invalid image dimensions or bridge not ready"), STATUS_SUCCESS;
    for (index = 0; index < MAX_SLOTS; index++) {
        s = &g_slots[index];
        if (s->retired && wait_slot(s, 0) == VK_SUCCESS) free_slot(s);
        if (!s->layers) break;
    }
    if (index == MAX_SLOTS) return fail(args->message, "out of slots"), STATUS_SUCCESS;
    if (!s->id) s->id = index;
    s->width = args->width;
    s->height = args->height;
    s->layers = args->layers ? args->layers : 1;
    s->format = args->vk_format ? (VkFormat)args->vk_format : VK_FORMAT_R8G8B8A8_UNORM;
    if (args->nt_handle) {
        if (import_gpu(s, args, args->message)) goto failed;
    } else {
        switch (s->format) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: s->row_bytes = s->width * 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: s->row_bytes = s->width * 8; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: s->row_bytes = s->width * 16; break;
        default:
            fail(args->message, "unsupported upload format %u", args->vk_format);
            goto failed;
        }
        snprintf(args->message, 256, "CPU upload %ux%u x%u", s->width, s->height, s->layers);
    }
    for (uint32_t layer = 0; layer < s->layers; layer++) {
        VkResult result = create_destination(s, &s->dst[layer]);
        if (result) {
            fail(args->message, "AHardwareBuffer layer %u: %d", layer, result);
            goto failed;
        }
    }
    args->id = s->id;
    if (g.sock >= 0)
        for (uint32_t layer = 0; layer < s->layers; layer++)
            if (app_send_buffer(s, layer)) break;
    args->result = 0;
    return STATUS_SUCCESS;

failed:
    free_slot(s);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- copy + readback */

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                    uint32_t src_family, uint32_t dst_family)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = src_family;
    b.dstQueueFamilyIndex = dst_family;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
}

static VkResult copy_to_app(const uint32_t (*images)[2], uint32_t count, int* fds, uint32_t* fd_count);

static NTSTATUS check_readback(void* data, bool clear)
{
    struct wxr_bridge_readback_args* args = data;
    struct slot* s = find_slot(args->id);
    uint32_t image[1][2] = { { args->id, 0 } };
    VkResult result;
    AHardwareBuffer_Desc desc;
    uint8_t* pixels = NULL;
    uint32_t x, y, step_x, step_y;

    args->result = -1;
    if (!s || !s->src) return fail(args->message, "bad GPU slot %u", args->id), STATUS_SUCCESS;
    if ((result = copy_to_app(image, 1, NULL, NULL)) || (result = wait_slot(s, COPY_TIMEOUT_NS)))
        return fail(args->message, "copy: %d", result), STATUS_SUCCESS;

    /* The runtime checks a real render-target clear before first use.
     * Diagnostics can also supply a spatial pattern to check the tiling. */
    AHardwareBuffer_describe(s->dst[0].buffer, &desc);
    if (AHardwareBuffer_lock(s->dst[0].buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, (void**)&pixels))
        return fail(args->message, "AHardwareBuffer_lock failed"), STATUS_SUCCESS;
    if (!pixels || desc.stride < s->width) {
        AHardwareBuffer_unlock(s->dst[0].buffer, NULL);
        return fail(args->message, "invalid readback layout"), STATUS_SUCCESS;
    }
    step_x = s->width > 16 ? s->width / 16 : 1;
    step_y = s->height > 16 ? s->height / 16 : 1;
    args->checked = args->mismatches = 0;
    for (y = 0; y < s->height; y += step_y) {
        for (x = 0; x < s->width; x += step_x) {
            uint32_t got;
            memcpy(&got, pixels + ((size_t)y * desc.stride + x) * 4, 4);
            args->checked++;
            uint32_t expected = clear ? 0xff00ff00u : wxr_bridge_pattern(x, y);
            if (got != expected && !args->mismatches++) args->first_bad = got;
        }
    }
    if (AHardwareBuffer_unlock(s->dst[0].buffer, NULL))
        return fail(args->message, "readback unlock failed"), STATUS_SUCCESS;

    snprintf(args->message, 256, "copied %ux%u, stride %u", s->width, s->height, desc.stride);
    args->result = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS bridge_copy_readback(void* data)
{
    return check_readback(data, false);
}

static NTSTATUS bridge_verify_clear(void* data)
{
    return check_readback(data, true);
}

/* ------------------------------------------------------------ submit */

/* Records one layer's copy into the slot's AHardwareBuffer. */
static void record_copy(VkCommandBuffer cmd, struct slot* s, uint32_t layer)
{
    VkImageSubresourceLayers src = { VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1 };
    VkImageSubresourceLayers dst = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };

    barrier(cmd, s->src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_EXTERNAL, g.family);
    barrier(cmd, s->dst[layer].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);

    if (s->format == VK_FORMAT_R8G8B8A8_SRGB) {
        /* Keep the game's encoded bytes. A blit into UNORM would decode
         * sRGB before the Android compositor sees the image. */
        VkImageCopy region = { .srcSubresource = src, .dstSubresource = dst,
                               .extent = { s->width, s->height, 1 } };
        pvkCmdCopyImage(cmd, s->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        s->dst[layer].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        VkImageBlit region = { .srcSubresource = src, .dstSubresource = dst };
        region.srcOffsets[1].x = region.dstOffsets[1].x = (int32_t)s->width;
        region.srcOffsets[1].y = region.dstOffsets[1].y = (int32_t)s->height;
        region.srcOffsets[1].z = region.dstOffsets[1].z = 1;
        pvkCmdBlitImage(cmd, s->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        s->dst[layer].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    }

    barrier(cmd, s->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            g.family, VK_QUEUE_FAMILY_EXTERNAL);
    barrier(cmd, s->dst[layer].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            g.family, VK_QUEUE_FAMILY_FOREIGN_EXT);
}

static NTSTATUS bridge_submit(void* data)
{
    struct wxr_bridge_submit_args* args = data;
    struct slot* s = find_slot(args->id);
    uint32_t image[1][2] = { { args->id, args->layer } };

    args->result = VK_ERROR_UNKNOWN;
    if (!s || !s->src || args->layer >= s->layers) return STATUS_SUCCESS;
    args->result = copy_to_app(image, 1, NULL, NULL);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------ app connection */

static void app_disconnect(void)
{
    /* Preserve cached, immutable textures for replay on reconnect. We no
     * longer know when the old consumer will finish reading them, so the
     * next write to an outstanding layer needs fresh storage. */
    for (unsigned i = 0; i < MAX_SLOTS; i++) {
        g_slots[i].orphaned |= g_slots[i].in_use;
        g_slots[i].in_use = 0;
    }
    if (g.sock >= 0) close(g.sock);
    g.sock = -1;
}

static int app_send(const void* data, size_t size, const int* fds, int fd_count)
{
    char control[CMSG_SPACE(sizeof(int) * WXR_DIRECT_MAX_FDS)];
    struct iovec iov = { (void*)data, size };
    struct msghdr msg = { 0 };

    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (fd_count) {
        struct cmsghdr* cmsg;
        memset(control, 0, sizeof(control));
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
        cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
        memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
    }
    if (sendmsg(g.sock, &msg, MSG_NOSIGNAL) != (ssize_t)size) {
        app_disconnect();
        return -1;
    }
    return 0;
}

static int app_send_buffer(struct slot* s, uint32_t layer)
{
    struct wxr_direct_buffer msg = { { s->src ? WXR_DIRECT_BUFFER : WXR_DIRECT_UPLOAD_BUFFER, sizeof(msg) } };
    msg.slot = s->id;
    msg.layer = layer;
    msg.width = s->width;
    msg.height = s->height;
    if (app_send(&msg, sizeof(msg), NULL, 0)) return -1;
    if (AHardwareBuffer_sendHandleToUnixSocket(s->dst[layer].buffer, g.sock)) {
        app_disconnect();
        return -1;
    }
    return 0;
}

/* The app may start listening after the game does, so this is retried from PRESENT.
 * Replay cached uploads. Orphaned GPU targets must be replaced before their next
 * copy, so only send the new handles from begin_write. */
static void app_connect(void)
{
    struct wxr_direct_hello hello = { { WXR_DIRECT_HELLO, sizeof(hello) } };
    struct sockaddr_un addr = { 0 };
    socklen_t length;
    uint32_t id, layer;

    g.sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (g.sock < 0) return;
    struct timeval timeout = { 0, 50000 };
    setsockopt(g.sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path + 1, WXR_DIRECT_SOCKET, strlen(WXR_DIRECT_SOCKET));  /* sun_path[0] = 0: abstract */
    length = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(WXR_DIRECT_SOCKET);
    if (connect(g.sock, (struct sockaddr*)&addr, length)) {
        app_disconnect();
        return;
    }
    hello.version = WXR_DIRECT_VERSION;
    hello.pid = getpid();
    if (app_send(&hello, sizeof(hello), NULL, 0)) return;
    for (id = 0; id < MAX_SLOTS; id++) {
        struct slot* s = &g_slots[id];
        if (s->retired) continue;
        for (layer = 0; layer < s->layers; layer++) {
            if (s->src && (s->orphaned & (1u << layer))) continue;
            if (app_send_buffer(s, layer)) return;
        }
    }
}

/* ------------------------------------------------------------- upload */

static VkResult begin_write(struct slot* s, uint32_t layer)
{
    uint32_t bit = 1u << layer;
    if (s->in_use & bit) {
        struct wxr_direct_access request = { { WXR_DIRECT_ACQUIRE, sizeof(request) }, s->id, layer };
        struct pollfd p = { g.sock, POLLIN, 0 };
        uint8_t ready;
        if (app_send(&request, sizeof(request), NULL, 0) || poll(&p, 1, 50) != 1 ||
            recv(g.sock, &ready, sizeof(ready), MSG_DONTWAIT) != 1 || !ready)
            app_disconnect();
        s->in_use &= ~bit;
    }
    if (s->orphaned & bit) {
        struct destination fresh = { 0 };
        VkResult result;
        if (s->src && (result = wait_slot(s, COPY_TIMEOUT_NS))) return result;
        if ((result = create_destination(s, &fresh))) {
            free_destination(&fresh);
            return result;
        }
        free_destination(&s->dst[layer]);
        s->dst[layer] = fresh;
        s->orphaned &= ~bit;
        if (g.sock >= 0) app_send_buffer(s, layer);
    }
    return VK_SUCCESS;
}

static uint8_t unorm8(float value)
{
    if (!(value > 0.0f)) return 0;  /* include quiet and signaling NaNs */
    value = value < 1.0f ? value : 1.0f;
    /* Match the GPU's round-to-nearest-even at exact half steps. */
    return (uint8_t)__builtin_roundevenf(value * 255.0f);
}

/* The mapped staging texture and host buffer cannot alias. Byte accesses
 * and fixed-size memcpy allow unaligned pitches and NEON vectorization. */
static void upload_row(uint8_t* restrict dst, const uint8_t* restrict src, uint32_t width, VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        memcpy(dst, src, width * 4);
        break;
    case VK_FORMAT_B8G8R8A8_UNORM:
        for (uint32_t x = 0; x < width; x++, src += 4, dst += 4) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = src[3];
        }
        break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        for (uint32_t x = 0; x < width; x++, src += 4, dst += 4) {
            uint32_t p;
            memcpy(&p, src, sizeof(p));
            dst[0] = ((p & 1023) * 255 + 511) / 1023;
            dst[1] = (((p >> 10) & 1023) * 255 + 511) / 1023;
            dst[2] = (((p >> 20) & 1023) * 255 + 511) / 1023;
            dst[3] = (p >> 30) * 85;
        }
        break;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        for (uint32_t i = 0; i < width * 4; i++) {
            _Float16 c;
            memcpy(&c, src + i * sizeof(c), sizeof(c));
            dst[i] = unorm8((float)c);
        }
        break;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        for (uint32_t i = 0; i < width * 4; i++) {
            float c;
            memcpy(&c, src + i * sizeof(c), sizeof(c));
            dst[i] = unorm8(c);
        }
        break;
    default:
        break;  /* unsupported formats are rejected at import */
    }
}

static NTSTATUS upload(struct wxr_bridge_upload_args* args, uint64_t last_address)
{
    struct slot* s = find_slot(args->id);
    uint32_t layer = args->layer;
    AHardwareBuffer_Desc desc;
    uint8_t* pixels;

    args->result = -1;
    if (!s || s->src || layer >= s->layers || !args->pixels || args->pixels > last_address ||
        args->pitch < s->row_bytes ||
        (uint64_t)(s->height - 1) * args->pitch + s->row_bytes - 1 > last_address - args->pixels)
        return STATUS_SUCCESS;

    s->uploaded &= ~(1u << layer);
    if (begin_write(s, layer)) return STATUS_SUCCESS;
    AHardwareBuffer_describe(s->dst[layer].buffer, &desc);
    if (desc.width != s->width || desc.height != s->height || desc.stride < s->width ||
        AHardwareBuffer_lock(s->dst[layer].buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, (void**)&pixels))
        return STATUS_SUCCESS;
    if (!pixels) {
        AHardwareBuffer_unlock(s->dst[layer].buffer, NULL);
        return STATUS_SUCCESS;
    }

    for (uint32_t y = 0; y < s->height; y++) {
        const uint8_t* src = (const uint8_t*)(uintptr_t)args->pixels + (size_t)y * args->pitch;
        uint8_t* dst = pixels + (size_t)y * desc.stride * 4;
        upload_row(dst, src, s->width, s->format);
    }
    /* Passing NULL waits for the CPU writes instead of returning a fence. */
    if (AHardwareBuffer_unlock(s->dst[layer].buffer, NULL)) return STATUS_SUCCESS;
    s->uploaded |= 1u << layer;
    args->result = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS bridge_upload(void* data)
{
    return upload(data, UINTPTR_MAX);
}

static NTSTATUS bridge_upload_wow64(void* data)
{
    return upload(data, UINT32_MAX);
}

/* ------------------------------------------------------------ present */

/* Queue a frame's GPU copies together. Only export sync fds for a PRESENT
 * on drivers with sync-file support. SUBMIT and COPY_READBACK use the same
 * command buffers and wait on their batch fence separately. */
static VkResult copy_to_app(const uint32_t (*images)[2], uint32_t count, int* fds, uint32_t* fd_count)
{
    static uint32_t next;
    struct copy_batch* batch = &g_present[next % PRESENT_RING];
    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkSemaphoreGetFdInfoKHR get_fd = { VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR };
    VkSemaphore signals[WXR_DIRECT_MAX_FDS];
    uint32_t first[WXR_DIRECT_MAX_FDS];
    uint32_t i, j, signal_count = 0;
    uint64_t slots = 0;
    VkResult result;

    /* Returning the consumer's fence for an old layer is independent of
     * the source image fence checked by the guest at xrWaitSwapchainImage. */
    for (i = 0; i < count; i++) {
        struct slot* s = find_slot(images[i][0]);
        if ((result = begin_write(s, images[i][1]))) return result;
        if (fds && g.sock < 0) return VK_SUCCESS;
    }

    if (!batch->cmd) {
        VkCommandBufferAllocateInfo alloc = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        alloc.commandPool = g.pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        if ((result = pvkAllocateCommandBuffers(g.device, &alloc, &batch->cmd))) return result;
    }
    if (!batch->fence) {
        VkFenceCreateInfo info = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if ((result = pvkCreateFence(g.device, &info, NULL, &batch->fence))) return result;
    }
    if (batch->slots && (result = pvkWaitForFences(g.device, 1, &batch->fence, VK_TRUE, COPY_TIMEOUT_NS)))
        return result;
    batch->slots = 0;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if ((result = pvkResetCommandBuffer(batch->cmd, 0)) ||
        (result = pvkBeginCommandBuffer(batch->cmd, &begin))) return result;
    for (i = 0; i < count; i++) {
        struct slot* s = find_slot(images[i][0]);
        for (j = 0; j < i; j++)
            if (images[j][0] == images[i][0] && images[j][1] == images[i][1]) break;
        first[i] = j;
        if (j < i) continue;  /* a semaphore can only be signalled once per submit */
        record_copy(batch->cmd, s, images[i][1]);
        slots |= 1ull << (s->id % MAX_SLOTS);
        if (fds && g.async_copy) signals[signal_count++] = s->done[images[i][1]];
    }
    if ((result = pvkEndCommandBuffer(batch->cmd))) return result;

    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &batch->cmd;
    submit.signalSemaphoreCount = signal_count;
    submit.pSignalSemaphores = signals;
    if ((result = pvkResetFences(g.device, 1, &batch->fence)) ||
        (result = pvkQueueSubmit(g.queue, 1, &submit, batch->fence))) return result;
    batch->slots = slots;
    next++;
    if (!fds) return VK_SUCCESS;
    if (!signal_count) return pvkWaitForFences(g.device, 1, &batch->fence, VK_TRUE, COPY_TIMEOUT_NS);

    /* Export every signal even if one failed. A successful -1 fd is a
     * signalled sync file. In either case send the entire frame as ready,
     * only after the batch fence signals. Failed exports cannot be reused. */
    bool ready = false;
    get_fd.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    for (i = 0; i < count; i++) {
        VkResult exported = VK_SUCCESS;
        fds[i] = -1;
        if (first[i] < i) {
            if (fds[first[i]] >= 0) fds[i] = dup(fds[first[i]]);
        } else {
            get_fd.semaphore = find_slot(images[i][0])->done[images[i][1]];
            exported = pvkGetSemaphoreFdKHR(g.device, &get_fd, &fds[i]);
        }
        if (exported) {
            g.async_copy = false;
            fds[i] = -1;
        }
        if (fds[i] < 0) ready = true;
    }
    if (ready) {
        for (i = 0; i < count; i++)
            if (fds[i] >= 0) close(fds[i]);
        return pvkWaitForFences(g.device, 1, &batch->fence, VK_TRUE, COPY_TIMEOUT_NS);
    }
    *fd_count = count;
    return VK_SUCCESS;
}

static NTSTATUS bridge_present(void* data)
{
    struct wxr_bridge_present_args* args = data;
    struct wxr_direct_frame msg = { { WXR_DIRECT_FRAME, sizeof(msg) } };
    int fds[WXR_DIRECT_MAX_FDS];
    uint32_t images[WXR_DIRECT_MAX_FDS][2];  /* slot, layer */
    uint32_t v, q, gpu_count = 0, fd_count = 0;

    args->result = VK_ERROR_UNKNOWN;
    args->sent = 0;
    if ((args->view_count && args->view_count != WXR_BRIDGE_MAX_VIEWS) ||
        args->quad_count > WXR_BRIDGE_MAX_QUADS) return STATUS_SUCCESS;

    /* Validate the entire frame before touching the relay queue. Only GPU
     * entries consume FDs, in the same order as the receiver. */
    for (uint32_t i = 0; i < args->view_count + args->quad_count; i++) {
        uint32_t id = i < args->view_count ? args->views[i].id : args->quads[i - args->view_count].id;
        uint32_t layer = i < args->view_count ? args->views[i].layer : args->quads[i - args->view_count].layer;
        struct slot* s = find_slot(id);
        if (!s || layer >= s->layers) return STATUS_SUCCESS;
        if (s->src) {
            images[gpu_count][0] = id;
            images[gpu_count++][1] = layer;
        } else if (!(s->uploaded & (1u << layer))) {
            return STATUS_SUCCESS;
        }
    }
    args->result = 0;
    if (!args->view_count && !args->quad_count) return STATUS_SUCCESS;
    if (g.sock < 0) app_connect();
    if (g.sock < 0) return STATUS_SUCCESS;
    if (gpu_count && (args->result = copy_to_app(images, gpu_count, fds, &fd_count))) return STATUS_SUCCESS;
    if (g.sock < 0) return STATUS_SUCCESS;
    if (!fd_count) msg.header.type = WXR_DIRECT_READY_FRAME;

    for (v = 0; v < args->view_count; v++) {
        const struct wxr_bridge_present_view* view = &args->views[v];
        struct slot* s = find_slot(view->id);
        s->in_use |= 1u << view->layer;
        msg.views[msg.view_count].slot = view->id;
        msg.views[msg.view_count].layer = view->layer;
        memcpy(msg.views[msg.view_count].rect, view->rect, sizeof(view->rect));
        memcpy(msg.views[msg.view_count].orientation, view->orientation, sizeof(view->orientation));
        memcpy(msg.views[msg.view_count].position, view->position, sizeof(view->position));
        memcpy(msg.views[msg.view_count].fov, view->fov, sizeof(view->fov));
        msg.view_count++;
    }

    for (q = 0; q < args->quad_count; q++) {
        const struct wxr_bridge_present_quad* quad = &args->quads[q];
        struct wxr_direct_quad* out = &msg.quads[msg.quad_count];
        struct slot* s = find_slot(quad->id);
        s->in_use |= 1u << quad->layer;
        out->space = quad->space;
        out->slot = quad->id;
        out->layer = quad->layer;
        memcpy(out->rect, quad->rect, sizeof(quad->rect));
        memcpy(out->orientation, quad->orientation, sizeof(quad->orientation));
        memcpy(out->position, quad->position, sizeof(quad->position));
        memcpy(out->size, quad->size, sizeof(quad->size));
        out->eye_visibility = quad->eye_visibility;
        out->flags = quad->flags;
        msg.quad_count++;
    }

    msg.frame = args->frame;
    msg.display_time = args->display_time;
    msg.space = args->space;
    args->sent = !app_send(&msg, sizeof(msg), fds, fd_count);
    for (v = 0; v < fd_count; v++) close(fds[v]);  /* the app has its own copies now */
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------- dump */

/* Writes one layer's buffer as raw RGBA8 rows, to check a real game
 * frame by eye before the app side exists. */
static NTSTATUS bridge_dump(void* data)
{
    struct wxr_bridge_dump_args* args = data;
    AHardwareBuffer_Desc desc;
    uint8_t* pixels = NULL;
    struct slot* s;
    uint32_t y;
    int file;

    args->result = -1;
    s = find_slot(args->id);
    if (!s || !s->src) return fail(args->message, "bad GPU slot %u", args->id), STATUS_SUCCESS;
    if (args->layer >= s->layers) return fail(args->message, "bad layer %u", args->layer), STATUS_SUCCESS;
    if (wait_slot(s, COPY_TIMEOUT_NS)) return fail(args->message, "copy fence failed"), STATUS_SUCCESS;

    AHardwareBuffer_describe(s->dst[args->layer].buffer, &desc);
    if (AHardwareBuffer_lock(s->dst[args->layer].buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, (void**)&pixels) || !pixels)
        return fail(args->message, "AHardwareBuffer_lock failed"), STATUS_SUCCESS;
    file = open(args->path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0) {
        AHardwareBuffer_unlock(s->dst[args->layer].buffer, NULL);
        return fail(args->message, "open %s failed", args->path), STATUS_SUCCESS;
    }
    for (y = 0; y < desc.height; y++)
        if (write(file, pixels + (size_t)y * desc.stride * 4, (size_t)desc.width * 4) < 0) break;
    close(file);
    AHardwareBuffer_unlock(s->dst[args->layer].buffer, NULL);

    args->width = desc.width;
    args->height = desc.height;
    snprintf(args->message, 256, "wrote %ux%u to %s", desc.width, desc.height, args->path);
    args->result = 0;
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] = {
    bridge_init,
    bridge_import,
    bridge_copy_readback,
    bridge_submit,
    bridge_dump,
    bridge_present,
    bridge_upload,
    bridge_release,
    bridge_wait,
    bridge_verify_clear,
};

/* The WoW64 entry additionally bounds UPLOAD to the guest address space. */
const unixlib_entry_t __wine_unix_call_wow64_funcs[] = {
    bridge_init,
    bridge_import,
    bridge_copy_readback,
    bridge_submit,
    bridge_dump,
    bridge_present,
    bridge_upload_wow64,
    bridge_release,
    bridge_wait,
    bridge_verify_clear,
};
