/* Checks of the window-system layer (wsi.c, docs/graphics/vulkan-package.md "Window output") on a MeoOS window.
 *   wsitest              surfaces, swapchains, pixels in the window, resize, two windows, closed windows;
 *                        ends with "wsitest: passed". With frames that are copied (MEOOS_WSI_COPY): only those
 *                        are in the window's own pixels, where a program can look
 *   wsitest shared       the same for images that the window shows itself, without a copy
 *   wsitest leak [n]     makes a swapchain anew n times (default 1000), with pauses around it to read the memory
 *   wsitest loop         presents until the window is closed or the program is ended
 *   wsitest region       times IMMEDIATE frames of a window of up to 1280x720, whole and with a 64x32 changed part
 * The window calls are MeoOS's own system calls (include/c3os_syscall.h). */
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "c3os_syscall.h"
#include "meoos.h"
#include "vk_meoos.h"

#define SECOND 1000000000ull
#define MAX_IMAGES 3

/* MeoOS: the manifest (the program asks for the GPU) */
__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct { uint32_t namesz, descsz, type; char name[8]; uint16_t version, size; uint32_t request, flags, zero; }
note = { 5, 16, 1, "c3os", 1, 16, 1u << 20 /* SBX_GPU */, 0, 0 };

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("wsitest FAIL: %s (line %d)\n", what, __LINE__); failures++; } } while (0)
#define MUST(call) do { VkResult r_ = (call); if (r_) { \
    printf("wsitest FAIL: %s = %d (line %d)\n", #call, r_, __LINE__); exit(1); } } while (0)

static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkFence fence;
static VkSemaphore acquired, drawn;

struct chain {
    int window;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkExtent2D extent;
    VkImage images[MAX_IMAGES];
    uint32_t count;
};

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int window_new(int w, int h)
{
    struct c3_surface pixels;
    long id = syscall(C3_win_create, "Vulkan window test", w, h, &pixels);
    if (id < 0) { puts("wsitest FAIL: no window"); exit(1); }
    return (int)id;
}

static void set_up(void)
{
    meoos_vulkan_env();
    const char *extensions[] = { "VK_KHR_surface", "VK_EXT_headless_surface", VK_MEOOS_SURFACE_EXTENSION_NAME };
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                  .enabledExtensionCount = 3, .ppEnabledExtensionNames = extensions };
    MUST(vkCreateInstance(&info, NULL, &instance));
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, &physical);
    if ((r && r != VK_INCOMPLETE) || !n) { puts("wsitest FAIL: no usable GPU"); exit(1); }
    float priority = 1;
    VkDeviceQueueCreateInfo one = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                    .pQueuePriorities = &priority };
    const char *wanted[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME };
    VkDeviceCreateInfo dev = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &one, .enabledExtensionCount = 2,
                               .ppEnabledExtensionNames = wanted };
    MUST(vkCreateDevice(physical, &dev, NULL, &device));
    vkGetDeviceQueue(device, 0, 0, &queue);
    VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                     .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool commands;
    MUST(vkCreateCommandPool(device, &pool, NULL, &commands));
    VkCommandBufferAllocateInfo buffer = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                           .commandPool = commands, .commandBufferCount = 1 };
    MUST(vkAllocateCommandBuffers(device, &buffer, &cmd));
    VkFenceCreateInfo f = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    MUST(vkCreateFence(device, &f, NULL, &fence));
    VkSemaphoreCreateInfo s = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    MUST(vkCreateSemaphore(device, &s, NULL, &acquired));
    MUST(vkCreateSemaphore(device, &s, NULL, &drawn));
}

/* A swapchain of the surface's size of now, in place of the one the chain has */
static VkResult make(struct chain *c, VkFormat format, VkPresentModeKHR mode)
{
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, c->surface, &caps);
    if (r) return r;
    c->extent = caps.currentExtent.width == 0xFFFFFFFF ? (VkExtent2D){ 64, 64 } : caps.currentExtent;
    VkSwapchainKHR old = c->swapchain;
    VkSwapchainCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = c->surface,
        .minImageCount = caps.minImageCount, .imageFormat = format,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = c->extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = mode, .clipped = VK_TRUE,
        .oldSwapchain = old };
    r = vkCreateSwapchainKHR(device, &info, NULL, &c->swapchain);
    if (r) { c->swapchain = old; return r; }
    if (old) vkDestroySwapchainKHR(device, old, NULL);
    c->count = MAX_IMAGES;
    return vkGetSwapchainImagesKHR(device, c->swapchain, &c->count, c->images);
}

