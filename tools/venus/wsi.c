/* The window-system layer of the package meo-vulkan: VK_KHR_surface, VK_KHR_swapchain and VK_MEOOS_surface on
 * MeoOS windows, between the Vulkan loader and any driver (docs/vulkan-package.md, "Window output"). MIT.
 *
 * Version 1 copies a finished image into the window's shared memory. The three steps that version 2 replaces are
 * record_copy(), the fence wait in present() and show(). */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include "c3os_syscall.h"
#include "vk_meoos.h"

#define LAYER_NAME "VK_LAYER_MEOOS_wsi"
#define MIN_IMAGES 2
#define MAX_IMAGES 3
#define MAX_QUEUES 16
#define FRAME_NS 16666667ull            /* FIFO: one image per frame of a 60 Hz screen */
#define HIDDEN_NS 100000000ull          /* a minimized window */
#define SHOWN_NS 200000000ull           /* FIFO: the longest wait for a frame answer (a hidden window's takes 100 ms) */
#define EXPORT __attribute__((visibility("default")))

/* What the layer calls below itself */
#define INSTANCE_FUNCTIONS(X) \
    X(DestroyInstance) X(EnumerateDeviceExtensionProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceMemoryProperties) X(CreateHeadlessSurfaceEXT) X(DestroySurfaceKHR) \
    X(GetPhysicalDeviceSurfaceSupportKHR) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) \
    X(GetPhysicalDevicePresentRectanglesKHR)
#define DEVICE_FUNCTIONS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(QueueSubmit) X(QueueSubmit2) X(QueueSubmit2KHR) X(QueueBindSparse) \
    X(QueueWaitIdle) X(DeviceWaitIdle) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) \
    X(BindImageMemory) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(InvalidateMappedMemoryRanges) X(CreateFence) \
    X(DestroyFence) X(ResetFences) X(WaitForFences) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) \
    X(CmdCopyImageToBuffer) X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) \
    X(AcquireNextImageKHR) X(AcquireNextImage2KHR) X(QueuePresentKHR) X(GetDeviceGroupPresentCapabilitiesKHR) \
    X(GetDeviceGroupSurfacePresentModesKHR)
#define MEMBER(name) PFN_vk##name name;

struct instance {
    struct instance *next;
    void *key;
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    INSTANCE_FUNCTIONS(MEMBER)
};

struct device {
    struct device *next;
    void *key;
    VkDevice handle;
    PFN_vkSetDeviceLoaderData set_loader_data; /* for the dispatchable handles that the layer makes itself */
    PFN_vkGetDeviceProcAddr gdpa;
    pthread_mutex_t queue_lock;         /* the app's submissions and ours */
    struct { VkQueue handle; uint32_t family; } queues[MAX_QUEUES];
    uint32_t queue_count;
    bool swapchain;                     /* the app enabled VK_KHR_swapchain */
    VkPhysicalDeviceMemoryProperties memory;
    DEVICE_FUNCTIONS(MEMBER)
};

/* Its address is the handle the app has */
struct surface {
    struct surface *next;
    int window;                         /* 0: headless */
    pthread_mutex_t lock;               /* mapping the window's pixels and writing them */
    int asked;                          /* FIFO: the serial of the frame request not yet answered, 0: none */
    bool two;                           /* the window has a second buffer of ours */
    VkExtent2D refused;                 /* the size at which it got none */
};

struct rect { int32_t x, y, w, h; };            /* struct win_rect of include/win.h */

struct image {
    VkImage image;
    VkDeviceMemory memory;
    VkCommandBuffer copy;
    bool acquired;
};

/* The app synchronizes its own calls on a swapchain (the specification asks that), so there is no lock here */
struct swapchain {
    struct swapchain *next;
    struct surface *surface;
    VkExtent2D extent;
    VkPresentModeKHR mode;
    bool retired;
    uint32_t count, last;
    struct image images[MAX_IMAGES];
    VkBuffer buffer;                    /* one for all: a present is finished before the next one starts */
    VkDeviceMemory buffer_memory;
    const uint32_t *pixels;
    VkFence fence;
    VkCommandPool pool;
    uint32_t pool_family;
    uint64_t due;                       /* when the next image may be shown */
    struct rect shown;                  /* what the present before this one changed (VK_KHR_incremental_present) */
    long flipped;                       /* the generation of the window buffers that present went into, 0: none */
};

static pthread_mutex_t lists = PTHREAD_MUTEX_INITIALIZER;
static struct instance *instances;
static struct device *devices;
static struct surface *surfaces;
static struct swapchain *swapchains;

#define FIND(list, member, value) \
    ({ pthread_mutex_lock(&lists); __typeof__(list) it = list; while (it && it->member != (value)) it = it->next; \
       pthread_mutex_unlock(&lists); it; })
#define ADD(list, item) \
    do { pthread_mutex_lock(&lists); (item)->next = list; list = (item); pthread_mutex_unlock(&lists); } while (0)
#define REMOVE(list, item) \
    do { pthread_mutex_lock(&lists); __typeof__(list) *p = &list; while (*p && *p != (item)) p = &(*p)->next; \
         if (*p) *p = (item)->next; pthread_mutex_unlock(&lists); } while (0)

/* Dispatchable handles of one instance or device share the loader's table, their first word */
static void *key_of(const void *handle) { return *(void *const *)handle; }
static struct instance *instance_of(const void *handle) { return FIND(instances, key, key_of(handle)); }
static struct device *device_of(const void *handle) { return FIND(devices, key, key_of(handle)); }

