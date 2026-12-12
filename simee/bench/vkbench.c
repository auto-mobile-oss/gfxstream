// A headless Vulkan client for measuring the renderer: it loads one driver directly (Mesa's
// gfxstream guest driver, whose host end is libgfxstream_backend), runs a few workloads and prints
// what each cost per unit of work.
//
//   vkbench DRIVER.so SERVER_PID SECONDS
//
// A line per workload: name, then wall, server CPU and client CPU nanoseconds per unit, then the
// server's voluntary and involuntary context switches per 1000 units. Server CPU is the process CPU
// clock of SERVER_PID, all its threads included (0: none, for a local driver). The last line is a
// hash of a rendered frame.
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <dirent.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

#include "draw_frag.h"
#include "draw_vert.h"

#define DEVICE_FUNCTIONS(X)                                                                        \
    X(AllocateCommandBuffers) X(AllocateDescriptorSets) X(AllocateMemory) X(BeginCommandBuffer)    \
    X(BindBufferMemory) X(BindImageMemory) X(CmdBeginRenderPass) X(CmdBindDescriptorSets)          \
    X(CmdBindPipeline) X(CmdBindVertexBuffers) X(CmdCopyImageToBuffer) X(CmdDraw)                  \
    X(CmdEndRenderPass) X(CmdPushConstants) X(CmdSetScissor) X(CmdSetViewport) X(CmdUpdateBuffer)  \
    X(CreateBuffer) X(CreateCommandPool) X(CreateDescriptorPool) X(CreateDescriptorSetLayout)      \
    X(CreateFence) X(CreateFramebuffer) X(CreateGraphicsPipelines) X(CreateImage)                  \
    X(CreateImageView) X(CreatePipelineLayout) X(CreateRenderPass) X(CreateShaderModule)           \
    X(DestroyBuffer) X(DestroyImage) X(DestroyImageView) X(DestroyPipeline) X(DestroyShaderModule) \
    X(DeviceWaitIdle) X(EndCommandBuffer) X(FreeMemory) X(GetBufferMemoryRequirements)             \
    X(GetDeviceQueue) X(GetImageMemoryRequirements) X(MapMemory) X(QueueSubmit) X(ResetFences)     \
    X(UpdateDescriptorSets) X(WaitForFences)
#define X(name) static PFN_vk##name vk##name;
DEVICE_FUNCTIONS(X)
#undef X

