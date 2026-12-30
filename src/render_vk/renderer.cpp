#include <nekomote/render_vk/renderer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include "frame_validation.hpp"
#include "mask_batch.hpp"
#include "spirv_shaders.hpp"
#include "vk_util.hpp"

namespace nekomote::render_vk
{
namespace
{

struct PushConstants
{
    float output_size[2]{};
    float origin_x{0}, origin_y{0}, scale{1};
    std::int32_t flip_x{0};
    float projection[2]{};
    std::int32_t premultiply{0};
    std::int32_t protection_pass{0};
    std::int32_t mask_write{0};
    std::int32_t use_mask{0};
    float mask_offset{0};
    float padding{0};
    float global_alpha{1};
    std::int32_t over_black{0};
    std::array<float, 4> atlas_texels{1, 1, 0, 0};
};
static_assert(offsetof(PushConstants, atlas_texels) == 64, "atlas UV layout mismatch");
static_assert(sizeof(PushConstants) == 80, "push constant layout mismatch");

struct BlitConstants
{
    float alpha;
    std::int32_t premultiplied;
    std::int32_t top_left;
    std::int32_t over_black;
};

enum PipelineIndex
{
    kPremultipliedOver = 0,
    kGroupOver,
    kTargetMultiply,
    kStraightOver,
    kProtectionPass,
    kMultiply,
    kMaskWrite,
    kBlit,
    kPipelineCount
};

VkPipelineLayout create_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout)
{
    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(PushConstants);
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &set_layout;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &pc_range;
    VkPipelineLayout layout;
    if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create pipeline layout");
    return layout;
}

VkPipelineLayout create_blit_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout)
{
    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(BlitConstants);
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &set_layout;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &pc_range;
    VkPipelineLayout layout;
    if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create blit pipeline layout");
    return layout;
}

VkDescriptorSetLayout create_descriptor_set_layout(VkDevice device)
{
    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = static_cast<std::uint32_t>(bindings.size());
    info.pBindings = bindings.data();
    VkDescriptorSetLayout layout;
    if (vkCreateDescriptorSetLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create descriptor set layout");
    return layout;
}

VkPipeline create_pipeline(VkDevice device, VkRenderPass render_pass, VkPipelineLayout layout,
                           VkShaderModule vert, VkShaderModule frag, VkBlendFactor src_factor,
                           VkBlendFactor dst_factor, VkBlendFactor src_alpha,
                           VkBlendFactor dst_alpha, bool no_vertex_input)
{
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(RenderVertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    std::array<VkVertexInputAttributeDescription, 3> attrs{};
    attrs[0].location = 0;
    attrs[0].binding = 0;
    attrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[0].offset = offsetof(RenderVertex, x);
    attrs[1].location = 1;
    attrs[1].binding = 0;
    attrs[1].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[1].offset = offsetof(RenderVertex, u);
    attrs[2].location = 2;
    attrs[2].binding = 0;
    attrs[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrs[2].offset = offsetof(RenderVertex, color);

    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    if (!no_vertex_input)
    {
        vertex_input.vertexBindingDescriptionCount = 1;
        vertex_input.pVertexBindingDescriptions = &binding;
        vertex_input.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attrs.size());
        vertex_input.pVertexAttributeDescriptions = attrs.data();
    }

    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkViewport viewport{};
    viewport.x = 0;
    viewport.y = 0;
    viewport.width = 1;
    viewport.height = 1;
    viewport.minDepth = 0;
    viewport.maxDepth = 1;
    VkRect2D scissor{};
    scissor.offset.x = 0;
    scissor.offset.y = 0;
    scissor.extent.width = 1;
    scissor.extent.height = 1;
    VkPipelineViewportStateCreateInfo viewport_state{};
    viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport_state.viewportCount = 1;
    viewport_state.pViewports = &viewport;
    viewport_state.scissorCount = 1;
    viewport_state.pScissors = &scissor;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
    raster.lineWidth = 1;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = VK_TRUE;
    attachment.srcColorBlendFactor = src_factor;
    attachment.dstColorBlendFactor = dst_factor;
    attachment.colorBlendOp = VK_BLEND_OP_ADD;
    attachment.srcAlphaBlendFactor = src_alpha;
    attachment.dstAlphaBlendFactor = dst_alpha;
    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;

    std::array<VkDynamicState, 2> dynamic_states{VK_DYNAMIC_STATE_VIEWPORT,
                                                 VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size());
    dynamic.pDynamicStates = dynamic_states.data();

    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport_state;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    info.renderPass = render_pass;
    info.subpass = 0;
    VkPipeline pipeline;
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) !=
        VK_SUCCESS)
        throw std::runtime_error("failed to create pipeline");
    return pipeline;
}

using render::Bounds;
using render::Clip;
using render::MaskBounds;

Clip clip(const Bounds& bounds, const Target& target, const View& view) noexcept
{
    if (!std::isfinite(bounds.left))
        return {};
    constexpr float kMaskBorderPixels = 2;
    const auto integer_bound = [](float value, int maximum)
    { return static_cast<int>(std::clamp(value, 0.0f, static_cast<float>(maximum))); };
    const int x = integer_bound(
        std::floor(bounds.left * view.scale + view.origin_x) - kMaskBorderPixels, target.width);
    const int y = integer_bound(
        std::floor(bounds.top * view.scale + view.origin_y) - kMaskBorderPixels, target.height);
    const int right = integer_bound(
        std::ceil(bounds.right * view.scale + view.origin_x) + kMaskBorderPixels, target.width);
    const int bottom = integer_bound(
        std::ceil(bounds.bottom * view.scale + view.origin_y) + kMaskBorderPixels, target.height);
    int clip_x = x, clip_right = right;
    if (view.flip_x)
    {
        clip_x = target.width - right;
        clip_right = target.width - x;
    }
    return {clip_x, target.height - bottom, std::max(0, clip_right - clip_x),
            std::max(0, bottom - y)};
}

Clip intersect(Clip a, Clip b) noexcept
{
    const int x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0, std::min(a.x + a.width, b.x + b.width) - x),
            std::max(0, std::min(a.y + a.height, b.y + b.height) - y)};
}

