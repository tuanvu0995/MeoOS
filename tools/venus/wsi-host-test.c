/* The window-system layer (wsi.c) on Linux against any driver: this program is the display server too, as it answers
 * the system calls of the layer, and it compares every picture a window would show. It tells which way the images
 * went. MIT.
 *   wsi-host-test [shared|copied]      the way the run has to take; built and run by wsi-host-test.sh */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "c3os_syscall.h"
#include "vk_meoos.h"

#define MUST(call) do { VkResult r_ = (call); if (r_) { printf("%s: %d\n", #call, r_); exit(1); } } while (0)
static int failed;
static void check(bool ok, const char *what) { if (!ok) { failed++; printf("FAIL %s\n", what); } }

/* ---- the display server ---- */

struct rect { int32_t x, y, w, h; };
struct gpu_buffer { int32_t fd; uint32_t format; uint64_t offset; int32_t w, h, stride; uint32_t reserved; };
struct gpu_frame { int32_t slot, fence_fd, x, y; struct rect changed; uint32_t ncover, reserved; struct rect cover[4]; };
#ifndef HEADER
#define HEADER 0                /* bytes a driver puts before the memory in a descriptor that is no dma-buf */
#endif
static int W = 333, H = 200;
static uint32_t *own;                               /* the window's pixels */
static struct { const uint32_t *px; struct gpu_buffer b; size_t bytes; } slots[4];
static int front = -1, pending = -1, serial, answered, shared_frames, copied_frames, attached;

static uint32_t window_pixel(int x, int y)
{
    return (front < 0 ? own[y * W + x] : slots[front].px[y * (slots[front].b.stride / 4) + x]) & 0xffffff;
}

static long window_call(int op, uintptr_t a)
{
    switch (op) {
    case 5: *(struct rect *)a = (struct rect){ 0, 0, W, H }; return 0;
    case 11: copied_frames++; return 0;
    case 19: copied_frames++; return -1;
    case 23: return 0;
    case 24:
        if ((int)a != serial || answered == serial) return 1;
        front = pending;
        pending = -1;
        answered = serial;
        return 1;
    case 26: {
        const struct gpu_buffer *g = (const void *)a;
        int i = 0;
        while (i < 4 && slots[i].px) i++;
        if (i == 4) { errno = ENOSPC; return -1; }
        check(!(g->stride % 64) && g->w == W && g->h == H && g->format == 0x34325258u, "a buffer is described right");
        slots[i].bytes = HEADER + g->offset + (size_t)g->stride * (size_t)g->h;
        void *px = mmap(NULL, slots[i].bytes, PROT_READ, MAP_SHARED, g->fd, 0);
        if (px == MAP_FAILED) { printf("a buffer cannot be mapped: %s\n", strerror(errno)); return -1; }
        slots[i].px = (const uint32_t *)px + (HEADER + g->offset) / 4;
        slots[i].b = *g;
        attached++;
        return i;
    }
    case 27: {
        const struct gpu_frame *f = (const void *)a;
        if (answered != serial || !slots[f->slot].px) { errno = EBUSY; check(false, "a frame comes when it may"); return -1; }
        check(f->slot != front, "the image on the screen is not presented again");
        if (f->fence_fd >= 0) poll(&(struct pollfd){ f->fence_fd, POLLIN, 0 }, 1, -1);
        pending = f->slot;
        shared_frames++;
        return ++serial;
    }
    case 28:
        for (int i = 0; i < 4; i++) {
            if (!slots[i].px) continue;
            munmap((void *)(slots[i].px - (HEADER + slots[i].b.offset) / 4), slots[i].bytes);
            slots[i].px = NULL;
            attached--;
        }
        front = pending = -1;
        answered = serial;
        return 0;
    default: errno = EINVAL; return -1;             /* no second buffer */
    }
}

long syscall(long nr, ...)
{
    va_list v;
    long a[6];
    va_start(v, nr);
    for (int i = 0; i < 6; i++) a[i] = va_arg(v, long);
    va_end(v);
    if (nr == C3_win_ctl) return window_call((int)a[1], (uintptr_t)a[2]);
    if (nr == C3_win_surface) {
        *(struct c3_surface *)a[1] = (struct c3_surface){ .px = (uintptr_t)own, .w = W, .h = H, .stride = W };
        return 0;
    }
    static long (*real)(long, ...);
    if (!real) real = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    return real(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
}

/* ---- the program ---- */

static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static VkCommandPool pool;
static VkSurfaceKHR surface;

static void set_up(void)
{
    const char *layer = "VK_LAYER_MEOOS_wsi", *surfaces[] = { "VK_KHR_surface", "VK_EXT_headless_surface" };
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    MUST(vkCreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .enabledLayerCount = 1, .ppEnabledLayerNames = &layer, .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = surfaces }, NULL, &instance));
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(instance, &n, &physical);
    const char *swapchain = "VK_KHR_swapchain";
    const float one = 1;
    const VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                        .pQueuePriorities = &one };
    MUST(vkCreateDevice(physical, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = &swapchain }, NULL, &device));
    vkGetDeviceQueue(device, 0, 0, &queue);
    MUST(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO },
                             NULL, &pool));
    PFN_vkCreateHeadlessSurfaceEXT create =
        (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT");
    const VkMeoosSurfaceCreateInfoMEOOS window = { .sType = VK_STRUCTURE_TYPE_MEOOS_SURFACE_CREATE_INFO_MEOOS,
                                                   .window = 1 };
    MUST(create(instance, &(VkHeadlessSurfaceCreateInfoEXT){
        .sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, .pNext = &window }, NULL, &surface));
}

