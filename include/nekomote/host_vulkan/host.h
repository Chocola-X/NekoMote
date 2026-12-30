#ifndef NEKOMOTE_HOST_VULKAN_H
#define NEKOMOTE_HOST_VULKAN_H

#include <nekomote/abi.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

typedef struct
{
    VkImage image;
    VkImageView view;
    VkFramebuffer framebuffer;
    VkSemaphore finished;
    uint64_t last_present;
} VkHostSwapImage;

typedef enum
{
    VK_HOST_VALIDATION_ENVIRONMENT,
    VK_HOST_VALIDATION_DISABLED,
    VK_HOST_VALIDATION_REQUIRED
} VkHostValidation;

/* Shared Vulkan presentation host for standalone shells and the C ABI sample.
 * Zero-initialize before use. All calls belong to the shell's graphics thread.
 * Owns instance/device/surface/swapchain and one in-flight submission. Transfers
 * surface ownership on select_device, including failure. Call wait_ready before
 * ANY mutation of the borrowing wallpaper (input, resize, advance or resource
 * release). On failure, stop device work before destroying the wallpaper, then
 * destroy this host, then the native window/display. destroy accepts partial
 * initialization. Normal presentation never reads pixels back to the CPU.
 * NEKOMOTE_VK_VALIDATION=1 requires Khronos validation (diagnostics only). */
typedef struct
{
    /* Options set before create_instance. By default use FIFO and the
     * NEKOMOTE_VK_VALIDATION environment setting. */
    VkHostValidation validation;
    int measure_immediate;
    int capture_presentation;

    /* Public after create_device. Pass these to nekomote_wallpaper_create_vk. */
    VkInstance instance;
    VkDebugReportCallbackEXT debug_callback;
    uint32_t validation_errors;
    uint32_t validation_warnings;
    VkPhysicalDevice physical_device;
    VkDevice device;
    VkQueue graphics_queue;
    uint32_t graphics_family;
    VkFormat color_format;

    /* Internal */
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    int direct; /* Current swapchain supports rendering without scaling or conversion. */
    int readable;
    int direct_frame; /* This frame binds a swapchain image, not the offscreen image. */
    VkExtent2D extent;
    VkCommandPool command_pool;
    VkCommandBuffer commands;
    VkFence fence;
    VkSemaphore acquired;
    VkRenderPass render_pass;
    VkFramebuffer framebuffer;
    VkImage output_image;
    VkDeviceMemory output_memory;
    VkImageView output_view;
    int output_w, output_h;
    VkImageLayout output_layout;
    VkHostSwapImage* swap_images;
    uint32_t swap_image_count;
    uint32_t image_index;
    uint64_t present_count;
    uint32_t image_age;
    int pending;
    int recording;
    int present_frame;
    int has_incremental_present;
    int incremental_swapchain;
    int recreate;
    int requested_w, requested_h;
} VkHostC;

#ifdef __cplusplus
extern "C"
{
#endif

    /* Returns 0 on success, -1 on error (operation + VkResult to stderr).
     * Call destroy after any partial initialization failure. */
    int vk_host_c_create_instance(VkHostC* host, const char** extensions, uint32_t ext_count);
    /* Optional PCI identification requires KHR properties2 at instance creation.
     * Returns 1 if available, 0 if unsupported, -1 on enumeration failure. */
    int vk_host_c_supports_properties2(void);
    /* NULL/empty keeps default scoring. Explicit PCI identity must match exactly
     * and support graphics/presentation; no fallback. Takes surface ownership. */
    int vk_host_c_select_device(VkHostC* host, VkSurfaceKHR surface, const char* pci_selector);
    int vk_host_c_create_device(VkHostC* host);
    /* Lifecycle boundary only, with no frame recording. NULL detaches a lost
     * native output; a replacement must support the existing device/queue.
     * Takes a distinct replacement's ownership even on failure. Retains wallpaper/device
     * resources and the offscreen target; never silently switches GPUs. */
    int vk_host_c_replace_surface(VkHostC* host, VkSurfaceKHR replacement);

    /* Per-frame: begin returns a target for vk_host_c_bind_target. */
    int vk_host_c_wait_ready(VkHostC* host);
    int vk_host_c_begin_frame(VkHostC* host, int w, int h, int present,
                              nekomote_vk_target* out_target);
    /* Match the borrowed target's row order to the current presentation path. */
    static inline nekomote_error vk_host_c_bind_target(const VkHostC* host, nekomote_wallpaper* wp,
                                                       nekomote_vk_target target)
    {
        return host->direct_frame ? nekomote_wallpaper_set_vk_surface_target(
                                        wp, target, NEKOMOTE_VK_TOP_FIRST, host->image_age)
                                  : nekomote_wallpaper_set_vk_target(wp, target);
    }

    /* 0: presented/offscreen complete, 1: out-of-date (no commit; retry), -1: error.
     * Wayland callers must cancel an uncommitted frame callback on retry.
     * Optional hints must cover every change since the previous presentation.
     * Passing NULL always requests a full update. */
    int vk_host_c_present(VkHostC* host, const nekomote_surface_damage* damage);

    static inline int vk_host_c_present_wallpaper(VkHostC* host, const nekomote_wallpaper* wp)
    {
        if (!host->direct_frame || !host->incremental_swapchain)
            return vk_host_c_present(host, NULL);
        nekomote_surface_damage damage;
        if (nekomote_wallpaper_get_surface_damage(wp, &damage) != NEKOMOTE_OK)
            return -1;
        return vk_host_c_present(host, &damage);
    }

    /* Diagnostic only: w*h*4 bytes, top-left straight RGBA. A direct swapchain
     * capture requires TRANSFER_SRC and a recording frame. Present must still
     * follow if begin_frame requested presentation. */
    int vk_host_c_capture(VkHostC* host, int w, int h, uint8_t* pixels);

    void vk_host_c_destroy(VkHostC* host);

#ifdef __cplusplus
}
#endif

#endif
