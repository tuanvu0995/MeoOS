/* The composer that draws with the GPU (docs/graphics/gpu-compositor.md): it asks the display server for frames on
 * /dev/compose, has a compute shader (composer.comp) mix the layers, and hands the result back in a buffer of
 * /dev/gpu0 that the screen reads.
 *   composer             composes until /dev/compose ends it (the CPU path then has the screen)
 *   composer for N       the same, and ends by itself after about N seconds: for a test nobody watches
 *   composer selftest    the shader against the same arithmetic on the CPU, on made-up layers
 *   composer selftest any   the same on a Vulkan driver that runs on the CPU too (on the build host)
 *
 * The composed rectangles go into a buffer of the composer's own, made in the way of the driver behind /dev/gpu0
 * (struct backend: virtio-gpu, or i915 on an Intel GPU). Where the driver hands that buffer out as a descriptor
 * (PRIME, i915) and Vulkan takes it in (VK_EXT_external_memory_dma_buf), the shader writes it directly; elsewhere
 * it writes a buffer of Vulkan's and the CPU copies the rectangles over.
 *
 * Under the same condition the pictures that programs draw with the GPU are taken in too, and the shader reads them
 * where they are (docs/graphics/gpu-window-buffers.md). */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "compose_abi.h"
#include "gpu_abi.h"
#include "meoos.h"
#include "shaders.h"

#define SOURCE_BUFFERS  2                   /* ids 1 .. SOURCE_BUFFERS - 1 of a frame's layers */

#define GPU_SOURCES     COMPOSE_GPU_LAYERS  /* program[] in composer.comp */

/* MeoOS: the manifest (the program asks for the GPU) */
__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct { uint32_t namesz, descsz, type; char name[8]; uint16_t version, size; uint32_t request, flags, zero; }
note = { 5, 16, 1, "c3os", 1, 16, 1u << 20, 0, 0 };

#define CHECK(call) do { VkResult r_ = (call); if (r_) die("%s = %d (line %d)", #call, r_, __LINE__); } while (0)
#define die(...) do { printf("composer: "); printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)

/* composer.comp's view of a layer */
struct shader_layer { int32_t place[4], clip[4]; uint32_t source[4], look[4]; };
struct push { int32_t area[4]; uint32_t count, width; };

static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkFence fence;
static VkPipeline pipe_line;
static VkPipelineLayout layout;
static VkDescriptorSet set;
static bool dma_buf;                        /* Vulkan imports DMA-BUF descriptors as memory */
static PFN_vkGetMemoryFdPropertiesKHR fd_properties;

/* A storage buffer the CPU sees */
struct store { VkBuffer buffer; VkDeviceMemory memory; void *ptr; VkDeviceSize size; };
static struct store sources, table, screen;

static struct store store_new(VkDeviceSize size, VkMemoryPropertyFlags more)
{
    struct store s = { .size = size };
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    CHECK(vkCreateBuffer(dev, &bc, NULL, &s.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, s.buffer, &req);
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(phys, &p);
    VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | more;
    for (uint32_t i = 0; i < p.memoryTypeCount; i++)
        if ((req.memoryTypeBits >> i & 1) && (p.memoryTypes[i].propertyFlags & wanted) == wanted) {
            VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                        .memoryTypeIndex = i };
            CHECK(vkAllocateMemory(dev, &ma, NULL, &s.memory));
            CHECK(vkBindBufferMemory(dev, s.buffer, s.memory, 0));
            CHECK(vkMapMemory(dev, s.memory, 0, size, 0, &s.ptr));
            return s;
        }
    die("no memory the CPU sees");
}