static struct chain chain_new(int window, VkPresentModeKHR mode)
{
    struct chain c = { .window = window };
    if (window) MUST(vkCreateMeoosSurfaceMEOOS(instance, window, &c.surface));
    else {
        PFN_vkCreateHeadlessSurfaceEXT headless =
            (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT");
        VkHeadlessSurfaceCreateInfoEXT info = { .sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT };
        MUST(headless(instance, &info, NULL, &c.surface));
    }
    MUST(make(&c, VK_FORMAT_B8G8R8A8_UNORM, mode));
    return c;
}

static void chain_free(struct chain *c)
{
    vkDestroySwapchainKHR(device, c->swapchain, NULL);
    vkDestroySurfaceKHR(instance, c->surface, NULL);
}

static void barrier(VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                         1, &b);
}

/* Fill an acquired image with one colour, waiting for `wait` if given; signals `drawn` */
static void fill(VkImage image, const float colour[4], VkSemaphore wait)
{
    VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    MUST(vkBeginCommandBuffer(cmd, &begin));
    barrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue value = { .float32 = { colour[0], colour[1], colour[2], colour[3] } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &all);
    barrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    MUST(vkEndCommandBuffer(cmd));
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait ? 1 : 0,
        .pWaitSemaphores = &wait, .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &drawn };
    MUST(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
}

/* Present an image; `part`: only that part changed (VK_KHR_incremental_present) */
static VkResult present_part(struct chain *c, uint32_t index, const VkRectLayerKHR *part)
{
    VkPresentRegionKHR region = { .rectangleCount = 1, .pRectangles = part };
    VkPresentRegionsKHR regions = { .sType = VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR, .swapchainCount = 1,
                                    .pRegions = &region };
    VkPresentInfoKHR info = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext = part ? &regions : NULL,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &drawn, .swapchainCount = 1, .pSwapchains = &c->swapchain,
        .pImageIndices = &index };
    VkResult r = vkQueuePresentKHR(queue, &info);
    vkQueueWaitIdle(queue);                     /* one command buffer and semaphores for every frame */
    return r;
}

static VkResult present(struct chain *c, uint32_t index) { return present_part(c, index, NULL); }

/* One frame of one colour, of which only `part` is said to have changed if given: the result of the acquire, or
 * else of the present */
static VkResult frame_part(struct chain *c, const float colour[4], const VkRectLayerKHR *part)
{
    uint32_t index;
    VkResult r = vkAcquireNextImageKHR(device, c->swapchain, SECOND, acquired, VK_NULL_HANDLE, &index);
    if (r) return r;
    fill(c->images[index], colour, acquired);
    return present_part(c, index, part);
}

static VkResult frame(struct chain *c, const float colour[4]) { return frame_part(c, colour, NULL); }

/* The window's own pixels: are they `rgb` in every corner and the middle, give or take one step? */
static bool looks(const struct chain *c, uint32_t rgb, bool say)
{
    struct c3_surface s;
    if (syscall(C3_win_surface, c->window, &s) < 0) return false;
    if ((uint32_t)s.w != c->extent.width || (uint32_t)s.h != c->extent.height) return false;
    const uint32_t *px = (const uint32_t *)(uintptr_t)s.px;
    int x[] = { 0, s.w - 1, 0, s.w - 1, s.w / 2 }, y[] = { 0, 0, s.h - 1, s.h - 1, s.h / 2 };
    for (int i = 0; i < 5; i++) {
        uint32_t got = px[(size_t)y[i] * (size_t)s.stride + (size_t)x[i]];
        for (int shift = 0; shift <= 16; shift += 8)
            if (abs((int)(got >> shift & 255) - (int)(rgb >> shift & 255)) > 1) {
                if (say) printf("wsitest: pixel %d,%d is %06x, not %06x\n", x[i], y[i], got & 0xffffff, rgb);
                return false;
            }
    }
    return true;
}

/* A FIFO frame is swapped in by the display server's next turn, after the present has returned */
static bool shows(const struct chain *c, uint32_t rgb)
{
    for (int i = 0; i < 100; i++) {
        if (looks(c, rgb, false)) return true;
        usleep(5000);
    }
    return looks(c, rgb, true);
}