// The batch already accounts for independent extent rounding and bilinear
// reads, including the content outside an inverted mask. Nothing samples the
// previous batch outside this area. Keep the full viewport for rasterization.
Clip mask_area(const render::MaskBatch& batch, const Image& mask) noexcept
{
    int left = mask.width, top = mask.height, right = 0, bottom = 0;
    for (const auto& slot : batch.slots())
    {
        const auto r = slot.footprint;
        left = std::min(left, r.x);
        top = std::min(top, r.y);
        right = std::max(right, r.x + r.width);
        bottom = std::max(bottom, r.y + r.height);
    }
    return intersect({left, top, right - left, bottom - top}, {0, 0, mask.width, mask.height});
}

int floor_power_two(int value) noexcept
{
    int result = 1;
    while (result <= value / 2)
        result *= 2;
    return result;
}

} // namespace

struct Renderer::Impl
{
    // Peers record in order on one queue. Each render clears its scratch
    // attachments before use, and finishes sampling them within the same call.
    // Layouts follow the images, even if the next draw uses a different peer.
    struct Attachments
    {
        Image color, mask;
        int logical_width{0}, logical_height{0};
        VkFramebuffer color_framebuffer{VK_NULL_HANDLE}, mask_framebuffer{VK_NULL_HANDLE};
        VkImageLayout color_layout{VK_IMAGE_LAYOUT_UNDEFINED},
            mask_layout{VK_IMAGE_LAYOUT_UNDEFINED};

        bool matches(int width, int height) const noexcept
        {
            return logical_width == width && logical_height == height;
        }
        void release_color() noexcept
        {
            if (color_framebuffer)
                vkDestroyFramebuffer(color.device, color_framebuffer, nullptr);
            color_framebuffer = VK_NULL_HANDLE;
            color = {};
            color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
        ~Attachments()
        {
            release_color();
            if (mask_framebuffer)
                vkDestroyFramebuffer(mask.device, mask_framebuffer, nullptr);
        }
    };

    struct Pipelines
    {
        DeviceContext ctx;
        VkRenderPass target_pass{VK_NULL_HANDLE}, color_pass{VK_NULL_HANDLE},
            mask_pass{VK_NULL_HANDLE};
        VkFormat mask_format{VK_FORMAT_UNDEFINED};
        VkDescriptorSetLayout set_layout{VK_NULL_HANDLE};
        VkPipelineLayout pipeline_layout{VK_NULL_HANDLE}, blit_pipeline_layout{VK_NULL_HANDLE};
        VkPipeline pipelines[kPipelineCount]{};
        VkShaderModule model_vert{VK_NULL_HANDLE}, model_frag{VK_NULL_HANDLE};
        VkShaderModule blit_vert{VK_NULL_HANDLE}, blit_frag{VK_NULL_HANDLE};
        VkSampler sampler{VK_NULL_HANDLE}, atlas_sampler{VK_NULL_HANDLE};
        std::uint32_t max_texture_size{0};
        VkExtent3D renderable_atlas_limit{};
        float movable_mask_width{};
        std::string device_name;
        // Do not retain an unused output through background-only peers.
        std::weak_ptr<Attachments> last_output;
        ~Pipelines();
    };
    DeviceContext ctx;
    // Pipelines outlive every descriptor set and framebuffer created from them.
    std::shared_ptr<Pipelines> shared;
    Impl(const DeviceContext& context, std::shared_ptr<Pipelines> pipelines)
        : ctx(context), shared(std::move(pipelines))
    {
    }
    VkCommandPool upload_pool{VK_NULL_HANDLE};
    VkDescriptorPool descriptor_pool{VK_NULL_HANDLE};
    Buffer vbo, ebo;

    struct Texture
    {
        TextureId id;
        std::shared_ptr<const Image> image;
        std::array<float, 4> texel_transform;
        VkDescriptorSet unmasked{VK_NULL_HANDLE}, masked{VK_NULL_HANDLE};
    };
    std::vector<Texture> textures;
    std::vector<DrawCommand> commands, mask_commands;
    std::vector<MaskDefinition> masks;
    std::vector<MaskBounds> mask_bounds;
    Bounds coverage;
    bool base_quad{false};
    std::size_t vertex_capacity{0}, index_capacity{0}, command_capacity{0}, texture_capacity{0};
    std::size_t mask_command_capacity{0}, mask_capacity{0}, descriptor_texture_capacity{0};
    std::uint64_t prepared_revision{0};
    std::uint64_t prepared_index_revision{0};
    std::size_t prepared_index_count{0};
    std::shared_ptr<const FrameProducer> prepared_producer;
    bool has_prepared_frame{false};
    ColorComposition composition{ColorComposition::PremultipliedOver};
    std::shared_ptr<Attachments> output;
    VkDescriptorSet blit_set{VK_NULL_HANDLE};
    int blit_width{0};

    // The host has completed the preceding submission before destruction or
    // resource mutation. The backend neither owns nor waits on host fences.
    ~Impl()
    {
        const auto dev = ctx.device;
        if (descriptor_pool)
            vkDestroyDescriptorPool(dev, descriptor_pool, nullptr);
        if (upload_pool)
            vkDestroyCommandPool(dev, upload_pool, nullptr);
    }

    void initialize_uploads()
    {
        VkCommandPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.queueFamilyIndex = ctx.graphics_queue_family;
        pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        check_vk(vkCreateCommandPool(ctx.device, &pool_info, nullptr, &upload_pool),
                 "create upload pool");
    }

    VkDescriptorSet allocate_descriptor_set()
    {
        VkDescriptorSetAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        info.descriptorPool = descriptor_pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &shared->set_layout;
        VkDescriptorSet result{VK_NULL_HANDLE};
        check_vk(vkAllocateDescriptorSets(ctx.device, &info, &result), "allocate model descriptor");
        return result;
    }

    void write_descriptor_set(VkDescriptorSet set, VkImageView atlas, VkImageView mask,
                              VkSampler image_sampler)
    {
        std::array<VkWriteDescriptorSet, 2> writes{};
        std::array<VkDescriptorImageInfo, 2> images{};
        for (std::size_t i = 0; i < images.size(); ++i)
        {
            images[i].sampler = i == 0 ? image_sampler : shared->sampler;
            images[i].imageView = i == 0 ? atlas : mask;
            images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = static_cast<std::uint32_t>(i);
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].descriptorCount = 1;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(ctx.device, static_cast<std::uint32_t>(writes.size()), writes.data(),
                               0, nullptr);
    }

