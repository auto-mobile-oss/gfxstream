// Composition-quad microbenchmark for a Vulkan driver: what gfxstream's CompositorVk does per frame,
// on its own. Each frame clears a WxH RGBA8 or BGRA8 target in a render pass and draws LAYERS
// full-screen textured quads of an opaque gradient into it, then one of a translucent color, with
// premultiplied-alpha blending, the vertex shader and pipeline state of host/vulkan/compositor_vk.cpp,
// and the fragment shader given. It prints one JSON line: the median, p10 and p90 milliseconds per
// frame (submit to fence) over FRAMES frames after a warm-up, and how far the composed frame is from
// what it must be: layers drawn 1:1 at texel centers, so each pixel is overlay + gradient * (1 -
// overlay alpha) (max_diff is the largest channel error, off_pixels the pixels more than 1 away).
// Exit 3 when off_pixels is not 0.
//
//   quadbench VERT.spv FRAG.spv [--width W] [--height H] [--layers N] [--frames N] [--warmup N]
//             [--dump OUT.rgba] [--bgra] [--fade] [--push] [--query] [--no-check] [--scaled]
//
// --dump writes the last frame, width * height * 4 bytes in the target's channel order, to OUT.rgba,
// to compare between drivers. --bgra makes the target B8G8R8A8_UNORM; the textures stay RGBA8.
// --fade blends every layer by a constant alpha instead (use it with --no-check).
// --push gives the fragment shader 8 floats of push constants, each a different k / 255 (PUSH below);
// alpha is the last (use it with --no-check, for a fragment shader that ignores the textures).
// --query draws the render pass QUERY_PASSES times in a frame, inside one occlusion query, with a
// barrier between them so that a driver that batches draws cannot join the passes. The JSON gains
// samples and samples_want, every pixel of every quad. Vulkan allows a query that is not precise to
// return any non-zero count; llvmpipe always counts. Exit 3 when they differ.
// --no-check leaves out max_diff and off_pixels, for a fragment shader that changes the colors.
//
// --scaled times and draws bilinear filtering: the layer is a texture of hash noise SCALE (0.73)
// times the target's size, magnified onto the target with LINEAR filtering and CLAMP_TO_EDGE, so
// every pixel is a non-trivial bilinear blend. A frame is that layer once, without the overlay
// (LAYERS is ignored). There is no expected image, so no max_diff or off_pixels: use --dump.
//
// The driver is whatever the Vulkan loader picks (VK_DRIVER_FILES). Build: cc -O2 quadbench.c
// -lvulkan -lm. Exit 1 on any Vulkan error, 2 on bad arguments.

#define _POSIX_C_SOURCE 200112L  // clock_gettime, CLOCK_MONOTONIC; snprintf

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

#define CHECK(x)                                                                    \
    do {                                                                            \
        VkResult r_ = (x);                                                          \
        if (r_ != VK_SUCCESS) {                                                     \
            fprintf(stderr, "quadbench: %s failed: %d (line %d)\n", #x, r_, __LINE__); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

static VkDevice dev;
static VkPhysicalDevice phys;

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(phys, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (p.memoryTypes[i].propertyFlags & want) == want) return i;
    fprintf(stderr, "quadbench: no memory type\n");
    exit(1);
}

static VkDeviceMemory bind_memory(VkMemoryRequirements req, VkMemoryPropertyFlags want) {
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .allocationSize = req.size,
                               .memoryTypeIndex = memory_type(req.memoryTypeBits, want)};
    VkDeviceMemory m;
    CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
    return m;
}

static VkBuffer host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* data, VkDeviceMemory* mem) {
    VkBufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
    VkBuffer b;
    CHECK(vkCreateBuffer(dev, &ci, NULL, &b));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, b, &req);
    *mem = bind_memory(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkBindBufferMemory(dev, b, *mem, 0));
    void* p;
    CHECK(vkMapMemory(dev, *mem, 0, size, 0, &p));
    memcpy(p, data, size);
    vkUnmapMemory(dev, *mem);
    return b;
}