/* Is the window's pixel x,y `rgb` (give or take one step), once the display server has had its turn? */
static bool pixel_is(const struct chain *c, int x, int y, uint32_t rgb)
{
    for (int i = 0; i < 100; i++) {
        struct c3_surface s;
        if (syscall(C3_win_surface, c->window, &s) < 0) return false;
        uint32_t got = ((const uint32_t *)(uintptr_t)s.px)[(size_t)y * (size_t)s.stride + (size_t)x];
        bool same = true;
        for (int shift = 0; shift <= 16; shift += 8)
            same &= abs((int)(got >> shift & 255) - (int)(rgb >> shift & 255)) <= 1;
        if (same) return true;
        if (i == 99) printf("wsitest: pixel %d,%d is %06x, not %06x\n", x, y, got & 0xffffff, rgb);
        usleep(5000);
    }
    return false;
}

static const float blue[4] = { 0x20 / 255.f, 0x40 / 255.f, 0xc0 / 255.f, 1 };
static const float red[4] = { 0xc0 / 255.f, 0x20 / 255.f, 0x10 / 255.f, 1 };
static const float half[4] = { 0.5f, 0.5f, 0.5f, 1 };

static void queries(struct chain *c)
{
    VkBool32 supported = VK_FALSE;
    MUST(vkGetPhysicalDeviceSurfaceSupportKHR(physical, 0, c->surface, &supported));
    CHECK(supported, "the queue family can present");
    VkSurfaceCapabilitiesKHR caps;
    MUST(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, c->surface, &caps));
    CHECK(caps.currentExtent.width == 320 && caps.currentExtent.height == 240, "the extent is the window's size");
    VkSurfaceFormatKHR formats[4];
    uint32_t n = 4;
    MUST(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, c->surface, &n, formats));
    CHECK(n == 2 && formats[0].format == VK_FORMAT_B8G8R8A8_UNORM, "two formats, UNORM first");
    VkPresentModeKHR modes[4];
    n = 4;
    MUST(vkGetPhysicalDeviceSurfacePresentModesKHR(physical, c->surface, &n, modes));
    CHECK(n == 2 && modes[0] == VK_PRESENT_MODE_FIFO_KHR && modes[1] == VK_PRESENT_MODE_IMMEDIATE_KHR,
          "present modes FIFO and IMMEDIATE");
    VkSurfaceKHR none;
    CHECK(vkCreateMeoosSurfaceMEOOS(instance, 9999, &none) == VK_ERROR_SURFACE_LOST_KHR, "no surface of no window");
}

static void pixels(struct chain *c)
{
    CHECK(frame(c, blue) == VK_SUCCESS && shows(c, 0x2040c0), "the presented image is in the window");
    CHECK(frame(c, red) == VK_SUCCESS && shows(c, 0xc02010), "and the next one");
    MUST(make(c, VK_FORMAT_B8G8R8A8_SRGB, VK_PRESENT_MODE_FIFO_KHR));
    CHECK(frame(c, half) == VK_SUCCESS && shows(c, 0xbcbcbc), "the sRGB format is encoded by the GPU");
    MUST(make(c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR));
    CHECK(frame(c, half) == VK_SUCCESS && shows(c, 0x808080), "UNORM is copied as it is");

    /* a fence instead of a semaphore */
    uint32_t index;
    MUST(vkAcquireNextImageKHR(device, c->swapchain, SECOND, VK_NULL_HANDLE, fence, &index));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, SECOND) == VK_SUCCESS, "the acquire fence is signalled");
    vkResetFences(device, 1, &fence);
    fill(c->images[index], blue, VK_NULL_HANDLE);
    CHECK(present(c, index) == VK_SUCCESS && shows(c, 0x2040c0), "present after an acquire with a fence");
}

/* VK_KHR_incremental_present: only the parts said to have changed reach the window, also when the frames go
 * into the window's two buffers in turn */