static struct surface *surface_of(VkSurfaceKHR handle)
{
    pthread_mutex_lock(&lists);
    struct surface *s = surfaces;
    while (s && (VkSurfaceKHR)(uintptr_t)s != handle) s = s->next;
    pthread_mutex_unlock(&lists);
    return s;
}

static struct swapchain *swapchain_of(VkSwapchainKHR handle)
{
    pthread_mutex_lock(&lists);
    struct swapchain *s = swapchains;
    while (s && (VkSwapchainKHR)(uintptr_t)s != handle) s = s->next;
    pthread_mutex_unlock(&lists);
    return s;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void sleep_until(uint64_t ns)
{
    struct timespec t = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) { }
}

/* The usual way Vulkan gives a list: its length, or as much of it as there is room for */
static VkResult give(const void *from, uint32_t have, size_t size, uint32_t *count, void *to)
{
    if (!to) { *count = have; return VK_SUCCESS; }
    uint32_t n = *count < have ? *count : have;
    memcpy(to, from, n * size);
    *count = n;
    return n < have ? VK_INCOMPLETE : VK_SUCCESS;
}

/* The client size of a window and whether it is minimized; false once it is gone (or is not the program's) */
static bool window_state(int window, VkExtent2D *size, bool *hidden)
{
    struct { int32_t x, y, w, h; } rect;            /* struct win_rect of include/win.h */
    long r = syscall(C3_win_ctl, window, 5, &rect);
    if (r < 0) return false;
    *size = (VkExtent2D){ (uint32_t)rect.w, (uint32_t)rect.h };
    *hidden = r == 1;
    return true;
}

/* Can this swapchain still show images? VK_SUCCESS, OUT_OF_DATE or SURFACE_LOST */
static VkResult swapchain_state(const struct swapchain *sc, bool *hidden)
{
    VkExtent2D size;
    *hidden = false;
    if (!sc->surface->window) return VK_SUCCESS;
    if (!window_state(sc->surface->window, &size, hidden)) return VK_ERROR_SURFACE_LOST_KHR;
    if (size.width != sc->extent.width || size.height != sc->extent.height) return VK_ERROR_OUT_OF_DATE_KHR;
    return VK_SUCCESS;
}

/* ---- the window's frames (docs/frame-timing.md) ---- */

/* FIFO: wait until the frame shown last has reached the screen, at most SHOWN_NS. The answer is taken without
 * reading the window's events, which are the app's. False: there is no request to wait for. */
static bool wait_shown(struct surface *s)
{
    if (!s->asked) return false;
    syscall(C3_win_ctl, s->window, 24, s->asked, SHOWN_NS / 1000);       /* sleeps until it is answered */
    s->asked = 0;
    return true;
}

static void copy_frame(const struct c3_surface *to, const struct swapchain *sc, struct rect r)
{
    uint32_t *px = (uint32_t *)(uintptr_t)to->px;
    for (int32_t y = r.y; y < r.y + r.h; y++)
        memcpy(px + (size_t)y * (uint32_t)to->stride + r.x, sc->pixels + (size_t)y * sc->extent.width + r.x,
               (size_t)r.w * 4);
}

static struct rect rect_union(struct rect a, struct rect b)
{
    if (!a.w) return b;
    int32_t x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int32_t x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w, y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (struct rect){ x0, y0, x1 - x0, y1 - y0 };
}

/* FIFO with two buffers: the frame is drawn into the buffer the screen does not read and swapped in. That buffer
 * holds the frame before the last one, so what the last present changed is copied too; after a swap of other
 * buffers (another generation) all of it. False: the window cannot do that now, and the frame goes the plain
 * way. */
static bool flip(struct swapchain *sc, struct rect changed)
{
    struct surface *s = sc->surface;
    if (s->refused.width == sc->extent.width && s->refused.height == sc->extent.height) return false;
    struct c3_surface back;
    long gen = syscall(C3_win_ctl, s->window, 21, &back);
    if (gen == -1 && errno == ENOENT) gen = syscall(C3_win_ctl, s->window, 20, &back);
    if (gen <= 0) {
        if (gen == -1 && errno == ENOMEM) s->refused = sc->extent;
        return false;
    }
    s->two = true;
    if ((uint32_t)back.w != sc->extent.width || (uint32_t)back.h != sc->extent.height) return false;
    const struct rect all = { 0, 0, (int32_t)back.w, (int32_t)back.h };
    copy_frame(&back, sc, gen == sc->flipped ? rect_union(sc->shown, changed) : all);
    sc->flipped = gen;
    long serial = syscall(C3_win_ctl, s->window, 22, gen, &changed);
    if (serial > 0) s->asked = (int)serial;
    else syscall(C3_win_present, s->window);            /* presents, and so swaps in, what was just drawn */
    return true;
}

/* ---- surfaces ---- */