static void vulkan_init(int any)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    CHECK(vkCreateInstance(&ic, NULL, &inst));
    uint32_t n = 4;
    VkPhysicalDevice list[4];
    CHECK(vkEnumeratePhysicalDevices(inst, &n, list));
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        if (any || p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) phys = list[i];
    }
    if (!phys) die("no GPU");
    float priority = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                   .pQueuePriorities = &priority };
    /* the output buffers taken in as memory, where the device can */
    static const char *const wanted[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                                          VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME };
    VkExtensionProperties have[256];
    uint32_t nhave = 256, found = 0;
    if (vkEnumerateDeviceExtensionProperties(phys, NULL, &nhave, have) < 0) nhave = 0;
    for (uint32_t i = 0; i < nhave; i++)
        for (int k = 0; k < 2; k++) found += !strcmp(have[i].extensionName, wanted[k]);
    dma_buf = found == 2;
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc,
                              .enabledExtensionCount = dma_buf ? 2 : 0, .ppEnabledExtensionNames = wanted };
    CHECK(vkCreateDevice(phys, &dc, NULL, &dev));
    if (dma_buf) fd_properties = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");
    dma_buf = fd_properties != NULL;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    VkDescriptorSetLayoutBinding bindings[4];
    for (uint32_t i = 0; i < 4; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, i == 3 ? GPU_SOURCES : 1,
                                                      VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo sl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4,
                                           .pBindings = bindings };
    VkDescriptorSetLayout set_layout;
    CHECK(vkCreateDescriptorSetLayout(dev, &sl, NULL, &set_layout));
    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct push) };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
    CHECK(vkCreatePipelineLayout(dev, &pl, NULL, &layout));
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(composer_comp),
                                    .pCode = composer_comp };
    VkShaderModule module;
    CHECK(vkCreateShaderModule(dev, &sm, NULL, &module));
    VkComputePipelineCreateInfo cp = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" },
        .layout = layout };
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &pipe_line));

    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 + GPU_SOURCES };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
                                      .pPoolSizes = &size };
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dp, NULL, &pool));
    VkDescriptorSetAllocateInfo da = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &set_layout };
    CHECK(vkAllocateDescriptorSets(dev, &da, &set));

    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool cpool;
    CHECK(vkCreateCommandPool(dev, &pc, NULL, &cpool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool,
                                       .commandBufferCount = 1 };
    CHECK(vkAllocateCommandBuffers(dev, &ca, &cmd));
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK(vkCreateFence(dev, &fc, NULL, &fence));
}

/* Element 'k' of binding 'at' of the shader to a buffer. Nothing is in flight: compose() waits for its fence. */
static void bind_element(uint32_t at, uint32_t k, VkBuffer buffer)
{
    VkDescriptorBufferInfo info = { buffer, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = at,
        .dstArrayElement = k,        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info };
    vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
}

static void bind_store(uint32_t at, VkBuffer buffer) { bind_element(at, 0, buffer); }

/* Which program's buffer each of them is bound to, 0: 'sources', as every element has to name some buffer */
static uint32_t bound[GPU_SOURCES];

static void unbind_program(uint32_t k)
{
    bound[k] = 0;
    bind_element(3, k, sources.buffer);
}

static void bind_stores(void)
{
    for (uint32_t k = 0; k < GPU_SOURCES; k++) unbind_program(k);
    bind_store(0, sources.buffer);
    bind_store(1, table.buffer);
    if (screen.buffer) bind_store(2, screen.buffer);       /* else an output buffer, bound for each frame */
}

/* The buffers for a screen of w x h pixels: for every buffer id a source of 'rows' rows, the screen's picture
 * and the window pictures */
static void buffers_init(uint32_t w, uint32_t h, uint32_t rows)
{
    sources = store_new((VkDeviceSize)w * rows * 4 * (SOURCE_BUFFERS - 1), 0);
    table = store_new(COMPOSE_LAYERS_MAX * sizeof(struct shader_layer), 0);
    screen = store_new((VkDeviceSize)w * h * 4, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    bind_stores();
}

/* Buffer 1 changed its size. Nothing is in flight: compose() waits for its fence. */
static void sources_resize(uint32_t w, uint32_t rows)
{
    vkDestroyBuffer(dev, sources.buffer, NULL);
    vkFreeMemory(dev, sources.memory, NULL);        /* unmaps it */
    sources = store_new((VkDeviceSize)w * rows * 4 * (SOURCE_BUFFERS - 1), 0);
    bind_stores();
}

/* ---- memory taken in by descriptor ---- */

/* The buffer behind a DMA-BUF descriptor as one the shader reads or writes, of 'bytes' bytes. Closes the
 * descriptor. False: this driver or device cannot. */
static bool buffer_import(int fd, uint64_t bytes, VkBuffer *out, VkDeviceMemory *out_memory)
{
    const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkExternalMemoryBufferCreateInfo external = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                  .handleTypes = type };
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external, .size = bytes,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    VkMemoryFdPropertiesKHR props = { VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (fd_properties(dev, type, fd, &props) || vkCreateBuffer(dev, &bc, NULL, &buffer)) goto no;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buffer, &req);
    uint32_t types = req.memoryTypeBits & props.memoryTypeBits;
    if (!types || req.size > ((bytes + 4095) & ~4095ull)) goto no;      /* never more than the buffer has */
    VkImportMemoryFdInfoKHR import = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .handleType = type, .fd = fd };
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = req.size,
                                .memoryTypeIndex = (uint32_t)__builtin_ctz(types) };
    if (vkAllocateMemory(dev, &ma, NULL, &memory)) goto no;
    fd = -1;                                        /* Vulkan's now */
    if (vkBindBufferMemory(dev, buffer, memory, 0)) goto no;
    *out = buffer;
    *out_memory = memory;
    return true;
no:
    if (memory) vkFreeMemory(dev, memory, NULL);
    if (buffer) vkDestroyBuffer(dev, buffer, NULL);
    if (fd >= 0) close(fd);
    return false;
}