static VkSwapchainKHR chain_new(VkPresentModeKHR mode, VkSwapchainKHR old)
{
    VkSurfaceCapabilitiesKHR caps;
    MUST(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
    VkSwapchainKHR c;
    MUST(vkCreateSwapchainKHR(device, &(VkSwapchainCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = 2,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageExtent = { (uint32_t)W, (uint32_t)H }, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = mode, .oldSwapchain = old }, NULL, &c));
    return c;
}

/* One frame of a colour, and what the window shows once it is there */
static VkResult frame(VkSwapchainKHR c, uint32_t rgb)
{
    VkImage images[8];
    uint32_t n = 8, index;
    vkGetSwapchainImagesKHR(device, c, &n, images);
    VkFence got;
    vkCreateFence(device, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &got);
    VkSemaphore drawn;
    vkCreateSemaphore(device, &(VkSemaphoreCreateInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO }, NULL, &drawn);
    VkResult r = vkAcquireNextImageKHR(device, c, UINT64_MAX, VK_NULL_HANDLE, got, &index);
    if (!r) {
        vkWaitForFences(device, 1, &got, VK_TRUE, UINT64_MAX);
        VkCommandBuffer cmd;
        vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 }, &cmd);
        vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO });
        VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .image = images[index], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                             1, &b);
        const VkClearColorValue colour = { .float32 = { (float)(rgb >> 16 & 255) / 255, (float)(rgb >> 8 & 255) / 255,
                                                        (float)(rgb & 255) / 255, 1 } };
        vkCmdClearColorImage(cmd, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &b.subresourceRange);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0,
                             NULL, 1, &b);
        vkEndCommandBuffer(cmd);
        MUST(vkQueueSubmit(queue, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
            .pCommandBuffers = &cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &drawn }, VK_NULL_HANDLE));
        r = vkQueuePresentKHR(queue, &(VkPresentInfoKHR){ .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &drawn, .swapchainCount = 1, .pSwapchains = &c,
            .pImageIndices = &index });
        vkQueueWaitIdle(queue);
        vkFreeCommandBuffers(device, pool, 1, &cmd);
        if (!r) {
            if (pending >= 0) front = pending, pending = -1, answered = serial;     /* the next vertical blank */
            bool right = true;
            for (int y = 0; y < H; y += H - 1)
                for (int x = 0; x < W; x++) right &= window_pixel(x, y) == rgb;
            check(right, "the window shows the frame");
        }
    }
    vkDestroySemaphore(device, drawn, NULL);
    vkDestroyFence(device, got, NULL);
    return r;
}

int main(int argc, char **argv)
{
    own = calloc(1024 * 1024, 4);
    set_up();
    VkSwapchainKHR c = chain_new(VK_PRESENT_MODE_FIFO_KHR, VK_NULL_HANDLE);
    for (uint32_t i = 1; i <= 8; i++) check(!frame(c, i * 0x1f0b07), "a frame is presented");
    bool shared = shared_frames == 8;
    check(shared || (!shared_frames && copied_frames == 8 && !attached), "all frames go one way");

    uint32_t held[3];
    VkFence got;
    vkCreateFence(device, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &got);
    check(!vkAcquireNextImageKHR(device, c, UINT64_MAX, VK_NULL_HANDLE, got, &held[0]), "an image");
    vkWaitForFences(device, 1, &got, VK_TRUE, UINT64_MAX);
    vkResetFences(device, 1, &got);
    check(!vkAcquireNextImageKHR(device, c, UINT64_MAX, VK_NULL_HANDLE, got, &held[1]), "a second one");
    vkWaitForFences(device, 1, &got, VK_TRUE, UINT64_MAX);
    vkResetFences(device, 1, &got);
    if (shared)
        check(vkAcquireNextImageKHR(device, c, 0, VK_NULL_HANDLE, got, &held[2]) == VK_NOT_READY,
              "but not the one on the screen");

    vkDestroyFence(device, got, NULL);

    /* another size */
    W = 400, H = 150;
    window_call(28, 0);
    VkSwapchainKHR next = chain_new(VK_PRESENT_MODE_FIFO_KHR, c);
    vkDestroySwapchainKHR(device, c, NULL);
    check(attached == (shared ? 3 : 0), "the window keeps the new images when the old swapchain goes");
    for (uint32_t i = 1; i <= 5; i++) check(!frame(next, i * 0x0b1f07), "a frame of the new size is presented");
    W = 401;
    check(frame(next, 0) == VK_ERROR_OUT_OF_DATE_KHR, "a resized window is out of date");
    W = 400;

    /* IMMEDIATE copies, and back */
    c = chain_new(VK_PRESENT_MODE_IMMEDIATE_KHR, next);
    vkDestroySwapchainKHR(device, next, NULL);
    check(!attached, "the window has let go of the shared images");
    int before = shared_frames;
    for (uint32_t i = 1; i <= 3; i++) check(!frame(c, i * 0x170b1f), "a frame without a wait is presented");
    check(shared_frames == before, "it is copied");
    next = chain_new(VK_PRESENT_MODE_FIFO_KHR, c);
    vkDestroySwapchainKHR(device, c, NULL);
    for (uint32_t i = 1; i <= 3; i++) check(!frame(next, i * 0x1f070b), "a frame is presented again");
    vkDestroySwapchainKHR(device, next, NULL);
    check(!attached, "nothing stays with the window");

    vkDestroySurfaceKHR(instance, surface, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    if (argc > 1) check(shared == !strcmp(argv[1], "shared"), "the images go the way that was asked for");
    printf("wsi-host-test: images are %s, %d failed\n", shared ? "shared" : "copied", failed);
    return failed != 0;
}