static VKAPI_ATTR VkResult VKAPI_CALL CreateHeadlessSurfaceEXT(VkInstance instance,
    const VkHeadlessSurfaceCreateInfoEXT *info, const VkAllocationCallbacks *allocator, VkSurfaceKHR *out)
{
    int window = 0;
    for (const VkBaseInStructure *next = info->pNext; next; next = next->pNext) {
        if (next->sType != VK_STRUCTURE_TYPE_MEOOS_SURFACE_CREATE_INFO_MEOOS) continue;
        window = ((const VkMeoosSurfaceCreateInfoMEOOS *)next)->window;
        VkExtent2D size;
        bool hidden;
        if (window <= 0 || !window_state(window, &size, &hidden)) return VK_ERROR_SURFACE_LOST_KHR;
    }
    struct surface *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->window = window;
    pthread_mutex_init(&s->lock, NULL);
    ADD(surfaces, s);
    *out = (VkSurfaceKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR handle,
    const VkAllocationCallbacks *allocator)
{
    struct surface *s = surface_of(handle);
    if (!s) {
        struct instance *i = instance_of(instance);
        if (handle && i->DestroySurfaceKHR) i->DestroySurfaceKHR(instance, handle, allocator);
        return;
    }
    REMOVE(surfaces, s);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physical, uint32_t family,
    VkSurfaceKHR handle, VkBool32 *supported)
{
    struct instance *i = instance_of(physical);
    if (!surface_of(handle)) return i->GetPhysicalDeviceSurfaceSupportKHR(physical, family, handle, supported);
    VkQueueFamilyProperties families[MAX_QUEUES];
    uint32_t n = MAX_QUEUES;
    i->GetPhysicalDeviceQueueFamilyProperties(physical, &n, families);
    *supported = family < n &&
                 (families[family].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT));
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physical,
    VkSurfaceKHR handle, VkSurfaceCapabilitiesKHR *caps)
{
    struct surface *s = surface_of(handle);
    if (!s) return instance_of(physical)->GetPhysicalDeviceSurfaceCapabilitiesKHR(physical, handle, caps);
    *caps = (VkSurfaceCapabilitiesKHR){
        .minImageCount = MIN_IMAGES, .maxImageCount = MAX_IMAGES,
        .currentExtent = { 0xFFFFFFFF, 0xFFFFFFFF }, .minImageExtent = { 1, 1 }, .maxImageExtent = { 4096, 4096 },
        .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                               VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT };
    if (s->window) {
        VkExtent2D size;
        bool hidden;
        if (!window_state(s->window, &size, &hidden)) return VK_ERROR_SURFACE_LOST_KHR;
        caps->currentExtent = caps->minImageExtent = caps->maxImageExtent = size;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical,
    VkSurfaceKHR handle, uint32_t *count, VkSurfaceFormatKHR *formats)
{
    if (!surface_of(handle))
        return instance_of(physical)->GetPhysicalDeviceSurfaceFormatsKHR(physical, handle, count, formats);
    static const VkSurfaceFormatKHR ours[] = {
        { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
    return give(ours, 2, sizeof(*ours), count, formats);
}

static VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physical,
    VkSurfaceKHR handle, uint32_t *count, VkPresentModeKHR *modes)
{
    if (!surface_of(handle))
        return instance_of(physical)->GetPhysicalDeviceSurfacePresentModesKHR(physical, handle, count, modes);
    static const VkPresentModeKHR ours[] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };
    return give(ours, 2, sizeof(*ours), count, modes);
}

static VKAPI_ATTR VkResult VKAPI_CALL GetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice physical,
    VkSurfaceKHR handle, uint32_t *count, VkRect2D *rects)
{
    struct surface *s = surface_of(handle);
    if (!s) return instance_of(physical)->GetPhysicalDevicePresentRectanglesKHR(physical, handle, count, rects);
    VkRect2D all = { { 0, 0 }, { 4096, 4096 } };
    bool hidden;
    if (s->window && !window_state(s->window, &all.extent, &hidden)) return VK_ERROR_SURFACE_LOST_KHR;
    return give(&all, 1, sizeof(all), count, rects);
}

/* ---- swapchains ---- */

static uint32_t memory_type(const struct device *d, uint32_t allowed, VkMemoryPropertyFlags wanted)
{
    for (uint32_t i = 0; i < d->memory.memoryTypeCount; i++)
        if (allowed >> i & 1 && (d->memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    return UINT32_MAX;
}

static VkResult allocate(struct device *d, const VkMemoryRequirements *needs, VkMemoryPropertyFlags wanted,
                         VkMemoryPropertyFlags enough, VkDeviceMemory *memory)
{
    uint32_t type = memory_type(d, needs->memoryTypeBits, wanted);
    if (type == UINT32_MAX) type = memory_type(d, needs->memoryTypeBits, enough);
    if (type == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                  .allocationSize = needs->size, .memoryTypeIndex = type };
    return d->AllocateMemory(d->handle, &info, NULL, memory);
}

static void free_swapchain(struct device *d, struct swapchain *sc)
{
    if (sc->pool) d->DestroyCommandPool(d->handle, sc->pool, NULL);
    for (uint32_t i = 0; i < sc->count; i++) {
        if (sc->images[i].image) d->DestroyImage(d->handle, sc->images[i].image, NULL);
        if (sc->images[i].memory) d->FreeMemory(d->handle, sc->images[i].memory, NULL);
    }
    if (sc->buffer) d->DestroyBuffer(d->handle, sc->buffer, NULL);
    if (sc->buffer_memory) d->FreeMemory(d->handle, sc->buffer_memory, NULL);
    if (sc->fence) d->DestroyFence(d->handle, sc->fence, NULL);
    free(sc);
}

static VkResult build_swapchain(struct device *d, struct swapchain *sc, const VkSwapchainCreateInfoKHR *info)
{
    VkResult r;
    VkImageCreateInfo image = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = info->imageFormat, .extent = { sc->extent.width, sc->extent.height, 1 }, .mipLevels = 1,
        .arrayLayers = info->imageArrayLayers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .sharingMode = info->imageSharingMode,
        .queueFamilyIndexCount = info->queueFamilyIndexCount, .pQueueFamilyIndices = info->pQueueFamilyIndices };
    VkMemoryRequirements needs;
    for (uint32_t i = 0; i < sc->count; i++) {
        if ((r = d->CreateImage(d->handle, &image, NULL, &sc->images[i].image))) return r;
        d->GetImageMemoryRequirements(d->handle, sc->images[i].image, &needs);
        if ((r = allocate(d, &needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, &sc->images[i].memory))) return r;
        if ((r = d->BindImageMemory(d->handle, sc->images[i].image, sc->images[i].memory, 0))) return r;
    }
    VkBufferCreateInfo buffer = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)sc->extent.width * sc->extent.height * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    if ((r = d->CreateBuffer(d->handle, &buffer, NULL, &sc->buffer))) return r;
    d->GetBufferMemoryRequirements(d->handle, sc->buffer, &needs);
    /* cached: the CPU reads every pixel back */
    VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if ((r = allocate(d, &needs, visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, visible, &sc->buffer_memory)))
        return r;
    if ((r = d->BindBufferMemory(d->handle, sc->buffer, sc->buffer_memory, 0))) return r;
    void *pixels;
    if ((r = d->MapMemory(d->handle, sc->buffer_memory, 0, VK_WHOLE_SIZE, 0, &pixels))) return r;
    sc->pixels = pixels;
    VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return d->CreateFence(d->handle, &fence, NULL, &sc->fence);
}

