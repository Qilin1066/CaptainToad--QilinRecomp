// NVN's alpha test as the translator's fragment programs carry it (tools/gpu/shader_xlate/AlphaTest.cs): a fragment
// shader with the pass, drawn on a Vulkan device of the test's own (no window), once per alpha test word
// (nx::gpu::alpha_test_word) into one row of an 8-pixel-wide target; pixel x has alpha x/8, and the row read back
// shows which fragments were discarded. Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include <volk.h>

#include "nx/gpu/shader.hpp"

#ifdef VOLK_NAMESPACE
using namespace volk;
#endif

namespace {

#include "alpha_test_spv.inc"

constexpr uint32_t kWidth = 8;
constexpr uint32_t kNever = 1, kLess = 2, kEqual = 3, kLessOrEqual = 4, kGreater = 5, kNotEqual = 6,
                   kGreaterOrEqual = 7, kAlways = 8;  // NVNalphaFunc

struct Case {
    const char* what;
    uint32_t word;
    uint8_t drawn;  // bit x: pixel x (alpha x/8) passes
};

const float kNaN = std::numeric_limits<float>::quiet_NaN();
const Case kCases[] = {
    {"no alpha test (a zero word)", 0, 0xff},
    {"NEVER 0.5", nx::gpu::alpha_test_word(kNever, 0.5f), 0x00},
    {"LESS 0.5", nx::gpu::alpha_test_word(kLess, 0.5f), 0x0f},
    {"EQUAL 0.5", nx::gpu::alpha_test_word(kEqual, 0.5f), 0x10},
    {"LEQUAL 0.5", nx::gpu::alpha_test_word(kLessOrEqual, 0.5f), 0x1f},
    {"GREATER 0.5 (a cut-out)", nx::gpu::alpha_test_word(kGreater, 0.5f), 0xe0},
    {"NOTEQUAL 0.5", nx::gpu::alpha_test_word(kNotEqual, 0.5f), 0xef},
    {"GEQUAL 0.5", nx::gpu::alpha_test_word(kGreaterOrEqual, 0.5f), 0xf0},
    {"ALWAYS 0.5", nx::gpu::alpha_test_word(kAlways, 0.5f), 0xff},
    {"GEQUAL 0.3", nx::gpu::alpha_test_word(kGreaterOrEqual, 0.3f), 0xf8},
    {"GEQUAL 0.875", nx::gpu::alpha_test_word(kGreaterOrEqual, 0.875f), 0x80},
    {"GREATER 0.875", nx::gpu::alpha_test_word(kGreater, 0.875f), 0x00},
    {"LESS 1.0", nx::gpu::alpha_test_word(kLess, 1.0f), 0xff},
    {"GREATER NaN", nx::gpu::alpha_test_word(kGreater, kNaN), 0x00},
    {"NOTEQUAL NaN", nx::gpu::alpha_test_word(kNotEqual, kNaN), 0xff},
    {"ALWAYS NaN", nx::gpu::alpha_test_word(kAlways, kNaN), 0xff},
    {"not a function (0: ALWAYS)", nx::gpu::alpha_test_word(0, 0.5f), 0xff},
};
constexpr uint32_t kRows = uint32_t(std::size(kCases));

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("alpha_test: FAILED %s\n", what);
        ++failures;
    }
}

template <class T>
T make(VkStructureType type, void* next = nullptr) {
    T v{};
    v.sType = type;
    v.pNext = next;
    return v;
}

struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;

    bool create() {
        if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
        auto app = make<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_3;
        auto ici = make<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
        volkLoadInstance(instance);
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> devices(n);
        vkEnumeratePhysicalDevices(instance, &n, devices.data());
        for (VkPhysicalDevice d : devices) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(d, &p);
            if (p.apiVersion < VK_API_VERSION_1_3) continue;
            if (!physical || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) physical = d, properties = p;
        }
        if (!physical) return false;
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> families(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &qn, families.data());
        family = qn;
        for (uint32_t k = 0; k < qn && family == qn; ++k)
            if (families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = k;
        if (family == qn) return false;
        const float priority = 1;
        auto qci = make<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        auto f13 = make<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        f13.dynamicRendering = VK_TRUE;
        auto dci = make<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13);
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (vkCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) return false;
        volkLoadDevice(device);
        vkGetDeviceQueue(device, family, 0, &queue);
        return true;
    }

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t k = 0; k < memory.memoryTypeCount; ++k)
            if ((bits >> k & 1) && (memory.memoryTypes[k].propertyFlags & want) == want) return k;
        return UINT32_MAX;
    }

    ~Device() {
        if (device) vkDestroyDevice(device, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
    }
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* data = nullptr;
};

