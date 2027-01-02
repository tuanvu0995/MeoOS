/* A triangle with a vertex and a fragment shader, drawn off screen: on Venus (docs/graphics/gpu-device.md) or on an Intel
 * GPU with ANV (docs/graphics/intel-render-design.md).
 *   tri              draws it once and checks the pixels; ends with "tri: passed"
 *   tri window [s] [width height] [nowait]
 *                    shows it turning in a window for s seconds (default 30) or until the window is closed. Every
 *                    frame is read back and copied into the window's pixels by the CPU. "nowait" leaves out the
 *                    pause between frames, to measure the rate.
 * The window calls are MeoOS's own system calls (include/c3os_syscall.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <vulkan/vulkan.h>
#include "shaders.h"
#include "meoos.h"

#define SIDE    320                     /* of the image whose pixels are checked, and of the window unless given */

/* MeoOS: the manifest (the program asks for the GPU) and the window calls */
__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct { uint32_t namesz, descsz, type; char name[8]; uint16_t version, size; uint32_t request, flags, zero; }
note = { 5, 16, 1, "c3os", 1, 16, 1u << 20 /* SBX_GPU */, 0, 0 };
#define C3_WIN_CREATE   0x1010
#define C3_WIN_CLOSE    0x1011
#define C3_WIN_PRESENT  0x1012
#define C3_WIN_WAIT     0x1013
#define WIN_EV_CLOSE    7
struct surface { uint64_t px; int32_t w, h, stride, id; };
struct event { uint8_t type, button, mods, down; int32_t x, y; uint32_t key, ch; };

static const char *at_stage = "start";      /* what a failure names */

static void stage(const char *name)
{
    at_stage = name;
    printf("tri: stage %s\n", name);
}

#define CHECK(call) do { VkResult r_ = (call); if (r_) { printf("tri FAIL at stage %s: %s = %d (line %d)\n", \
                         at_stage, #call, r_, __LINE__); exit(1); } } while (0)

static struct {
    int w, h;                           /* of the image drawn */
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    VkCommandBuffer cmd;
    VkRenderPass pass;
    VkFramebuffer frame;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkImage image;
    VkBuffer buffer;
    VkFence fence;
    const uint32_t *pixels;             /* the drawn image, 0xXXRRGGBB */
} g;

static VkDeviceMemory memory(VkMemoryRequirements req, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(g.phys, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; i++)
        if ((req.memoryTypeBits >> i & 1) && (p.memoryTypes[i].propertyFlags & wanted) == wanted) {
            VkMemoryAllocateInfo info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                          .memoryTypeIndex = i };
            VkDeviceMemory mem;
            CHECK(vkAllocateMemory(g.dev, &info, NULL, &mem));
            return mem;
        }
    puts("tri FAIL: no such memory type");
    exit(1);
}

static void device(void)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    stage("instance");
    meoos_vulkan_env();
    VkResult made = vkCreateInstance(&ic, NULL, &inst);
    if (made) { printf("tri FAIL at stage instance: no usable GPU (vkCreateInstance = %d)\n", made); exit(1); }
    stage("find the GPU");
    uint32_t n = 4;
    VkPhysicalDevice list[4];
    VkResult found = vkEnumeratePhysicalDevices(inst, &n, list);
    if (found) { printf("tri FAIL at stage find the GPU: vkEnumeratePhysicalDevices = %d\n", found); exit(1); }
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            g.phys = list[i];
            printf("tri: %s\n", p.deviceName);
        }
    }
    if (!g.phys) { puts("tri FAIL: no usable GPU"); exit(1); }
    stage("device");
    float priority = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                   .pQueuePriorities = &priority };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc };
    CHECK(vkCreateDevice(g.phys, &dc, NULL, &g.dev));
    vkGetDeviceQueue(g.dev, 0, 0, &g.queue);
    puts("tri: device created");
}

