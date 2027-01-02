/* A Vulkan program without shaders, to see whether Venus works on MeoOS (docs/graphics/gpu-device.md): the Khronos loader,
 * the device, host-visible memory, a clear of an image and copies on the GPU, a fence, and what comes back.
 * Ends with "vktest: passed". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "meoos.h"

#define SIDE    256
#define BYTES   (SIDE * SIDE * 4)

/* The manifest (docs/security/sandbox-design.md): the program asks for the GPU */
__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct { uint32_t namesz, descsz, type; char name[8]; uint16_t version, size; uint32_t request, flags, zero; }
note = { 5, 16, 1, "c3os", 1, 16, 1u << 20 /* SBX_GPU */, 0, 0 };

#define CHECK(call) do { VkResult r_ = (call); if (r_) { printf("vktest FAIL: %s = %d (line %d)\n", #call, r_, __LINE__); \
                         exit(1); } } while (0)

static uint32_t memory_type(VkPhysicalDevice phys, uint32_t allowed, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(phys, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; i++)
        if ((allowed >> i & 1) && (p.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    puts("vktest FAIL: no such memory type");
    exit(1);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    meoos_vulkan_env();
    VkResult made = vkCreateInstance(&ic, NULL, &inst);
    if (made) { printf("vktest FAIL: no usable GPU (vkCreateInstance = %d)\n", made); return 1; }
    puts("vktest ok: instance");

    uint32_t n = 4;
    VkPhysicalDevice list[4], phys = VK_NULL_HANDLE;
    VkResult found = vkEnumeratePhysicalDevices(inst, &n, list);
    if (found) { printf("vktest FAIL: no usable GPU (vkEnumeratePhysicalDevices = %d)\n", found); return 1; }
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        printf("vktest ok: device \"%s\", Vulkan %u.%u.%u\n", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) phys = list[i];
    }
    if (!phys) { puts("vktest FAIL: no usable GPU"); return 1; }

    float priority = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0,
                                   .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc };
    VkDevice dev;
    CHECK(vkCreateDevice(phys, &dc, NULL, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);
    puts("vktest ok: logical device and queue");

    /* a buffer the program can read, and an image only the GPU touches */
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer buf;
    CHECK(vkCreateBuffer(dev, &bc, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = memory_type(phys, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &ma, NULL, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    uint32_t *pixels;
    CHECK(vkMapMemory(dev, mem, 0, BYTES, 0, (void **)&pixels));
    memset(pixels, 0, BYTES);
    puts("vktest ok: host-visible memory mapped");

    VkImageCreateInfo imc = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { SIDE, SIDE, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VkImage img;
    CHECK(vkCreateImage(dev, &imc, NULL, &img));
    vkGetImageMemoryRequirements(dev, img, &req);
    VkMemoryAllocateInfo ima = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = memory_type(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VkDeviceMemory imem;
    CHECK(vkAllocateMemory(dev, &ima, NULL, &imem));
    CHECK(vkBindImageMemory(dev, img, imem, 0));

    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &pc, NULL, &pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &ca, &cmd));
    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageMemoryBarrier to = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = all };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                         1, &to);
    VkClearColorValue colour = { .float32 = { 1.0f, 0.5f, 0.25f, 1.0f } };
    vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_GENERAL, &colour, 1, &all);
    VkMemoryBarrier between = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &between, 0, NULL,
                         0, NULL);
    VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                               .imageExtent = { SIDE, SIDE, 1 } };
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &copy);
    CHECK(vkEndCommandBuffer(cmd));

    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    CHECK(vkCreateFence(dev, &fc, NULL, &fence));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    for (int round = 0; round < 100; round++) {
        memset(pixels, 0, BYTES);
        CHECK(vkResetFences(dev, 1, &fence));
        CHECK(vkQueueSubmit(queue, 1, &si, fence));
        CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));
        for (int i = 0; i < SIDE * SIDE; i++) {
            uint32_t v = pixels[i];
            if ((v & 0xff) != 255 || (v >> 8 & 0xff) < 127 || (v >> 8 & 0xff) > 128 || v >> 24 != 255) {
                printf("vktest FAIL: round %d, pixel %d is 0x%08x\n", round, i, v);
                return 1;
            }
        }
    }
    printf("vktest ok: the GPU cleared and copied an image 100 times (pixel 0x%08x)\n", pixels[0]);

    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyImage(dev, img, NULL);
    vkDestroyBuffer(dev, buf, NULL);
    vkFreeMemory(dev, imem, NULL);
    vkFreeMemory(dev, mem, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    puts("vktest: passed");
    return 0;
}