static bool has_swapchain(const struct surface *surface)
{
    pthread_mutex_lock(&lists);
    struct swapchain *s = swapchains;
    while (s && (s->surface != surface || s->retired)) s = s->next;
    pthread_mutex_unlock(&lists);
    return s;
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
    const VkAllocationCallbacks *allocator, VkSwapchainKHR *out)
{
    struct device *d = device_of(device);
    struct surface *surface = surface_of(info->surface);
    if (!surface) return d->CreateSwapchainKHR(device, info, allocator, out);
    struct swapchain *old = swapchain_of(info->oldSwapchain);
    if (old) old->retired = true;
    if (has_swapchain(surface)) return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
    struct swapchain *sc = calloc(1, sizeof(*sc));
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->surface = surface;
    sc->extent = info->imageExtent;
    sc->mode = info->presentMode;
    sc->count = info->minImageCount < MIN_IMAGES ? MIN_IMAGES
              : info->minImageCount > MAX_IMAGES ? MAX_IMAGES : info->minImageCount;
    sc->last = sc->count - 1;
    VkResult r = build_swapchain(d, sc, info);
    if (r) { free_swapchain(d, sc); return r; }
    ADD(swapchains, sc);
    *out = (VkSwapchainKHR)(uintptr_t)sc;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR(VkDevice device, VkSwapchainKHR handle,
    const VkAllocationCallbacks *allocator)
{
    struct device *d = device_of(device);
    struct swapchain *sc = swapchain_of(handle);
    if (!sc) {
        if (handle && d->DestroySwapchainKHR) d->DestroySwapchainKHR(device, handle, allocator);
        return;
    }
    REMOVE(swapchains, sc);
    /* the window's second buffer goes with the last swapchain that used it */
    struct surface *s = sc->surface;
    pthread_mutex_lock(&s->lock);
    if (s->two && !has_swapchain(s)) {
        wait_shown(s);
        syscall(C3_win_ctl, s->window, 23);
        s->two = false;
    }
    pthread_mutex_unlock(&s->lock);
    free_swapchain(d, sc);
}

static VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR handle, uint32_t *count,
    VkImage *images)
{
    struct swapchain *sc = swapchain_of(handle);
    if (!sc) return device_of(device)->GetSwapchainImagesKHR(device, handle, count, images);
    VkImage all[MAX_IMAGES];
    for (uint32_t i = 0; i < sc->count; i++) all[i] = sc->images[i].image;
    return give(all, sc->count, sizeof(*all), count, images);
}

static VkResult acquire(struct device *d, struct swapchain *sc, uint64_t timeout, VkSemaphore semaphore,
                        VkFence fence, uint32_t *index)
{
    bool hidden;
    VkResult state = sc->retired ? VK_ERROR_OUT_OF_DATE_KHR : swapchain_state(sc, &hidden);
    if (state) return state;
    uint32_t i = 0, next = 0;
    for (; i < sc->count; i++) {
        next = (sc->last + 1 + i) % sc->count;
        if (!sc->images[next].acquired) break;
    }
    if (i == sc->count) {
        /* The app holds every image, and only its own present gives one back, which it may not call on this
         * swapchain while it is here: nothing can happen but the time passing */
        if (!timeout) return VK_NOT_READY;
        uint64_t now = now_ns();
        sleep_until(timeout < UINT64_MAX - now ? now + timeout : now + 3600ull * 1000000000ull);
        return VK_TIMEOUT;
    }
    if (semaphore || fence) {
        VkSubmitInfo signal = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                .signalSemaphoreCount = semaphore ? 1 : 0, .pSignalSemaphores = &semaphore };
        pthread_mutex_lock(&d->queue_lock);
        VkResult r = d->QueueSubmit(d->queues[0].handle, 1, &signal, fence);
        pthread_mutex_unlock(&d->queue_lock);
        if (r) return r;
    }
    sc->images[next].acquired = true;
    sc->last = next;
    *index = next;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImageKHR(VkDevice device, VkSwapchainKHR handle, uint64_t timeout,
    VkSemaphore semaphore, VkFence fence, uint32_t *index)
{
    struct device *d = device_of(device);
    struct swapchain *sc = swapchain_of(handle);
    if (!sc) return d->AcquireNextImageKHR(device, handle, timeout, semaphore, fence, index);
    return acquire(d, sc, timeout, semaphore, fence, index);
}

static VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *info,
    uint32_t *index)
{
    struct device *d = device_of(device);
    struct swapchain *sc = swapchain_of(info->swapchain);
    if (!sc) return d->AcquireNextImage2KHR(device, info, index);
    return acquire(d, sc, info->timeout, info->semaphore, info->fence, index);
}

/* Step 1 of a present: the commands that hand an image over (version 1: copy what changed where the CPU can read
 * it, into the one buffer, which so holds the whole last frame) */
static void record_copy(struct device *d, const struct swapchain *sc, const struct image *image, struct rect r)
{
    VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                       .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d->BeginCommandBuffer(image->copy, &begin);
    VkImageMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image->image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    d->CmdPipelineBarrier(image->copy, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                          0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy copy = { .bufferOffset = ((VkDeviceSize)r.y * sc->extent.width + (VkDeviceSize)r.x) * 4,
                               .bufferRowLength = sc->extent.width,
                               .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                               .imageOffset = { r.x, r.y, 0 }, .imageExtent = { (uint32_t)r.w, (uint32_t)r.h, 1 } };
    d->CmdCopyImageToBuffer(image->copy, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc->buffer, 1, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkBufferMemoryBarrier read = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = sc->buffer, .size = VK_WHOLE_SIZE };
    d->CmdPipelineBarrier(image->copy, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                          0, NULL, 1, &read, 1, &barrier);
    d->EndCommandBuffer(image->copy);
}

/* The copy commands of a swapchain belong to the family of the queue it is presented on */
static VkResult record_copies(struct device *d, struct swapchain *sc, uint32_t family)
{
    if (sc->pool && sc->pool_family == family) return VK_SUCCESS;
    if (sc->pool) d->DestroyCommandPool(d->handle, sc->pool, NULL);
    sc->pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                     .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family };
    VkResult r = d->CreateCommandPool(d->handle, &pool, NULL, &sc->pool);
    if (r) return r;
    sc->pool_family = family;
    for (uint32_t i = 0; i < sc->count; i++) {
        VkCommandBufferAllocateInfo one = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = sc->pool, .commandBufferCount = 1 };
        r = d->AllocateCommandBuffers(d->handle, &one, &sc->images[i].copy);
        if (!r) r = d->set_loader_data(d->handle, sc->images[i].copy);
        if (r) { d->DestroyCommandPool(d->handle, sc->pool, NULL); sc->pool = VK_NULL_HANDLE; return r; }
    }
    return VK_SUCCESS;
}

/* Step 3 of a present: wait for the image's turn and put it into the window.
 * FIFO is paced by the frame answers: the next frame is put in once the last one is on the screen. Where the
 * system gives none, and for a surface without a window, by the clock. IMMEDIATE does not wait. */
static VkResult show(struct device *d, struct swapchain *sc, struct rect changed)
{
    bool hidden;
    VkResult state = swapchain_state(sc, &hidden);
    if (state) return state;
    struct surface *s = sc->surface;
    bool fifo = sc->mode == VK_PRESENT_MODE_FIFO_KHR, waited = false;
    if (s->window && fifo) {
        pthread_mutex_lock(&s->lock);
        waited = wait_shown(s);
        pthread_mutex_unlock(&s->lock);
    }
    uint64_t period = waited ? 0 : hidden ? HIDDEN_NS : fifo ? FRAME_NS : 0;
    if (period) {
        uint64_t now = now_ns();
        if (sc->due > now) sleep_until(sc->due);
        else sc->due = now;
        sc->due += period;
    }
    if (!s->window) return VK_SUCCESS;
    VkMappedMemoryRange all = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = sc->buffer_memory,
                                .size = VK_WHOLE_SIZE };
    d->InvalidateMappedMemoryRanges(d->handle, 1, &all);
    pthread_mutex_lock(&s->lock);
    if (!fifo || !flip(sc, changed)) {
        sc->flipped = 0;                                /* the back buffer misses what goes to the front now */
        /* asked for every time: after a resize the window has other pixels, also back at its old size */
        struct c3_surface window;
        if (syscall(C3_win_surface, s->window, &window) < 0) {
            state = VK_ERROR_SURFACE_LOST_KHR;
        } else if ((uint32_t)window.w != sc->extent.width || (uint32_t)window.h != sc->extent.height) {
            state = VK_ERROR_OUT_OF_DATE_KHR;
        } else {
            copy_frame(&window, sc, changed);
            long serial = syscall(C3_win_ctl, s->window, fifo ? 19 : 11, changed.x, changed.y, changed.w, changed.h);
            if (fifo && serial > 0) s->asked = (int)serial;
        }
    }
    sc->shown = changed;
    pthread_mutex_unlock(&s->lock);
    return state;
}

/* VK_KHR_incremental_present: what the app says it changed, as one rectangle inside the image; all of it when
 * it says nothing */