/* The programs' buffers the display server lists, taken in when a layer first names one */
static struct program { uint32_t id; VkBuffer buffer; VkDeviceMemory memory; } programs[COMPOSE_GPU_MAX];

/* Let go of those the frame does not list any more. Nothing is in flight. */
static void programs_sweep(const struct compose_frame *f)
{
    for (int i = 0; i < COMPOSE_GPU_MAX; i++) {
        struct program *p = &programs[i];
        bool live = false;
        for (uint32_t k = 0; k < f->ngpu && k < COMPOSE_GPU_MAX && !live; k++) live = f->gpu[k].id == p->id;
        if (!p->id || live) continue;
        for (uint32_t k = 0; k < GPU_SOURCES; k++) if (bound[k] == p->id) unbind_program(k);
        vkDestroyBuffer(dev, p->buffer, NULL);
        vkFreeMemory(dev, p->memory, NULL);
        *p = (struct program){ 0 };
    }
}

/* The buffer 'g' of the list, taken in now if it was not before; NULL: gone, or this driver does not take it */
static const struct program *program_of(int fd, const struct compose_gpu *g)
{
    struct program *free = NULL;
    for (int i = 0; i < COMPOSE_GPU_MAX; i++) {
        if (programs[i].id == g->id) return &programs[i];
        if (!programs[i].id && !free) free = &programs[i];
    }
    int buffer = free ? ioctl(fd, COMPOSE_BUFFER, (unsigned long)g->id) : -1;
    if (buffer < 0) return NULL;
    if (!buffer_import(buffer, g->bytes, &free->buffer, &free->memory)) {
        ioctl(fd, COMPOSE_REFUSE, (unsigned long)g->id);
        return NULL;
    }
    free->id = g->id;
    return free;
}

/* The element of program[] in the shader that holds the buffer of layer 'l', counted from 1; 0: none, and the layer
 * is not drawn. 'used': the elements this frame's layers have. *offset: of the picture's first pixel, in pixels. */
static uint32_t program_element(int fd, const struct compose_frame *f, const struct compose_layer *l, uint32_t *used,
                                uint32_t *offset)
{
    const struct compose_gpu *g = NULL;
    for (uint32_t k = 0; k < f->ngpu && k < COMPOSE_GPU_MAX; k++) if (f->gpu[k].id == l->buffer) g = &f->gpu[k];
    if (!g || l->src_x < 0 || l->src_y < 0 || l->src_w <= 0 || l->src_h <= 0 || l->src_stride <= 0 ||
        (int64_t)l->src_x + l->src_w > l->src_stride || g->offset % 4 || g->offset > g->bytes ||
        ((uint64_t)l->src_y + (uint64_t)l->src_h) * (uint64_t)l->src_stride * 4 > g->bytes - g->offset) return 0;
    *offset = (uint32_t)(g->offset / 4);
    const struct program *p = program_of(fd, g);
    if (!p) return 0;
    for (uint32_t k = 0; k < GPU_SOURCES; k++)
        if (bound[k] == g->id) { *used |= 1u << k; return k + 1; }
    for (uint32_t k = 0; k < GPU_SOURCES; k++) {
        if (*used >> k & 1) continue;
        bound[k] = g->id;
        bind_element(3, k, p->buffer);
        *used |= 1u << k;
        return k + 1;
    }
    return 0;
}

/* The frame's layers for the shader. A source buffer id starts at (id - 1) buffers into 'sources'. Nothing is
 * read outside them, whatever a frame says. */
static void set_layers(int fd, const struct compose_frame *f)
{
    struct shader_layer *out = table.ptr;
    uint32_t used = 0, offset;
    programs_sweep(f);
    for (uint32_t i = 0; i < f->nlayers && i < COMPOSE_LAYERS_MAX; i++) {
        const struct compose_layer *l = &f->layers[i];
        struct shader_layer s = { .place = { l->x, l->y, l->w, l->h },
                                  .clip = { l->clip[0], l->clip[1], l->clip[2], l->clip[3] },
                                  .look = { l->colour, l->opacity > 255 ? 255u : l->opacity, l->flags } };
        const uint32_t rows = f->rows;
        if (l->flags & COMPOSE_SCREEN) {
            s.source[1] = f->width;             /* the shader reads at the pixel's own place */
        } else if (l->buffer && l->buffer < SOURCE_BUFFERS && l->src_w > 0 && l->src_h > 0 && l->src_x >= 0 &&
                   l->src_y >= 0 && (uint32_t)l->src_stride == f->width &&
                   (uint64_t)l->src_x + l->src_w <= f->width && (uint64_t)l->src_y + l->src_h <= rows) {
            s.source[0] = (l->buffer - 1) * f->width * rows + (uint32_t)l->src_y * f->width + (uint32_t)l->src_x;
            s.source[1] = (uint32_t)l->src_stride;
            s.source[2] = (uint32_t)l->src_w;
            s.source[3] = (uint32_t)l->src_h;
        } else if (l->buffer >= COMPOSE_GPU_FIRST && (s.look[3] = program_element(fd, f, l, &used, &offset))) {
            s.source[0] = offset + (uint32_t)l->src_y * (uint32_t)l->src_stride + (uint32_t)l->src_x;
            s.source[1] = (uint32_t)l->src_stride;
            s.source[2] = (uint32_t)l->src_w;
            s.source[3] = (uint32_t)l->src_h;
        } else if (l->buffer) {
            s.place[2] = 0;                 /* not a source of this composer: not drawn */
        }
        out[i] = s;
    }
}

