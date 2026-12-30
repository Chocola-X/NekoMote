#pragma once

#include <nekomote/render_vk/renderer.hpp>

#include <nekomote/host_vulkan/host.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

#include "vk_util.hpp"

namespace nekomote::player
{
enum class ValidationPolicy
{
    Disabled,
    IfAvailable,
    Required
};
#ifdef NDEBUG
inline constexpr auto kDefaultValidationPolicy = ValidationPolicy::Disabled;
#else
inline constexpr auto kDefaultValidationPolicy = ValidationPolicy::IfAvailable;
#endif
enum class PresentationPolicy
{
    Synchronized,
    SynchronizedCapture,
    ApplicationPacedMeasurement
};
// This host owns device/presentation and the sole frame submission. Backend
// resources borrow the device and command buffer; destroy them after wait_ready
// and before this host. A single in-flight frame keeps shared CPU/GPU ownership
// explicit; presentation semaphores are owned per swapchain image.
class VkHost
{
  public:
    explicit VkHost(PresentationPolicy policy = PresentationPolicy::Synchronized)
    {
        host_.measure_immediate = policy == PresentationPolicy::ApplicationPacedMeasurement;
        host_.capture_presentation = policy == PresentationPolicy::SynchronizedCapture;
    }
    VkHost(const VkHost&) = delete;
    VkHost& operator=(const VkHost&) = delete;
    ~VkHost()
    {
        vk_host_c_destroy(&host_);
    }

    VkInstance instance() const noexcept
    {
        return host_.instance;
    }
    bool validation_enabled() const noexcept
    {
        return host_.debug_callback != VK_NULL_HANDLE;
    }
    std::uint32_t validation_errors() const noexcept
    {
        return __atomic_load_n(&host_.validation_errors, __ATOMIC_RELAXED);
    }
    bool can_capture() const noexcept
    {
        return !host_.direct_frame || (host_.readable && host_.recording);
    }

    void create_instance(std::vector<const char*> extensions,
                         ValidationPolicy policy = kDefaultValidationPolicy)
    {
        if (extensions.size() > std::numeric_limits<std::uint32_t>::max())
            throw std::runtime_error("too many Vulkan extensions");
        if (policy == ValidationPolicy::IfAvailable)
        {
            std::uint32_t count = 0;
            render_vk::check_vk(vkEnumerateInstanceLayerProperties(&count, nullptr),
                                "enumerate layers");
            std::vector<VkLayerProperties> layers(count);
            render_vk::check_vk(vkEnumerateInstanceLayerProperties(&count, layers.data()),
                                "read layers");
            const bool available =
                std::any_of(layers.begin(), layers.end(),
                            [](const auto& l) {
                                return std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0;
                            });
            policy = available ? ValidationPolicy::Required : ValidationPolicy::Disabled;
        }
        host_.validation = policy == ValidationPolicy::Required ? VK_HOST_VALIDATION_REQUIRED
                                                                : VK_HOST_VALIDATION_DISABLED;
        if (vk_host_c_create_instance(&host_, extensions.data(),
                                      static_cast<std::uint32_t>(extensions.size())) != 0)
            throw std::runtime_error("cannot create Vulkan instance");
    }

    void select_physical_device(VkSurfaceKHR owned_surface, const char* pci_selector = nullptr)
    {
        if (vk_host_c_select_device(&host_, owned_surface, pci_selector) != 0)
            throw std::runtime_error("cannot select requested Vulkan graphics/presentation device");
    }

    void create_device()
    {
        if (vk_host_c_create_device(&host_) != 0)
            throw std::runtime_error("cannot create Vulkan presentation device");
    }

    render_vk::DeviceContext context() const
    {
        return {host_.instance,       host_.physical_device, host_.device,
                host_.graphics_queue, host_.graphics_family, host_.color_format};
    }

    void wait_ready()
    {
        if (vk_host_c_wait_ready(&host_) != 0)
            throw std::runtime_error("cannot wait for Vulkan frame");
    }
    void wait_noexcept() noexcept
    {
        if (host_.device)
            vkDeviceWaitIdle(host_.device);
        host_.pending = false;
    }
    render_vk::Target begin_frame(int width, int height, bool present)
    {
        nekomote_vk_target target{};
        if (vk_host_c_begin_frame(&host_, width, height, present, &target) != 0)
            throw std::runtime_error("cannot begin Vulkan frame");
        render_vk::Target result{static_cast<VkCommandBuffer>(target.commands),
                                 static_cast<VkFramebuffer>(target.framebuffer), width, height};
        if (host_.direct_frame)
        {
            result.origin = render_vk::TargetOrigin::TopLeft;
            history_.attach(result, host_.image_age);
        }
        return result;
    }
    bool present()
    {
        const auto regions =
            host_.direct_frame && host_.incremental_swapchain ? history_.damage() : std::nullopt;
        nekomote_vk_damage damage{};
        if (regions)
        {
            static_assert(NEKOMOTE_VK_DAMAGE_REGIONS ==
                          render_vk::SurfaceHistory::Regions{}.size());
            for (std::size_t i = 0; i < regions->size(); ++i)
            {
                const auto& r = (*regions)[i];
                damage.regions[i] = {r.offset.x, r.offset.y, static_cast<int>(r.extent.width),
                                     static_cast<int>(r.extent.height)};
            }
        }
        const int result = vk_host_c_present(&host_, regions ? &damage : nullptr);
        if (result < 0)
            throw std::runtime_error("cannot present Vulkan frame");
        return result == 0;
    }
    ImageRgba8 capture(int width, int height)
    {
        ImageRgba8 result;
        const int w = host_.direct_frame ? host_.requested_w : host_.output_w;
        const int h = host_.direct_frame ? host_.requested_h : host_.output_h;
        if (width != w || height != h || width <= 0 || height <= 0 ||
            static_cast<std::size_t>(width) >
                result.pixels.max_size() / 4 / static_cast<std::size_t>(height))
            throw std::runtime_error("invalid Vulkan capture size");
        result.width = width;
        result.height = height;
        result.pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                             4);
        if (vk_host_c_capture(&host_, width, height, result.pixels.data()) != 0)
            throw std::runtime_error("cannot capture Vulkan frame");
        return result;
    }

  private:
    VkHostC host_{};
    render_vk::SurfaceHistory history_;
};

struct VkCompletionGuard
{
    VkHost* host{nullptr};
    ~VkCompletionGuard()
    {
        if (host)
            host->wait_noexcept();
    }
};
} // namespace nekomote::player