static struct rect changed_of(const struct swapchain *sc, const VkPresentRegionKHR *region)
{
    const struct rect all = { 0, 0, (int32_t)sc->extent.width, (int32_t)sc->extent.height };
    if (!region || !region->rectangleCount || !region->pRectangles) return all;
    struct rect u = { 0 };
    for (uint32_t i = 0; i < region->rectangleCount; i++) {
        const VkRectLayerKHR *k = &region->pRectangles[i];
        int64_t x0 = k->offset.x < 0 ? 0 : k->offset.x, y0 = k->offset.y < 0 ? 0 : k->offset.y;
        int64_t x1 = (int64_t)k->offset.x + k->extent.width, y1 = (int64_t)k->offset.y + k->extent.height;
        if (x1 > all.w) x1 = all.w;
        if (y1 > all.h) y1 = all.h;
        if (x1 > x0 && y1 > y0) u = rect_union(u, (struct rect){ (int32_t)x0, (int32_t)y0, (int32_t)(x1 - x0), (int32_t)(y1 - y0) });
    }
    return u.w ? u : (struct rect){ 0, 0, 1, 1 };       /* nothing changed: still a frame, of one pixel */
}

static uint32_t family_of(const struct device *d, VkQueue queue)
{
    for (uint32_t i = 0; i < d->queue_count; i++) if (d->queues[i].handle == queue) return d->queues[i].family;
    return d->queues[0].family;
}

#define MAX_PRESENTED 16

static VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info)
{
    struct device *d = device_of(queue);
    uint32_t n = info->swapchainCount;
    if (!n || !swapchain_of(info->pSwapchains[0])) {
        pthread_mutex_lock(&d->queue_lock);
        VkResult r = d->QueuePresentKHR(queue, info);
        pthread_mutex_unlock(&d->queue_lock);
        return r;
    }
    if (n > MAX_PRESENTED) return VK_ERROR_OUT_OF_HOST_MEMORY;

    struct swapchain *chains[MAX_PRESENTED];
    struct rect changed[MAX_PRESENTED];
    VkCommandBuffer copies[MAX_PRESENTED];
    const VkPresentRegionsKHR *regions = NULL;
    for (const VkBaseInStructure *e = info->pNext; e; e = e->pNext)
        if (e->sType == VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR) regions = (const VkPresentRegionsKHR *)e;
    if (regions && regions->swapchainCount != n) regions = NULL;
    VkResult results[MAX_PRESENTED], r = VK_SUCCESS;
    uint32_t copied = 0;
    VkFence fence = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; i++) {
        struct swapchain *sc = chains[i] = swapchain_of(info->pSwapchains[i]);
        bool hidden;
        results[i] = sc ? swapchain_state(sc, &hidden) : VK_ERROR_SURFACE_LOST_KHR;
        if (results[i]) continue;
        results[i] = record_copies(d, sc, family_of(d, queue));
        if (results[i]) continue;
        changed[i] = changed_of(sc, regions && regions->pRegions ? &regions->pRegions[i] : NULL);
        struct image *image = &sc->images[info->pImageIndices[i]];
        record_copy(d, sc, image, changed[i]);
        copies[copied++] = image->copy;
        if (!fence) fence = sc->fence;
    }

    /* submitted also with nothing to copy: the app's semaphores have to be waited for in any case */
    VkPipelineStageFlags stages[MAX_PRESENTED];
    VkPipelineStageFlags *wait = stages;
    if (info->waitSemaphoreCount > MAX_PRESENTED) wait = malloc(info->waitSemaphoreCount * sizeof(*wait));
    if (!wait) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < info->waitSemaphoreCount; i++) wait[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = info->waitSemaphoreCount,
        .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = wait, .commandBufferCount = copied,
        .pCommandBuffers = copies };
    if (fence) d->ResetFences(d->handle, 1, &fence);
    pthread_mutex_lock(&d->queue_lock);
    if (copied || info->waitSemaphoreCount) r = d->QueueSubmit(queue, 1, &submit, fence);
    pthread_mutex_unlock(&d->queue_lock);
    if (wait != stages) free(wait);
    /* step 2 */
    if (!r && fence) r = d->WaitForFences(d->handle, 1, &fence, VK_TRUE, UINT64_MAX);
    if (r) return r;

    for (uint32_t i = 0; i < n; i++) {
        if (!results[i]) results[i] = show(d, chains[i], changed[i]);
        if (chains[i]) chains[i]->images[info->pImageIndices[i]].acquired = false;
        if (info->pResults) info->pResults[i] = results[i];
        if (results[i] < 0 && (r >= 0 || results[i] == VK_ERROR_SURFACE_LOST_KHR)) r = results[i];
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL GetDeviceGroupPresentCapabilitiesKHR(VkDevice device,
    VkDeviceGroupPresentCapabilitiesKHR *caps)
{
    memset(caps->presentMask, 0, sizeof(caps->presentMask));
    caps->presentMask[0] = 1;
    caps->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL GetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface,
    VkDeviceGroupPresentModeFlagsKHR *modes)
{
    if (!surface_of(surface)) return device_of(device)->GetDeviceGroupSurfacePresentModesKHR(device, surface, modes);
    *modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

/* ---- the app's use of its queues, kept apart from ours ---- */

#define LOCKED(type, object, call) \
    struct device *d = device_of(object); \
    pthread_mutex_lock(&d->queue_lock); \
    type r = d->call; \
    pthread_mutex_unlock(&d->queue_lock); \
    return r

static VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo *s, VkFence fence)
{ LOCKED(VkResult, queue, QueueSubmit(queue, n, s, fence)); }
static VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2 *s, VkFence fence)
{ LOCKED(VkResult, queue, QueueSubmit2(queue, n, s, fence)); }
static VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2KHR(VkQueue queue, uint32_t n, const VkSubmitInfo2 *s, VkFence fence)
{ LOCKED(VkResult, queue, QueueSubmit2KHR(queue, n, s, fence)); }
static VKAPI_ATTR VkResult VKAPI_CALL QueueBindSparse(VkQueue queue, uint32_t n, const VkBindSparseInfo *s,
                                                      VkFence fence)
{ LOCKED(VkResult, queue, QueueBindSparse(queue, n, s, fence)); }
static VKAPI_ATTR VkResult VKAPI_CALL QueueWaitIdle(VkQueue queue)
{ LOCKED(VkResult, queue, QueueWaitIdle(queue)); }
static VKAPI_ATTR VkResult VKAPI_CALL DeviceWaitIdle(VkDevice device)
{ LOCKED(VkResult, device, DeviceWaitIdle(device)); }

