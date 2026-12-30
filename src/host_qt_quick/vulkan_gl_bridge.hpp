#pragma once

#include <nekomote/abi.h>

#include <QSize>
#include <cstdint>
#include <memory>

namespace nekomote::qt_quick
{
// Owns a separate Vulkan 1.0 device and a GPU-only image shared with the current
// Qt OpenGL context. All methods and destruction require that same current
// context/thread. Destroy ABI wallpaper resources before destroying this bridge.
// Resource mutations require wait_ready(); it waits Vulkan work, not Qt sampling.
class VulkanGlBridge
{
  public:
    VulkanGlBridge();
    ~VulkanGlBridge();
    VulkanGlBridge(const VulkanGlBridge&) = delete;
    VulkanGlBridge& operator=(const VulkanGlBridge&) = delete;

    nekomote_vk_device_context device_context() const noexcept;
    void wait_ready();
    // Teardown-only drain before the ABI wallpaper releases Vulkan resources.
    void wait_noexcept() noexcept;
    struct Frame
    {
        nekomote_vk_target target;
        std::uint32_t image_age;
    };
    // Borrowed until present(). The host only reads the shared image.
    // Render the wallpaper once per frame, using bottom-first surface rows.
    Frame begin_frame(QSize size);
    // GL copies the changed regions to qt_fbo between external GPU semaphores.
    // Report age zero to the wallpaper when Qt replaces its copy of the image.
    void present(unsigned qt_fbo, const nekomote_surface_damage& damage);
    unsigned validation_errors() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace nekomote::qt_quick
