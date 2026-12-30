#include <nekomote/host_vulkan/host.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_CHECK(op, msg)                                                                          \
    do                                                                                             \
    {                                                                                              \
        VkResult _r = (op);                                                                        \
        if (_r != VK_SUCCESS)                                                                      \
        {                                                                                          \
            fprintf(stderr, "[host_vulkan] %s: VkResult %d\n", msg, (int)_r);                      \
            return -1;                                                                             \
        }                                                                                          \
    } while (0)

static const uint64_t GPU_WAIT_NS = 5000000000ULL;

static uint32_t find_memory_type(VkPhysicalDevice pd, uint32_t filter, VkMemoryPropertyFlags props)
{
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(pd, &mem);
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
        if ((filter & (1u << i)) && (mem.memoryTypes[i].propertyFlags & props) == props)
            return i;
    fprintf(stderr, "[host_vulkan] no suitable memory type\n");
    return 0xFFFFFFFF;
}

static void record_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_l,
                           VkImageLayout new_l)
{
    VkPipelineStageFlags src_stage = 0, dst_stage = 0;
    VkAccessFlags src_access = 0, dst_access = 0;
    switch (old_l)
    {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            src_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            src_access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            /* The acquire semaphore covers the layout transition. */
            src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            break;
        default:
            break;
    }
    switch (new_l)
    {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dst_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            dst_access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            dst_access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            dst_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            break;
        default:
            break;
    }
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

static int create_framebuffer(VkHostC* h, VkImage image, uint32_t width, uint32_t height,
                              VkImageView* output_view, VkFramebuffer* framebuffer)
{
    VkImageViewCreateInfo view = {0};
    view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = h->color_format;
    view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view.subresourceRange.levelCount = 1;
    view.subresourceRange.layerCount = 1;
    VK_CHECK(vkCreateImageView(h->device, &view, NULL, output_view), "create output view");

    VkFramebufferCreateInfo fb = {0};
    fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb.renderPass = h->render_pass;
    fb.attachmentCount = 1;
    fb.pAttachments = output_view;
    fb.width = width;
    fb.height = height;
    fb.layers = 1;
    VK_CHECK(vkCreateFramebuffer(h->device, &fb, NULL, framebuffer), "create framebuffer");

    return 0;
}

static void destroy_output(VkHostC* h)
{
    if (h->framebuffer)
        vkDestroyFramebuffer(h->device, h->framebuffer, NULL);
    h->framebuffer = VK_NULL_HANDLE;

    if (h->output_view)
        vkDestroyImageView(h->device, h->output_view, NULL);
    if (h->output_image)
        vkDestroyImage(h->device, h->output_image, NULL);
    if (h->output_memory)
        vkFreeMemory(h->device, h->output_memory, NULL);
    h->output_view = VK_NULL_HANDLE;
    h->output_image = VK_NULL_HANDLE;
    h->output_memory = VK_NULL_HANDLE;

    h->output_w = h->output_h = 0;
}

static int create_output_image(VkHostC* h, int w, int hgt)
{
    destroy_output(h);
    VkImageCreateInfo img = {0};
    img.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img.imageType = VK_IMAGE_TYPE_2D;
    img.format = h->color_format;
    img.extent.width = (uint32_t)w;
    img.extent.height = (uint32_t)hgt;
    img.extent.depth = 1;
    img.mipLevels = 1;
    img.arrayLayers = 1;
    img.samples = VK_SAMPLE_COUNT_1_BIT;
    img.tiling = VK_IMAGE_TILING_OPTIMAL;
    img.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    img.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(h->device, &img, NULL, &h->output_image), "create output image");

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(h->device, h->output_image, &req);
    uint32_t mt = find_memory_type(h->physical_device, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFF)
        return -1;
    VkMemoryAllocateInfo alloc = {0};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = mt;
    VK_CHECK(vkAllocateMemory(h->device, &alloc, NULL, &h->output_memory), "alloc output memory");
    VK_CHECK(vkBindImageMemory(h->device, h->output_image, h->output_memory, 0), "bind output");

    if (create_framebuffer(h, h->output_image, (uint32_t)w, (uint32_t)hgt, &h->output_view,
                           &h->framebuffer) != 0)
        return -1;
    h->output_w = w;
    h->output_h = hgt;
    h->output_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 0;
}

static void destroy_swapchain(VkHostC* h)
{
    for (uint32_t i = 0; i < h->swap_image_count; ++i)
    {
        VkHostSwapImage* image = &h->swap_images[i];
        if (image->framebuffer)
            vkDestroyFramebuffer(h->device, image->framebuffer, NULL);
        if (image->view)
            vkDestroyImageView(h->device, image->view, NULL);
        if (image->finished)
            vkDestroySemaphore(h->device, image->finished, NULL);
    }
    free(h->swap_images);
    h->swap_images = NULL;
    h->swap_image_count = 0;
    h->present_count = 0;
    h->image_age = 0;
    h->direct = h->readable = h->direct_frame = h->incremental_swapchain = 0;
    if (h->swapchain)
        vkDestroySwapchainKHR(h->device, h->swapchain, NULL);
    h->swapchain = VK_NULL_HANDLE;
}

