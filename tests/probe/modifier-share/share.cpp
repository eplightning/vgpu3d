// SPDX-License-Identifier: MIT
#include "../venus-share-context.h"
#include <array>
#include <cmath>
#include <functional>
#ifndef _WIN32
#include <dlfcn.h>
#include <unistd.h>
#endif
#include "vertex.h"
#include "pattern.h"
#include "sampled.h"

struct Format {
    const char *name;
    VkFormat base, view;
};

constexpr Format cases[] = {
    {"BGRA8", VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM},
    {"BGRA8-sRGB", VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB},
    {"RGBA8", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM},
    {"RGBA8-sRGB", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
    {"RGB10A2", VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32}
};
constexpr Format fp16 = {"FP16", VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
constexpr uint64_t flipModifier = 0x0300000000606014ULL;
constexpr VkExtent3D sizes[] = {{1601, 901, 1}, {3839, 2159, 1}, {1601, 901, 1}};
constexpr uint64_t modifiers[] = {0x0300000000606015ULL, 0x0300000000606014ULL, 0x0300000000606013ULL,
                                  0x0300000000606012ULL, 0x0300000000606011ULL, 0x0300000000606010ULL};

struct Layout {
    uint64_t modifier{};
    VkSubresourceLayout plane{};
    VkMemoryRequirements req{};
    uint32_t type{};
#ifdef _WIN32
    HANDLE shared{};
#else
    int shared = -1;
    ~Layout() { if (shared >= 0) close(shared); }
#endif
};

#ifdef _WIN32
static void preflight(Context &ctx, const Format *first, const Format *end)
{
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceLayeredApiVulkanPropertiesKHR vk{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_VULKAN_PROPERTIES_KHR};
    vk.properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    VkPhysicalDeviceLayeredApiPropertiesKHR layer{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_PROPERTIES_KHR, &vk};
    VkPhysicalDeviceLayeredApiPropertiesListKHR list{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_PROPERTIES_LIST_KHR};
    list.layeredApiCount = 1;
    list.pLayeredApis = &layer;
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &list};
    ctx.instance_fn<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2")(ctx.gpu, &props);
    printf("Host driver=%u %s %s\n", driver.driverID, driver.driverName, driver.driverInfo);
    if (driver.driverID != VK_DRIVER_ID_NVIDIA_PROPRIETARY) throw std::runtime_error("Expected NVIDIA renderer");
    auto formats = ctx.instance_fn<PFN_vkGetPhysicalDeviceFormatProperties2>("vkGetPhysicalDeviceFormatProperties2");
    for (auto it = first; it != end; ++it) {
        const Format &f = *it;
        VkDrmFormatModifierPropertiesListEXT ms{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 fp{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ms};
        formats(ctx.gpu, f.view, &fp);
        std::vector<VkDrmFormatModifierPropertiesEXT> props(ms.drmFormatModifierCount);
        ms.pDrmFormatModifierProperties = props.data();
        formats(ctx.gpu, f.view, &fp);
        for (auto id : modifiers) {
            if (f.base == fp16.base && id != flipModifier) continue;
            bool found = false;
            constexpr VkFormatFeatureFlags mask = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                                  VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            for (const auto &m : props)
                found |= m.drmFormatModifier == id && m.drmFormatModifierPlaneCount == 1 &&
                         (m.drmFormatModifierTilingFeatures & mask) == mask;
            if (!found) throw std::runtime_error("Modifier capabilities differ from the NVIDIA survey");
        }
    }
}
#endif

struct Image {
    Context &c;
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkFormat format{};
    explicit Image(Context &ctx) : c(ctx) {}
    ~Image()
    {
        if (view) DEV(c, vkDestroyImageView)(c.device, view, nullptr);
        if (image) DEV(c, vkDestroyImage)(c.device, image, nullptr);
        if (memory) DEV(c, vkFreeMemory)(c.device, memory, nullptr);
    }

    void init(Format f, VkExtent3D extent, Layout *shared = nullptr, bool importing = false)
    {
        format = f.view;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = f.base;
        ci.extent = extent;
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = usage;
        VkFormat pair[] = {f.base, f.view};
        VkImageFormatListCreateInfo views{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        views.pViewFormats = pair;
        views.viewFormatCount = 2;
        if (f.base != f.view) {
            ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            ci.pNext = &views;
        }
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, ci.pNext};
        external.handleTypes = handle_type;
#ifdef _WIN32
        VkImageDrmFormatModifierListCreateInfoEXT choices{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, ci.pNext};
        choices.drmFormatModifierCount = std::size(modifiers);
        choices.pDrmFormatModifiers = modifiers;
        if (f.base == fp16.base) {
            choices.drmFormatModifierCount = 1;
            choices.pDrmFormatModifiers = &flipModifier;
        }
        VkImageDrmFormatModifierExplicitCreateInfoEXT exact{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, ci.pNext};
        VkSubresourceLayout plane{};
        if (shared) {
            ci.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            if (importing) {
                plane.offset = shared->plane.offset;
                plane.rowPitch = shared->plane.rowPitch;
                exact.drmFormatModifier = shared->modifier;
                exact.drmFormatModifierPlaneCount = 1;
                exact.pPlaneLayouts = &plane;
                external.pNext = &exact;
            } else {
                external.pNext = &choices;
            }
        }
#endif
        if (shared) ci.pNext = &external;
        check(DEV(c, vkCreateImage)(c.device, &ci, nullptr, &image), "Create image");
        VkMemoryRequirements req{};
        DEV(c, vkGetImageMemoryRequirements)(c.device, image, &req);
        if (shared) {
#ifdef _WIN32
            VkImageDrmFormatModifierPropertiesEXT selected{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
            check(DEV(c, vkGetImageDrmFormatModifierPropertiesEXT)(c.device, image, &selected), "Query chosen modifier");
            VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
            VkSubresourceLayout actual{};
            DEV(c, vkGetImageSubresourceLayout)(c.device, image, &sub, &actual);
            printf("  %s modifier=0x%016llx pitch=%llu offset=%llu size=%llu bytes=%llu types=0x%x\n",
                   importing ? "import" : "export", selected.drmFormatModifier, actual.rowPitch, actual.offset,
                   actual.size, req.size, req.memoryTypeBits);
            bool valid = false;
            for (auto id : modifiers) valid |= id == selected.drmFormatModifier;
            if ((f.base == fp16.base && selected.drmFormatModifier != flipModifier) || !valid || !actual.rowPitch) throw std::runtime_error("Unexpected selected modifier or pitch");
            if (importing && (selected.drmFormatModifier != shared->modifier ||
                              actual.rowPitch != plane.rowPitch || actual.offset != plane.offset ||
                              actual.size != shared->plane.size))
                throw std::runtime_error("Explicit layout mismatch");
            shared->modifier = selected.drmFormatModifier;
            shared->plane = actual;
#endif
            if (importing && (shared->req.size != req.size || shared->req.alignment != req.alignment ||
                              !(req.memoryTypeBits & (1u << shared->type))))
                throw std::runtime_error("Incompatible dedicated memory");
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = importing ? shared->type : c.type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = image;
        VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.handleTypes = handle_type;
#ifdef _WIN32
        VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
        if (importing) imp.handle = shared->shared;
#else
        VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        if (importing) imp.fd = shared->shared;
#endif
        imp.handleType = handle_type;
        if (shared) {
            ai.pNext = &dedicated;
            dedicated.pNext = importing ? static_cast<const void *>(&imp) : static_cast<const void *>(&exp);
        }
        check(DEV(c, vkAllocateMemory)(c.device, &ai, nullptr, &memory), importing ? "Import allocation" : "Allocate memory");
#ifndef _WIN32
        if (importing) shared->shared = -1;
#endif
        check(DEV(c, vkBindImageMemory)(c.device, image, memory, 0), "Bind image");
        if (shared && !importing) {
            shared->req = req;
            shared->type = ai.memoryTypeIndex;
#ifdef _WIN32
            VkMemoryGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
            info.memory = memory;
            info.handleType = handle_type;
            check(DEV(c, vkGetMemoryWin32HandleKHR)(c.device, &info, &shared->shared), "Export KMT handle");
            if (!shared->shared) throw std::runtime_error("Empty KMT handle");
#else
            VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
            info.memory = memory;
            info.handleType = handle_type;
            check(DEV(c, vkGetMemoryFdKHR)(c.device, &info, &shared->shared), "Export fd");
#endif
        }
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f.view;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        check(DEV(c, vkCreateImageView)(c.device, &vi, nullptr, &view), "Create image view");
    }

    void barrier(VkCommandBuffer cmd, bool acquire)
    {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = acquire ? 0 : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = acquire ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT : 0;
        b.srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : c.family;
        b.dstQueueFamilyIndex = acquire ? c.family : VK_QUEUE_FAMILY_EXTERNAL;
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        DEV(c, vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                      0,0,nullptr,0,nullptr,1,&b);
    }
};

struct Pass {
    Context &c;
    std::vector<std::function<void()>> cleanup;
    explicit Pass(Context &ctx) : c(ctx) {}
    ~Pass() { for (auto it = cleanup.rbegin(); it != cleanup.rend(); ++it) (*it)(); }

    template<class T, class Info, class Create, class Destroy>
    T make(const Info &info, Create create, Destroy destroy, const char *name)
    {
        T object{};
        check(create(c.device, &info, nullptr, &object), name);
        cleanup.push_back([this, destroy, object]() { destroy(c.device, object, nullptr); });
        return object;
    }
#define MAKE(type, args) make<Vk##type>(args, DEV(c, vkCreate##type), DEV(c, vkDestroy##type), #type)

    VkShaderModule shader(const uint32_t *code, size_t size)
    {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = size;
        info.pCode = code;
        return MAKE(ShaderModule, info);
    }

    void draw(VkCommandBuffer cmd, VkExtent3D size, Image &dst, Image *src, uint32_t seed)
    {
        VkDescriptorSetLayout sl{};
        VkDescriptorSet set{};
        if (src) {
            VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            VkSampler sampler = MAKE(Sampler, sc);
            VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                                  VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
            VkDescriptorSetLayoutCreateInfo lc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            lc.bindingCount = 1;
            lc.pBindings = &binding;
            sl = MAKE(DescriptorSetLayout, lc);
            VkDescriptorPoolSize cap{binding.descriptorType, 1};
            VkDescriptorPoolCreateInfo pc{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pc.maxSets = pc.poolSizeCount = 1;
            pc.pPoolSizes = &cap;
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = MAKE(DescriptorPool, pc);
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &sl;
            check(DEV(c, vkAllocateDescriptorSets)(c.device, &ai, &set), "Allocate descriptors");
            VkDescriptorImageInfo input{sampler, src->view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.descriptorType = binding.descriptorType;
            write.descriptorCount = 1;
            write.pImageInfo = &input;
            DEV(c, vkUpdateDescriptorSets)(c.device, 1, &write, 0, nullptr);
        }
        VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(seed)};
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = src ? 1 : 0;
        layout.pSetLayouts = &sl;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &range;
        VkPipelineLayout pl = MAKE(PipelineLayout, layout);
        VkAttachmentDescription color{};
        color.format = dst.format;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkAttachmentReference attachment{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &attachment;
        VkSubpassDependency dep{0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, 0};
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = rp.subpassCount = rp.dependencyCount = 1;
        rp.pAttachments = &color;
        rp.pSubpasses = &sub;
        rp.pDependencies = &dep;
        VkRenderPass pass = MAKE(RenderPass, rp);
        VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fb.renderPass = pass;
        fb.layers = fb.attachmentCount = 1;
        fb.pAttachments = &dst.view;
        fb.width = size.width;
        fb.height = size.height;
        VkFramebuffer frame = MAKE(Framebuffer, fb);

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[0].module = shader(vertex, sizeof(vertex));
        stages[1].module = src ? shader(sampled, sizeof(sampled)) : shader(pattern, sizeof(pattern));
        stages[0].pName = stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{0,0,float(size.width),float(size.height),0,1};
        VkRect2D area{{0,0},{size.width,size.height}};
        VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport.viewportCount = viewport.scissorCount = 1;
        viewport.pViewports = &vp;
        viewport.pScissors = &area;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &blend;
        VkGraphicsPipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pipeline.stageCount = 2;
        pipeline.pStages = stages;
        pipeline.pVertexInputState = &vi;
        pipeline.pInputAssemblyState = &ia;
        pipeline.pViewportState = &viewport;
        pipeline.pRasterizationState = &rs;
        pipeline.pMultisampleState = &ms;
        pipeline.pColorBlendState = &cb;
        pipeline.layout = pl;
        pipeline.renderPass = pass;
        VkPipeline pipe{};
        check(DEV(c, vkCreateGraphicsPipelines)(c.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipe), "Create pipeline");
        cleanup.push_back([this,pipe]() { DEV(c, vkDestroyPipeline)(c.device, pipe, nullptr); });
        VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        begin.renderPass = pass;
        begin.framebuffer = frame;
        begin.renderArea = area;
        DEV(c, vkCmdBeginRenderPass)(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
        DEV(c, vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        if (src)
            DEV(c, vkCmdBindDescriptorSets)(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, nullptr);
        else
            DEV(c, vkCmdPushConstants)(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(seed), &seed);
        DEV(c, vkCmdDraw)(cmd, 3, 1, 0, 0);
        DEV(c, vkCmdEndRenderPass)(cmd);
    }
#undef MAKE
};

static bool verifyFp16(VkExtent3D size, uint32_t seed, const uint32_t *pixels, const uint32_t *reference)
{
    const uint32_t count = size.width * size.height;
    uint32_t rawDiff = 0, sampledDiff = 0, invalid = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t x = i % size.width, y = i / size.width;
        uint32_t channels[] = {x+17*y, 3*x+y, (x^y)*5, x+y};
        rawDiff += pixels[i*2] != reference[i*2] || pixels[i*2+1] != reference[i*2+1];
        uint32_t sample = pixels[count*2+i];
        sampledDiff += sample != reference[count*2+i];
        bool bad = false;
        for (unsigned j = 0; j < 4; ++j) {
            unsigned mask = j == 3 ? 3 : 1023;
            double expected = double((channels[j]+seed)&mask) / mask;
            unsigned bits = (pixels[2*i+j/2] >> (16*(j%2))) & 65535;
            // This pattern contains only zero and positive normal half floats.
            double value = bits ? std::ldexp(1.0+(bits&1023)/1024.0, int(bits>>10)-15) : 0;
            int observed = (sample >> (8*j)) & 255;
            bad |= bits > 0x3c00 || std::abs(value-expected) > 0.00049 ||
                   std::abs(observed-std::round(expected*255)) > 1;
        }
        invalid += bad;
    }
    printf("  FP16 pixels=%u rawDiff=%u sampledDiff=%u invalid=%u\n", count, rawDiff, sampledDiff, invalid);
    return !(rawDiff || sampledDiff || invalid);
}

static bool verify(Format f, VkExtent3D extent, uint32_t seed, const uint32_t *pixels, const uint32_t *reference)
{
    bool bgra = f.base == VK_FORMAT_B8G8R8A8_UNORM;
    bool ten = f.base == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    bool srgb = f.base != f.view;
    int expected[1024], decoded[1024];
    for (int i = 0; i < 1024; ++i) {
        double x = i / 1023.0;
        if (srgb) x = x <= 0.0031308 ? x*12.92 : 1.055*std::pow(x, 1/2.4)-0.055;
        expected[i] = int(std::round(x * (ten ? 1023 : 255)));
        x = i / (ten ? 1023.0 : 255.0);
        if (srgb) x = x <= 0.04045 ? x/12.92 : std::pow((x+0.055)/1.055, 2.4);
        decoded[i] = int(std::round(x * 255));
    }
    uint32_t count = extent.width * extent.height, badRaw = 0, badSample = 0;
    uint32_t rawDiff = 0, sampledDiff = 0, roundedRaw = 0, roundedSample = 0;
    int maxRaw = 0, maxSample = 0;
    bool reported = false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t x = i % extent.width, y = i / extent.width;
        uint32_t raw = pixels[i], out = pixels[count+i];
        uint32_t rgb[] = {x+17*y, 3*x+y, (x^y)*5};
        unsigned a = (x+y+seed)&3;
        bool wrong = (raw >> (ten ? 30 : 24)) != a*(ten ? 1 : 85);
        bool sampleWrong = (out >> 24) != a*85;
        bool rawChanged = raw != reference[i], sampledChanged = out != reference[count+i];
        rawDiff += rawChanged;
        sampledDiff += sampledChanged;
        int rawError = 0, sampleError = 0;
        for (unsigned j = 0; j < 3; ++j) {
            int value = (raw >> ((bgra ? 2-j : j)*(ten ? 10 : 8))) & (ten ? 1023 : 255);
            int sample = (out >> (8*j)) & 255;
            int dr = std::abs(value-expected[(rgb[j]+seed)&1023]);
            int ds = std::abs(sample-decoded[value]);
            if (dr > rawError) rawError = dr;
            if (ds > sampleError) sampleError = ds;
        }
        if (rawError > maxRaw) maxRaw = rawError;
        if (sampleError > maxSample) maxSample = sampleError;
        roundedRaw += rawError != 0;
        roundedSample += sampleError != 0;
        // Only format conversions may differ from CPU rounding. Both GPU readbacks must agree exactly.
        wrong |= rawError > (ten ? 0 : 1);
        sampleWrong |= sampleError > ((srgb || ten) ? 1 : 0);
        if (!reported && (wrong || sampleWrong || rawChanged || sampledChanged)) {
            reported = true;
            printf("  first mismatch x=%u y=%u producer=%08x/%08x importer=%08x/%08x\n",
                   x, y, reference[i], reference[count+i], raw, out);
        }
        badRaw += wrong;
        badSample += sampleWrong;
    }
    printf("  pixels=%u rawMismatch=%u sampleMismatch=%u\n", count, badRaw, badSample);
    printf("  CPU rounding raw=%u max=%d sampled=%u max=%d\n", roundedRaw, maxRaw, roundedSample, maxSample);
    printf("  producer vs importer rawDiff=%u sampledDiff=%u\n", rawDiff, sampledDiff);
    return !badRaw && !badSample && !rawDiff && !sampledDiff;
}

static void sampleAndCopy(Context &ctx, VkCommandBuffer cmd, VkExtent3D size, Image &source,
                          Image &output, Pass &reader, TransferBuffer &read, uint32_t seed)
{
    reader.draw(cmd, size, output, &source, seed);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    copy.imageExtent = size;
    for (auto image : {source.image, output.image}) {
        DEV(ctx, vkCmdCopyImageToBuffer)(cmd, image, VK_IMAGE_LAYOUT_GENERAL, read.buffer, 1, &copy);
        copy.bufferOffset += VkDeviceSize(size.width) * size.height * (source.format == fp16.view ? 8 : 4);
    }
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    DEV(ctx, vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                0,1,&host,0,nullptr,0,nullptr);
}

static bool run(Context &a, Context &b, Format f, VkExtent3D size, uint32_t seed)
{
    printf("BEGIN %s %ux%u seed=%u\n", f.name, size.width, size.height, seed);
    Layout info;
    Image original(a), imported(b), output(b), local(a);
    TransferBuffer read(b), reference(a);
    Pass writer(a), reader(b), localReader(a);
    original.init(f, size, &info);
    imported.init(f, size, &info, true);
    local.init(cases[2], size);
    reference.create(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, f.base == fp16.base ? 3 : 2);
    output.init(cases[2], size);
    read.create(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, f.base == fp16.base ? 3 : 2);
    auto cmd = a.begin();
    writer.draw(cmd, size, original, nullptr, seed);
    sampleAndCopy(a, cmd, size, original, local, localReader, reference, seed);
    original.barrier(cmd, false);
    a.complete(cmd);
    cmd = b.begin();
    imported.barrier(cmd, true);
    sampleAndCopy(b, cmd, size, imported, output, reader, read, seed);
    b.complete(cmd);
    void *ptr{}, *ref{};
    check(DEV(a, vkMapMemory)(a.device, reference.memory, 0, VK_WHOLE_SIZE, 0, &ref), "Map producer");
    check(DEV(b, vkMapMemory)(b.device, read.memory, 0, VK_WHOLE_SIZE, 0, &ptr), "Map importer");
    auto actual = static_cast<const uint32_t *>(ptr);
    auto expected = static_cast<const uint32_t *>(ref);
    bool ok = f.base == fp16.base ? verifyFp16(size, seed, actual, expected) : verify(f, size, seed, actual, expected);
    DEV(b, vkUnmapMemory)(b.device, read.memory);
    DEV(a, vkUnmapMemory)(a.device, reference.memory);
    printf("%s %s %ux%u seed=%u modifier=0x%016llx\n", ok ? "PASS" : "FAIL", f.name,
           size.width, size.height, seed, static_cast<unsigned long long>(info.modifier));
    return ok;
}

int main(int argc, char **argv)
{
    setvbuf(stdout,nullptr,_IONBF,0);
    try {
#ifdef _WIN32
        auto dll = LoadLibraryExW(L"venus-modifiers.dll", nullptr,
                                   LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto get = dll ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void *>(GetProcAddress(dll, "vk_icdGetInstanceProcAddr"))) : nullptr;
#else
        puts("Control only: native optimal images via opaque fd, no Venus or DRM modifiers");
        auto dll = dlopen("libvulkan.so.1", RTLD_NOW);
        auto get = dll ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(dll,"vkGetInstanceProcAddr")) : nullptr;
#endif
        if (!get) throw std::runtime_error("Vulkan dispatch unavailable");
        const bool hdr = argc == 2 && !std::strcmp(argv[1], "--fp16");
        const Format *first = hdr ? &fp16 : cases;
        const Format *end = first + (hdr ? 1 : std::size(cases));
        Context producer, consumer;
        for (auto c : {&producer,&consumer}) {
            c->open(get, true);
#ifdef _WIN32
            preflight(*c, first, end);
#endif
            c->open_device(true);
        }
        unsigned passed = 0, total = 0;
        for (auto it = first; it != end; ++it) {
            for (unsigned i = 0; i < std::size(sizes); ++i) {
                ++total;
                passed += run(producer, consumer, *it, sizes[i], 113 + 299*i);
            }
        }
        printf("TOTAL %u/%u\n", passed, total);
        return passed == total ? 0 : 1;
    } catch (const std::exception &e) {
        printf("FAIL %s\n", e.what());
        return 2;
    }
}
