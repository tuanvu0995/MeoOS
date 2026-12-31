/* A compute test with a result check, built from what the composer uses (composer.c, composer.comp): Vulkan 1.1
 * without extensions, one compute shader (compute.comp), three storage buffers, push constants, several
 * dispatches with memory barriers, and a result in cached memory that the CPU reads. Every pixel is compared
 * with the same arithmetic on the CPU, for several sizes and frames.
 *   vkcompute          on the GPU; ends with "vkcompute: PASS" or "vkcompute: FAIL ..."
 *   vkcompute any      also takes a CPU implementation of Vulkan, to try the program on a development computer
 * The inputs change every frame and the result buffer keeps what earlier frames left, which the CPU has read by
 * then: data that stays behind in a cache of the GPU or the CPU shows as a wrong pixel. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "shaders.h"
#include "meoos.h"

#define LAYERS  8
#define SHIFTS  4096                    /* the shader reads up to this far behind a pixel's own word */
#define FRAMES  8                       /* per size; the even ones draw the whole screen */

/* MeoOS: the manifest (the program asks for the GPU) */
__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct { uint32_t namesz, descsz, type; char name[8]; uint16_t version, size; uint32_t request, flags, zero; }
note = { 5, 16, 1, "c3os", 1, 16, 1u << 20 /* SBX_GPU */, 0, 0 };

#define CHECK(call) do { VkResult r_ = (call); if (r_) { \
    printf("vkcompute: FAIL: %s = %d (line %d)\n", #call, r_, __LINE__); exit(1); } } while (0)

/* compute.comp's view of a layer and its push constants */
struct layer { int32_t rect[4]; uint32_t look[4]; };
struct push { int32_t area[4]; uint32_t count, width, tag; };

static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkFence fence;
static VkPipeline pipe_line;
static VkPipelineLayout layout;
static VkDescriptorSet set;

struct store { VkBuffer buffer; VkDeviceMemory memory; void *ptr; };

static struct store store_new(const char *name, VkDeviceSize size, VkMemoryPropertyFlags more)
{
    struct store s;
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
            CHECK(vkMapMemory(dev, s.memory, 0, VK_WHOLE_SIZE, 0, &s.ptr));
            static int said;            /* once for each of the three buffers */
            if (said++ < 3)
                printf("vkcompute: %s in memory type %u (flags 0x%x)\n", name, i, p.memoryTypes[i].propertyFlags);
            return s;
        }
    printf("vkcompute: FAIL: no memory with flags 0x%x for %s\n", wanted, name);
    exit(1);
}

static void store_free(struct store *s)
{
    vkDestroyBuffer(dev, s->buffer, NULL);
    vkFreeMemory(dev, s->memory, NULL);         /* unmaps it */
}

static void vulkan_init(int any)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    meoos_vulkan_env();
    CHECK(vkCreateInstance(&ic, NULL, &inst));
    uint32_t n = 4;
    VkPhysicalDevice list[4];
    VkResult found = vkEnumeratePhysicalDevices(inst, &n, list);
    if (found < 0) { printf("vkcompute: FAIL: vkEnumeratePhysicalDevices = %d\n", found); exit(1); }
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(list[i], &p);
        if (any || p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            phys = list[i];
            printf("vkcompute: %s\n", p.deviceName);
        }
    }
    if (!phys) { puts("vkcompute: FAIL: no usable GPU"); exit(1); }
    float priority = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                   .pQueuePriorities = &priority };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc };
    CHECK(vkCreateDevice(phys, &dc, NULL, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);

    VkDescriptorSetLayoutBinding bindings[3];
    for (int i = 0; i < 3; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                                      VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo sl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3,
                                           .pBindings = bindings };
    VkDescriptorSetLayout set_layout;
    CHECK(vkCreateDescriptorSetLayout(dev, &sl, NULL, &set_layout));
    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(struct push) };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
    CHECK(vkCreatePipelineLayout(dev, &pl, NULL, &layout));
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(compute_comp),
                                    .pCode = compute_comp };
    VkShaderModule module;
    CHECK(vkCreateShaderModule(dev, &sm, NULL, &module));
    VkComputePipelineCreateInfo cp = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = module, .pName = "main" },
        .layout = layout };
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &pipe_line));

    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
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

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* One command buffer with a dispatch per rectangle; returns the milliseconds from the submit to the fence */
static double run(const struct push *p, uint32_t n)
{
    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                       .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_line);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    VkMemoryBarrier between = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT };
    for (uint32_t i = 0; i < n; i++) {
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p[i]), &p[i]);
        vkCmdDispatch(cmd, (uint32_t)(p[i].area[2] - p[i].area[0] + 7) / 8,
                      (uint32_t)(p[i].area[3] - p[i].area[1] + 7) / 8, 1);
        /* the rectangles overlap: one is done before the next writes */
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
    double start = now_ms();
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    /* long: a guarded build of the Intel driver spends tens of seconds on a submission */
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 120000000000ull));
    return now_ms() - start;
}