#define CHECK(call)                                                              \
    do {                                                                         \
        VkResult r_ = (call);                                                    \
        if (r_ != VK_SUCCESS) {                                                  \
            fprintf(stderr, "vkbench: line %d: %s = %d\n", __LINE__, #call, r_); \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

enum { WIDTH = 1280, HEIGHT = 720, DRAWS = 2000, SETS = 500, BLOB = 65536, UBO_STRIDE = 256 };

static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkFence fence;
static VkPhysicalDeviceMemoryProperties memory_types;
static VkRenderPass render_pass;
static VkFramebuffer framebuffer;
static VkPipelineLayout layout;
static VkPipeline pipelines[2];
static VkDescriptorSet sets[SETS];
static VkBuffer vertices, uniforms, readback, scratch;
static VkImage target;

static uint64_t clock_ns(clockid_t id) {
    struct timespec t;
    if (clock_gettime(id, &t)) {
        perror("vkbench: clock_gettime");
        exit(1);
    }
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// The context switches of all the threads PID has now: voluntary, then involuntary.
static void count_switches(int pid, long long counts[2]) {
    char path[300], line[128];
    counts[0] = counts[1] = 0;
    snprintf(path, sizeof path, "/proc/%d/task", pid);
    DIR* tasks = opendir(path);
    if (!tasks) {
        perror("vkbench: the server's threads");
        exit(1);
    }
    for (struct dirent* task; (task = readdir(tasks));) {
        if (task->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "/proc/%d/task/%s/status", pid, task->d_name);
        FILE* status = fopen(path, "r");
        if (!status) continue;  // the thread has just ended
        while (fgets(line, sizeof line, status)) {
            long long n;
            if (sscanf(line, "voluntary_ctxt_switches: %lld", &n) == 1) counts[0] += n;
            if (sscanf(line, "nonvoluntary_ctxt_switches: %lld", &n) == 1) counts[1] += n;
        }
        fclose(status);
    }
    closedir(tasks);
}

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < memory_types.memoryTypeCount; i++) {
        if ((bits >> i & 1) && (memory_types.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    fprintf(stderr, "vkbench: no memory type for 0x%x\n", want);
    exit(1);
}

static VkDeviceMemory allocate(VkMemoryRequirements need, VkMemoryPropertyFlags flags) {
    VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, need.size,
                                 memory_type(need.memoryTypeBits, flags)};
    VkDeviceMemory memory;
    CHECK(vkAllocateMemory(dev, &info, NULL, &memory));
    return memory;
}

static VkBuffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags,
                            VkDeviceMemory* memory, void** map) {
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                               .usage = usage};
    VkBuffer buffer;
    CHECK(vkCreateBuffer(dev, &info, NULL, &buffer));
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(dev, buffer, &need);
    *memory = allocate(need, flags);
    CHECK(vkBindBufferMemory(dev, buffer, *memory, 0));
    if (map) CHECK(vkMapMemory(dev, *memory, 0, VK_WHOLE_SIZE, 0, map));
    return buffer;
}

static VkImage make_image(uint32_t width, uint32_t height, VkImageUsageFlags usage,
                          VkDeviceMemory* memory, VkImageView* view) {
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                              .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                              .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
                              .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage};
    VkImage image;
    CHECK(vkCreateImage(dev, &info, NULL, &image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(dev, image, &need);
    *memory = allocate(need, 0);
    CHECK(vkBindImageMemory(dev, image, *memory, 0));
    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CHECK(vkCreateImageView(dev, &view_info, NULL, view));
    return image;
}

static VkShaderModule make_shader(const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule module;
    CHECK(vkCreateShaderModule(dev, &info, NULL, &module));
    return module;
}

static VkPipeline make_pipeline(VkBool32 blend) {
    VkShaderModule vert = make_shader(draw_vert, sizeof draw_vert);
    VkShaderModule frag = make_shader(draw_frag, sizeof draw_frag);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main"}};
    VkVertexInputBindingDescription binding = {0, 8, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attribute = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vertex = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &attribute};
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
        .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo samples = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState attachment = {
        blend, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, 0xf};
    VkPipelineColorBlendStateCreateInfo blending = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &attachment};
    VkDynamicState states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2,
        .pDynamicStates = states};
    VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vertex, .pInputAssemblyState = &assembly, .pViewportState = &viewport,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blending,
        .pDynamicState = &dynamic, .layout = layout, .renderPass = render_pass};
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &info, NULL, &pipeline));
    vkDestroyShaderModule(dev, vert, NULL);
    vkDestroyShaderModule(dev, frag, NULL);
    return pipeline;
}

static void begin(void) {
    VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cmd, &info));
}

static void submit_and_wait(void) {
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                         .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &info, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    CHECK(vkResetFences(dev, 1, &fence));
}

static void begin_pass(void) {
    VkClearValue clear = {.color = {.float32 = {0.1f, 0.2f, 0.3f, 1}}};
    VkRenderPassBeginInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = render_pass, .framebuffer = framebuffer,
                                  .renderArea = {{0, 0}, {WIDTH, HEIGHT}}, .clearValueCount = 1,
                                  .pClearValues = &clear};
    vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport = {0, 0, WIDTH, HEIGHT, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertices, &offset);
}

// A small quad, with the state a UI toolkit sets around each one.
static void draw_one(uint32_t i, VkDescriptorSet set) {
    float x = (float)(i * 37 % 100) / 50 - 1, y = (float)(i * 61 % 100) / 50 - 1;
    float push[8] = {x, y, 0.03f, 0.05f,
                     (float)(i % 7) / 7, (float)(i % 5) / 5, (float)(i % 3) / 3, 0.5f};
    uint32_t offset = i % SETS * UBO_STRIDE;
    VkRect2D scissor = {{(int32_t)(i % 64), (int32_t)(i % 32)}, {WIDTH - 64, HEIGHT - 32}};
    if (i % 8 == 0) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[i / 8 % 2]);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof push, push);
    vkCmdDraw(cmd, 4, 1, 0, 0);
}

// Units: one draw and its state.
static uint32_t run_draw(void) {
    begin();
    begin_pass();
    for (uint32_t i = 0; i < DRAWS; i++) draw_one(i, sets[0]);
    vkCmdEndRenderPass(cmd);
    submit_and_wait();
    return DRAWS;
}

// Units: one descriptor set written, bound and drawn with.
static uint32_t run_descriptor(void) {
    begin();
    begin_pass();
    for (uint32_t i = 0; i < SETS; i++) {
        VkDescriptorBufferInfo buffer = {uniforms, 0, 16};
        VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                      .dstSet = sets[i], .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                      .pBufferInfo = &buffer};
        vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
        draw_one(i, sets[i]);
    }
    vkCmdEndRenderPass(cmd);
    submit_and_wait();
    return SETS;
}

