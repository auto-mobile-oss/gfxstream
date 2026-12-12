// A headless Vulkan client for measuring the renderer: it loads one driver directly (Mesa's
// gfxstream guest driver, whose host end is libgfxstream_backend), runs a few workloads and prints
// what each cost per unit of work.
//
//   vkbench DRIVER.so SERVER_PID SECONDS WORKLOAD...
//
// A line per workload: name, then wall, server CPU and client CPU nanoseconds per unit, then the
// units done. Server CPU is the process CPU clock of SERVER_PID, all its threads included (0: none,
// for a local driver). The last line is a hash of a rendered frame, unless only training ran.
//
// draw, descriptor, object, pipeline and upload are what is measured. compute, texture, indexed and
// sync train a profile-guided build: they spend their time in other commands, so that a gain on the
// measured ones is a gain the profile was not fitted to.
//
// With VKBENCH_CONTROL=DIR, "enable" goes to the pipe DIR/ctl before each timed part and "disable"
// after it, and DIR/ack answers: perf record's --control protocol, which count.c speaks too.
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>

#include "shaders.h"  // draw_vert, draw_frag, train_comp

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
    X(UpdateDescriptorSets) X(WaitForFences)                                                       \
    /* training only */                                                                            \
    X(CmdBindIndexBuffer) X(CmdClearColorImage) X(CmdCopyBuffer) X(CmdCopyBufferToImage)           \
    X(CmdDispatch) X(CmdDrawIndexed) X(CmdFillBuffer) X(CmdPipelineBarrier)                        \
    X(CreateComputePipelines) X(CreateEvent) X(CreateQueryPool) X(CreateSampler)                   \
    X(CreateSemaphore) X(DestroyDescriptorPool) X(DestroyEvent) X(DestroyFence)                    \
    X(DestroyQueryPool) X(DestroySampler) X(DestroySemaphore) X(GetFenceStatus)                    \
    X(ResetDescriptorPool)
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

// What only the training workloads use.
static struct {
    VkBuffer storage[2], indices;
    VkImage texture;
    VkImageView texture_view;
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkDescriptorSet sets[8];
    VkPipelineLayout layout;
    VkPipeline pipeline;
} train;

static VkSampler make_sampler(uint32_t i) {
    VkSamplerCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = i % 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                .maxLod = (float)(i % 5)};
    VkSampler sampler;
    CHECK(vkCreateSampler(dev, &info, NULL, &sampler));
    return sampler;
}

static VkDescriptorPool make_training_pool(uint32_t count, VkDescriptorSet* out) {
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count},
                                     {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count}};
    VkDescriptorPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = count, .poolSizeCount = 2, .pPoolSizes = sizes};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &info, NULL, &pool));
    VkDescriptorSetLayout layouts[8];
    for (uint32_t i = 0; i < count; i++) layouts[i] = train.set_layout;
    VkDescriptorSetAllocateInfo allocate_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL,
                                                 pool, count, layouts};
    CHECK(vkAllocateDescriptorSets(dev, &allocate_info, out));
    return pool;
}

static void write_training_set(VkDescriptorSet set, uint32_t i) {
    VkDescriptorBufferInfo buffer = {train.storage[i % 2], 0, VK_WHOLE_SIZE};
    VkDescriptorImageInfo image = {train.sampler, train.texture_view,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .pBufferInfo = &buffer},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &image}};
    vkUpdateDescriptorSets(dev, 2, writes, 0, NULL);
}

static void make_training_objects(void) {
    VkDeviceMemory memory;
    for (int i = 0; i < 2; i++) {
        train.storage[i] = make_buffer(BLOB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                       0, &memory, NULL);
    }
    void* map;
    train.indices = make_buffer(4096, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                &memory, &map);
    static const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    memcpy(map, indices, sizeof indices);
    train.texture = make_image(64, 64, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               &memory, &train.texture_view);
    train.sampler = make_sampler(0);

    VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2,
        .pBindings = bindings};
    CHECK(vkCreateDescriptorSetLayout(dev, &set_info, NULL, &train.set_layout));
    make_training_pool(8, train.sets);
    for (uint32_t i = 0; i < 8; i++) write_training_set(train.sets[i], i);

    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &train.set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    CHECK(vkCreatePipelineLayout(dev, &layout_info, NULL, &train.layout));
    VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = make_shader(train_comp, sizeof train_comp), .pName = "main"},
        .layout = train.layout};
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &info, NULL, &train.pipeline));

    // indexed draws with the graphics pipelines, which need a written set.
    VkDescriptorBufferInfo buffer = {uniforms, 0, 16};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[0],
                                  .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                  .pBufferInfo = &buffer};
    vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
}

