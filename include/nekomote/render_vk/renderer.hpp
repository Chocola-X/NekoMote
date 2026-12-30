#pragma once

#include <nekomote/image.hpp>
#include <nekomote/render_frame.hpp>
#include <nekomote/render_surface.hpp>

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace nekomote::render_vk
{

// Vulkan device context created and owned by the host. The renderer does not
// create or destroy instance/device; it only records commands and manages GPU
// resources on the provided device. Targets Vulkan 1.0 core for broad driver
// compatibility; no 1.1+ features are used.
struct DeviceContext
{
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue graphics_queue{VK_NULL_HANDLE};
    std::uint32_t graphics_queue_family{0};
    VkFormat color_format{VK_FORMAT_R8G8B8A8_UNORM};
};

// Host owns a single in-flight submission. Before prepare/resource mutation it
// waits for the preceding submission. render only records into commands; it
// never submits or owns presentation synchronization. The target is already in
// COLOR_ATTACHMENT_OPTIMAL; a compatible single-color LOAD/STORE pass is used.
// BottomLeft preserves GL raster rounding in shared/offscreen images. TopLeft
// draws directly into a native display target. Scratch attachments always use
// BottomLeft, independently of the target.
// All renderer resources must be destroyed before the host device.
using render::Capacity;
using render::SurfaceHistory;
using render::TargetContents;
using render::TargetOrigin;
using render::View;

struct Target
{
    VkCommandBuffer commands{VK_NULL_HANDLE};
    VkFramebuffer framebuffer{VK_NULL_HANDLE};
    int width{0}, height{0};
    TargetOrigin origin{TargetOrigin::BottomLeft};
    SurfaceHistory* history{nullptr}; // Borrowed for this frame, see SurfaceHistory::attach.
    std::uint64_t image_key() const noexcept
    {
        // Non-dispatchable handles are 64-bit, pointer or integer.
        return reinterpret_cast<std::uint64_t>(framebuffer);
    }
};

class Renderer
{
  public:
    explicit Renderer(const DeviceContext& ctx);
    ~Renderer();
    Renderer(Renderer&&) noexcept;
    Renderer& operator=(Renderer&&) noexcept;
    // Peers share pipelines and may reuse same-size scratch attachments.
    // Geometry and texture bindings stay local. Complete preparation and
    // resource changes for all peers before recording the first peer. A
    // shared colour attachment may grow. Record peers serially and submit
    // in recording order on the same graphics queue, with one submission in
    // flight. The source may die first. Destroy all peers before the device.
    Renderer create_peer() const;
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void reserve(Capacity capacity);
    void upload_texture(TextureId id, ImageViewRgba8 image, TextureRegion region = {});
    // Retain an immutable image from the same peer family under a local ID.
    // Counts against reserve(). The source remains usable and may die first.
    void retain_texture(const Renderer& peer, TextureId source, TextureId destination);
    void prepare(RenderFrame frame);
    // Combined preparation and resize for a horizontally centered, unit-scale
    // view (either mirror direction). Recheck every frame. A compact colour
    // image grows on demand. Use resize_output for unrestricted views.
    // Unit permits omission of the group colour attachment. Prepare again
    // with Variable before applying a fade. ProtectedStraight always isolates.
    void prepare_centered(RenderFrame frame, int width, int height,
                          GroupAlpha alpha = GroupAlpha::Variable);
    // Explicit resource-retirement boundary after a successful prepare, before
    // render. Keeps textures referenced by normal or mask commands in that
    // prepared frame; drops the other local bindings. Shared images survive
    // while another peer retains them. Uses the same context/thread and
    // completion contract as prepare. No allocation; returns bindings dropped.
    std::size_t release_unused_textures();
    void resize_output(int width, int height);
    void render(Target target, const View& view, TargetContents contents = TargetContents::Clear);
    std::string diagnostics() const;

  private:
    void resize_intermediates(int width, int height, int color_width);
    struct Impl;
    explicit Renderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace nekomote::render_vk