    const Texture* find_texture(TextureId id) const
    {
        const auto it = std::find_if(textures.begin(), textures.end(),
                                     [id](const Texture& t) { return t.id == id; });
        return it == textures.end() ? nullptr : &*it;
    }

    void check_texture_slot(TextureId id) const
    {
        if (!id.valid() || find_texture(id) || textures.size() >= texture_capacity)
            throw std::runtime_error("invalid, duplicate or excessive texture ID");
    }

    void add_texture(TextureId id, std::shared_ptr<const Image> image,
                     std::array<float, 4> texel_transform)
    {
        // Allocate both bindings together so failure cannot consume one slot.
        const std::array layouts{shared->set_layout, shared->set_layout};
        std::array<VkDescriptorSet, 2> sets{};
        VkDescriptorSetAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        info.descriptorPool = descriptor_pool;
        info.descriptorSetCount = static_cast<std::uint32_t>(layouts.size());
        info.pSetLayouts = layouts.data();
        check_vk(vkAllocateDescriptorSets(ctx.device, &info, sets.data()),
                 "allocate model texture descriptors");
        // Both bindings must be valid. Unmasked draws never access the
        // second sampler, including when rendering into the mask itself.
        write_descriptor_set(sets[0], image->view, image->view, shared->atlas_sampler);
        write_descriptor_set(sets[1], image->view, output ? output->mask.view : image->view,
                             shared->atlas_sampler);
        textures.push_back({id, std::move(image), texel_transform, sets[0], sets[1]});
    }