static void regions(struct chain *c)
{
    const VkRectLayerKHR first = { { 10, 10 }, { 20, 20 }, 0 }, second = { { 200, 100 }, { 30, 40 }, 0 },
                         outside = { { 300, 230 }, { 100, 100 }, 0 };
    CHECK(frame(c, red) == VK_SUCCESS && shows(c, 0xc02010), "a whole red frame");
    CHECK(frame_part(c, blue, &first) == VK_SUCCESS && pixel_is(c, 15, 15, 0x2040c0) && pixel_is(c, 40, 40, 0xc02010)
          && pixel_is(c, 160, 120, 0xc02010), "only the changed part of a blue frame");
    CHECK(frame_part(c, half, &second) == VK_SUCCESS && pixel_is(c, 210, 110, 0x808080)
          && pixel_is(c, 15, 15, 0x2040c0) && pixel_is(c, 160, 120, 0xc02010),
          "the next part, and the one before stays");
    CHECK(frame_part(c, blue, &outside) == VK_SUCCESS && pixel_is(c, 310, 235, 0x2040c0)
          && pixel_is(c, 210, 110, 0x808080), "a part reaching past the image is cut");
    CHECK(frame(c, blue) == VK_SUCCESS && shows(c, 0x2040c0), "a frame without parts is whole");
}

/* Frame times of IMMEDIATE presents of a window of up to 1280x720, whole and with a small changed part */
static void region_timing(void)
{
    struct chain c = chain_new(window_new(1280, 720), VK_PRESENT_MODE_IMMEDIATE_KHR);
    const VkRectLayerKHR caret = { { 600, 340 }, { 64, 32 }, 0 };
    for (int part = 0; part < 2; part++) {
        for (int i = 0; i < 10; i++) MUST(frame_part(&c, blue, part ? &caret : NULL));
        double start = now();
        for (int i = 0; i < 120; i++) MUST(frame_part(&c, i & 1 ? blue : red, part ? &caret : NULL));
        printf("wsitest: %ux%u IMMEDIATE, %s: %.2f ms a frame\n", c.extent.width, c.extent.height,
               part ? "64x32 changed" : "whole", (now() - start) * 1000 / 120);
    }
    chain_free(&c);
}

static void timeouts(struct chain *c)
{
    uint32_t held[MAX_IMAGES], index;
    for (uint32_t i = 0; i < c->count; i++) {
        MUST(vkAcquireNextImageKHR(device, c->swapchain, SECOND, VK_NULL_HANDLE, fence, &held[i]));
        MUST(vkWaitForFences(device, 1, &fence, VK_TRUE, SECOND));
        MUST(vkResetFences(device, 1, &fence));
    }
    CHECK(vkAcquireNextImageKHR(device, c->swapchain, 0, acquired, VK_NULL_HANDLE, &index) == VK_NOT_READY,
          "no image left, timeout 0");
    double start = now();
    CHECK(vkAcquireNextImageKHR(device, c->swapchain, SECOND / 10, acquired, VK_NULL_HANDLE, &index) == VK_TIMEOUT,
          "no image left, 100 ms");
    CHECK(now() - start >= 0.095 && now() - start < 1, "after 100 ms");
    for (uint32_t i = 0; i < c->count; i++) {
        fill(c->images[held[i]], red, VK_NULL_HANDLE);
        CHECK(present(c, held[i]) == VK_SUCCESS, "a held image is presented");
    }
    CHECK(frame(c, blue) == VK_SUCCESS, "and the images are there again");
}

static double sixty_frames(struct chain *c)
{
    double start = now();
    for (int i = 0; i < 60; i++) MUST(frame(c, blue));
    return now() - start;
}

static void pacing(struct chain *c)
{
    double fifo = sixty_frames(c);
    MUST(make(c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_IMMEDIATE_KHR));
    double immediate = sixty_frames(c);
    printf("wsitest: 60 frames, FIFO %.0f ms, IMMEDIATE %.0f ms\n", fifo * 1000, immediate * 1000);
    CHECK(fifo >= 0.9, "FIFO waits for a frame's time");
    CHECK(immediate < fifo, "IMMEDIATE does not");
    MUST(make(c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR));
}