static int surface_format(VkHostC* h, VkSurfaceFormatKHR* result)
{
    uint32_t n = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(h->physical_device, h->surface, &n, NULL),
             "query surface formats");
    if (!n)
    {
        fprintf(stderr, "[host_vulkan] no surface formats\n");
        return -1;
    }
    VkSurfaceFormatKHR* formats = malloc(sizeof(VkSurfaceFormatKHR) * n);
    if (!formats)
    {
        fprintf(stderr, "[host_vulkan] alloc failed: surface formats\n");
        return -1;
    }
    const VkResult read_formats =
        vkGetPhysicalDeviceSurfaceFormatsKHR(h->physical_device, h->surface, &n, formats);
    if (read_formats != VK_SUCCESS || !n)
    {
        free(formats);
        fprintf(stderr, "[host_vulkan] read surface formats: VkResult %d\n", (int)read_formats);
        return -1;
    }
    VkSurfaceFormatKHR selected = formats[0];
    for (uint32_t i = 0; i < n; ++i)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM)
        {
            selected = formats[i];
            if (!h->color_format || selected.format == h->color_format)
                break;
        }
    free(formats);
    if (selected.format == VK_FORMAT_UNDEFINED)
        selected.format = h->color_format ? h->color_format : VK_FORMAT_B8G8R8A8_UNORM;
    if (selected.format != VK_FORMAT_B8G8R8A8_UNORM && selected.format != VK_FORMAT_R8G8B8A8_UNORM)
    {
        fprintf(stderr, "[host_vulkan] no UNORM presentation format\n");
        return -1;
    }
    *result = selected;
    return 0;
}

static int supports_immediate(VkHostC* h)
{
    uint32_t count = 0;
    VK_CHECK(
        vkGetPhysicalDeviceSurfacePresentModesKHR(h->physical_device, h->surface, &count, NULL),
        "query measurement present modes");
    VkPresentModeKHR* modes = calloc(count, sizeof(*modes));
    if (!modes)
        return -1;
    const VkResult r =
        vkGetPhysicalDeviceSurfacePresentModesKHR(h->physical_device, h->surface, &count, modes);
    int found = 0;
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i)
            if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
                found = 1;
    free(modes);
    if (!found)
    {
        fprintf(stderr, "[host_vulkan] measurement requires IMMEDIATE presentation (VkResult %d)\n",
                (int)r);
        return -1;
    }
    return 0;
}