/* compute.comp on the CPU, one dispatch */
static void reference(const struct push *p, const uint32_t *pixels, const struct layer *layers, uint32_t *screen)
{
    for (int y = p->area[1]; y < p->area[3]; y++)
        for (int x = p->area[0]; x < p->area[2]; x++) {
            uint32_t here = (uint32_t)y * p->width + (uint32_t)x, under = pixels[here] ^ p->tag;
            for (uint32_t i = 0; i < p->count; i++) {
                const struct layer *l = &layers[i];
                if (x < l->rect[0] || y < l->rect[1] || x >= l->rect[2] || y >= l->rect[3]) continue;
                uint32_t c = l->look[0] ^ pixels[here + l->look[2]], a = l->look[1], r = 0;
                for (int shift = 0; shift <= 16; shift += 8)
                    r |= (((under >> shift & 255) * (255 - a) + (c >> shift & 255) * a + 127) / 255) << shift;
                under = r;
            }
            screen[here] = under;
        }
}

static uint32_t random_state = 1;

static uint32_t rnd(void)               /* xorshift32 */
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    return random_state ^= random_state << 5;
}

/* A rectangle inside w x h; its edges are mostly not at multiples of the shader's 8 x 8 groups */
static void rectangle(int32_t *r, int w, int h)
{
    r[0] = (int32_t)(rnd() % (uint32_t)(w / 2));
    r[1] = (int32_t)(rnd() % (uint32_t)(h / 2));
    r[2] = r[0] + 1 + (int32_t)(rnd() % (uint32_t)(w - r[0]));
    r[3] = r[1] + 1 + (int32_t)(rnd() % (uint32_t)(h - r[1]));
}

static int test_size(int w, int h)
{
    const size_t screen_words = (size_t)w * h, source_words = screen_words + SHIFTS;
    struct store sources = store_new("sources", source_words * 4, 0);
    struct store table = store_new("layers", LAYERS * sizeof(struct layer), 0);
    struct store screen = store_new("result", screen_words * 4, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    struct store *all[3] = { &sources, &table, &screen };
    VkDescriptorBufferInfo info[3];
    VkWriteDescriptorSet write[3];
    for (int i = 0; i < 3; i++) {
        info[i] = (VkDescriptorBufferInfo){ all[i]->buffer, 0, VK_WHOLE_SIZE };
        write[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info[i] };
    }
    vkUpdateDescriptorSets(dev, 3, write, 0, NULL);

    /* the CPU's copies: the mapped input buffers are only written */
    uint32_t *pixels = malloc(source_words * 4), *want = malloc(screen_words * 4);
    if (!pixels || !want) { puts("vkcompute: FAIL: no memory for the reference"); exit(1); }
    memset(want, 0xa5, screen_words * 4);
    memset(screen.ptr, 0xa5, screen_words * 4);

    double least = 1e30, most = 0, sum = 0;
    int ok = 1, full = 0;
    for (int frame = 0; frame < FRAMES && ok; frame++) {
        for (size_t i = 0; i < source_words; i++) pixels[i] = rnd();
        struct layer layers[LAYERS];
        for (int i = 0; i < LAYERS; i++) {
            rectangle(layers[i].rect, w, h);
            layers[i].look[0] = rnd();
            layers[i].look[1] = rnd() & 255;
            layers[i].look[2] = rnd() % SHIFTS;
            layers[i].look[3] = 0;
        }
        memcpy(sources.ptr, pixels, source_words * 4);
        memcpy(table.ptr, layers, sizeof(layers));

        /* every other frame the whole screen, then three overlapping parts; in between only the parts */
        struct push p[4];
        uint32_t n = 0, whole = !(frame & 1);
        for (int i = whole ? 0 : 1; i < 4; i++, n++) {
            p[n] = (struct push){ { 0, 0, w, h }, LAYERS, (uint32_t)w, rnd() };
            if (i) rectangle(p[n].area, w, h);
        }
        double took = run(p, n);
        if (whole) {
            least = took < least ? took : least;
            most = took > most ? took : most;
            sum += took;
            full++;
        }
        for (uint32_t i = 0; i < n; i++) reference(&p[i], pixels, layers, want);

        const uint32_t *got = screen.ptr;
        size_t wrong = 0;
        for (size_t i = 0; i < screen_words; i++)
            if (got[i] != want[i] && wrong++ < 4)
                printf("vkcompute: %dx%d frame %d, pixel %zu,%zu is 0x%08x, the CPU says 0x%08x\n", w, h, frame,
                       i % w, i / w, got[i], want[i]);
        if (wrong) {
            printf("vkcompute: FAIL: %dx%d frame %d: %zu of %zu pixels differ\n", w, h, frame, wrong, screen_words);
            ok = 0;
        }
    }
    if (ok)
        printf("vkcompute: %dx%d: %d frames equal; submit to fence, whole screen: %.2f ms (%.2f to %.2f)\n", w, h,
               FRAMES, sum / full, least, most);
    free(pixels);
    free(want);
    store_free(&sources);
    store_free(&table);
    store_free(&screen);
    return ok;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vulkan_init(argc > 1 && !strcmp(argv[1], "any"));
    static const int sizes[][2] = { { 64, 64 }, { 333, 211 }, { 1280, 720 }, { 1920, 1080 } };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        if (!test_size(sizes[i][0], sizes[i][1])) return 1;
    puts("vkcompute: PASS");
    return 0;
}