bool make_buffer(const Device& d, VkDeviceSize size, VkBufferUsageFlags usage, Buffer& b) {
    auto bci = make<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bci.size = size;
    bci.usage = usage;
    if (vkCreateBuffer(d.device, &bci, nullptr, &b.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(d.device, b.buffer, &req);
    auto mai = make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = d.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(d.device, &mai, nullptr, &b.memory) != VK_SUCCESS)
        return false;
    vkBindBufferMemory(d.device, b.buffer, b.memory, 0);
    return vkMapMemory(d.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.data) == VK_SUCCESS;
}

VkShaderModule make_module(const Device& d, const uint32_t* words, size_t count) {
    auto smci = make<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    smci.codeSize = count * 4;
    smci.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(d.device, &smci, nullptr, &m);
    return m;
}

// Draws every case; the target's rows read back (RGBA8, kWidth x kRows), or empty on a Vulkan failure.
std::vector<uint32_t> draw(const Device& d) {
    constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;
    const VkDeviceSize stride = std::max<VkDeviceSize>(256, d.properties.limits.minUniformBufferOffsetAlignment);

    // The target.
    auto ici = make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = kFormat;
    ici.extent = {kWidth, kRows, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(d.device, &ici, nullptr, &image) != VK_SUCCESS) return {};
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(d.device, image, &req);
    auto mai = make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = d.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX) mai.memoryTypeIndex = d.memory_type(req.memoryTypeBits, 0);
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(d.device, &mai, nullptr, &image_memory) != VK_SUCCESS) return {};
    vkBindImageMemory(d.device, image, image_memory, 0);
    auto ivci = make<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    ivci.image = image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = kFormat;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    vkCreateImageView(d.device, &ivci, nullptr, &view);

    // The support buffers (one word each, at the uniform offset alignment) and the read-back buffer.
    Buffer support, readback;
    if (!make_buffer(d, stride * kRows, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, support) ||
        !make_buffer(d, kWidth * kRows * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readback))
        return {};
    std::memset(support.data, 0, size_t(stride * kRows));
    for (uint32_t k = 0; k < kRows; ++k)
        std::memcpy(static_cast<uint8_t*>(support.data) + k * stride + nx::gpu::kSupportAlphaTest, &kCases[k].word, 4);

    // The pipeline: set 0 binding 0 the support buffer (dynamic offset per row).
    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                         nullptr};
    auto dslci = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    dslci.bindingCount = 1;
    dslci.pBindings = &binding;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(d.device, &dslci, nullptr, &set_layout);
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1};
    auto dpci = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &pool_size;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    vkCreateDescriptorPool(d.device, &dpci, nullptr, &pool);
    auto dsai = make<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    dsai.descriptorPool = pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &set_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(d.device, &dsai, &set) != VK_SUCCESS) return {};
    const VkDescriptorBufferInfo dbi{support.buffer, 0, 16};  // the alpha test word, all the shader declares
    auto write = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    write.pBufferInfo = &dbi;
    vkUpdateDescriptorSets(d.device, 1, &write, 0, nullptr);
    auto plci = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &set_layout;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    vkCreatePipelineLayout(d.device, &plci, nullptr, &layout);

    VkShaderModule vert = make_module(d, kAlphaTestVert, std::size(kAlphaTestVert));
    VkShaderModule frag = make_module(d, kAlphaTestFrag, std::size(kAlphaTestFrag));
    if (!vert || !frag) return {};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (auto& s : stages) s = make<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT, stages[0].module = vert, stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, stages[1].module = frag, stages[1].pName = "main";
    auto vertex_input = make<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    auto assembly = make<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto viewport = make<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport.viewportCount = viewport.scissorCount = 1;
    auto raster = make<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1;
    auto multisample = make<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = 0xf;
    auto blend = make<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto dynamic = make<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    auto rendering = make<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &kFormat;
    auto gpci = make<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering);
    gpci.stageCount = uint32_t(stages.size());
    gpci.pStages = stages.data();
    gpci.pVertexInputState = &vertex_input;
    gpci.pInputAssemblyState = &assembly;
    gpci.pViewportState = &viewport;
    gpci.pRasterizationState = &raster;
    gpci.pMultisampleState = &multisample;
    gpci.pColorBlendState = &blend;
    gpci.pDynamicState = &dynamic;
    gpci.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(d.device, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipeline) != VK_SUCCESS) return {};

    // One draw per row, its support buffer at the row's offset.
    auto cpci = make<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    cpci.queueFamilyIndex = d.family;
    VkCommandPool command_pool = VK_NULL_HANDLE;
    vkCreateCommandPool(d.device, &cpci, nullptr, &command_pool);
    auto cbai = make<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    cbai.commandPool = command_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(d.device, &cbai, &cb);
    auto begin = make<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &begin);
    auto barrier = make<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = ivci.subresourceRange;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &barrier);
    auto color = make<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    color.imageView = view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto ri = make<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = {{0, 0}, {kWidth, kRows}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &color;
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    for (uint32_t k = 0; k < kRows; ++k) {
        const VkViewport vp{0, float(k), float(kWidth), 1, 0, 1};
        const VkRect2D scissor{{0, int32_t(k)}, {kWidth, 1}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &scissor);
        const uint32_t offset = uint32_t(k * stride);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
        vkCmdDraw(cb, 3, 1, 0, 0);
    }
    vkCmdEndRendering(cb);
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &barrier);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {kWidth, kRows, 1};
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
    auto host = make<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = readback.buffer;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0,
                         nullptr);
    vkEndCommandBuffer(cb);
    auto fci = make<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(d.device, &fci, nullptr, &fence);
    auto si = make<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    std::vector<uint32_t> pixels;
    if (vkQueueSubmit(d.queue, 1, &si, fence) == VK_SUCCESS &&
        vkWaitForFences(d.device, 1, &fence, VK_TRUE, 10'000'000'000ull) == VK_SUCCESS) {
        pixels.resize(kWidth * kRows);
        std::memcpy(pixels.data(), readback.data, pixels.size() * 4);
    }

    vkDestroyFence(d.device, fence, nullptr);
    vkDestroyCommandPool(d.device, command_pool, nullptr);
    vkDestroyPipeline(d.device, pipeline, nullptr);
    vkDestroyShaderModule(d.device, vert, nullptr);
    vkDestroyShaderModule(d.device, frag, nullptr);
    vkDestroyPipelineLayout(d.device, layout, nullptr);
    vkDestroyDescriptorPool(d.device, pool, nullptr);
    vkDestroyDescriptorSetLayout(d.device, set_layout, nullptr);
    for (Buffer* b : {&support, &readback}) {
        vkDestroyBuffer(d.device, b->buffer, nullptr);
        vkFreeMemory(d.device, b->memory, nullptr);
    }
    vkDestroyImageView(d.device, view, nullptr);
    vkDestroyImage(d.device, image, nullptr);
    vkFreeMemory(d.device, image_memory, nullptr);
    return pixels;
}

}  // namespace