static VkShaderModule shader(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "quadbench: cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t* code = malloc(n);
    if (fread(code, 1, n, f) != (size_t)n) exit(2);
    fclose(f);
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = code};
    VkShaderModule m;
    CHECK(vkCreateShaderModule(dev, &ci, NULL, &m));
    free(code);
    return m;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int cmp_double(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}

// The first and last render passes hold the query's begin and end, so 3 leaves one with neither.
#define QUERY_PASSES 3

// The uniform block of compositor.vert and compositor.frag.
struct ubo {
    float pos[16], tex[16], color[16];
    uint32_t mode[4];
    float alpha[4], rgba[4];
};

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: quadbench VERT.spv FRAG.spv [--width W] [--height H] [--layers N] [--frames N] [--warmup N] "
                        "[--dump OUT.rgba] [--bgra] [--fade] [--push] [--query] [--no-check] [--scaled]\n");
        return 2;
    }
    uint32_t width = 1080, height = 2400, layers = 3, frames = 200, warmup = 20;
    const char* dump = NULL;
    int scaled = 0, bgra = 0, fade = 0, push = 0, query = 0, check = 1;
    for (int i = 3; i < argc; i += 2) {
        int flag = 1;
        if (!strcmp(argv[i], "--scaled")) scaled = 1;
        else if (!strcmp(argv[i], "--bgra")) bgra = 1;
        else if (!strcmp(argv[i], "--fade")) fade = 1;
        else if (!strcmp(argv[i], "--push")) push = 1;
        else if (!strcmp(argv[i], "--query")) query = 1;
        else if (!strcmp(argv[i], "--no-check")) check = 0;
        else flag = 0;
        if (flag) {
            i--;  // no value
            continue;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "quadbench: %s needs a value\n", argv[i]);
            return 2;
        }
        uint32_t v = (uint32_t)strtoul(argv[i + 1], NULL, 10);
        if (!strcmp(argv[i], "--dump")) dump = argv[i + 1];
        else if (!strcmp(argv[i], "--width")) width = v;
        else if (!strcmp(argv[i], "--height")) height = v;
        else if (!strcmp(argv[i], "--layers")) layers = v;
        else if (!strcmp(argv[i], "--frames")) frames = v;
        else if (!strcmp(argv[i], "--warmup")) warmup = v;
        else {
            fprintf(stderr, "quadbench: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (scaled) {
        layers = 1;
        check = 0;
    }
    if (!width || !height || !layers || !frames) return 2;
    // The layer's size: the target's, or SCALE times it for --scaled.
    const double SCALE = 0.73;
    const uint32_t src_width = scaled ? (uint32_t)(width * SCALE) : width;
    const uint32_t src_height = scaled ? (uint32_t)(height * SCALE) : height;
    if (!src_width || !src_height) return 2;

    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    VkResult er = vkEnumeratePhysicalDevices(inst, &n, &phys);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || n == 0) {
        fprintf(stderr, "quadbench: no Vulkan device\n");
        return 1;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0,
                                   .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci};
    CHECK(vkCreateDevice(phys, &dci, NULL, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    const VkFormat target_format = bgra ? VK_FORMAT_B8G8R8A8_UNORM : format;
    const VkExtent3D extent = {width, height, 1};
    const VkExtent3D src_extent = {src_width, src_height, 1};

    // The opaque layer (sampled), the target (color attachment) and the translucent overlay (sampled).
    VkImage images[3];
    VkDeviceMemory image_mem[3];
    VkImageView views[3];
    for (int i = 0; i < 3; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = i == 1 ? target_format : format,
                                .extent = i == 0 ? src_extent : extent, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = i != 1 ? VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                                : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        CHECK(vkCreateImage(dev, &ci, NULL, &images[i]));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev, images[i], &req);
        image_mem[i] = bind_memory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK(vkBindImageMemory(dev, images[i], image_mem[i], 0));
        VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i],
                                     .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = i == 1 ? target_format : format,
                                     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(dev, &vci, NULL, &views[i]));
    }

    // The layer's contents, with opaque alpha: a gradient, or hash noise for --scaled. The staging
    // buffer also takes the target back, so it is the target's size (the layer is never larger).
    size_t texels = (size_t)width * height;
    uint32_t* pixels = calloc(texels, 4);
    for (uint32_t y = 0; y < src_height; y++)
        for (uint32_t x = 0; x < src_width; x++) {
            uint32_t h = x * 0x9e3779b1u ^ y * 0x85ebca77u;
            h = (h ^ (h >> 15)) * 0x2c1b3c6du;
            h ^= h >> 13;
            pixels[(size_t)y * src_width + x] =
                scaled ? 0xff000000u | (h & 0xffffffu)
                       : 0xff000000u | ((y * 255 / height) << 16) | ((x * 255 / width) << 8) | ((x ^ y) & 0xff);
        }
    VkDeviceMemory staging_mem;
    VkBuffer staging = host_buffer(texels * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   pixels, &staging_mem);
    // The overlay: one premultiplied color at alpha 128/255 (no channel above its alpha).
    const uint8_t overlay[4] = {64, 96, 32, 128};
    uint32_t* opix = malloc(texels * 4);
    for (size_t i = 0; i < texels; i++) memcpy(&opix[i], overlay, 4);
    VkDeviceMemory ostaging_mem;
    VkBuffer ostaging = host_buffer(texels * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, opix, &ostaging_mem);
    free(opix);

    struct { float pos[2], tex[2]; } verts[4] = {{{-1, -1}, {0, 0}}, {{1, -1}, {1, 0}}, {{1, 1}, {1, 1}}, {{-1, 1}, {0, 1}}};
    uint16_t idx[6] = {0, 1, 2, 2, 3, 0};
    struct ubo u = {.mode = {2, 0, 0, 0}, .alpha = {1, 1, 1, 1}};  // HWC2_COMPOSITION_DEVICE, opaque
    for (int i = 0; i < 4; i++) u.pos[i * 5] = u.tex[i * 5] = u.color[i * 5] = 1.0f;
    VkDeviceMemory vmem, imem, umem;
    VkBuffer vbuf = host_buffer(sizeof verts, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, verts, &vmem);
    VkBuffer ibuf = host_buffer(sizeof idx, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, idx, &imem);
    VkBuffer ubuf = host_buffer(sizeof u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &u, &umem);

    VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                               .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                               .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxAnisotropy = 1.0f,
                               .compareOp = VK_COMPARE_OP_ALWAYS,
                               .borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK};
    VkSampler sampler;
    CHECK(vkCreateSampler(dev, &sci, NULL, &sampler));

    VkDescriptorSetLayoutBinding binds[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dslci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                             .bindingCount = 2, .pBindings = binds};
    VkDescriptorSetLayout dsl;
    CHECK(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl));
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}};
    VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2,
                                       .poolSizeCount = 2, .pPoolSizes = sizes};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dpci, NULL, &pool));
    VkDescriptorSetLayout dsls[2] = {dsl, dsl};
    VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                        .descriptorSetCount = 2, .pSetLayouts = dsls};
    VkDescriptorSet sets[2];  // the opaque layer, the overlay
    CHECK(vkAllocateDescriptorSets(dev, &dsai, sets));
    for (int i = 0; i < 2; i++) {
        VkDescriptorImageInfo dii = {sampler, views[i == 0 ? 0 : 2], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo dbi = {ubuf, 0, sizeof u};
        VkWriteDescriptorSet writes[2] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[i], .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[i], .dstBinding = 1, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &dbi}};
        vkUpdateDescriptorSets(dev, 2, writes, 0, NULL);
    }

    VkAttachmentDescription att = {.format = target_format, .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                   .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                   .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                   .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                .pColorAttachments = &ref};
    VkRenderPassCreateInfo rpci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                   .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub};
    VkRenderPass rp;
    CHECK(vkCreateRenderPass(dev, &rpci, NULL, &rp));
    VkFramebufferCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
                                   .attachmentCount = 1, .pAttachments = &views[1], .width = width,
                                   .height = height, .layers = 1};
    VkFramebuffer fb;
    CHECK(vkCreateFramebuffer(dev, &fci, NULL, &fb));

    const float PUSH[8] = {230 / 255.f, 26 / 255.f, 128 / 255.f, 77 / 255.f, 51 / 255.f, 102 / 255.f, 153 / 255.f, 1};
    const VkPushConstantRange push_range = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof PUSH};
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                       .pSetLayouts = &dsl, .pushConstantRangeCount = push ? 1 : 0,
                                       .pPushConstantRanges = &push_range};
    VkPipelineLayout layout;
    CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &layout));
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = shader(argv[1]), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = shader(argv[2]), .pName = "main"}};
    VkVertexInputBindingDescription vb = {0, sizeof verts[0], VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[2] = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0},
                                               {1, 0, VK_FORMAT_R32G32_SFLOAT, 2 * sizeof(float)}};
    VkPipelineVertexInputStateCreateInfo vis = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
                                                .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ias = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                  .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, (float)width, (float)height, 0, 1};
    VkRect2D sc = {{0, 0}, {width, height}};
    VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                 .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT, .minSampleShading = 1.0f};
    // compositor_vk.cpp's alphaBlendAttachment: premultiplied alpha.
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf};
    if (fade) {
        blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
        blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = 1, .pAttachments = &blend,
                                               .blendConstants = {0.2f, 0.4f, 0.6f, 0.8f}};
    VkGraphicsPipelineCreateInfo gpci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
                                         .pStages = stages, .pVertexInputState = &vis, .pInputAssemblyState = &ias,
                                         .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                         .pColorBlendState = &cbs, .layout = layout, .renderPass = rp};
    VkPipeline pipe;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
    VkCommandPool cpool;
    CHECK(vkCreateCommandPool(dev, &cpci, NULL, &cpool));
    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
    VkCommandBuffer cbs_[2];
    CHECK(vkAllocateCommandBuffers(dev, &cbai, cbs_));
    VkFenceCreateInfo fnci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(dev, &fnci, NULL, &fence));
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

    // Upload the layer and the overlay once.
    VkCommandBuffer up = cbs_[0];
    CHECK(vkBeginCommandBuffer(up, &bi));
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = extent};
    VkBufferImageCopy src_copy = copy;
    src_copy.imageExtent = src_extent;
    for (int i = 0; i < 2; i++) {
        VkImage img = images[i == 0 ? 0 : 2];
        VkImageMemoryBarrier b0 = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(up, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
        vkCmdCopyBufferToImage(up, i == 0 ? staging : ostaging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               i == 0 ? &src_copy : &copy);
        VkImageMemoryBarrier b1 = b0;
        b1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
    }
    CHECK(vkEndCommandBuffer(up));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &up};
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    CHECK(vkResetFences(dev, 1, &fence));

    VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                  .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
    VkQueryPool qpool;
    CHECK(vkCreateQueryPool(dev, &qpci, NULL, &qpool));

    // One composition, recorded once and submitted per frame.
    VkCommandBuffer cb = cbs_[1];
    CHECK(vkBeginCommandBuffer(cb, &bi));
    if (query) {
        vkCmdResetQueryPool(cb, qpool, 0, 1);
        vkCmdBeginQuery(cb, qpool, 0, 0);
    }
    VkClearValue clear = {.color = {.float32 = {0, 0, 0, 1}}};
    VkRenderPassBeginInfo rpbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb,
                                  .renderArea = sc, .clearValueCount = 1, .pClearValues = &clear};
    VkDeviceSize zero = 0;
    for (int pass = 0; pass < (query ? QUERY_PASSES : 1); pass++) {
        if (pass) {
            VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                  .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        }
        vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &zero);
        vkCmdBindIndexBuffer(cb, ibuf, 0, VK_INDEX_TYPE_UINT16);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &sets[0], 0, NULL);
        if (push) vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof PUSH, PUSH);
        for (uint32_t l = 0; l < layers; l++) vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
        if (!scaled) {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &sets[1], 0, NULL);
            vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
        }
        vkCmdEndRenderPass(cb);
    }
    if (query) vkCmdEndQuery(cb, qpool, 0);
    CHECK(vkEndCommandBuffer(cb));
    si.pCommandBuffers = &cb;

    double* t = malloc(sizeof(double) * frames);
    for (uint32_t f = 0; f < warmup + frames; f++) {
        double t0 = now_ms();
        CHECK(vkQueueSubmit(queue, 1, &si, fence));
        CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
        CHECK(vkResetFences(dev, 1, &fence));
        if (f >= warmup) t[f - warmup] = now_ms() - t0;
    }
    qsort(t, frames, sizeof t[0], cmp_double);

    char counts[96] = "";
    int wrong_count = 0;
    if (query) {
        uint64_t samples = 0, want = (uint64_t)width * height * (layers + !scaled) * QUERY_PASSES;
        CHECK(vkGetQueryPoolResults(dev, qpool, 0, 1, sizeof samples, &samples, sizeof samples,
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        wrong_count = samples != want;
        snprintf(counts, sizeof counts, ", \"samples\": %llu, \"samples_want\": %llu", (unsigned long long)samples,
                 (unsigned long long)want);
    }

    // The last frame back, into the staging buffer (the render pass left it in TRANSFER_SRC_OPTIMAL).
    CHECK(vkResetCommandBuffer(up, 0));
    CHECK(vkBeginCommandBuffer(up, &bi));
    VkImageMemoryBarrier rb = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = images[1], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(up, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL,
                         0, NULL, 1, &rb);
    vkCmdCopyImageToBuffer(up, images[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &copy);
    VkBufferMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = staging, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0, NULL);
    CHECK(vkEndCommandBuffer(up));
    si.pCommandBuffers = &up;
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    const uint8_t* got;
    CHECK(vkMapMemory(dev, staging_mem, 0, texels * 4, 0, (void**)&got));
    if (dump) {
        FILE* f = fopen(dump, "wb");
        if (!f || fwrite(got, 4, texels, f) != texels || fclose(f) != 0) {
            fprintf(stderr, "quadbench: cannot write %s\n", dump);
            return 1;
        }
    }
    if (!check) {
        printf("{\"device\": \"%s\", \"frag\": \"%s\", \"width\": %u, \"height\": %u, \"src_width\": %u, "
               "\"src_height\": %u, \"layers\": %u, \"frames\": %u, \"ms_p10\": %.3f, \"ms_p50\": %.3f, \"ms_p90\": %.3f%s}\n",
               props.deviceName, argv[2], width, height, src_width, src_height, layers, frames, t[frames / 10],
               t[frames / 2], t[frames * 9 / 10], counts);
        vkUnmapMemory(dev, staging_mem);
        vkDeviceWaitIdle(dev);
        free(pixels);
        return wrong_count ? 3 : 0;
    }
    const uint8_t* base = (const uint8_t*)pixels;
    double max_diff = 0;
    size_t off = 0;
    for (size_t i = 0; i < texels; i++) {
        double px = 0;
        for (int c = 0; c < 4; c++) {
            // ONE, ONE_MINUS_SRC_ALPHA over the opaque layer.
            double want = overlay[c] + base[i * 4 + c] * (255.0 - overlay[3]) / 255.0;
            double d = fabs(got[i * 4 + (bgra && c != 3 ? 2 - c : c)] - want);
            if (d > px) px = d;
        }
        if (px > max_diff) max_diff = px;
        if (px > 1.0) off++;
    }
    vkUnmapMemory(dev, staging_mem);
    printf("{\"device\": \"%s\", \"frag\": \"%s\", \"width\": %u, \"height\": %u, \"layers\": %u, \"frames\": %u, "
           "\"ms_p10\": %.3f, \"ms_p50\": %.3f, \"ms_p90\": %.3f, \"max_diff\": %.2f, \"off_pixels\": %zu%s}\n",
           props.deviceName, argv[2], width, height, layers, frames, t[frames / 10], t[frames / 2], t[frames * 9 / 10],
           max_diff, off, counts);
    vkDeviceWaitIdle(dev);
    free(pixels);
    return off || wrong_count ? 3 : 0;
}