/* Compose the rectangles on the GPU into 'screen' and wait for it */
static uint32_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000);
}

static void compose(const struct compose_frame *f, int32_t (*areas)[4], uint32_t n, struct compose_done *took)
{
    uint32_t t0 = now_us();
    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                       .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_line);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    VkMemoryBarrier between = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT };
    for (uint32_t i = 0; i < n; i++) {
        struct push p = { { areas[i][0], areas[i][1], areas[i][2], areas[i][3] },
                          f->nlayers < COMPOSE_LAYERS_MAX ? f->nlayers : COMPOSE_LAYERS_MAX, f->width };
        if (p.area[0] >= p.area[2] || p.area[1] >= p.area[3]) continue;
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (uint32_t)(p.area[2] - p.area[0] + 7) / 8, (uint32_t)(p.area[3] - p.area[1] + 7) / 8, 1);
        /* rectangles may overlap: one is done before the next writes */
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             1, &between, 0, NULL, 0, NULL);
    }
    VkMemoryBarrier to_cpu = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_cpu,
                         0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    CHECK(vkResetFences(dev, 1, &fence));
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    uint32_t t1 = now_us();
    /* A frame later than the display server's 500 ms is dropped there and the composer goes on: only a GPU that
     * does not answer at all ends it */
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
    if (took) {
        took->submit_us = t1 - t0;
        took->fence_us = now_us() - t1;
    }
}

static void copy_rect(uint32_t *dst, const uint32_t *src, uint32_t width, uint32_t height, const int32_t *r)
{
    int x0 = r[0] < 0 ? 0 : r[0], y0 = r[1] < 0 ? 0 : r[1];
    int x1 = r[2] > (int)width ? (int)width : r[2], y1 = r[3] > (int)height ? (int)height : r[3];
    for (int y = y0; y < y1 && x0 < x1; y++)
        memcpy(dst + (size_t)y * width + x0, src + (size_t)y * width + x0, (size_t)(x1 - x0) * 4);
}

/* The window buffers of the frame's copies (buffers 2 and up), mapped read-only while their generation lasts */
static struct { const uint32_t *px; uint32_t generation, bytes; } windows[COMPOSE_WINDOWS_MAX];

/* What an app presented: from its window's buffer into the room of buffer 1, as the display server once did */
static void window_copies(int fd, const struct compose_frame *f, uint32_t *dst, uint32_t rows)
{
    for (int i = 0; i < COMPOSE_WINDOWS_MAX; i++)
        if (windows[i].px && windows[i].generation != f->window_generation[i]) {
            munmap((void *)windows[i].px, windows[i].bytes);
            windows[i].px = NULL;
        }
    for (uint32_t k = 0; k < f->ncopy && k < COMPOSE_COPY_MAX; k++) {
        const struct compose_copy *c = &f->copy[k];
        uint32_t b = c->buffer - 2;
        if (b >= COMPOSE_WINDOWS_MAX || c->generation != f->window_generation[b]) continue;
        if (!windows[b].px) {
            void *at = mmap(NULL, c->bytes, PROT_READ, MAP_SHARED, fd, (off_t)COMPOSE_WINDOW_OFFSET(c->buffer, c->generation));
            if (at == MAP_FAILED) continue;
            windows[b].px = at;
            windows[b].generation = c->generation;
            windows[b].bytes = c->bytes;
        }
        if (c->w <= 0 || c->h <= 0 || c->src_x < 0 || c->src_y < 0 || c->src_x + c->w > c->src_stride || c->x < 0 ||
            c->y < 0 || (uint32_t)(c->x + c->w) > f->width || (uint32_t)(c->y + c->h) > rows ||
            (uint64_t)(c->src_y + c->h) * (uint64_t)c->src_stride * 4 > windows[b].bytes)
            continue;
        for (int y = 0; y < c->h; y++)
            memcpy(dst + (size_t)(c->y + y) * f->width + c->x,
                   windows[b].px + (size_t)(c->src_y + y) * (size_t)c->src_stride + c->src_x, (size_t)c->w * 4);
    }
}

/* ---- the display server ---- */