    Image upload_image(ImageViewRgba8 image)
    {
        if (image.width <= 0 || image.height <= 0 ||
            static_cast<std::uint32_t>(image.width) > shared->max_texture_size ||
            static_cast<std::uint32_t>(image.height) > shared->max_texture_size ||
            static_cast<std::size_t>(image.width) > std::numeric_limits<std::size_t>::max() / 4 /
                                                        static_cast<std::size_t>(image.height) ||
            image.pixels.size() !=
                static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4)
            throw std::runtime_error("invalid or unsupported texture dimensions");
        // Large atlases can otherwise duplicate the full image in host-visible
        // memory. The graphics queue supports copies of any number of RGBA rows.
        constexpr std::size_t kStagingBytes = 4 * 1024 * 1024;
        const auto pitch = static_cast<std::size_t>(image.width) * 4;
        const auto rows = std::clamp<std::size_t>(kStagingBytes / pitch, 1,
                                                  static_cast<std::size_t>(image.height));
        auto staging = create_mapped_buffer(ctx.device, ctx.physical_device, rows * pitch,
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const auto limit = shared->renderable_atlas_limit;
        if (static_cast<std::uint32_t>(image.width) <= limit.width &&
            static_cast<std::uint32_t>(image.height) <= limit.height)
            usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        auto result = create_image(ctx.device, ctx.physical_device, image.width, image.height,
                                   VK_FORMAT_R8G8B8A8_UNORM, usage);
        // The fence for each transfer protects reuse of the mapped storage.
        // The image stays in TRANSFER_DST across all disjoint row copies.
        for (int y = 0; y < image.height;)
        {
            const int height = std::min(static_cast<int>(rows), image.height - y);
            std::memcpy(staging.mapped_data,
                        image.pixels.data() + static_cast<std::size_t>(y) * pitch,
                        static_cast<std::size_t>(height) * pitch);
            const auto upload_commands = begin_one_time_commands(ctx.device, upload_pool);
            if (y == 0)
                record_image_barrier(upload_commands, result.handle, VK_IMAGE_LAYOUT_UNDEFINED,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageOffset.y = y;
            copy.imageExtent = {static_cast<std::uint32_t>(image.width),
                                static_cast<std::uint32_t>(height), 1};
            vkCmdCopyBufferToImage(upload_commands, staging.handle, result.handle,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            y += height;
            if (y == image.height)
                record_image_barrier(upload_commands, result.handle,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            end_one_time_commands(ctx.device, ctx.graphics_queue, upload_pool, upload_commands);
        }
        return result;
    }
};

Renderer::Impl::Pipelines::~Pipelines()
{
    const auto dev = ctx.device;
    for (auto pipeline : pipelines)
        if (pipeline)
            vkDestroyPipeline(dev, pipeline, nullptr);
    if (blit_pipeline_layout)
        vkDestroyPipelineLayout(dev, blit_pipeline_layout, nullptr);
    if (pipeline_layout)
        vkDestroyPipelineLayout(dev, pipeline_layout, nullptr);
    if (set_layout)
        vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
    if (atlas_sampler)
        vkDestroySampler(dev, atlas_sampler, nullptr);
    if (sampler)
        vkDestroySampler(dev, sampler, nullptr);
    if (model_vert)
        vkDestroyShaderModule(dev, model_vert, nullptr);
    if (model_frag)
        vkDestroyShaderModule(dev, model_frag, nullptr);
    if (blit_vert)
        vkDestroyShaderModule(dev, blit_vert, nullptr);
    if (blit_frag)
        vkDestroyShaderModule(dev, blit_frag, nullptr);
    if (target_pass)
        vkDestroyRenderPass(dev, target_pass, nullptr);
    if (color_pass)
        vkDestroyRenderPass(dev, color_pass, nullptr);
    if (mask_pass)
        vkDestroyRenderPass(dev, mask_pass, nullptr);
}

Renderer::Renderer(const DeviceContext& ctx)
    : impl_(std::make_unique<Impl>(ctx, std::make_shared<Impl::Pipelines>()))
{
    auto& p = *impl_;
    p.shared->ctx = ctx;
    if (!ctx.device || !ctx.physical_device || !ctx.graphics_queue)
        throw std::runtime_error("invalid Vulkan device context");
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx.physical_device, &props);
    p.shared->device_name = props.deviceName;
    // A shifted viewport may start one mask width to the left or end
    // two widths to the right. Stay inside the device's viewport range.
    const auto& range = props.limits.viewportBoundsRange;
    p.shared->movable_mask_width = std::min(-range[0], range[1] * 0.5f);
    p.shared->max_texture_size = props.limits.maxImageDimension2D;
    // Some devices allow lossless colour compression for renderable images
    // only. A texture upload never needs an extra pass. Preserve the sampled
    // path when this combination has a more restrictive extent or is absent.
    VkImageFormatProperties image{};
    const auto status = vkGetPhysicalDeviceImageFormatProperties(
        ctx.physical_device, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        0, &image);
    if (status == VK_SUCCESS)
        p.shared->renderable_atlas_limit = image.maxExtent;
    else if (status != VK_ERROR_FORMAT_NOT_SUPPORTED)
        check_vk(status, "query renderable atlas support");
    const VkFormatFeatureFlags mask_features =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    // The reference stores coverage in a five-bit green channel. An eight-bit
    // attachment is a semantic change, not an acceptable unsupported-format fallback.
    for (auto format : {VK_FORMAT_R5G5B5A1_UNORM_PACK16, VK_FORMAT_B5G5R5A1_UNORM_PACK16,
                        VK_FORMAT_A1R5G5B5_UNORM_PACK16})
    {
        VkFormatProperties support{};
        vkGetPhysicalDeviceFormatProperties(ctx.physical_device, format, &support);
        if ((support.optimalTilingFeatures & mask_features) == mask_features)
        {
            p.shared->mask_format = format;
            break;
        }
    }
    if (p.shared->mask_format == VK_FORMAT_UNDEFINED)
        throw std::runtime_error("five-bit linearly filtered mask coverage unsupported");
    p.shared->target_pass = create_color_render_pass(ctx.device, ctx.color_format);
    p.shared->color_pass = create_color_render_pass(ctx.device, VK_FORMAT_R8G8B8A8_UNORM);
    p.shared->mask_pass = create_color_render_pass(ctx.device, p.shared->mask_format);
    p.shared->set_layout = create_descriptor_set_layout(ctx.device);
    p.shared->sampler = create_sampler(ctx.device);
    p.shared->atlas_sampler = create_sampler(ctx.device, SamplerCoordinates::Texels);
    p.shared->model_vert = create_shader_module(ctx.device, model_vert_spv, model_vert_size);
    p.shared->model_frag = create_shader_module(ctx.device, model_frag_spv, model_frag_size);
    p.shared->blit_vert = create_shader_module(ctx.device, blit_vert_spv, blit_vert_size);
    p.shared->blit_frag = create_shader_module(ctx.device, blit_frag_spv, blit_frag_size);
    p.shared->pipeline_layout = create_pipeline_layout(ctx.device, p.shared->set_layout);
    p.shared->blit_pipeline_layout = create_blit_pipeline_layout(ctx.device, p.shared->set_layout);
    p.shared->pipelines[kPremultipliedOver] = create_pipeline(
        ctx.device, p.shared->target_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false);
    p.shared->pipelines[kGroupOver] = create_pipeline(
        ctx.device, p.shared->color_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false);
    p.shared->pipelines[kTargetMultiply] = create_pipeline(
        ctx.device, p.shared->target_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false);
    p.shared->pipelines[kStraightOver] = create_pipeline(
        ctx.device, p.shared->color_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false);
    p.shared->pipelines[kProtectionPass] = create_pipeline(
        ctx.device, p.shared->color_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false);
    p.shared->pipelines[kMultiply] = create_pipeline(
        ctx.device, p.shared->color_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false);
    p.shared->pipelines[kMaskWrite] = create_pipeline(
        ctx.device, p.shared->mask_pass, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false);
    p.shared->pipelines[kBlit] = create_pipeline(
        ctx.device, p.shared->target_pass, p.shared->blit_pipeline_layout, p.shared->blit_vert,
        p.shared->blit_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, true);
    p.initialize_uploads();
}

Renderer::~Renderer() = default;
Renderer::Renderer(Renderer&&) noexcept = default;
Renderer& Renderer::operator=(Renderer&&) noexcept = default;
Renderer::Renderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl))
{
}
Renderer Renderer::create_peer() const
{
    auto peer = std::make_unique<Impl>(impl_->ctx, impl_->shared);
    peer->initialize_uploads();
    return Renderer(std::move(peer));
}

void Renderer::reserve(Capacity capacity)
{
    auto& p = *impl_;
    if (capacity.vertices > std::numeric_limits<std::size_t>::max() / sizeof(RenderVertex) ||
        capacity.indices > std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t) ||
        capacity.textures > (std::numeric_limits<std::uint32_t>::max() - 2U) / 4U)
        throw std::runtime_error("GPU capacity exceeds representable range");
    if (!p.descriptor_pool)
    {
        const auto set_count = static_cast<std::uint32_t>(capacity.textures * 2 + 1);
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, set_count * 2};
        VkDescriptorPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        info.maxSets = set_count;
        info.poolSizeCount = 1;
        info.pPoolSizes = &size;
        check_vk(vkCreateDescriptorPool(p.ctx.device, &info, nullptr, &p.descriptor_pool),
                 "create model descriptor pool");
        p.descriptor_texture_capacity = capacity.textures;
    }
    else if (capacity.textures > p.descriptor_texture_capacity)
        throw std::runtime_error("texture reserve exceeds established descriptor capacity");
    auto vbo = capacity.vertices ? create_mapped_buffer(p.ctx.device, p.ctx.physical_device,
                                                        capacity.vertices * sizeof(RenderVertex),
                                                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
                                 : Buffer{};
    auto ebo = capacity.indices ? create_mapped_buffer(p.ctx.device, p.ctx.physical_device,
                                                       capacity.indices * sizeof(std::uint32_t),
                                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
                                : Buffer{};
    p.mask_bounds.reserve(capacity.masks);
    p.mask_commands.reserve(capacity.mask_commands);
    p.masks.reserve(capacity.masks);
    p.commands.reserve(capacity.commands);
    p.textures.reserve(capacity.textures);
    p.vbo = std::move(vbo);
    p.ebo = std::move(ebo);
    p.vertex_capacity = capacity.vertices;
    p.index_capacity = capacity.indices;
    p.command_capacity = capacity.commands;
    p.texture_capacity = capacity.textures;
    p.mask_command_capacity = capacity.mask_commands;
    p.mask_capacity = capacity.masks;
    p.prepared_producer.reset();
    p.prepared_revision = 0;
    p.has_prepared_frame = false;
}

void Renderer::upload_texture(TextureId id, ImageViewRgba8 image, TextureRegion region)
{
    auto& p = *impl_;
    p.check_texture_slot(id);
    if (!region.valid_for(image.width, image.height))
        throw std::runtime_error("invalid texture crop region");
    p.add_texture(id, std::make_shared<const Image>(p.upload_image(image)),
                  region.texel_transform(image.width, image.height));
}

void Renderer::retain_texture(const Renderer& peer, TextureId source, TextureId destination)
{
    auto& p = *impl_;
    if (p.shared != peer.impl_->shared)
        throw std::runtime_error("texture source is not in this renderer family");
    p.check_texture_slot(destination);
    const auto* texture = peer.impl_->find_texture(source);
    if (!texture)
        throw std::runtime_error("texture source is unavailable");
    p.add_texture(destination, texture->image, texture->texel_transform);
}

void Renderer::prepare(RenderFrame frame)
{
    auto& p = *impl_;
    if (p.has_prepared_frame && frame.producer && frame.producer == p.prepared_producer &&
        frame.revision != 0 && frame.revision == p.prepared_revision)
        return;
    const bool reuse_indices = p.has_prepared_frame && frame.producer &&
                               frame.producer == p.prepared_producer && frame.revision != 0 &&
                               frame.index_revision != 0 &&
                               frame.index_revision == p.prepared_index_revision &&
                               frame.indices.size() == p.prepared_index_count;
    // A failed upload may have changed buffers before reporting its error.
    // Never let the last successful token authorize reuse after that failure.
    p.prepared_producer.reset();
    p.prepared_revision = 0;
    p.has_prepared_frame = false;
    if (frame.composition != ColorComposition::PremultipliedOver &&
        frame.composition != ColorComposition::PremultipliedGroup &&
        frame.composition != ColorComposition::ProtectedStraight)
        throw std::runtime_error("unsupported color composition");
    if (frame.vertices.size() > p.vertex_capacity || frame.indices.size() > p.index_capacity ||
        frame.commands.size() > p.command_capacity ||
        frame.mask_commands.size() > p.mask_command_capacity ||
        frame.masks.size() > p.mask_capacity)
        throw std::runtime_error("frame exceeds reserved capacity");
    p.coverage = render::validate_geometry(frame, std::numeric_limits<std::uint32_t>::max(),
                                           render::GeometryBounds::All);
    const auto validate = [&p, &frame](const DrawCommand& command)
    {
        if (!p.find_texture(command.texture) || command.first_index > frame.indices.size() ||
            command.index_count > frame.indices.size() - command.first_index)
            throw std::runtime_error("invalid draw command");
        if (command.protection != ColorProtection::None &&
            (command.protection != ColorProtection::PreserveTranslucent ||
             frame.composition != ColorComposition::ProtectedStraight))
            throw std::runtime_error("color protection requires straight composition");
        if (command.blend != BlendMode::Over &&
            (command.blend != BlendMode::Multiply ||
             frame.composition == ColorComposition::PremultipliedOver ||
             command.protection != ColorProtection::None))
            throw std::runtime_error("unsupported blend mode");
        if (command.mask.valid() && (command.mask.value > frame.masks.size() ||
                                     frame.composition == ColorComposition::PremultipliedOver))
            throw std::runtime_error("invalid mask reference");
    };
    for (const auto& command : frame.commands)
        validate(command);
    for (const auto& command : frame.mask_commands)
    {
        validate(command);
        if (command.mask.valid() || command.protection != ColorProtection::None ||
            command.blend != BlendMode::Over)
            throw std::runtime_error("nested mask commands are unverified");
    }
    for (const auto& mask : frame.masks)
        if (mask.first_command > frame.mask_commands.size() ||
            mask.command_count > frame.mask_commands.size() - mask.first_command)
            throw std::runtime_error("invalid mask command range");

    // A bounding box alone cannot prove that a layer covers every sample.
    // Recognize the two triangles of an axis-aligned rectangle once per
    // prepared base. The actual output extent and placement are checked below.
    p.base_quad = false;
    if (frame.composition == ColorComposition::PremultipliedOver && frame.commands.size() == 1 &&
        frame.commands.front().index_count == 6)
    {
        const auto indices = frame.indices.subspan(frame.commands.front().first_index, 6);
        const auto& a = frame.vertices[indices[0]];
        const auto& b = frame.vertices[indices[1]];
        const auto& c = frame.vertices[indices[2]];
        const auto& d = frame.vertices[indices[5]];
        p.base_quad = indices[0] == indices[3] && indices[2] == indices[4] && a.x == 0 &&
                      a.y == 0 && b.x == c.x && b.y == 0 && d.x == 0 && d.y == c.y &&
                      c.x == p.coverage.right && c.y == p.coverage.bottom;
    }

    render::collect_mask_bounds(frame, p.mask_bounds);

    const auto upload = [](Buffer& buffer, const void* bytes, std::size_t size)
    {
        if (!size)
            return;
        std::memcpy(buffer.mapped_data, bytes, size);
    };
    upload(p.vbo, frame.vertices.data(), frame.vertices.size() * sizeof(RenderVertex));
    if (!reuse_indices)
        upload(p.ebo, frame.indices.data(), frame.indices.size() * sizeof(std::uint32_t));
    p.commands.assign(frame.commands.begin(), frame.commands.end());
    p.mask_commands.assign(frame.mask_commands.begin(), frame.mask_commands.end());
    p.masks.assign(frame.masks.begin(), frame.masks.end());
    p.composition = frame.composition;
    p.prepared_producer = frame.producer;
    p.prepared_revision = frame.revision;
    p.prepared_index_revision = frame.index_revision;
    p.prepared_index_count = frame.indices.size();
    p.has_prepared_frame = true;
}

std::size_t Renderer::release_unused_textures()
{
    auto& p = *impl_;
    std::size_t released = 0;
    for (auto texture = p.textures.begin(); texture != p.textures.end();)
    {
        const auto referenced = [id = texture->id](const DrawCommand& command)
        { return command.texture == id; };
        if (std::any_of(p.commands.begin(), p.commands.end(), referenced) ||
            std::any_of(p.mask_commands.begin(), p.mask_commands.end(), referenced))
        {
            ++texture;
            continue;
        }
        const std::array<VkDescriptorSet, 2> sets{texture->unmasked, texture->masked};
        check_vk(vkFreeDescriptorSets(p.ctx.device, p.descriptor_pool,
                                      static_cast<std::uint32_t>(sets.size()), sets.data()),
                 "release unused texture descriptors");
        texture = p.textures.erase(texture);
        ++released;
    }
    return released;
}
void Renderer::prepare_centered(RenderFrame frame, int width, int height, GroupAlpha alpha)
{
    prepare(frame);
    const auto& p = *impl_;
    if (p.composition == ColorComposition::PremultipliedOver || width <= 0 || height <= 0)
        return;
    if (p.composition == ColorComposition::PremultipliedGroup && alpha == GroupAlpha::Unit)
    {
        resize_intermediates(width, height, 0);
        return;
    }
    // Keep the origin, projection and the entire mask grid unchanged. Reserve
    // both mirror positions and the same two-pixel margin as clip().
    int color_width = width;
    constexpr int compact_minimum = 768;
    if (width >= compact_minimum && width % 8 == 0)
    {
        const float extent = std::max(-p.coverage.left, p.coverage.right);
        constexpr float margin = 2;
        if (extent + margin <= static_cast<float>(width / 4))
            color_width -= width / 4;
        else if (extent + margin <= static_cast<float>(width / 8 * 3))
            color_width -= width / 8;
    }
    resize_intermediates(width, height, color_width);
}

void Renderer::resize_output(int width, int height)
{
    resize_intermediates(width, height, width);
}

void Renderer::resize_intermediates(int width, int height, int color_width)
{
    auto& p = *impl_;
    if (p.composition == ColorComposition::PremultipliedOver || width <= 0 || height <= 0)
        return;
    const bool same_size = p.output && p.output->matches(width, height);
    if (same_size && p.output->color.width >= color_width)
    {
        // Keep the attachment while another peer may still use it. Once
        // exclusive again, invalidate this renderer's cached descriptor too.
        if (!color_width && p.output->color_framebuffer && p.output.use_count() == 1)
        {
            p.output->release_color();
            p.blit_width = 0;
        }
        return;
    }
    if (!p.descriptor_pool)
        throw std::runtime_error("reserve resources before protected output resize");
    if (static_cast<std::uint32_t>(width) > p.shared->max_texture_size ||
        static_cast<std::uint32_t>(height) > p.shared->max_texture_size)
        throw std::runtime_error("output exceeds GPU texture dimensions");
    constexpr auto usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const auto make_fb = [&p](const Image& image, VkRenderPass pass)
    {
        VkFramebufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = pass;
        info.attachmentCount = 1;
        info.pAttachments = &image.view;
        info.width = static_cast<std::uint32_t>(image.width);
        info.height = static_cast<std::uint32_t>(image.height);
        info.layers = 1;
        VkFramebuffer framebuffer{};
        check_vk(vkCreateFramebuffer(p.ctx.device, &info, nullptr, &framebuffer),
                 "create intermediate framebuffer");
        return framebuffer;
    };
    if (!p.blit_set)
        p.blit_set = p.allocate_descriptor_set();
    auto output = same_size ? p.output : p.shared->last_output.lock();
    if (!output || !output->matches(width, height))
    {
        output = std::make_shared<Impl::Attachments>();
        output->logical_width = width;
        output->logical_height = height;
        output->mask = create_image(p.ctx.device, p.ctx.physical_device, floor_power_two(width),
                                    floor_power_two(height), p.shared->mask_format, usage);
        output->mask_framebuffer = make_fb(output->mask, p.shared->mask_pass);
    }
    if (output->color.width < color_width)
    {
        // Create the replacement and its framebuffer before
        // changing a shared output so other peers remain usable on failure.
        auto color = create_image(p.ctx.device, p.ctx.physical_device, color_width, height,
                                  VK_FORMAT_R8G8B8A8_UNORM, usage);
        const auto fb = make_fb(color, p.shared->color_pass);
        output->release_color();
        output->color_framebuffer = fb;
        output->color = std::move(color);
    }
    p.shared->last_output = output;
    p.output = std::move(output);
    if (!same_size)
    {
        p.blit_width = 0;
        for (const auto& texture : p.textures)
            p.write_descriptor_set(texture.masked, texture.image->view, p.output->mask.view,
                                   p.shared->atlas_sampler);
    }
}

void Renderer::render(Target target, const View& view, TargetContents contents)
{
    if (contents != TargetContents::Clear && contents != TargetContents::Preserve)
        throw std::runtime_error("invalid target contents policy");
    if (target.width <= 0 || target.height <= 0)
        return;
    if (!target.commands || !target.framebuffer)
        throw std::runtime_error("invalid Vulkan output target");
    if (!std::isfinite(view.origin_x) || !std::isfinite(view.origin_y) ||
        !std::isfinite(view.scale) || view.scale <= 0 || !std::isfinite(view.alpha) ||
        view.alpha < 0 || view.alpha > 1 ||
        std::any_of(view.clear.begin(), view.clear.end(),
                    [](float v) { return !std::isfinite(v); }))
        throw std::runtime_error("invalid output view");
    auto& p = *impl_;
    const bool straight = p.composition == ColorComposition::ProtectedStraight;
    const bool grouped = p.composition == ColorComposition::PremultipliedGroup;
    const bool isolated = straight || (grouped && view.alpha < 1);
    auto* output = p.output.get();
    if ((straight || grouped) && (!output || !output->matches(target.width, target.height) ||
                                  (isolated && !output->color_framebuffer)))
        throw std::runtime_error("group composition requires explicit output resize");
    const bool top_left = target.origin == TargetOrigin::TopLeft;
    const auto target_clip = [&](Clip rect)
    {
        if (top_left)
            rect.y = target.height - rect.y - rect.height;
        return rect;
    };
    const auto cmd = target.commands;
    const Clip full{0, 0, target.width, target.height};
    const auto coverage = target_clip(clip(p.coverage, target, view));
    const Clip raster = isolated ? Clip{0, 0, output->color.width, target.height} : full;
    if (raster.width < target.width &&
        (view.scale != 1 || view.origin_x != static_cast<float>(target.width) * 0.5f ||
         coverage.x + coverage.width > raster.width))
        throw std::runtime_error("compact output requires a matching centered frame");
    const auto rect = [](Clip c)
    {
        return VkRect2D{
            {c.x, c.y},
            {static_cast<std::uint32_t>(c.width), static_cast<std::uint32_t>(c.height)}};
    };
    // A single revisioned, unmasked first layer can be replayed only where
    // this image was covered. Other layers always draw in full and in order.
    const bool restore_base = target.history && contents == TargetContents::Clear &&
                              p.composition == ColorComposition::PremultipliedOver &&
                              p.commands.size() == 1 && !p.commands.front().mask.valid() &&
                              p.prepared_revision && p.prepared_producer;
    const bool over_black = target.history && contents == TargetContents::Clear &&
                            view.clear == std::array<float, 4>{0, 0, 0, 1};
    const bool opaque_base = over_black && restore_base && p.base_quad && view.origin_x == 0 &&
                             view.origin_y == 0 && view.scale == 1 &&
                             p.coverage.right == static_cast<float>(target.width) &&
                             p.coverage.bottom == static_cast<float>(target.height);
    SurfaceHistory::Regions restore{};
    if (target.history)
    {
        if (restore_base)
        {
            const auto* texture = p.find_texture(p.commands.front().texture);
            if (!texture)
                throw std::runtime_error("prepared base texture is unavailable");
            restore = target.history->restore(target, view, p.prepared_revision,
                                              p.prepared_producer, texture->image);
        }
        else
        {
            if (contents == TargetContents::Clear)
                restore = target.history->restore(target, {0, 0, 1, view.clear}, 0, {}, {});
            target.history->cover_model(rect(coverage));
        }
    }
    const auto to_clip = [](VkRect2D area)
    {
        return Clip{area.offset.x, area.offset.y, static_cast<int>(area.extent.width),
                    static_cast<int>(area.extent.height)};
    };
    Clip scissor{-1, -1, 0, 0};
    const auto set_scissor = [&](Clip clip)
    {
        if (clip.x == scissor.x && clip.y == scissor.y && clip.width == scissor.width &&
            clip.height == scissor.height)
            return;
        scissor = clip;
        const auto area = rect(clip);
        vkCmdSetScissor(cmd, 0, 1, &area);
    };
    const auto begin = [&](VkRenderPass pass, VkFramebuffer fb, int width, int height, Clip area,
                           bool clear, std::array<float, 4> rgba)
    {
        VkRenderPassBeginInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        info.renderPass = pass;
        info.framebuffer = fb;
        info.renderArea.offset = {area.x, area.y};
        info.renderArea.extent = {static_cast<std::uint32_t>(area.width),
                                  static_cast<std::uint32_t>(area.height)};
        vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport viewport{};
        viewport.width = static_cast<float>(width);
        viewport.height = static_cast<float>(height);
        viewport.maxDepth = 1;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        // Clear/Preserve is an explicit operation; changing clearValueCount does
        // not alter the attachment's LOAD operation.
        if (clear)
        {
            VkClearAttachment attachment{};
            attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            std::copy(rgba.begin(), rgba.end(), attachment.clearValue.color.float32);
            VkClearRect rects[restore.size()]{{info.renderArea, 0, 1}, {info.renderArea, 0, 1}};
            std::uint32_t count = 1;
            if (target.history && fb == target.framebuffer)
            {
                count = 0;
                for (auto region : restore)
                    if (region.extent.width && region.extent.height)
                        rects[count++] = {region, 0, 1};
                if (!count)
                    return;
            }
            // A single full-surface clear on RADV/Raven 22.3 leaves isolated
            // bright edge pixels after blending on presentable BGRA images.
            // Two disjoint rectangles still clear every pixel in one command.
            if (top_left && fb == target.framebuffer && height > 1 && count == 1 &&
                rects[0].rect.extent.width == info.renderArea.extent.width &&
                rects[0].rect.extent.height == info.renderArea.extent.height)
            {
                rects[0].rect.extent.height /= 2;
                rects[1].rect.extent.height -= rects[0].rect.extent.height;
                rects[1].rect.offset.y += static_cast<std::int32_t>(rects[0].rect.extent.height);
                count = 2;
            }
            vkCmdClearAttachments(cmd, 1, &attachment, count, rects);
        }
    };
    if (isolated)
    {
        // A later peer can grow the shared colour image after our prepare.
        // A release during exclusive use resets our cached binding.
        if (p.blit_width != output->color.width)
        {
            p.write_descriptor_set(p.blit_set, output->color.view, output->color.view,
                                   p.shared->sampler);
            p.blit_width = output->color.width;
        }
        record_image_barrier(cmd, output->color.handle, output->color_layout,
                             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        output->color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        begin(p.shared->color_pass, output->color_framebuffer, target.width, target.height, raster,
              true, {});
    }
    else
        begin(p.shared->target_pass, target.framebuffer, target.width, target.height, full,
              contents == TargetContents::Clear && !opaque_base, view.clear);

    if (p.vbo.handle && p.ebo.handle)
    {
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &p.vbo.handle, &offset);
        vkCmdBindIndexBuffer(cmd, p.ebo.handle, 0, VK_INDEX_TYPE_UINT32);
    }
    PushConstants pc{};
    pc.output_size[0] = static_cast<float>(target.width);
    pc.output_size[1] = static_cast<float>(target.height);
    pc.origin_x = view.origin_x;
    pc.origin_y = view.origin_y;
    pc.scale = view.scale;
    pc.flip_x = view.flip_x ? 1 : 0;
    pc.projection[0] = 2 / static_cast<float>(target.width);
    const float y_scale = 2 / static_cast<float>(target.height);
    const float color_y = top_left && !isolated ? y_scale : -y_scale;
    pc.projection[1] = color_y;
    pc.global_alpha = isolated ? 1 : view.alpha;
    pc.over_black = opaque_base ? 1 : 0;
    const auto over = straight ? kStraightOver : (isolated ? kGroupOver : kPremultipliedOver);
    const auto multiply = isolated ? kMultiply : kTargetMultiply;
    // The mask and colour pipelines use the same layout. Track only commands
    // recorded by this render call. The final blit binds a different layout.
    PipelineIndex bound_pipeline = kPipelineCount;
    VkDescriptorSet bound_set = VK_NULL_HANDLE;
    PushConstants previous{};
    const auto draw_indexed =
        [&](const DrawCommand& draw, PipelineIndex pipeline, VkDescriptorSet set)
    {
        if (bound_pipeline != pipeline)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.shared->pipelines[pipeline]);
            bound_pipeline = pipeline;
        }
        if (bound_set != set)
        {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.shared->pipeline_layout,
                                    0, 1, &set, 0, nullptr);
            bound_set = set;
        }
        // output_size is positive, so the first draw always pushes the block.
        if (std::memcmp(&pc, &previous, sizeof(pc)) != 0)
        {
            vkCmdPushConstants(cmd, p.shared->pipeline_layout,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                               sizeof(pc), &pc);
            previous = pc;
        }
        vkCmdDrawIndexed(cmd, draw.index_count, 1, draw.first_index, 0, 0);
    };
    render::MaskBatch batch;
    const auto clip_for = [&](MaskId id)
    {
        const auto& bounds = p.mask_bounds[id.value - 1];
        const auto content = clip(bounds.content, target, view);
        return p.masks[id.value - 1].inverted
                   ? content
                   : intersect(clip(bounds.source, target, view), content);
    };
    const std::span<const DrawCommand> commands{p.commands};
    for (std::size_t pos = 0; pos < commands.size(); ++pos)
    {
        const auto& command = commands[pos];
        if (!command.index_count)
            continue;
        if (command.mask.valid())
        {
            const auto* slot = batch.find(command.mask);
            if (!slot)
            {
                const float mask_width = static_cast<float>(output->mask.width);
                const auto placement = mask_width <= p.shared->movable_mask_width
                                           ? render::MaskPlacement::Horizontal
                                           : render::MaskPlacement::Fixed;
                batch.build(commands.subspan(pos), target.width, target.height, output->mask.width,
                            output->mask.height, clip_for, placement);
                slot = &batch.slots().front();
                vkCmdEndRenderPass(cmd);
                record_image_barrier(cmd, output->mask.handle, output->mask_layout,
                                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                output->mask_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                begin(p.shared->mask_pass, output->mask_framebuffer, output->mask.width,
                      output->mask.height, mask_area(batch, output->mask), true, {});
                // Reuse the same bottom-up mask and guard texels on both outputs.
                pc.projection[1] = -y_scale;
                pc.use_mask = 0;
                int offset = 0;
                for (const auto& entry : batch.slots())
                {
                    if (offset != entry.offset_x)
                    {
                        offset = entry.offset_x;
                        const VkViewport viewport{static_cast<float>(offset),
                                                  0,
                                                  mask_width,
                                                  static_cast<float>(output->mask.height),
                                                  0,
                                                  1};
                        vkCmdSetViewport(cmd, 0, 1, &viewport);
                    }
                    set_scissor(entry.write);
                    pc.mask_write = entry.channel;
                    const auto& definition = p.masks[entry.id.value - 1];
                    for (std::uint32_t i = 0; i < definition.command_count; ++i)
                    {
                        const auto& draw = p.mask_commands[definition.first_command + i];
                        if (!draw.index_count)
                            continue;
                        const auto* texture = p.find_texture(draw.texture);
                        if (!texture)
                            throw std::runtime_error("prepared mask texture is unavailable");
                        pc.atlas_texels = texture->texel_transform;
                        // Never sample the mask while writing to it.
                        draw_indexed(draw, kMaskWrite, texture->unmasked);
                    }
                }
                vkCmdEndRenderPass(cmd);
                record_image_barrier(cmd, output->mask.handle, output->mask_layout,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                output->mask_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                pc.projection[1] = color_y;
                begin(isolated ? p.shared->color_pass : p.shared->target_pass,
                      isolated ? output->color_framebuffer : target.framebuffer, target.width,
                      target.height, raster, false, {});
            }
            set_scissor(isolated ? intersect(slot->content, raster) : target_clip(slot->content));
            // Mask width is a power of two. Integer texel offsets have
            // an exact representation in normalized coordinates.
            pc.mask_offset =
                static_cast<float>(slot->offset_x) / static_cast<float>(output->mask.width);
            pc.mask_write = 0;
            pc.use_mask = p.masks[command.mask.value - 1].inverted ? -slot->channel : slot->channel;
        }
        else
        {
            if (!restore_base)
                set_scissor(raster);
            pc.use_mask = 0;
        }
        const auto* texture = p.find_texture(command.texture);
        if (!texture)
            throw std::runtime_error("prepared draw texture is unavailable");
        pc.atlas_texels = texture->texel_transform;
        const auto set = command.mask.valid() ? texture->masked : texture->unmasked;
        if (straight && command.protection == ColorProtection::PreserveTranslucent)
        {
            pc.protection_pass = 1;
            pc.premultiply = 0;
            draw_indexed(command, kProtectionPass, set);
            pc.protection_pass = 0;
        }
        pc.premultiply = command.blend == BlendMode::Multiply || !straight ? 1 : 0;
        const auto pipeline = command.blend == BlendMode::Multiply ? multiply : over;
        if (restore_base)
        {
            for (auto region : restore)
            {
                if (!region.extent.width || !region.extent.height)
                    continue;
                set_scissor(to_clip(region));
                draw_indexed(command, pipeline, set);
            }
        }
        else
            draw_indexed(command, pipeline, set);
    }
    vkCmdEndRenderPass(cmd);
    if (isolated)
    {
        record_image_barrier(cmd, output->color.handle, output->color_layout,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        output->color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        // A composite over black can also erase old coverage inside the
        // cleared scratch image. Restore larger regions and UI damage with
        // the normal target clear, including after a change of model.
        auto area = rect(coverage);
        if (over_black &&
            static_cast<std::uint32_t>(restore[0].offset.x) + restore[0].extent.width <=
                static_cast<std::uint32_t>(raster.width))
        {
            SurfaceHistory::include(area, restore[0]);
            restore[0] = {};
        }
        begin(p.shared->target_pass, target.framebuffer, raster.width, target.height, full,
              contents == TargetContents::Clear, view.clear);
        set_scissor(to_clip(area));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.shared->pipelines[kBlit]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                p.shared->blit_pipeline_layout, 0, 1, &p.blit_set, 0, nullptr);
        const BlitConstants blit{view.alpha, grouped ? 1 : 0, top_left ? 1 : 0, over_black ? 1 : 0};
        vkCmdPushConstants(cmd, p.shared->blit_pipeline_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(blit), &blit);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
    }
}

std::string Renderer::diagnostics() const
{
    return "Vulkan 1.0 | " + impl_->shared->device_name;
}

} // namespace nekomote::render_vk