/* The image drawn into, and the buffer it is copied to for the CPU */
static void targets(void)
{
    stage("image and buffer");
    VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { g.w, g.h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    CHECK(vkCreateImage(g.dev, &ic, NULL, &g.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g.dev, g.image, &req);
    CHECK(vkBindImageMemory(g.dev, g.image, memory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0));

    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)g.w * g.h * 4,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    CHECK(vkCreateBuffer(g.dev, &bc, NULL, &g.buffer));
    vkGetBufferMemoryRequirements(g.dev, g.buffer, &req);
    /* cached: the CPU reads every pixel back */
    VkDeviceMemory mem = memory(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    CHECK(vkBindBufferMemory(g.dev, g.buffer, mem, 0));
    CHECK(vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&g.pixels));
}

static VkShaderModule shader(const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code };
    VkShaderModule module;
    CHECK(vkCreateShaderModule(g.dev, &info, NULL, &module));
    return module;
}

static void pipeline(void)
{
    stage("pipeline");
    VkAttachmentDescription colour = { .format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                 .pColorAttachments = &ref };
    VkSubpassDependency after = { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 };
    VkRenderPassCreateInfo rc = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &colour, .subpassCount = 1, .pSubpasses = &sub, .dependencyCount = 1, .pDependencies = &after };
    CHECK(vkCreateRenderPass(g.dev, &rc, NULL, &g.pass));

    VkImageViewCreateInfo vc = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkImageView view;
    CHECK(vkCreateImageView(g.dev, &vc, NULL, &view));
    VkFramebufferCreateInfo fc = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = g.pass,
        .attachmentCount = 1, .pAttachments = &view, .width = g.w, .height = g.h, .layers = 1 };
    CHECK(vkCreateFramebuffer(g.dev, &fc, NULL, &g.frame));

    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float) };
    VkPipelineLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                      .pPushConstantRanges = &push };
    CHECK(vkCreatePipelineLayout(g.dev, &lc, NULL, &g.layout));
    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = shader(tri_vert, sizeof(tri_vert)), .pName = "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = shader(tri_frag, sizeof(tri_frag)), .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vertices = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo assembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport viewport = { 0, 0, g.w, g.h, 0, 1 };
    VkRect2D scissor = { { 0, 0 }, { g.w, g.h } };
    VkPipelineViewportStateCreateInfo views = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor };
    VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo samples = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState blend_one = { .colorWriteMask = 0xf };
    VkPipelineColorBlendStateCreateInfo blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend_one };
    VkGraphicsPipelineCreateInfo pc = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &vertices, .pInputAssemblyState = &assembly,
        .pViewportState = &views, .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &blend, .layout = g.layout, .renderPass = g.pass };
    CHECK(vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &pc, NULL, &g.pipe));

    VkCommandPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(g.dev, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .commandBufferCount = 1 };
    CHECK(vkAllocateCommandBuffers(g.dev, &ca, &g.cmd));
    VkFenceCreateInfo fence_info = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK(vkCreateFence(g.dev, &fence_info, NULL, &g.fence));
}

/* Draw the triangle turned by 'angle' and wait until the pixels are there */
static void draw(float angle)
{
    static int said;                    /* a window draws many times */
    if (!said) stage("record the commands");
    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK(vkBeginCommandBuffer(g.cmd, &begin));
    VkClearValue clear = { .color = { .float32 = { 0.08f, 0.08f, 0.10f, 1.0f } } };
    VkRenderPassBeginInfo pass = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = g.pass,
        .framebuffer = g.frame, .renderArea = { { 0, 0 }, { g.w, g.h } }, .clearValueCount = 1, .pClearValues = &clear };
    vkCmdBeginRenderPass(g.cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipe);
    vkCmdPushConstants(g.cmd, g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(angle), &angle);
    vkCmdDraw(g.cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(g.cmd);
    VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                               .imageExtent = { g.w, g.h, 1 } };
    vkCmdCopyImageToBuffer(g.cmd, g.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.buffer, 1, &copy);
    CHECK(vkEndCommandBuffer(g.cmd));
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g.cmd };
    CHECK(vkResetFences(g.dev, 1, &g.fence));
    if (!said) stage("submit");
    CHECK(vkQueueSubmit(g.queue, 1, &submit, g.fence));
    if (!said) stage("wait for the fence");
    /* long: a guarded build of the Intel driver spends tens of seconds on a submission */
    CHECK(vkWaitForFences(g.dev, 1, &g.fence, VK_TRUE, 120000000000ull));
    said = 1;
}