/* An output buffer: its handle on /dev/gpu0, the CPU's mapping, and the same memory as Vulkan's when imported
 * (VK_NULL_HANDLE: the CPU copies into it) */
struct output { uint32_t handle, *px; VkBuffer buffer; VkDeviceMemory memory; };

/* The output buffer as a buffer the shader writes, through a DMA-BUF descriptor of it. False: not on this driver
 * or device, and the CPU copies. */
static bool output_import(int gpu, struct output *o, uint64_t bytes)
{
    struct drm_prime_handle h = { .handle = o->handle, .flags = DRM_RDWR | DRM_CLOEXEC, .fd = -1 };
    if (!dma_buf || ioctl(gpu, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h)) return false;
    return buffer_import(h.fd, bytes, &o->buffer, &o->memory);
}

static void venus_start(int gpu)
{
    struct drm_virtgpu_context_set_param param = { VIRTGPU_CONTEXT_PARAM_CAPSET_ID, VIRTGPU_CAPSET_VENUS };
    struct drm_virtgpu_context_init init = { 1, 0, (uintptr_t)&param };
    if (ioctl(gpu, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init)) die("no context: %s", strerror(errno));
}

static struct output venus_output(int gpu, uint64_t bytes)
{
    struct output o = { 0 };
    struct drm_virtgpu_resource_create_blob c = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D,
                                                  .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE,
                                                  .size = (bytes + 65535) & ~65535ull };
    if (ioctl(gpu, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &c)) die("no output buffer: %s", strerror(errno));
    struct drm_virtgpu_map m = { .handle = c.bo_handle };
    if (ioctl(gpu, DRM_IOCTL_VIRTGPU_MAP, &m)) die("no output mapping: %s", strerror(errno));
    o.px = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)m.offset);
    if (o.px == MAP_FAILED) die("cannot map the output: %s", strerror(errno));
    o.handle = c.bo_handle;
    return o;
}

/* i915: a buffer of system memory, mapped write-back, which is what the kernel can read */
static struct output i915_output(int gpu, uint64_t bytes)
{
    struct output o = { 0 };
    struct drm_i915_gem_create c = { .size = bytes };
    if (ioctl(gpu, DRM_IOCTL_I915_GEM_CREATE, &c)) die("no output buffer: %s", strerror(errno));
    struct drm_i915_gem_mmap_offset m = { .handle = c.handle, .flags = I915_MMAP_OFFSET_WB };
    if (ioctl(gpu, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m)) die("no output mapping: %s", strerror(errno));
    o.px = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, gpu, (off_t)m.offset);
    if (o.px == MAP_FAILED) die("cannot map the output: %s", strerror(errno));
    o.handle = c.handle;
    return o;
}

struct backend {
    const char *driver;                             /* the name DRM_IOCTL_VERSION gives */
    void (*start)(int gpu);                         /* NULL: nothing to set up */
    struct output (*output)(int gpu, uint64_t bytes);
};

static const struct backend backends[] = {
    { "virtio_gpu", venus_start, venus_output },
    { "i915", NULL, i915_output },
};

static const struct backend *backend_of(int gpu)
{
    char name[32] = "";
    struct drm_version v = { .name_len = sizeof(name) - 1, .name = (uintptr_t)name };
    if (ioctl(gpu, DRM_IOCTL_VERSION, &v)) die("no driver name: %s", strerror(errno));
    for (size_t i = 0; i < sizeof(backends) / sizeof(backends[0]); i++)
        if (!strcmp(name, backends[i].driver)) return &backends[i];
    die("no output buffers for the driver '%s'", name);
}