int main() {
    // The word itself: zero is no test, and the reference keeps all but its low 3 mantissa bits.
    expect(nx::gpu::alpha_test_word(kAlways, 0.875f) == 0 && nx::gpu::alpha_test_word(0, kNaN) == 0,
           "always-pass functions produce the same support word regardless of reference");
    expect((nx::gpu::alpha_test_word(kGreater, 0.5f) & 7) == ((kGreater - 1) ^ 7), "the function bits");
    expect((nx::gpu::alpha_test_word(kGreater, 0.5f) & ~7u) == std::bit_cast<uint32_t>(0.5f), "the reference bits");

    Device d;
    if (!d.create()) {
        std::printf("alpha_test: no Vulkan 1.3 device, skipped\n");
        return 77;
    }
    std::printf("alpha_test: %s\n", d.properties.deviceName);
    const std::vector<uint32_t> pixels = draw(d);
    expect(!pixels.empty(), "the draws");
    for (uint32_t k = 0; k < kRows && !pixels.empty(); ++k) {
        uint8_t drawn = 0;
        for (uint32_t x = 0; x < kWidth; ++x)
            if ((pixels[k * kWidth + x] & 0xff) == 0xff) drawn |= uint8_t(1u << x);  // red: drawn (cleared to 0)
        char what[96];
        std::snprintf(what, sizeof what, "%s: drawn 0x%02x, want 0x%02x", kCases[k].what, drawn, kCases[k].drawn);
        expect(drawn == kCases[k].drawn, what);
    }
    if (failures) return 1;
    std::printf("alpha_test: %u alpha test words, every discard as NVN's alpha test\n", kRows);
    return 0;
}