/* Is the pixel at (x, y) strongly of one channel (shift 16 red, 8 green, 0 blue)? */
static int mostly(int x, int y, int shift)
{
    uint32_t v = g.pixels[y * SIDE + x];
    for (int other = 0; other <= 16; other += 8)
        if (other != shift && (v >> other & 0xff) > 80) return 0;
    return (v >> shift & 0xff) > 160;
}

static int check(void)
{
    draw(0);
    stage("check the pixels");
    uint32_t corner = g.pixels[0], middle = g.pixels[SIDE / 2 * SIDE + SIDE / 2];
    int ok = (corner & 0xffffff) == 0x14141a && g.pixels[SIDE * SIDE - 1] == corner;
    /* a little inside each corner of the triangle: its colour; in the middle: all three */
    ok &= mostly(SIDE / 2, SIDE / 10 + 12, 16) && mostly(SIDE * 83 / 100, SIDE * 68 / 100, 8) &&
          mostly(SIDE * 17 / 100, SIDE * 68 / 100, 0);
    ok &= (middle >> 16 & 0xff) > 60 && (middle >> 8 & 0xff) > 60 && (middle & 0xff) > 60;
    int covered = 0;
    for (int i = 0; i < SIDE * SIDE; i++) covered += g.pixels[i] != corner;
    /* an equilateral triangle of circumradius 0.8 covers 0.208 of the square */
    ok &= covered > SIDE * SIDE * 20 / 100 && covered < SIDE * SIDE * 22 / 100;
    printf("tri: corner 0x%06x, middle 0x%06x, %d of %d pixels covered\n", corner & 0xffffff, middle & 0xffffff,
           covered, SIDE * SIDE);
    puts(ok ? "tri: passed" : "tri FAIL at stage check the pixels: they are not those of the triangle");
    return !ok;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int window(int seconds, int width, int height, int pause_us, double asked)
{
    struct surface s;
    long id = syscall(C3_WIN_CREATE, "Vulkan triangle", width, height, &s);
    if (id < 0) { puts("tri FAIL: no window"); return 1; }
    double start = now(), said = start;
    int frames = 0, total = 0, open = 1;
    while (open && now() - start < seconds) {
        draw((float)(now() - start));
        for (int y = 0; y < s.h && y < g.h; y++)
            memcpy((uint32_t *)(uintptr_t)s.px + (size_t)y * s.stride, g.pixels + (size_t)y * g.w,
                   (size_t)(s.w < g.w ? s.w : g.w) * 4);
        syscall(C3_WIN_PRESENT, id);
        if (!total) printf("tri: first frame %.0f ms after the start, window %dx%d\n", (now() - asked) * 1000, s.w, s.h);
        frames++;
        total++;
        struct event ev;
        while (syscall(C3_WIN_WAIT, id, &ev, 1, 0, 0) == 1)
            if (ev.type == WIN_EV_CLOSE) open = 0;
        if (pause_us) usleep(pause_us);    /* leave the display server its time */
        if (now() - said >= 5) {
            printf("tri: %.0f frames a second\n", frames / (now() - said));
            said = now();
            frames = 0;
        }
    }
    syscall(C3_WIN_CLOSE, id);
    printf("tri: %d frames in %.1f s, %.0f a second\n", total, now() - start, total / (now() - start));
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    double asked = now();
    int in_window = argc > 1 && !strcmp(argv[1], "window");
    int width = in_window && argc > 4 ? atoi(argv[3]) : SIDE, height = in_window && argc > 4 ? atoi(argv[4]) : SIDE;
    if (width < 1 || height < 1) { puts("tri FAIL: bad size"); return 1; }
    g.w = width;
    g.h = height;
    device();
    targets();
    pipeline();
    if (!in_window) return check();
    int pause_us = argc > 5 && !strcmp(argv[5], "nowait") ? 0 : 8000;
    return window(argc > 2 ? atoi(argv[2]) : 30, width, height, pause_us, asked);
}