static int serve(uint32_t seconds)
{
    /* the composer's own file of the device, for the buffers it hands back (Mesa has one of its own) */
    int gpu = open("/dev/gpu0", O_RDWR | O_CLOEXEC);
    if (gpu < 0) die("no /dev/gpu0: %s", strerror(errno));
    const struct backend *backend = backend_of(gpu);
    if (backend->start) backend->start(gpu);
    /* opened after Vulkan is ready: from here on a frame is due within 500 ms */
    int fd = open("/dev/compose", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("cannot open /dev/compose: %s", strerror(errno));

    static struct compose_frame f;
    static int32_t areas[2 * COMPOSE_DAMAGE_MAX][4], before[COMPOSE_DAMAGE_MAX][4];
    uint32_t nbefore = 0, frames = 0, rows = 0, generation = 0, *source = NULL;
    struct output out[2];
    int which = 0, imported = 0;
    struct timespec began, now;
    clock_gettime(CLOCK_MONOTONIC, &began);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        /* closing /dev/compose gives the screen back to the CPU path */
        if (seconds && (uint32_t)(now.tv_sec - began.tv_sec) >= seconds) {
            printf("composer: %u frames composed, ending after %u s\n", frames, seconds);
            return 0;
        }
        if (ioctl(fd, dma_buf ? COMPOSE_WAIT_GPU : COMPOSE_WAIT, &f)) {
            if (errno == EAGAIN) continue;              /* nothing moved */
            die("the display server ended it after %u frames: %s", frames, strerror(errno));
        }
        if (!source || f.generation != generation) {
            if (f.rows < f.height || f.rows > COMPOSE_ROWS_MAX(f.height)) die("a buffer of %u rows", f.rows);
            if (source) munmap(source, (size_t)f.width * rows * 4);
            source = mmap(NULL, (size_t)f.width * f.rows * 4, PROT_READ, MAP_SHARED, fd, (off_t)COMPOSE_OFFSET(1));
            /* it may have changed again after this frame was dropped; a frame that counts is then late */
            if (source == MAP_FAILED) { source = NULL; continue; }
            rows = f.rows;
            generation = f.generation;
            if (!sources.buffer) {
                buffers_init(f.width, f.height, rows);
                for (int i = 0; i < 2; i++) {
                    out[i] = backend->output(gpu, (uint64_t)f.width * f.height * 4);
                    imported += output_import(gpu, &out[i], (uint64_t)f.width * f.height * 4);
                }
                if (imported == 2) {                    /* Vulkan's picture of the screen is not needed */
                    vkDestroyBuffer(dev, screen.buffer, NULL);
                    vkFreeMemory(dev, screen.memory, NULL);
                    screen = (struct store){ 0 };
                }
                printf("composer: %s\n", imported == 2 ? "the shader writes the output buffers"
                                                       : "the output buffers are copied by the CPU");
            } else {
                sources_resize(f.width, rows);
            }
        }
        /* upload what changed, then compose what this output buffer has not had */
        struct compose_done d = { .seq = f.seq, .gpu_fd = gpu };
        uint32_t t = now_us();
        uint32_t n = f.ndamage < COMPOSE_DAMAGE_MAX ? f.ndamage : COMPOSE_DAMAGE_MAX, count = 0;
        for (uint32_t i = 0; i < f.nupload && i < COMPOSE_UPLOAD_MAX; i++)
            copy_rect(sources.ptr, source, f.width, rows, f.upload[i]);
        window_copies(fd, &f, sources.ptr, rows);
        set_layers(fd, &f);
        if (frames < 2) {
            int32_t all[4] = { 0, 0, (int32_t)f.width, (int32_t)f.height };
            memcpy(areas[count++], all, sizeof(all));
        } else {
            memcpy(areas, before, nbefore * sizeof(before[0]));
            count = nbefore;
            memcpy(areas + count, f.damage, n * sizeof(before[0]));
            count += n;
        }
        for (uint32_t i = 0; i < count; i++) {          /* to the screen's edges: the shader counts on it */
            if (areas[i][0] < 0) areas[i][0] = 0;
            if (areas[i][1] < 0) areas[i][1] = 0;
            if (areas[i][2] > (int32_t)f.width) areas[i][2] = (int32_t)f.width;
            if (areas[i][3] > (int32_t)f.height) areas[i][3] = (int32_t)f.height;
        }
        d.upload_us = now_us() - t;
        bool direct = imported == 2;
        if (direct) bind_store(2, out[which].buffer);
        compose(&f, areas, count, &d);
        t = now_us();
        for (uint32_t i = 0; i < count && !direct; i++)
            copy_rect(out[which].px, screen.ptr, f.width, f.height, areas[i]);
        nbefore = n;
        memcpy(before, f.damage, n * sizeof(before[0]));
        d.copy_us = now_us() - t;
        d.handle = out[which].handle;
        if (ioctl(fd, COMPOSE_DONE, &d)) {
            if (errno == EAGAIN) continue;              /* dropped: the CPU path has the screen */
            die("DONE: %s", strerror(errno));
        }
        which ^= 1;
        frames++;
    }
}

/* ---- selftest: the shader against the same arithmetic on the CPU ---- */

static uint32_t cpu_fetch(const struct compose_layer *l, const uint32_t *src, uint32_t x, uint32_t y)
{
    return src[((uint32_t)l->src_y + y) * (uint32_t)l->src_stride + (uint32_t)l->src_x + x];
}