// Units: one image and one buffer, each with its memory, made and destroyed. Every step that
// returns something is a round trip.
static uint32_t run_object(void) {
    enum { N = 50 };
    for (uint32_t i = 0; i < N; i++) {
        VkDeviceMemory buffer_memory, image_memory;
        VkImageView view;
        VkBuffer buffer = make_buffer(4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &buffer_memory, NULL);
        VkImage image = make_image(16, 16, VK_IMAGE_USAGE_SAMPLED_BIT, &image_memory, &view);
        vkDestroyImageView(dev, view, NULL);
        vkDestroyImage(dev, image, NULL);
        vkDestroyBuffer(dev, buffer, NULL);
        vkFreeMemory(dev, image_memory, NULL);
        vkFreeMemory(dev, buffer_memory, NULL);
    }
    return N;
}

// Units: one graphics pipeline and its two shader modules, made and destroyed.
static uint32_t run_pipeline(void) {
    enum { N = 10 };
    for (uint32_t i = 0; i < N; i++) vkDestroyPipeline(dev, make_pipeline(i % 2), NULL);
    return N;
}

// Units: 64 KiB sent inline in a command buffer.
static uint32_t run_upload(void) {
    enum { N = 16 };
    static uint32_t data[BLOB / 4];
    begin();
    for (uint32_t i = 0; i < N; i++) {
        data[i] = i;
        vkCmdUpdateBuffer(cmd, scratch, 0, BLOB, data);
    }
    submit_and_wait();
    return N;
}

static const struct {
    const char* name;
    uint32_t (*run)(void);
} workloads[] = {{"draw", run_draw},
                 {"descriptor", run_descriptor},
                 {"object", run_object},
                 {"pipeline", run_pipeline},
                 {"upload", run_upload}};

static void measure(const char* name, uint32_t (*run)(void), double seconds, int pid,
                    clockid_t server) {
    for (int i = 0; i < 3; i++) run();  // first touches, shader compiles, buffer growth
    uint64_t units = 0, limit = (uint64_t)(seconds * 1e9);
    long long before[2] = {0, 0}, after[2] = {0, 0};
    if (pid) count_switches(pid, before);
    uint64_t server0 = server ? clock_ns(server) : 0, client0 = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t wall0 = clock_ns(CLOCK_MONOTONIC), wall;
    do {
        units += run();
        wall = clock_ns(CLOCK_MONOTONIC) - wall0;
    } while (wall < limit);
    uint64_t client_cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID) - client0;
    uint64_t server_cpu = server ? clock_ns(server) - server0 : 0;
    if (pid) count_switches(pid, after);
    printf("%s %.1f %.1f %.1f %.3f %.3f\n", name, (double)wall / (double)units,
           (double)server_cpu / (double)units, (double)client_cpu / (double)units,
           1e3 * (double)(after[0] - before[0]) / (double)units,
           1e3 * (double)(after[1] - before[1]) / (double)units);
    fflush(stdout);
}

static void setup(const char* driver) {
    void* lib = dlopen(driver, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "vkbench: %s\n", dlerror());
        exit(1);
    }
    VkResult (*negotiate)(uint32_t*) =
        (VkResult(*)(uint32_t*))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    uint32_t version = 5;
    if (negotiate) CHECK(negotiate(&version));
    if (!gipa) {
        fprintf(stderr, "vkbench: %s has no vkGetInstanceProcAddr\n", driver);
        exit(1);
    }

    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "vkbench", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                          .pApplicationInfo = &app};
    VkInstance instance;
    CHECK(((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&instance_info, NULL, &instance));
#define INSTANCE(name) PFN_vk##name vk##name = (PFN_vk##name)gipa(instance, "vk" #name)
    INSTANCE(EnumeratePhysicalDevices);
    INSTANCE(GetPhysicalDeviceProperties);
    INSTANCE(GetPhysicalDeviceMemoryProperties);
    INSTANCE(CreateDevice);
    INSTANCE(GetDeviceProcAddr);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    VkResult found = vkEnumeratePhysicalDevices(instance, &count, &physical);
    if ((found != VK_SUCCESS && found != VK_INCOMPLETE) || count == 0) {
        fprintf(stderr, "vkbench: no Vulkan device (%d)\n", found);
        exit(1);
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    fprintf(stderr, "vkbench: %s, Vulkan %u.%u\n", properties.deviceName,
            VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion));
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_types);

    // Queue family 0 does graphics on lavapipe, the only host driver this runs over.
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                          .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
    CHECK(vkCreateDevice(physical, &device_info, NULL, &dev));