static void resize(struct chain *c)
{
    uint32_t index;
    MUST(vkAcquireNextImageKHR(device, c->swapchain, SECOND, acquired, VK_NULL_HANDLE, &index));
    fill(c->images[index], blue, acquired);
    syscall(C3_win_ctl, c->window, 4, 400, 300);
    CHECK(present(c, index) == VK_ERROR_OUT_OF_DATE_KHR, "present after a resize is out of date");
    CHECK(vkAcquireNextImageKHR(device, c->swapchain, SECOND, acquired, VK_NULL_HANDLE, &index)
          == VK_ERROR_OUT_OF_DATE_KHR, "so is acquire");

    VkSwapchainKHR second = VK_NULL_HANDLE, first = c->swapchain;
    MUST(make(c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR));
    CHECK(c->extent.width == 400 && c->extent.height == 300 && c->swapchain != first, "a swapchain of the new size");
    VkSwapchainCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = c->surface,
        .minImageCount = 2, .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageExtent = c->extent,
        .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR };
    CHECK(vkCreateSwapchainKHR(device, &info, NULL, &second) == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR,
          "a second swapchain without oldSwapchain is refused");
    CHECK(frame(c, red) == VK_SUCCESS && shows(c, 0xc02010), "pixels at the new size");
}

struct closing { int window; useconds_t after; };

static void *close_later(void *arg)
{
    const struct closing *c = arg;
    usleep(c->after);
    syscall(C3_win_close, c->window);
    return NULL;
}

static void two_windows(struct chain *a)
{
    struct chain b = chain_new(window_new(200, 160), VK_PRESENT_MODE_FIFO_KHR);
    CHECK(frame(a, blue) == VK_SUCCESS && frame(&b, red) == VK_SUCCESS, "two swapchains");
    CHECK(shows(a, 0x2040c0) && shows(&b, 0xc02010), "each window has its own image");

    /* both in one present, then again with the second window closed in between */
    for (int closed = 0; closed < 2; closed++) {
        struct chain *both[2] = { a, &b };
        uint32_t index[2];
        for (int i = 0; i < 2; i++) {
            MUST(vkAcquireNextImageKHR(device, both[i]->swapchain, SECOND, VK_NULL_HANDLE, fence, &index[i]));
            MUST(vkWaitForFences(device, 1, &fence, VK_TRUE, SECOND));
            MUST(vkResetFences(device, 1, &fence));
            fill(both[i]->images[index[i]], i == closed ? blue : red, VK_NULL_HANDLE);
            if (!i) {           /* `drawn` is binary: taken before the second image signals it again */
                VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                VkSubmitInfo take = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                                      .pWaitSemaphores = &drawn, .pWaitDstStageMask = &stage };
                MUST(vkQueueSubmit(queue, 1, &take, VK_NULL_HANDLE));
            }
            MUST(vkQueueWaitIdle(queue));
        }
        if (closed) syscall(C3_win_close, b.window);
        VkSwapchainKHR chains[2] = { a->swapchain, b.swapchain };
        VkResult results[2];
        VkPresentInfoKHR info = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
            .pWaitSemaphores = &drawn, .swapchainCount = 2, .pSwapchains = chains, .pImageIndices = index,
            .pResults = results };
        VkResult r = vkQueuePresentKHR(queue, &info);
        MUST(vkQueueWaitIdle(queue));
        if (!closed)
            CHECK(r == VK_SUCCESS && shows(a, 0x2040c0) && shows(&b, 0xc02010), "one present of two swapchains");
        else
            CHECK(r == VK_ERROR_SURFACE_LOST_KHR && results[0] == VK_SUCCESS
                  && results[1] == VK_ERROR_SURFACE_LOST_KHR && shows(a, 0xc02010),
                  "a closed window loses its surface, the other one is shown");
    }
    uint32_t index;
    VkSurfaceCapabilitiesKHR caps;
    CHECK(vkAcquireNextImageKHR(device, b.swapchain, 0, acquired, VK_NULL_HANDLE, &index)
          == VK_ERROR_SURFACE_LOST_KHR, "acquire of a closed window");
    CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, b.surface, &caps) == VK_ERROR_SURFACE_LOST_KHR,
          "capabilities of a closed window");
    chain_free(&b);
}

static void closed_while_presenting(void)
{
    struct chain c = chain_new(window_new(200, 160), VK_PRESENT_MODE_IMMEDIATE_KHR);
    struct closing later = { c.window, 200000 };
    pthread_t thread;
    pthread_create(&thread, NULL, close_later, &later);
    VkResult r = VK_SUCCESS;
    for (double start = now(); !r && now() - start < 10;) r = frame(&c, blue);
    pthread_join(thread, NULL);
    CHECK(r == VK_ERROR_SURFACE_LOST_KHR, "closed from another thread while presenting");
    chain_free(&c);
}

/* Does the window show this chain's own images, and is the last one `rgb`? The window lets go of its buffers, which
 * leaves the last picture in its own pixels; the chain needs a new swapchain after it. */