static int create_swapchain(VkHostC* h, int w, int hgt)
{
    VK_CHECK(vkDeviceWaitIdle(h->device), "wait swapchain rebuild");
    h->pending = 0;

    destroy_swapchain(h);

    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(h->physical_device, h->surface, &caps),
             "query surface caps");
    h->extent = caps.currentExtent;
    if (h->extent.width == 0xFFFFFFFF || h->extent.height == 0xFFFFFFFF)
    {
        uint32_t cw = (uint32_t)w;
        uint32_t ch = (uint32_t)hgt;
        if (h->extent.width == 0xFFFFFFFF)
            h->extent.width = cw < caps.minImageExtent.width   ? caps.minImageExtent.width
                              : cw > caps.maxImageExtent.width ? caps.maxImageExtent.width
                                                               : cw;
        if (h->extent.height == 0xFFFFFFFF)
            h->extent.height = ch < caps.minImageExtent.height   ? caps.minImageExtent.height
                               : ch > caps.maxImageExtent.height ? caps.maxImageExtent.height
                                                                 : ch;
    }
    if (!h->extent.width || !h->extent.height)
    {
        fprintf(stderr, "[host_vulkan] surface unavailable\n");
        return -1;
    }

    VkSurfaceFormatKHR selected;
    if (surface_format(h, &selected) != 0)
        return -1;

    /* Keep the renderer's attachment format across resize and surface
     * replacement. Only a mismatched surface or extent needs a scaled blit. */
    h->readable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    h->direct = (!h->capture_presentation || h->readable) && selected.format == h->color_format &&
                h->extent.width == (uint32_t)w && h->extent.height == (uint32_t)hgt &&
                (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (!h->direct)
    {
        VkFormatProperties src, dst;
        vkGetPhysicalDeviceFormatProperties(h->physical_device, h->color_format, &src);
        vkGetPhysicalDeviceFormatProperties(h->physical_device, selected.format, &dst);
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
            !(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
            !(dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
        {
            fprintf(stderr, "[host_vulkan] cannot scale or convert presentation image\n");
            return -1;
        }
    }
    uint32_t image_count = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    if (caps.maxImageCount)
        image_count = image_count > caps.maxImageCount ? caps.maxImageCount : image_count;

    VkSwapchainCreateInfoKHR info = {0};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = h->surface;
    info.minImageCount = image_count;
    info.imageFormat = selected.format;
    info.imageColorSpace = selected.colorSpace;
    info.imageExtent = h->extent;
    info.imageArrayLayers = 1;
    info.imageUsage =
        h->direct ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (h->direct && h->readable)
        info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    // Present regions use the surface's transformed coordinate system.
    h->incremental_swapchain = h->has_incremental_present && h->direct &&
                               caps.currentTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alpha_modes[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR};
    for (size_t i = 0; i < sizeof(alpha_modes) / sizeof(alpha_modes[0]); ++i)
        if (caps.supportedCompositeAlpha & alpha_modes[i])
        {
            info.compositeAlpha = alpha_modes[i];
            break;
        }
    if (h->measure_immediate && supports_immediate(h) != 0)
        return -1;
    info.presentMode =
        h->measure_immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    /* Preserve even occluded pixels for the next acquisition and diagnostics. */
    info.clipped = VK_FALSE;
    VK_CHECK(vkCreateSwapchainKHR(h->device, &info, NULL, &h->swapchain), "create swapchain");

    uint32_t n = 0;
    VK_CHECK(vkGetSwapchainImagesKHR(h->device, h->swapchain, &n, NULL), "query swap images");
    if (!n)
        return -1;
    h->swap_images = calloc(n, sizeof(*h->swap_images));
    if (!h->swap_images)
        return -1;
    VkImage* handles = calloc(n, sizeof(*handles));
    if (!handles)
        return -1;
    const VkResult read = vkGetSwapchainImagesKHR(h->device, h->swapchain, &n, handles);
    if (read == VK_SUCCESS)
        for (uint32_t i = 0; i < n; ++i)
            h->swap_images[i].image = handles[i];
    free(handles);
    VK_CHECK(read, "read swap images");
    h->swap_image_count = n;
    for (uint32_t i = 0; i < n; ++i)
    {
        VkHostSwapImage* image = &h->swap_images[i];
        VkSemaphoreCreateInfo sem = {0};
        sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VK_CHECK(vkCreateSemaphore(h->device, &sem, NULL, &image->finished),
                 "create swap semaphore");
        if (h->direct && create_framebuffer(h, image->image, h->extent.width, h->extent.height,
                                            &image->view, &image->framebuffer) != 0)
            return -1;
    }
    h->requested_w = w;
    h->requested_h = hgt;
    h->recreate = 0;
    return 0;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL validation_report(VkDebugReportFlagsEXT flags,
                                                        VkDebugReportObjectTypeEXT object_type,
                                                        uint64_t object, size_t location,
                                                        int32_t message_code, const char* layer,
                                                        const char* message, void* userdata)
{
    (void)object_type;
    (void)object;
    (void)location;
    (void)message_code;
    VkHostC* h = userdata;
    if (flags & VK_DEBUG_REPORT_ERROR_BIT_EXT)
        __atomic_fetch_add(&h->validation_errors, 1U, __ATOMIC_RELAXED);
    else
        __atomic_fetch_add(&h->validation_warnings, 1U, __ATOMIC_RELAXED);
    fprintf(stderr, "[host_vulkan][validation] %s: %s\n", layer, message);
    return VK_FALSE;
}

int vk_host_c_supports_properties2(void)
{
    uint32_t count = 0;
    VK_CHECK(vkEnumerateInstanceExtensionProperties(NULL, &count, NULL),
             "enumerate instance extensions");
    VkExtensionProperties* extensions = calloc(count ? count : 1, sizeof(*extensions));
    if (!extensions)
        return -1;
    VkResult status = vkEnumerateInstanceExtensionProperties(NULL, &count, extensions);
    int found = 0;
    if (status == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i)
            if (!strcmp(extensions[i].extensionName,
                        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
                found = 1;
    free(extensions);
    if (status != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] read instance extensions: VkResult %d\n", (int)status);
        return -1;
    }
    return found;
}

static int read_pci(VkInstance instance, VkPhysicalDevice device, int supported, char out[32])
{
    if (!instance || !supported)
        return 0;
    PFN_vkGetPhysicalDeviceProperties2KHR query =
        (PFN_vkGetPhysicalDeviceProperties2KHR)vkGetInstanceProcAddr(
            instance, "vkGetPhysicalDeviceProperties2KHR");
    if (!query)
        return 0;
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
    VkPhysicalDeviceProperties2KHR properties = {0};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR;
    properties.pNext = &pci;
    query(device, &properties);
    snprintf(out, 32, "pci:%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice,
             pci.pciFunction);
    return 1;
}

static int valid_pci(const char* selector)
{
    unsigned domain, bus, device, function;
    char normalized[32];
    if (strlen(selector) != 16 ||
        sscanf(selector, "pci:%4x:%2x:%2x.%1x", &domain, &bus, &device, &function) != 4 ||
        domain > 0xffff || bus > 0xff || device > 31 || function > 7)
        return 0;
    snprintf(normalized, sizeof(normalized), "pci:%04x:%02x:%02x.%x", domain, bus, device,
             function);
    return !strcmp(selector, normalized);
}

int vk_host_c_create_instance(VkHostC* h, const char** extensions, uint32_t ext_count)
{
    const char* validation = h && h->validation == VK_HOST_VALIDATION_ENVIRONMENT
                                 ? getenv("NEKOMOTE_VK_VALIDATION")
                                 : NULL;
    const int enable_validation = (h && h->validation == VK_HOST_VALIDATION_REQUIRED) ||
                                  (validation && strcmp(validation, "1") == 0);
    if (!h || h->instance || (ext_count && !extensions) || ext_count > UINT32_MAX - 2 ||
        (validation && *validation && strcmp(validation, "0") && strcmp(validation, "1")))
    {
        fprintf(stderr, "[host_vulkan] invalid instance input or NEKOMOTE_VK_VALIDATION (0|1)\n");
        return -1;
    }
    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "NekoMote";
    app.pEngineName = "NekoMote";
    app.apiVersion = VK_API_VERSION_1_0;

    VkDebugReportCallbackCreateInfoEXT callback = {0};
    callback.sType = VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT;
    callback.flags = VK_DEBUG_REPORT_ERROR_BIT_EXT | VK_DEBUG_REPORT_WARNING_BIT_EXT |
                     VK_DEBUG_REPORT_PERFORMANCE_WARNING_BIT_EXT;
    callback.pfnCallback = validation_report;
    callback.pUserData = h;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    VkInstanceCreateInfo info = {0};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    const int properties2 = vk_host_c_supports_properties2();
    if (properties2 < 0)
        return -1;
    const char** enabled_extensions = calloc((size_t)ext_count + 2, sizeof(*enabled_extensions));
    if (!enabled_extensions)
        return -1;
    if (ext_count)
        memcpy(enabled_extensions, extensions, (size_t)ext_count * sizeof(*extensions));
    info.enabledExtensionCount = ext_count;
    info.ppEnabledExtensionNames = enabled_extensions;
    int already_properties2 = 0;
    for (uint32_t i = 0; i < ext_count; ++i)
        if (!strcmp(extensions[i], VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
            already_properties2 = 1;
    if (properties2 && !already_properties2)
        enabled_extensions[info.enabledExtensionCount++] =
            VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    if (enable_validation)
    {
        enabled_extensions[info.enabledExtensionCount++] = VK_EXT_DEBUG_REPORT_EXTENSION_NAME;
        info.enabledLayerCount = 1;
        info.ppEnabledLayerNames = &layer;
        info.pNext = &callback;
    }
    const VkResult result = vkCreateInstance(&info, NULL, &h->instance);
    free(enabled_extensions);
    if (result != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] create instance: VkResult %d%s\n", (int)result,
                enable_validation ? " (Khronos validation required)" : "");
        return -1;
    }
    if (enable_validation)
    {
        PFN_vkCreateDebugReportCallbackEXT create_callback =
            (PFN_vkCreateDebugReportCallbackEXT)vkGetInstanceProcAddr(
                h->instance, "vkCreateDebugReportCallbackEXT");
        if (!create_callback)
        {
            fprintf(stderr, "[host_vulkan] validation callback unavailable\n");
            return -1;
        }
        VK_CHECK(create_callback(h->instance, &callback, NULL, &h->debug_callback),
                 "create validation callback");
        fprintf(stderr, "[host_vulkan] Khronos validation enabled\n");
    }
    return 0;
}

int vk_host_c_select_device(VkHostC* h, VkSurfaceKHR surface, const char* pci_selector)
{
    if (!h)
        return -1;
    h->surface = surface;
    h->physical_device = VK_NULL_HANDLE;
    if (pci_selector && *pci_selector && !valid_pci(pci_selector))
    {
        fprintf(stderr, "[host_vulkan] invalid PCI selector: %s\n", pci_selector);
        return -1;
    }
    const int explicit_pci = pci_selector && *pci_selector;
    char selected_pci[32] = "unavailable";
    uint32_t count = 0;
    VkPhysicalDevice* devices = NULL;
    VkExtensionProperties* extensions = NULL;
    VkQueueFamilyProperties* queues = NULL;
    int result = -1;
#define SELECT_CHECK(op, message)                                                                  \
    do                                                                                             \
    {                                                                                              \
        const VkResult status = (op);                                                              \
        if (status != VK_SUCCESS)                                                                  \
        {                                                                                          \
            fprintf(stderr, "[host_vulkan] %s: VkResult %d\n", message, (int)status);              \
            goto cleanup;                                                                          \
        }                                                                                          \
    } while (0)
    SELECT_CHECK(vkEnumeratePhysicalDevices(h->instance, &count, NULL), "enumerate devices");
    if (!count)
        goto cleanup;
    devices = calloc(count, sizeof(*devices));
    if (!devices)
        goto cleanup;
    SELECT_CHECK(vkEnumeratePhysicalDevices(h->instance, &count, devices), "read devices");
    int best = -1;
    for (uint32_t d = 0; d < count; ++d)
    {
        uint32_t n = 0;
        SELECT_CHECK(vkEnumerateDeviceExtensionProperties(devices[d], NULL, &n, NULL),
                     "enumerate device extensions");
        if (!n)
            continue;
        extensions = calloc(n, sizeof(*extensions));
        if (!extensions)
            goto cleanup;
        SELECT_CHECK(vkEnumerateDeviceExtensionProperties(devices[d], NULL, &n, extensions),
                     "read device extensions");
        int has_swapchain = 0;
        int has_incremental = 0;
        int has_pci = 0;
        for (uint32_t i = 0; i < n; ++i)
        {
            if (strcmp(extensions[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                has_swapchain = 1;
            if (!strcmp(extensions[i].extensionName, VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME))
                has_incremental = 1;
            if (!strcmp(extensions[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME))
                has_pci = 1;
        }
        free(extensions);
        extensions = NULL;
        if (!has_swapchain)
            continue;
        char candidate_pci[32] = "unavailable";
        const int identified = read_pci(h->instance, devices[d], has_pci, candidate_pci);
        if (explicit_pci && (!identified || strcmp(pci_selector, candidate_pci)))
            continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[d], &n, NULL);
        if (!n)
            continue;
        queues = calloc(n, sizeof(*queues));
        if (!queues)
            goto cleanup;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[d], &n, queues);
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(devices[d], &properties);
        const int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                          : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                                                                                            : 1;
        for (uint32_t i = 0; i < n; ++i)
        {
            VkBool32 present = VK_FALSE;
            SELECT_CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(devices[d], i, surface, &present),
                         "query presentation queue");
            if ((queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present && score > best)
            {
                best = score;
                h->physical_device = devices[d];
                h->graphics_family = i;
                h->has_incremental_present = has_incremental;
                memcpy(selected_pci, candidate_pci, sizeof(selected_pci));
            }
        }
        free(queues);
        queues = NULL;
    }
    if (h->physical_device)
    {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(h->physical_device, &properties);
        fprintf(stderr, "[host_vulkan] Vulkan 1.0 device=%s id=%s\n", properties.deviceName,
                selected_pci);
        result = 0;
    }
cleanup:
    free(queues);
    free(extensions);
    free(devices);
    if (result)
    {
        h->physical_device = VK_NULL_HANDLE;
        fprintf(stderr, "[host_vulkan] cannot select graphics/present device%s%s%s\n",
                explicit_pci ? " for " : "", explicit_pci ? pci_selector : "",
                explicit_pci ? " (requires PCI identification and target surface support)" : "");
    }
#undef SELECT_CHECK
    return result;
}

int vk_host_c_create_device(VkHostC* h)
{
    VkSurfaceFormatKHR selected;
    if (surface_format(h, &selected) != 0)
        return -1;
    h->color_format = selected.format;
    float priority = 1;
    VkDeviceQueueCreateInfo queue = {0};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = h->graphics_family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    const char* extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                                VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME};
    VkDeviceCreateInfo info = {0};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = h->has_incremental_present ? 2U : 1U;
    info.ppEnabledExtensionNames = extensions;
    VK_CHECK(vkCreateDevice(h->physical_device, &info, NULL, &h->device), "create device");
    vkGetDeviceQueue(h->device, h->graphics_family, 0, &h->graphics_queue);

    VkCommandPoolCreateInfo pool = {0};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = h->graphics_family;
    VK_CHECK(vkCreateCommandPool(h->device, &pool, NULL, &h->command_pool), "create command pool");

    VkCommandBufferAllocateInfo cmd = {0};
    cmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmd.commandPool = h->command_pool;
    cmd.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(h->device, &cmd, &h->commands), "alloc commands");

    VkFenceCreateInfo fence = {0};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VK_CHECK(vkCreateFence(h->device, &fence, NULL, &h->fence), "create fence");

    VkSemaphoreCreateInfo sem = {0};
    sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VK_CHECK(vkCreateSemaphore(h->device, &sem, NULL, &h->acquired), "create acquire semaphore");

    /* Single LOAD/STORE attachment compatible with render_vk::Renderer. */
    VkAttachmentDescription attachment = {0};
    attachment.format = h->color_format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2] = {0};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    deps[0].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo rp = {0};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1;
    rp.pAttachments = &attachment;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    VK_CHECK(vkCreateRenderPass(h->device, &rp, NULL, &h->render_pass), "create render pass");
    return 0;
}

int vk_host_c_replace_surface(VkHostC* h, VkSurfaceKHR replacement)
{
    if (h->recording || h->present_frame || !h->device ||
        (replacement && replacement == h->surface))
    {
        fprintf(stderr, "[host_vulkan] replace surface requires an initialized, idle host\n");
        if (replacement && replacement != h->surface)
            vkDestroySurfaceKHR(h->instance, replacement, NULL);
        return -1;
    }
    if (replacement)
    {
        VkBool32 supported = VK_FALSE;
        const VkResult result = vkGetPhysicalDeviceSurfaceSupportKHR(
            h->physical_device, h->graphics_family, replacement, &supported);
        if (result != VK_SUCCESS || !supported)
        {
            fprintf(stderr, "[host_vulkan] replacement surface cannot use selected queue: %d\n",
                    (int)result);
            vkDestroySurfaceKHR(h->instance, replacement, NULL);
            return -1;
        }
    }
    const VkResult result = vkDeviceWaitIdle(h->device);
    if (result != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] wait for surface replacement: %d\n", (int)result);
        if (replacement)
            vkDestroySurfaceKHR(h->instance, replacement, NULL);
        return -1;
    }
    h->pending = 0;
    destroy_swapchain(h);
    if (h->surface)
        vkDestroySurfaceKHR(h->instance, h->surface, NULL);
    h->surface = replacement;
    h->recreate = 1;
    h->present_frame = 0;
    return 0;
}

int vk_host_c_wait_ready(VkHostC* h)
{
    if (h->pending)
    {
        VK_CHECK(vkWaitForFences(h->device, 1, &h->fence, VK_TRUE, GPU_WAIT_NS), "wait frame");
        h->pending = 0;
    }
    return 0;
}

static int begin_commands(VkHostC* h)
{
    VK_CHECK(vkResetCommandBuffer(h->commands, 0), "reset commands");
    VkCommandBufferBeginInfo begin = {0};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(h->commands, &begin), "begin commands");
    h->recording = 1;
    return 0;
}

int vk_host_c_begin_frame(VkHostC* h, int w, int hgt, int present, nekomote_vk_target* out_target)
{
    if (vk_host_c_wait_ready(h) != 0)
        return -1;
    if (h->recording || h->present_frame)
    {
        fprintf(stderr, "[host_vulkan] frame already recording or awaiting presentation\n");
        return -1;
    }
    if (!out_target || w <= 0 || hgt <= 0 || (present && !h->surface))
    {
        fprintf(stderr, "[host_vulkan] invalid frame size\n");
        return -1;
    }
    if (present && (h->recreate || !h->swapchain || w != h->requested_w || hgt != h->requested_h))
    {
        if (create_swapchain(h, w, hgt) != 0)
            return -1;
    }
    h->present_frame = present;
    if (present)
    {
        VkResult r = vkAcquireNextImageKHR(h->device, h->swapchain, GPU_WAIT_NS, h->acquired,
                                           VK_NULL_HANDLE, &h->image_index);
        if (r == VK_ERROR_OUT_OF_DATE_KHR)
        {
            if (create_swapchain(h, w, hgt) != 0)
                return -1;
            r = vkAcquireNextImageKHR(h->device, h->swapchain, GPU_WAIT_NS, h->acquired,
                                      VK_NULL_HANDLE, &h->image_index);
        }
        if (r == VK_SUBOPTIMAL_KHR)
            h->recreate = 1;
        else if (r != VK_SUCCESS)
        {
            fprintf(stderr, "[host_vulkan] acquire: VkResult %d\n", (int)r);
            return -1;
        }
    }
    h->direct_frame = present && h->direct;
    if (h->direct_frame)
    {
        if (h->output_image)
            destroy_output(h);
    }
    else if ((h->output_w != w || h->output_h != hgt) && create_output_image(h, w, hgt) != 0)
        return -1;
    if (begin_commands(h) != 0)
        return -1;

    out_target->commands = h->commands;
    if (h->direct_frame)
    {
        const VkHostSwapImage* image = &h->swap_images[h->image_index];
        const uint64_t age = h->present_count + 1 - image->last_present;
        h->image_age = image->last_present && age <= UINT32_MAX ? (uint32_t)age : 0;
        record_barrier(h->commands, image->image,
                       h->image_age ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        out_target->framebuffer = image->framebuffer;
    }
    else
    {
        record_barrier(h->commands, h->output_image, h->output_layout,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        h->output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        out_target->framebuffer = h->framebuffer;
    }
    out_target->width = w;
    out_target->height = hgt;
    return 0;
}

static void blit_to_surface(VkHostC* h, VkImage swap_image)
{
    record_barrier(h->commands, h->output_image, h->output_layout,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    record_barrier(h->commands, swap_image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit = {0};
    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.dstSubresource.layerCount = 1;
    blit.srcOffsets[0].x = 0;
    blit.srcOffsets[0].y = h->output_h;
    blit.srcOffsets[1].x = h->output_w;
    blit.srcOffsets[1].y = 0;
    blit.srcOffsets[1].z = 1;
    blit.dstOffsets[1].x = (int32_t)h->extent.width;
    blit.dstOffsets[1].y = (int32_t)h->extent.height;
    blit.dstOffsets[1].z = 1;
    vkCmdBlitImage(h->commands, h->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swap_image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    record_barrier(h->commands, swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    record_barrier(h->commands, h->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

static int submit(VkHostC* h)
{
    if (!h->recording)
        return 0;
    VkSemaphore finished = VK_NULL_HANDLE;
    if (h->present_frame)
    {
        const VkHostSwapImage* image = &h->swap_images[h->image_index];
        finished = image->finished;
        if (h->direct_frame)
            record_barrier(h->commands, image->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        else
            blit_to_surface(h, image->image);
    }
    VK_CHECK(vkEndCommandBuffer(h->commands), "end commands");
    /* The initial layout transition also waits for acquisition. */
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &h->commands;
    if (h->present_frame)
    {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &h->acquired;
        si.pWaitDstStageMask = &wait_stage;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &finished;
    }
    VK_CHECK(vkResetFences(h->device, 1, &h->fence), "reset fence");
    VK_CHECK(vkQueueSubmit(h->graphics_queue, 1, &si, h->fence), "submit");
    h->recording = 0;
    h->pending = 1;
    return 0;
}

static uint32_t present_rectangles(const VkHostC* h, const nekomote_surface_damage* damage,
                                   VkRectLayerKHR* rects)
{
    if (!h->incremental_swapchain || !h->direct_frame || !h->present_count || !damage)
        return 0;
    uint32_t used = 0;
    for (uint32_t i = 0; i < NEKOMOTE_SURFACE_DAMAGE_REGIONS; ++i)
    {
        const nekomote_surface_region r = damage->regions[i];
        if (!r.width || !r.height)
            continue;
        // Fall back to the complete image if a hint cannot be used.
        if (r.x < 0 || r.y < 0 || r.width < 0 || r.height < 0 || r.width > h->requested_w - r.x ||
            r.height > h->requested_h - r.y ||
            (r.width == h->requested_w && r.height == h->requested_h))
            return 0;
        rects[used++] = (VkRectLayerKHR){{r.x, r.y}, {(uint32_t)r.width, (uint32_t)r.height}, 0};
    }
    return used;
}

int vk_host_c_present(VkHostC* h, const nekomote_surface_damage* changes)
{
    if (submit(h) != 0)
        return -1;
    if (!h->present_frame)
        return 0;
    VkSemaphore finished = h->swap_images[h->image_index].finished;
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &finished;
    pi.swapchainCount = 1;
    pi.pSwapchains = &h->swapchain;
    pi.pImageIndices = &h->image_index;
    VkRectLayerKHR rects[NEKOMOTE_SURFACE_DAMAGE_REGIONS];
    const VkPresentRegionKHR damage = {present_rectangles(h, changes, rects), rects};
    const VkPresentRegionsKHR hints = {VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR, NULL, 1, &damage};
    if (damage.rectangleCount)
        pi.pNext = &hints;
    VkResult r = vkQueuePresentKHR(h->graphics_queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR)
    {
        h->recreate = 1;
        h->present_frame = 0;
        return 1;
    }
    if (r == VK_SUBOPTIMAL_KHR)
        h->recreate = 1;
    else if (r != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] present: VkResult %d\n", (int)r);
        return -1;
    }
    if (h->direct_frame)
        h->swap_images[h->image_index].last_present = ++h->present_count;
    h->present_frame = 0;
    return 0;
}

int vk_host_c_capture(VkHostC* h, int w, int hgt, uint8_t* pixels)
{
    const int width = h->direct_frame ? h->requested_w : h->output_w;
    const int height = h->direct_frame ? h->requested_h : h->output_h;
    if (!pixels || w <= 0 || hgt <= 0 || (size_t)w > SIZE_MAX / 4 / (size_t)hgt || w != width ||
        hgt != height)
    {
        fprintf(stderr, "[host_vulkan] capture size mismatch\n");
        return -1;
    }
    if (h->direct_frame && (!h->recording || !h->readable))
    {
        fprintf(stderr, "[host_vulkan] need a recording, readable swapchain for capture\n");
        return -1;
    }
    if (vk_host_c_wait_ready(h) != 0)
        return -1;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;

    int submitted = 0;
    int result = -1;
#define CAPTURE_CHECK(op, msg)                                                                     \
    do                                                                                             \
    {                                                                                              \
        VkResult capture_result = (op);                                                            \
        if (capture_result != VK_SUCCESS)                                                          \
        {                                                                                          \
            fprintf(stderr, "[host_vulkan] %s: VkResult %d\n", msg, (int)capture_result);          \
            goto cleanup;                                                                          \
        }                                                                                          \
    } while (0)
    size_t size = (size_t)w * (size_t)hgt * 4;
    VkBufferCreateInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CAPTURE_CHECK(vkCreateBuffer(h->device, &bi, NULL, &buffer), "create capture buffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(h->device, buffer, &req);
    uint32_t mt = find_memory_type(h->physical_device, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == 0xFFFFFFFF)
        goto cleanup;
    VkMemoryAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    CAPTURE_CHECK(vkAllocateMemory(h->device, &ai, NULL, &mem), "alloc capture memory");
    CAPTURE_CHECK(vkBindBufferMemory(h->device, buffer, mem, 0), "bind capture buffer");

    /* Append before the presentation transition, or use the idle frame
     * command buffer when reading an already submitted offscreen frame. */
    if (!h->recording && begin_commands(h) != 0)
        goto cleanup;
    const VkImage image = h->direct_frame ? h->swap_images[h->image_index].image : h->output_image;
    record_barrier(h->commands, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy = {0};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent.width = (uint32_t)w;
    copy.imageExtent.height = (uint32_t)hgt;
    copy.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(h->commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                           &copy);
    record_barrier(h->commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (submit(h) != 0)
        goto cleanup;
    submitted = 1;
    if (vk_host_c_wait_ready(h) != 0)
        goto cleanup;
    submitted = 0;

    void* mapped = NULL;
    CAPTURE_CHECK(vkMapMemory(h->device, mem, 0, size, 0, &mapped), "map capture");
    size_t stride = (size_t)w * 4;
    for (int y = 0; y < hgt; ++y)
    {
        const int source = h->direct_frame ? y : (hgt - 1 - y);
        memcpy(pixels + (size_t)y * stride, (const uint8_t*)mapped + (size_t)source * stride,
               stride);
    }
    vkUnmapMemory(h->device, mem);

    /* Unpremultiply alpha to match GL's PNG contract */
    for (size_t i = 0; i < size; i += 4)
    {
        if (h->color_format == VK_FORMAT_B8G8R8A8_UNORM)
        {
            const uint8_t blue = pixels[i];
            pixels[i] = pixels[i + 2];
            pixels[i + 2] = blue;
        }
        uint8_t a = pixels[i + 3];
        if (a)
            for (size_t c = 0; c < 3; ++c)
            {
                unsigned v = (unsigned)pixels[i + c] * 255U + a / 2U;
                v /= a;
                pixels[i + c] = (uint8_t)(v > 255U ? 255U : v);
            }
    }

    result = 0;
cleanup:
    // A timed out copy may still reference these resources. Stop their device
    // work before freeing them; do not treat timeout as completed submission.
    if (submitted)
        vkDeviceWaitIdle(h->device);
    if (buffer)
        vkDestroyBuffer(h->device, buffer, NULL);
    if (mem)
        vkFreeMemory(h->device, mem, NULL);
#undef CAPTURE_CHECK
    return result;
}

void vk_host_c_destroy(VkHostC* h)
{
    if (h->device)
        vkDeviceWaitIdle(h->device);
    h->pending = 0;
    destroy_output(h);
    destroy_swapchain(h);
    if (h->render_pass)
        vkDestroyRenderPass(h->device, h->render_pass, NULL);
    if (h->acquired)
        vkDestroySemaphore(h->device, h->acquired, NULL);
    if (h->fence)
        vkDestroyFence(h->device, h->fence, NULL);
    if (h->command_pool)
        vkDestroyCommandPool(h->device, h->command_pool, NULL);
    if (h->device)
        vkDestroyDevice(h->device, NULL);
    if (h->surface)
        vkDestroySurfaceKHR(h->instance, h->surface, NULL);
    if (h->debug_callback)
    {
        PFN_vkDestroyDebugReportCallbackEXT destroy_callback =
            (PFN_vkDestroyDebugReportCallbackEXT)vkGetInstanceProcAddr(
                h->instance, "vkDestroyDebugReportCallbackEXT");
        destroy_callback(h->instance, h->debug_callback, NULL);
        fprintf(stderr, "[host_vulkan] validation errors=%u warnings=%u\n", h->validation_errors,
                h->validation_warnings);
    }
    if (h->instance)
        vkDestroyInstance(h->instance, NULL);
    memset(h, 0, sizeof(*h));
}