/* ---- instance and device ---- */

/* The link of a create info's chain that leads down the layers */
static void *chain_info(const void *next, VkStructureType type, VkLayerFunction function)
{
    for (const VkLayerInstanceCreateInfo *i = next; i; i = i->pNext)
        if (i->sType == type && i->function == function) return (void *)i;
    return NULL;
}
_Static_assert(offsetof(VkLayerInstanceCreateInfo, function) == offsetof(VkLayerDeviceCreateInfo, function),
               "chain_info() reads both");

static VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info,
    const VkAllocationCallbacks *allocator, VkInstance *out)
{
    VkLayerInstanceCreateInfo *link =
        chain_info(info->pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult r = create(info, allocator, out);
    if (r) return r;
    struct instance *i = calloc(1, sizeof(*i));
    if (!i) return VK_ERROR_OUT_OF_HOST_MEMORY;
    i->handle = *out;
    i->key = key_of(*out);
    i->gipa = gipa;
#define LOAD(name) i->name = (PFN_vk##name)gipa(*out, "vk" #name);
    INSTANCE_FUNCTIONS(LOAD)
#undef LOAD
    ADD(instances, i);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks *allocator)
{
    if (!instance) return;
    struct instance *i = instance_of(instance);
    REMOVE(instances, i);
    i->DestroyInstance(instance, allocator);
    free(i);
}

/* Window-system device extensions that a driver may have of its own and that do not work on our surfaces */
static bool hidden_extension(const char *name)
{
    static const char *const names[] = {
        "VK_KHR_swapchain_maintenance1", "VK_EXT_swapchain_maintenance1", "VK_KHR_swapchain_mutable_format",
        "VK_KHR_present_id", "VK_KHR_present_id2", "VK_KHR_present_wait", "VK_KHR_present_wait2",
        "VK_KHR_display_swapchain", "VK_KHR_shared_presentable_image",
        "VK_KHR_present_mode_fifo_latest_ready", "VK_EXT_present_mode_fifo_latest_ready", "VK_EXT_hdr_metadata",
        "VK_EXT_display_control", "VK_EXT_present_timing", "VK_GOOGLE_display_timing" };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) if (!strcmp(name, names[i])) return true;
    return false;
}

static VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice physical,
    const char *layer, uint32_t *count, VkExtensionProperties *properties)
{
    static const VkExtensionProperties ours[] = {
        { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION },
        { VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME, VK_KHR_INCREMENTAL_PRESENT_SPEC_VERSION } };
    if (layer && !strcmp(layer, LAYER_NAME)) return give(ours, 2, sizeof(*ours), count, properties);
    struct instance *i = instance_of(physical);
    if (layer) return i->EnumerateDeviceExtensionProperties(physical, layer, count, properties);
    uint32_t n = 0, kept = 0;
    VkResult r = i->EnumerateDeviceExtensionProperties(physical, NULL, &n, NULL);
    if (r) return r;
    VkExtensionProperties *all = malloc((n ? n : 1) * sizeof(*all));
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    r = i->EnumerateDeviceExtensionProperties(physical, NULL, &n, all);
    for (uint32_t e = 0; !r && e < n; e++) if (!hidden_extension(all[e].extensionName)) all[kept++] = all[e];
    if (!r) r = give(all, kept, sizeof(*all), count, properties);
    free(all);
    return r;
}