#define X(name)                                                      \
    vk##name = (PFN_vk##name)vkGetDeviceProcAddr(dev, "vk" #name);   \
    if (!vk##name) {                                                 \
        fprintf(stderr, "vkbench: the driver has no vk" #name "\n"); \
        exit(1);                                                     \
    }
    DEVICE_FUNCTIONS(X)
#undef X
    vkGetDeviceQueue(dev, 0, 0, &queue);
}

// Returns the mapped readback buffer.
static const uint8_t* make_objects(void) {
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo cmd_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                            VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(dev, &cmd_info, &cmd));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(vkCreateFence(dev, &fence_info, NULL, &fence));

    VkMemoryPropertyFlags host =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkDeviceMemory memory;
    void* map;
    vertices = make_buffer(4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, host, &memory, &map);
    static const float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    memcpy(map, corners, sizeof corners);
    uniforms = make_buffer(SETS * UBO_STRIDE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, &memory, &map);
    for (uint32_t i = 0; i < SETS * UBO_STRIDE / 4; i++) {
        ((float*)map)[i] = 0.5f + (float)(i % 9) / 18;
    }
    scratch = make_buffer(BLOB, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, &memory, NULL);
    readback = make_buffer(WIDTH * HEIGHT * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, &memory, &map);

    VkImageView view;
    target = make_image(WIDTH, HEIGHT,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        &memory, &view);
    VkAttachmentDescription attachment = {
        0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
        VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    .colorAttachmentCount = 1, .pColorAttachments = &reference};
    VkSubpassDependency after = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass, .dependencyCount = 1,
        .pDependencies = &after};
    CHECK(vkCreateRenderPass(dev, &pass_info, NULL, &render_pass));
    VkFramebufferCreateInfo framebuffer_info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = render_pass,
        .attachmentCount = 1, .pAttachments = &view, .width = WIDTH, .height = HEIGHT, .layers = 1};
    CHECK(vkCreateFramebuffer(dev, &framebuffer_info, NULL, &framebuffer));

    VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
                                            VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
        .pBindings = &binding};
    VkDescriptorSetLayout set_layout;
    CHECK(vkCreateDescriptorSetLayout(dev, &set_info, NULL, &set_layout));
    VkPushConstantRange range = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    CHECK(vkCreatePipelineLayout(dev, &layout_info, NULL, &layout));
    VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, SETS};
    VkDescriptorPoolCreateInfo descriptor_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = SETS, .poolSizeCount = 1,
        .pPoolSizes = &size};
    VkDescriptorPool descriptors;
    CHECK(vkCreateDescriptorPool(dev, &descriptor_info, NULL, &descriptors));
    for (uint32_t i = 0; i < SETS; i++) {
        VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL,
                                            descriptors, 1, &set_layout};
        CHECK(vkAllocateDescriptorSets(dev, &info, &sets[i]));
    }
    pipelines[0] = make_pipeline(VK_TRUE);
    pipelines[1] = make_pipeline(VK_FALSE);
    return map;
}

// FNV-1a of a frame drawn through every set: renderers that decode differently differ here.
static void print_frame_hash(const uint8_t* pixels) {
    run_descriptor();
    begin();
    VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {WIDTH, HEIGHT, 1}};
    vkCmdCopyImageToBuffer(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
    submit_and_wait();
    uint64_t hash = 0xcbf29ce484222325u;
    for (size_t i = 0; i < WIDTH * HEIGHT * 4; i++) hash = (hash ^ pixels[i]) * 0x100000001b3u;
    printf("frame %016llx\n", (unsigned long long)hash);
}

int main(int argc, char** argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: vkbench DRIVER.so SERVER_PID SECONDS\n");
        return 2;
    }
    clockid_t server = 0;
    int pid = atoi(argv[2]);
#ifdef __linux__
    if (pid && clock_getcpuclockid(pid, &server)) {
        fprintf(stderr, "vkbench: no CPU clock for process %d\n", pid);
        return 1;
    }
#endif
    setup(argv[1]);
    const uint8_t* pixels = make_objects();
    run_descriptor();  // writes every set before anything draws with one
    for (size_t i = 0; i < sizeof workloads / sizeof *workloads; i++) {
        measure(workloads[i].name, workloads[i].run, atof(argv[3]), pid, server);
    }
    print_frame_hash(pixels);
    CHECK(vkDeviceWaitIdle(dev));
    fflush(stdout);
    _exit(0);  // the kernel takes the rest back; driver teardown is not what is measured
}