static void image_barrier(VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .oldLayout = from,
        .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = train.texture,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
}

// Units: one dispatch with its bindings and barrier; some buffer fills and copies.
static uint32_t run_compute(void) {
    enum { N = 400 };
    begin();
    image_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    for (uint32_t i = 0; i < N; i++) {
        uint32_t push[2] = {i, i * 7};
        if (i % 4 == 0) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, train.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, train.layout, 0, 1,
                                &train.sets[i % 8], 0, NULL);
        vkCmdPushConstants(cmd, train.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
        vkCmdDispatch(cmd, 1, 1, 1);
        VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             1, &barrier, 0, NULL, 0, NULL);
        if (i % 10 == 0) {
            VkBufferCopy region = {0, 4096, 1024};
            vkCmdFillBuffer(cmd, train.storage[0], 0, 4096, i);
            vkCmdCopyBuffer(cmd, train.storage[0], train.storage[1], 1, &region);
        }
    }
    submit_and_wait();
    return N;
}

// Units: one texture cleared, filled from a buffer and put in a descriptor set.
static uint32_t run_texture(void) {
    enum { N = 100 };
    begin();
    for (uint32_t i = 0; i < N; i++) {
        VkClearColorValue clear = {.uint32 = {i, i, i, i}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageExtent = {64, 64, 1}};
        image_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cmd, train.texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
        vkCmdCopyBufferToImage(cmd, train.storage[i % 2], train.texture,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        image_barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_training_set(train.sets[i % 8], i);
    }
    submit_and_wait();
    return N;
}

// Units: one indexed draw; the state around it changes rarely, unlike in run_draw.
static uint32_t run_indexed(void) {
    enum { N = 800 };
    begin();
    begin_pass();
    VkRect2D scissor = {{0, 0}, {WIDTH, HEIGHT}};
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    for (uint32_t i = 0; i < N; i++) {
        float push[8] = {(float)(i % 50) / 25 - 1, (float)(i % 40) / 20 - 1, 0.02f, 0.02f, 1, 1, 0, 1};
        uint32_t offset = i % SETS * UBO_STRIDE;
        if (i % 32 == 0) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[i / 32 % 2]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &sets[0], 1,
                                    &offset);
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof push, push);
        }
        vkCmdBindIndexBuffer(cmd, train.indices, 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, 6, 1, 0, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
    submit_and_wait();
    return N;
}

// Units: one of each small object made and destroyed.
static uint32_t run_sync(void) {
    enum { N = 20 };
    for (uint32_t i = 0; i < N; i++) {
        VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkEventCreateInfo event_info = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
        VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                            .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 8};
        VkSemaphore semaphore;
        VkEvent event;
        VkFence other;
        VkQueryPool queries;
        VkDescriptorSet some[4];
        VkSampler sampler = make_sampler(i);
        CHECK(vkCreateSemaphore(dev, &semaphore_info, NULL, &semaphore));
        CHECK(vkCreateEvent(dev, &event_info, NULL, &event));
        CHECK(vkCreateFence(dev, &fence_info, NULL, &other));
        CHECK(vkCreateQueryPool(dev, &query_info, NULL, &queries));
        VkDescriptorPool pool = make_training_pool(4, some);
        vkGetFenceStatus(dev, other);
        CHECK(vkResetDescriptorPool(dev, pool, 0));
        vkDestroyDescriptorPool(dev, pool, NULL);
        vkDestroyQueryPool(dev, queries, NULL);
        vkDestroyFence(dev, other, NULL);
        vkDestroyEvent(dev, event, NULL);
        vkDestroySemaphore(dev, semaphore, NULL);
        vkDestroySampler(dev, sampler, NULL);
    }
    return N;
}