static bool has_extension(struct instance *i, VkPhysicalDevice physical, const char *name)
{
    uint32_t n = 0;
    bool found = false;
    if (i->EnumerateDeviceExtensionProperties(physical, NULL, &n, NULL) || !n) return false;
    VkExtensionProperties *all = malloc(n * sizeof(*all));
    if (all && !i->EnumerateDeviceExtensionProperties(physical, NULL, &n, all))
        for (uint32_t e = 0; e < n; e++) found |= !strcmp(all[e].extensionName, name);
    free(all);
    return found;
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
    const VkAllocationCallbacks *allocator, VkDevice *out)
{
    struct instance *i = instance_of(physical);
    VkLayerDeviceCreateInfo *link =
        chain_info(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LAYER_LINK_INFO);
    VkLayerDeviceCreateInfo *callback =
        chain_info(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LOADER_DATA_CALLBACK);
    if (!link || !link->u.pLayerInfo || !callback) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    /* the driver may not know VK_KHR_swapchain: it is ours, so it does not go down */
    const char **names = malloc((info->enabledExtensionCount + 1) * sizeof(*names));
    if (!names) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkDeviceCreateInfo down = *info;
    uint32_t n = 0;
    bool swapchain = false, foreign = false;
    for (uint32_t e = 0; e < info->enabledExtensionCount; e++) {
        const char *name = info->ppEnabledExtensionNames[e];
        if (!strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) { swapchain = true; continue; }
        if (!strcmp(name, VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME)) continue;     /* ours too */
        foreign |= !strcmp(name, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        names[n++] = name;
    }
    /* Venus turns an image's hand-over to the presentation layout into one to the "foreign" queue family */
    if (swapchain && !foreign && has_extension(i, physical, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME))
        names[n++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
    down.ppEnabledExtensionNames = names;
    down.enabledExtensionCount = n;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(i->handle, "vkCreateDevice");
    VkResult r = create(physical, &down, allocator, out);
    free(names);
    if (r) return r;

    struct device *d = calloc(1, sizeof(*d));
    if (!d) return VK_ERROR_OUT_OF_HOST_MEMORY;
    d->handle = *out;
    d->key = key_of(*out);
    d->set_loader_data = callback->u.pfnSetDeviceLoaderData;
    d->gdpa = gdpa;
    d->swapchain = swapchain;
    pthread_mutex_init(&d->queue_lock, NULL);
    i->GetPhysicalDeviceMemoryProperties(physical, &d->memory);
#define LOAD(name) d->name = (PFN_vk##name)gdpa(*out, "vk" #name);
    DEVICE_FUNCTIONS(LOAD)
#undef LOAD
    for (uint32_t q = 0; q < info->queueCreateInfoCount; q++) {
        const VkDeviceQueueCreateInfo *queues = &info->pQueueCreateInfos[q];
        for (uint32_t index = 0; !queues->flags && index < queues->queueCount && d->queue_count < MAX_QUEUES; index++) {
            VkQueue queue;
            d->GetDeviceQueue(*out, queues->queueFamilyIndex, index, &queue);
            d->set_loader_data(*out, queue);
            d->queues[d->queue_count].handle = queue;
            d->queues[d->queue_count++].family = queues->queueFamilyIndex;
        }
    }
    ADD(devices, d);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks *allocator)
{
    if (!device) return;
    struct device *d = device_of(device);
    REMOVE(devices, d);
    d->DestroyDevice(device, allocator);
    pthread_mutex_destroy(&d->queue_lock);
    free(d);
}

struct entry { const char *name; PFN_vkVoidFunction function; };
#define ENTRY(name) { "vk" #name, (PFN_vkVoidFunction)name }

static PFN_vkVoidFunction find(const struct entry *table, size_t n, const char *name)
{
    for (size_t i = 0; i < n; i++) if (!strcmp(table[i].name, name)) return table[i].function;
    return NULL;
}

/* Queue functions, given out when there is something below them */
static const struct entry queue_entries[] = {
    ENTRY(QueueSubmit), ENTRY(QueueSubmit2), ENTRY(QueueSubmit2KHR), ENTRY(QueueBindSparse), ENTRY(QueueWaitIdle),
    ENTRY(DeviceWaitIdle) };
/* VK_KHR_swapchain, ours whatever the driver has */
static const struct entry swapchain_entries[] = {
    ENTRY(CreateSwapchainKHR), ENTRY(DestroySwapchainKHR), ENTRY(GetSwapchainImagesKHR), ENTRY(AcquireNextImageKHR),
    ENTRY(AcquireNextImage2KHR), ENTRY(QueuePresentKHR), ENTRY(GetDeviceGroupPresentCapabilitiesKHR),
    ENTRY(GetDeviceGroupSurfacePresentModesKHR) };
#define COUNT(a) (sizeof(a) / sizeof(*(a)))

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name)
{
    struct device *d = device_of(device);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)GetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)DestroyDevice;
    PFN_vkVoidFunction ours = find(swapchain_entries, COUNT(swapchain_entries), name);
    if (ours) return d->swapchain ? ours : NULL;
    ours = find(queue_entries, COUNT(queue_entries), name);
    PFN_vkVoidFunction below = d->gdpa(device, name);
    return ours && below ? ours : below;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name)
{
    static const struct entry entries[] = {
        ENTRY(GetInstanceProcAddr), ENTRY(CreateInstance), ENTRY(DestroyInstance), ENTRY(CreateDevice),
        ENTRY(EnumerateDeviceExtensionProperties), ENTRY(GetDeviceProcAddr), ENTRY(DestroyDevice),
        ENTRY(CreateHeadlessSurfaceEXT), ENTRY(DestroySurfaceKHR), ENTRY(GetPhysicalDeviceSurfaceSupportKHR),
        ENTRY(GetPhysicalDeviceSurfaceCapabilitiesKHR), ENTRY(GetPhysicalDeviceSurfaceFormatsKHR),
        ENTRY(GetPhysicalDeviceSurfacePresentModesKHR), ENTRY(GetPhysicalDevicePresentRectanglesKHR) };
    PFN_vkVoidFunction ours = find(entries, COUNT(entries), name);
    if (ours) return ours;
    ours = find(swapchain_entries, COUNT(swapchain_entries), name);
    if (!ours) ours = find(queue_entries, COUNT(queue_entries), name);
    if (ours) return ours;
    struct instance *i = instance ? instance_of(instance) : NULL;
    return i ? i->gipa(instance, name) : NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *layer)
{
    if (layer->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || layer->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    layer->loaderLayerInterfaceVersion = 2;
    layer->pfnGetInstanceProcAddr = GetInstanceProcAddr;
    layer->pfnGetDeviceProcAddr = GetDeviceProcAddr;
    layer->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