static bool shared_is(struct chain *c, uint32_t rgb)
{
    for (int i = 0; i < 20; i++) usleep(5000);                  /* the frame may still wait for the display's turn */
    if (looks(c, rgb, false)) { puts("wsitest: the picture was copied"); return false; }
    return !syscall(C3_win_ctl, c->window, 28, 1L) && !syscall(C3_win_ctl, c->window, 28, -1L) && looks(c, rgb, true);
}

/* A window that opens or changes its size is animated, and the display server copies its picture meanwhile */
static void settle(void) { sleep(1); }

static void shared(void)
{
    struct chain c = chain_new(window_new(320, 240), VK_PRESENT_MODE_FIFO_KHR);
    settle();
    CHECK(frame(&c, red) == VK_SUCCESS && frame(&c, blue) == VK_SUCCESS && shared_is(&c, 0x2040c0),
          "the window shows the image itself");
    MUST(make(&c, VK_FORMAT_B8G8R8A8_SRGB, VK_PRESENT_MODE_FIFO_KHR));
    CHECK(frame(&c, half) == VK_SUCCESS && shared_is(&c, 0xbcbcbc), "the sRGB format is encoded by the GPU");
    MUST(make(&c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR));
    timeouts(&c);
    double fifo = sixty_frames(&c);
    printf("wsitest: 60 shared frames %.0f ms\n", fifo * 1000);
    CHECK(fifo >= 0.9, "FIFO waits for a frame's time");
    syscall(C3_win_ctl, c.window, 4, 400, 300);
    CHECK(frame(&c, red) == VK_ERROR_OUT_OF_DATE_KHR, "a resize ends the swapchain");
    settle();
    MUST(make(&c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_FIFO_KHR));
    CHECK(frame(&c, red) == VK_SUCCESS && shared_is(&c, 0xc02010), "an image of the new size");
    MUST(make(&c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_IMMEDIATE_KHR));
    CHECK(frame(&c, blue) == VK_SUCCESS && shows(&c, 0x2040c0), "IMMEDIATE copies");
    chain_free(&c);
}

static void headless(void)
{
    struct chain c = chain_new(0, VK_PRESENT_MODE_FIFO_KHR);
    CHECK(frame(&c, blue) == VK_SUCCESS, "a headless surface takes frames");
    chain_free(&c);
}

static void leak(int times)
{
    struct chain c = chain_new(window_new(320, 240), VK_PRESENT_MODE_IMMEDIATE_KHR);
    static const char *const marks[] = { "warm", "half", "made anew" };
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < (round ? times / 2 : 10); i++) {
            MUST(make(&c, VK_FORMAT_B8G8R8A8_UNORM, VK_PRESENT_MODE_IMMEDIATE_KHR));
            MUST(frame(&c, blue));
        }
        printf("wsitest: %s\n", marks[round]);
        fflush(stdout);
        sleep(4);
    }
    chain_free(&c);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    bool sharing = argc > 1 && (!strcmp(argv[1], "shared") || !strcmp(argv[1], "loop"));
    if (!sharing) setenv("MEOOS_WSI_COPY", "1", 1);
    set_up();
    if (argc > 1 && !strcmp(argv[1], "leak")) {
        leak(argc > 2 ? atoi(argv[2]) : 1000);
    } else if (argc > 1 && !strcmp(argv[1], "region")) {
        region_timing();
    } else if (argc > 1 && !strcmp(argv[1], "shared")) {
        shared();
    } else if (argc > 1 && !strcmp(argv[1], "loop")) {
        struct chain c = chain_new(window_new(320, 240), VK_PRESENT_MODE_FIFO_KHR);
        puts("wsitest: presenting");
        while (!frame(&c, blue)) { }
        chain_free(&c);
    } else {
        struct chain c = chain_new(window_new(320, 240), VK_PRESENT_MODE_FIFO_KHR);
        queries(&c);
        pixels(&c);
        regions(&c);
        timeouts(&c);
        pacing(&c);
        resize(&c);
        two_windows(&c);
        closed_while_presenting();
        headless();
        chain_free(&c);
    }
    vkDestroyFence(device, fence, NULL);
    vkDestroySemaphore(device, acquired, NULL);
    vkDestroySemaphore(device, drawn, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    if (!failures) puts("wsitest: passed");
    return failures != 0;
}