static uint32_t cpu_sample(const struct compose_layer *l, const uint32_t *src, int x, int y)
{
    uint32_t rx = (uint32_t)(x - l->x), ry = (uint32_t)(y - l->y), sw = (uint32_t)l->src_w, sh = (uint32_t)l->src_h;
    if (l->w == l->src_w && l->h == l->src_h) return cpu_fetch(l, src, rx, ry);
    int32_t fx = (int32_t)((2 * rx + 1) * sw * 128u / (uint32_t)l->w) - 128;
    int32_t fy = (int32_t)((2 * ry + 1) * sh * 128u / (uint32_t)l->h) - 128;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    uint32_t px = (uint32_t)fx >> 8, py = (uint32_t)fy >> 8, wx = fx & 255, wy = fy & 255;
    if (px > sw - 1) px = sw - 1;
    if (py > sh - 1) py = sh - 1;
    uint32_t qx = px + 1 > sw - 1 ? sw - 1 : px + 1, qy = py + 1 > sh - 1 ? sh - 1 : py + 1, r = 0;
    uint32_t a = cpu_fetch(l, src, px, py), b = cpu_fetch(l, src, qx, py), c = cpu_fetch(l, src, px, qy),
             d = cpu_fetch(l, src, qx, qy);
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t top = (a >> shift & 255) * (256 - wx) + (b >> shift & 255) * wx;
        uint32_t bottom = (c >> shift & 255) * (256 - wx) + (d >> shift & 255) * wx;
        r |= (top * (256 - wy) + bottom * wy + 32768) >> 16 << shift;
    }
    return r;
}

static uint32_t cpu_coverage(const struct compose_layer *l, int x, int y)
{
    int r = (int)(l->flags & COMPOSE_RADIUS), i = x - l->x, j = y - l->y;
    if (l->w - 1 - i < i) i = l->w - 1 - i;
    if (l->h - 1 - j < j) j = l->h - 1 - j;
    if (i >= r || j >= r) return 255;
    int yy = (r - 1 - j) * 16 + 8, rr = r * 16, root = 0;
    for (int bit = 1 << 15; bit; bit >>= 1)
        if (rr * rr > yy * yy && (int64_t)(root + bit) * (root + bit) <= rr * rr - yy * yy) root += bit;
    int c = i * 16 + 8 - (rr - root) + 8;
    return c <= 0 ? 0 : c >= 16 ? 255 : (uint32_t)(c * 255 / 16);
}

/* Two buffers as a program would hand them over, with the picture not at the start */
#define MADE_BYTES  (400 * 300 * 4 + 256)
static struct store made[2];

static uint32_t cpu_pixel(const struct compose_frame *f, const uint32_t *own, int x, int y)
{
    uint32_t under = 0;
    for (uint32_t i = 0; i < f->nlayers; i++) {
        const struct compose_layer *l = &f->layers[i];
        if (x < l->x || y < l->y || x >= l->x + l->w || y >= l->y + l->h || x < l->clip[0] || y < l->clip[1] ||
            x >= l->clip[2] || y >= l->clip[3]) continue;
        const uint32_t *src = own;
        if (l->buffer >= COMPOSE_GPU_FIRST) {
            uint32_t k = l->buffer - COMPOSE_GPU_FIRST;
            src = (const uint32_t *)made[k].ptr + f->gpu[k].offset / 4;
        }
        uint32_t c = (l->flags & COMPOSE_SCREEN) ? src[(uint32_t)y * f->width + (uint32_t)x]
                     : l->buffer ? cpu_sample(l, src, x, y) : l->colour;
        uint32_t a = l->opacity, r = c & 0xffffff;
        if (l->flags & COMPOSE_RADIUS) a = (a * cpu_coverage(l, x, y) + 127) / 255;
        if (a < 255) {
            r = 0;
            for (int shift = 0; shift <= 16; shift += 8)
                r |= (((under >> shift & 255) * (255 - a) + (c >> shift & 255) * a + 127) / 255) << shift;
        }
        under = r;
    }
    return under;
}

/* One scene (in the buffers of selftest()): the shader's pixels against the CPU's, and the shader's best time of a few */
static int scene(const char *name, uint32_t w, uint32_t h, const struct compose_layer *layers, uint32_t n)
{
    static struct compose_frame f;
    f = (struct compose_frame){ .width = w, .height = h, .rows = h, .nlayers = n };
    memcpy(f.layers, layers, n * sizeof(*layers));
    f.ngpu = 2;
    for (uint32_t k = 0; k < 2; k++) {
        if (!made[k].buffer) made[k] = store_new(MADE_BYTES, 0);
        for (uint32_t i = 0; i < MADE_BYTES / 4; i++) ((uint32_t *)made[k].ptr)[i] = (i + 7 * k) * 2246822519u >> 8;
        f.gpu[k] = (struct compose_gpu){ .id = COMPOSE_GPU_FIRST + k, .bytes = MADE_BYTES, .offset = 64 * (k + 1) };
        programs[k] = (struct program){ .id = COMPOSE_GPU_FIRST + k, .buffer = made[k].buffer, .memory = made[k].memory };
    }
    uint32_t *src = sources.ptr;
    for (uint32_t i = 0; i < w * h; i++) src[i] = i * 2654435761u >> 8;
    set_layers(-1, &f);
    int32_t areas[1][4] = { { 0, 0, (int32_t)w, (int32_t)h } };
    uint32_t best = ~0u;
    for (int run = 0; run < 5; run++) {
        struct compose_done took;
        compose(&f, areas, 1, &took);
        if (took.fence_us < best) best = took.fence_us;
    }
    const uint32_t *got = screen.ptr;
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t want = cpu_pixel(&f, src, (int)x, (int)y);
            if ((got[y * w + x] & 0xffffff) != want && !wrong++)
                printf("composer: %s: pixel %u,%u is 0x%06x, the CPU says 0x%06x\n", name, x, y, got[y * w + x] & 0xffffff, want);
        }
    printf("composer selftest, %s: %u of %u pixels differ, %u us on the GPU: %s\n", name, wrong, w * h, best,
           wrong ? "FAIL" : "passed");
    return wrong != 0;
}