static const struct {
    const char* name;
    uint32_t (*run)(void);
    int training;
} workloads[] = {{"draw", run_draw, 0},       {"descriptor", run_descriptor, 0},
                 {"object", run_object, 0},   {"pipeline", run_pipeline, 0},
                 {"upload", run_upload, 0},   {"compute", run_compute, 1},
                 {"texture", run_texture, 1}, {"indexed", run_indexed, 1},
                 {"sync", run_sync, 1}};
enum { WORKLOADS = sizeof workloads / sizeof *workloads };

static int control_fd = -1, ack_fd = -1;

static void open_control(void) {
    const char* dir = getenv("VKBENCH_CONTROL");
    if (!dir) return;
    char path[4096];
    snprintf(path, sizeof path, "%s/ctl", dir);
    control_fd = open(path, O_WRONLY);
    snprintf(path, sizeof path, "%s/ack", dir);
    ack_fd = open(path, O_RDONLY);
    if (control_fd < 0 || ack_fd < 0) {
        perror("vkbench: the control pipes");
        exit(1);
    }
}

static void control(const char* command) {
    if (control_fd < 0) return;
    char ack[16];
    ssize_t size = (ssize_t)strlen(command);
    if (write(control_fd, command, (size_t)size) != size || read(ack_fd, ack, sizeof ack) <= 0) {
        perror("vkbench: control");
        exit(1);
    }
}

static void measure(const char* name, uint32_t (*run)(void), double seconds, clockid_t server) {
    for (int i = 0; i < 3; i++) run();  // first touches, shader compiles, buffer growth
    control("enable\n");
    uint64_t units = 0, limit = (uint64_t)(seconds * 1e9);
    uint64_t server0 = server ? clock_ns(server) : 0, client0 = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t wall0 = clock_ns(CLOCK_MONOTONIC), wall;
    do {
        units += run();
        wall = clock_ns(CLOCK_MONOTONIC) - wall0;
    } while (wall < limit);
    uint64_t client_cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID) - client0;
    uint64_t server_cpu = server ? clock_ns(server) - server0 : 0;
    control("disable\n");
    printf("%s %.1f %.1f %.1f %llu\n", name, (double)wall / (double)units,
           (double)server_cpu / (double)units, (double)client_cpu / (double)units,
           (unsigned long long)units);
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
    if (argc < 5) {
        fprintf(stderr, "usage: vkbench DRIVER.so SERVER_PID SECONDS WORKLOAD...\n");
        return 2;
    }
    int wanted[WORKLOADS] = {0}, measuring = 0, training = 0;
    for (int a = 4; a < argc; a++) {
        int i = 0;
        while (i < WORKLOADS && strcmp(argv[a], workloads[i].name)) i++;
        if (i == WORKLOADS) {
            fprintf(stderr, "vkbench: no workload %s\n", argv[a]);
            return 2;
        }
        wanted[i] = 1;
        *(workloads[i].training ? &training : &measuring) = 1;
    }
    clockid_t server = 0;
#ifdef __linux__
    pid_t pid = atoi(argv[2]);
    if (pid && clock_getcpuclockid(pid, &server)) {
        fprintf(stderr, "vkbench: no CPU clock for process %d\n", pid);
        return 1;
    }
#endif
    setup(argv[1]);
    const uint8_t* pixels = make_objects();
    if (training) make_training_objects();
    if (measuring) run_descriptor();  // writes every set before anything draws with one
    open_control();
    for (int i = 0; i < WORKLOADS; i++) {
        if (wanted[i]) measure(workloads[i].name, workloads[i].run, atof(argv[3]), server);
    }
    if (measuring) print_frame_hash(pixels);
    CHECK(vkDeviceWaitIdle(dev));
    fflush(stdout);
    _exit(0);  // the kernel takes the rest back; driver teardown is not what is measured
}