static int selftest(void)
{
    enum { W = 320, H = 240, DW = 1920, DH = 1080 };
    buffers_init(DW, DH, DH);                           /* room for either scene */
    /* a plain colour; the picture copied; scaled down and faded; scaled up, clipped and partly off screen; a
     * part of the picture away from its start, with rounded corners; the screen's own pixels, rounded */
    static const struct compose_layer layers[] = {
        { .colour = 0x336699, .w = W, .h = H, .clip = { 0, 0, W, H }, .opacity = 255 },
        { .buffer = 1, .x = 10, .y = 20, .w = 160, .h = 120, .src_w = 160, .src_h = 120, .src_stride = W,
          .clip = { 0, 0, W, H }, .opacity = 255 },
        { .buffer = 1, .x = 101, .y = 57, .w = 137, .h = 93, .src_w = W, .src_h = H, .src_stride = W,
          .clip = { 0, 0, W, H }, .opacity = 128 },
        { .buffer = 1, .x = 200, .y = 150, .w = 250, .h = 190, .src_w = 90, .src_h = 70, .src_stride = W,
          .clip = { 210, 160, 310, 230 }, .opacity = 201 },
        { .buffer = 1, .x = 30, .y = 140, .w = 80, .h = 60, .src_x = 40, .src_y = 100, .src_w = 120, .src_h = 90,
          .src_stride = W, .clip = { 0, 0, W, H }, .opacity = 230, .flags = 9 },
        { .x = -10, .y = 180, .w = 90, .h = 80, .clip = { 0, 0, W, H }, .opacity = 255,
          .flags = COMPOSE_SCREEN | 8 },
        /* programs' own buffers: as they are, and scaled */
        { .buffer = COMPOSE_GPU_FIRST, .x = 5, .y = 5, .w = 60, .h = 50, .src_x = 30, .src_y = 200, .src_w = 60,
          .src_h = 50, .src_stride = 400, .clip = { 0, 0, W, H }, .opacity = 255 },
        { .buffer = COMPOSE_GPU_FIRST + 1, .x = 220, .y = 5, .w = 90, .h = 70, .src_x = 3, .src_y = 1, .src_w = 120,
          .src_h = 100, .src_stride = 200, .clip = { 0, 0, W, H }, .opacity = 190, .flags = 6 },
    };
    int failed = scene("every kind of layer", W, H, layers, sizeof(layers) / sizeof(layers[0]));
    /* a 1080p desktop: the picture, eight rounded windows stacked over each other (the top one faded), a
     * translucent bar and dock */
    static struct compose_layer desk[11] = {
        { .buffer = 1, .w = DW, .h = DH, .src_w = DW, .src_h = DH, .src_stride = DW, .clip = { 0, 0, DW, DH },
          .opacity = 255 },
    };
    for (int k = 0; k < 8; k++)
        desk[1 + k] = (struct compose_layer){ .buffer = 1, .x = 120 + 60 * k, .y = 90 + 40 * k, .w = 1100, .h = 700,
                                              .src_x = 37 * k, .src_y = 23 * k, .src_w = 1100, .src_h = 700,
                                              .src_stride = DW, .clip = { 0, 0, DW, DH },
                                              .opacity = k == 7 ? 216 : 255, .flags = 10 };
    desk[9] = (struct compose_layer){ .colour = 0xf0f0f0, .w = DW, .h = 32, .clip = { 0, 0, DW, DH }, .opacity = 224 };
    desk[10] = (struct compose_layer){ .colour = 0xe8e8e8, .x = 660, .y = DH - 80, .w = 600, .h = 72,
                                       .clip = { 0, 0, DW, DH }, .opacity = 200, .flags = 16 };
    return failed | scene("stacked windows at 1080p", DW, DH, desk, 11);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int test = argc > 1 && !strcmp(argv[1], "selftest");
    meoos_vulkan_env();                 /* the driver of the package meo-vulkan, where that is installed */
    vulkan_init(test && argc > 2 && !strcmp(argv[2], "any"));
    if (test) return selftest();
    return serve(argc > 2 && !strcmp(argv[1], "for") ? (uint32_t)strtoul(argv[2], NULL, 10) : 0);
}
