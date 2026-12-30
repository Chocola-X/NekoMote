#include <nekomote/host_vulkan/host.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Fault injection only: no device, display, queue, or Vulkan driver is used.
 * Link wrapping keeps the real host failure/cleanup paths under test. */
enum Failure
{
    FAIL_NONE,
    FAIL_DEVICE_READ,
    FAIL_EXTENSION_COUNT,
    FAIL_EXTENSION_READ,
    FAIL_QUEUE_SUPPORT,
    FAIL_FORMAT_READ,
    FAIL_DEVICE_IDLE
};

static enum Failure failure;
static unsigned allocation_attempts;
static unsigned fail_allocation;
static unsigned live_allocations;
static void* allocations[16];
static VkResult present_result;
static VkRectLayerKHR observed_regions[NEKOMOTE_SURFACE_DAMAGE_REGIONS];
static uint32_t observed_count;
static unsigned present_calls;
static unsigned destroyed_framebuffers, destroyed_views;
static unsigned destroyed_surfaces, destroyed_swapchains, destroyed_semaphores;
static int failures;
static int multiple_devices;
static int reverse_devices;
static int cannot_present;
static int no_pci;
static int no_properties2;
PFN_vkVoidFunction __wrap_vkGetInstanceProcAddr(VkInstance instance, const char* name);

void* __real_malloc(size_t size);
void* __real_calloc(size_t count, size_t size);
void __real_free(void* pointer);
void* __wrap_malloc(size_t size);
void* __wrap_calloc(size_t count, size_t size);
void __wrap_free(void* pointer);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEnumeratePhysicalDevices(VkInstance instance,
                                                                 uint32_t* count,
                                                                 VkPhysicalDevice* devices);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice device, const char* layer, uint32_t* count, VkExtensionProperties* extensions);
VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice device, uint32_t* count, VkQueueFamilyProperties* queues);
VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice device, VkPhysicalDeviceProperties* properties);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice device,
                                                                           uint32_t family,
                                                                           VkSurfaceKHR surface,
                                                                           VkBool32* supported);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkDeviceWaitIdle(VkDevice device);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                      const VkAllocationCallbacks* allocator);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                        const VkAllocationCallbacks* allocator);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroySemaphore(VkDevice device, VkSemaphore semaphore,
                                                     const VkAllocationCallbacks* allocator);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyImageView(VkDevice device, VkImageView view,
                                                     const VkAllocationCallbacks* allocator);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
                                                       const VkAllocationCallbacks* allocator);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice device, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* capabilities);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t* count, VkSurfaceFormatKHR* formats);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueuePresentKHR(VkQueue queue,
                                                        const VkPresentInfoKHR* info);

static void* track(void* pointer)
{
    if (!pointer)
        return NULL;
    for (unsigned i = 0; i < sizeof(allocations) / sizeof(allocations[0]); ++i)
        if (!allocations[i])
        {
            allocations[i] = pointer;
            ++live_allocations;
            return pointer;
        }
    abort();
}

void* __wrap_malloc(size_t size)
{
    if (++allocation_attempts == fail_allocation)
        return NULL;
    return track(__real_malloc(size));
}

void* __wrap_calloc(size_t count, size_t size)
{
    if (++allocation_attempts == fail_allocation)
        return NULL;
    return track(__real_calloc(count, size));
}

void __wrap_free(void* pointer)
{
    if (pointer)
        for (unsigned i = 0; i < sizeof(allocations) / sizeof(allocations[0]); ++i)
            if (allocations[i] == pointer)
            {
                allocations[i] = NULL;
                --live_allocations;
                break;
            }
    __real_free(pointer);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEnumeratePhysicalDevices(VkInstance instance,
                                                                 uint32_t* count,
                                                                 VkPhysicalDevice* devices)
{
    (void)instance;
    *count = multiple_devices ? 2U : 1U;
    if (devices)
    {
        if (failure == FAIL_DEVICE_READ)
            return VK_INCOMPLETE;
        devices[0] = (VkPhysicalDevice)(uintptr_t)(reverse_devices ? 2 : 1);
        if (multiple_devices)
            devices[1] = (VkPhysicalDevice)(uintptr_t)(reverse_devices ? 1 : 2);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice device, const char* layer, uint32_t* count, VkExtensionProperties* extensions)
{
    (void)layer;
    const int incremental = device == (VkPhysicalDevice)(uintptr_t)2;
    *count = (multiple_devices && !no_pci ? 2U : 1U) + (incremental ? 1U : 0U);
    if (!extensions && failure == FAIL_EXTENSION_COUNT)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (extensions)
    {
        if (failure == FAIL_EXTENSION_READ)
            return VK_INCOMPLETE;
        memset(extensions, 0, sizeof(*extensions));
        strcpy(extensions[0].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (multiple_devices && !no_pci)
            strcpy(extensions[1].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
        if (incremental)
            strcpy(extensions[*count - 1].extensionName, VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice device, uint32_t* count, VkQueueFamilyProperties* queues)
{
    (void)device;
    *count = 1;
    if (queues)
    {
        memset(queues, 0, sizeof(*queues));
        queues[0].queueFlags = VK_QUEUE_GRAPHICS_BIT;
        queues[0].queueCount = 1;
    }
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice device, VkPhysicalDeviceProperties* properties)
{
    (void)device;
    memset(properties, 0, sizeof(*properties));
    strcpy(properties->deviceName, "same-model synthetic device");
    properties->deviceType = device == (VkPhysicalDevice)(uintptr_t)2
                                 ? VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                                 : VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice device,
                                                                           uint32_t family,
                                                                           VkSurfaceKHR surface,
                                                                           VkBool32* supported)
{
    (void)device;
    (void)family;
    (void)surface;
    *supported = cannot_present ? VK_FALSE : VK_TRUE;
    return failure == FAIL_QUEUE_SUPPORT ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkDeviceWaitIdle(VkDevice device)
{
    (void)device;
    return failure == FAIL_DEVICE_IDLE ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                      const VkAllocationCallbacks* allocator)
{
    (void)instance;
    (void)surface;
    (void)allocator;
    ++destroyed_surfaces;
}
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                        const VkAllocationCallbacks* allocator)
{
    (void)device;
    (void)swapchain;
    (void)allocator;
    ++destroyed_swapchains;
}
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroySemaphore(VkDevice device, VkSemaphore semaphore,
                                                     const VkAllocationCallbacks* allocator)
{
    (void)device;
    (void)semaphore;
    (void)allocator;
    ++destroyed_semaphores;
}
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyImageView(VkDevice device, VkImageView view,
                                                     const VkAllocationCallbacks* allocator)
{
    (void)device;
    (void)view;
    (void)allocator;
    ++destroyed_views;
}
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
                                                       const VkAllocationCallbacks* allocator)
{
    (void)device;
    (void)framebuffer;
    (void)allocator;
    ++destroyed_framebuffers;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice device, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* capabilities)
{
    (void)device;
    (void)surface;
    memset(capabilities, 0, sizeof(*capabilities));
    capabilities->supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    capabilities->currentExtent = (VkExtent2D){64, 64};
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t* count, VkSurfaceFormatKHR* formats)
{
    (void)device;
    (void)surface;
    *count = 1;
    if (formats)
        return failure == FAIL_FORMAT_READ ? VK_INCOMPLETE : VK_ERROR_INITIALIZATION_FAILED;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
{
    (void)queue;
    if (info->swapchainCount != 1 || info->waitSemaphoreCount != 1)
        abort();
    observed_count = 0;
    if (info->pNext)
    {
        const VkPresentRegionsKHR* hints = info->pNext;
        if (hints->sType != VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR || hints->swapchainCount != 1 ||
            !hints->pRegions)
            abort();
        const VkPresentRegionKHR* region = hints->pRegions;
        if (!region->rectangleCount || region->rectangleCount > NEKOMOTE_SURFACE_DAMAGE_REGIONS)
            abort();
        observed_count = region->rectangleCount;
        memcpy(observed_regions, region->pRectangles, observed_count * sizeof(*observed_regions));
    }
    ++present_calls;
    return present_result;
}

static VKAPI_ATTR void VKAPI_CALL pci_properties(VkPhysicalDevice device,
                                                 VkPhysicalDeviceProperties2* properties)
{
    VkPhysicalDevicePCIBusInfoPropertiesEXT* pci = properties->pNext;
    pci->pciDomain = 0;
    pci->pciBus = device == (VkPhysicalDevice)(uintptr_t)2 ? 3U : 0U;
    pci->pciDevice = device == (VkPhysicalDevice)(uintptr_t)2 ? 0U : 2U;
    pci->pciFunction = 0;
}

PFN_vkVoidFunction __wrap_vkGetInstanceProcAddr(VkInstance instance, const char* name)
{
    (void)instance;
    if (!no_properties2 && !strcmp(name, "vkGetPhysicalDeviceProperties2KHR"))
        return (PFN_vkVoidFunction)pci_properties;
    return NULL;
}

static void expect(int condition, const char* context)
{
    if (!condition)
    {
        fprintf(stderr, "FAIL: %s (injection=%d allocation=%u)\n", context, (int)failure,
                fail_allocation);
        ++failures;
    }
}

static void reset(enum Failure selected, unsigned allocation)
{
    expect(live_allocations == 0, "previous case released all host allocations");
    failure = selected;
    allocation_attempts = 0;
    fail_allocation = allocation;
}

static void selection_case(enum Failure selected, unsigned allocation)
{
    reset(selected, allocation);
    VkHostC host = {0};
    const VkSurfaceKHR surface = (VkSurfaceKHR)(uintptr_t)1;
    const int result = vk_host_c_select_device(&host, surface, NULL);
    expect(result == (selected == FAIL_NONE && !allocation ? 0 : -1),
           "selection reports injected error");
    const unsigned expected_attempts =
        allocation ? allocation
                   : (selected == FAIL_DEVICE_READ || selected == FAIL_EXTENSION_COUNT
                          ? 1U
                          : (selected == FAIL_EXTENSION_READ ? 2U : 3U));
    expect(allocation_attempts == expected_attempts, "selection reached intended failure branch");
    expect(host.surface == surface, "selection retains surface ownership even on failure");
    expect(live_allocations == 0, "selection releases all temporary allocations");
}

static void format_case(unsigned allocation)
{
    reset(FAIL_FORMAT_READ, allocation);
    VkHostC host = {0};
    host.device = (VkDevice)(uintptr_t)1;
    host.physical_device = (VkPhysicalDevice)(uintptr_t)2;
    host.surface = (VkSurfaceKHR)(uintptr_t)3;
    nekomote_vk_target target = {0};
    expect(vk_host_c_begin_frame(&host, 64, 64, 1, &target) == -1,
           "swapchain reports injected format error");
    expect(allocation_attempts == 1, "format failure reached format allocation/read branch");
    expect(live_allocations == 0, "format failure releases temporary array");
}

static void presentation_case(VkResult injected, int expected, int recreate)
{
    reset(FAIL_NONE, 0);
    VkHostC host = {0};
    VkHostSwapImage image = {0};
    host.swap_images = &image;
    host.present_frame = 1;
    present_result = injected;
    present_calls = 0;
    /* recording=0 models the already-submitted frame, bypassing GPU work. */
    expect(vk_host_c_present(&host, NULL) == expected,
           "present distinguishes accepted/retry/error");
    expect(present_calls == 1, "present reached injected queue result");
    expect(host.recreate == recreate, "present requests rebuild only when required");
    if (expected >= 0)
        expect(!host.present_frame, "accepted/retry result consumes present request");
    if (expected == 1)
    {
        expect(vk_host_c_present(&host, NULL) == 0,
               "retry cannot present the obsolete image twice");
        expect(present_calls == 1, "retry result clears obsolete present request");
    }
}

static void incremental_case(void)
{
    reset(FAIL_NONE, 0);
    VkHostC host = {0};
    VkHostSwapImage image = {0};
    host.swap_images = &image;
    host.requested_w = 64;
    host.requested_h = 48;
    host.direct_frame = 1;
    host.incremental_swapchain = 1;
    present_result = VK_SUCCESS;
    nekomote_surface_damage damage = {{{1, 4, 9, 7}, {0, 0, 0, 0}, {57, 40, 7, 8}}};
    host.present_frame = 1;
    expect(vk_host_c_present(&host, &damage) == 0 && !observed_count,
           "the first presentation updates the entire surface");
    host.present_frame = 1;
    expect(vk_host_c_present(&host, &damage) == 0 && observed_count == 2 &&
               observed_regions[0].offset.x == 1 && observed_regions[0].offset.y == 4 &&
               observed_regions[1].offset.x == 57 && observed_regions[1].offset.y == 40 &&
               observed_regions[1].extent.width == 7 && observed_regions[1].extent.height == 8 &&
               !observed_regions[0].layer && !observed_regions[1].layer,
           "present passes separated nonempty regions in physical coordinates");
    host.present_frame = 1;
    damage.regions[2].height++;
    expect(vk_host_c_present(&host, &damage) == 0 && !observed_count,
           "an out-of-bounds hint requests the complete image");
    host.present_frame = 1;
    damage.regions[2].height--;
    host.incremental_swapchain = 0;
    expect(vk_host_c_present(&host, &damage) == 0 && !observed_count,
           "direct presentation works without the optional extension");
    host.present_frame = 1;
    host.incremental_swapchain = 1;
    host.direct_frame = 0;
    expect(vk_host_c_present(&host, &damage) == 0 && !observed_count,
           "never forward unscaled regions to a blitted output");
}

static void pci_selection_case(const char* selector, uintptr_t expected)
{
    reset(FAIL_NONE, 0);
    VkHostC host = {0};
    host.instance = (VkInstance)(uintptr_t)1;
    const int result = vk_host_c_select_device(&host, (VkSurfaceKHR)(uintptr_t)1, selector);
    expect((result == 0) == (expected != 0), "PCI selection reports success only for target");
    expect(host.physical_device == (VkPhysicalDevice)expected,
           "PCI selection does not substitute another device");
    if (expected)
        expect(host.has_incremental_present == (expected == 2),
               "incremental presentation must belong to the selected device");
    expect(live_allocations == 0, "PCI selection frees all temporary allocations");
}

static void surface_replacement_case(enum Failure selected, int recording, int unsupported)
{
    reset(selected, 0);
    destroyed_framebuffers = destroyed_views = 0;
    destroyed_surfaces = destroyed_swapchains = destroyed_semaphores = 0;
    cannot_present = unsupported;
    VkHostC host = {0};
    host.instance = (VkInstance)(uintptr_t)1;
    host.device = (VkDevice)(uintptr_t)2;
    host.physical_device = (VkPhysicalDevice)(uintptr_t)3;
    host.surface = (VkSurfaceKHR)(uintptr_t)4;
    host.swapchain = (VkSwapchainKHR)(uintptr_t)5;
    host.output_image = (VkImage)(uintptr_t)6;
    host.recording = recording;
    host.pending = 1;
    host.swap_images = __wrap_calloc(2, sizeof(VkHostSwapImage));
    host.swap_images[0].finished = (VkSemaphore)(uintptr_t)7;
    host.swap_images[0].view = (VkImageView)(uintptr_t)9;
    host.swap_images[0].framebuffer = (VkFramebuffer)(uintptr_t)10;
    // A partial second image has a semaphore and view but no framebuffer.
    host.swap_images[1].finished = (VkSemaphore)(uintptr_t)11;
    host.swap_images[1].view = (VkImageView)(uintptr_t)12;
    host.swap_image_count = 2;
    const int success = selected == FAIL_NONE && !recording && !unsupported;
    expect(vk_host_c_replace_surface(&host, (VkSurfaceKHR)(uintptr_t)8) == (success ? 0 : -1),
           "replacement reports queue/idle/recording failures");
    expect(destroyed_surfaces == 1, "replacement releases exactly old or rejected surface");
    expect(host.surface == (VkSurfaceKHR)(uintptr_t)(success ? 8 : 4),
           "failed replacement retains old surface");
    expect(host.device == (VkDevice)(uintptr_t)2 && host.output_image == (VkImage)(uintptr_t)6,
           "replacement retains wallpaper device and target");
    expect(destroyed_swapchains == (success ? 1U : 0U) &&
               destroyed_semaphores == (success ? 2U : 0U) &&
               destroyed_framebuffers == (success ? 1U : 0U) &&
               destroyed_views == (success ? 2U : 0U),
           "only successful replacement retires presentation resources");
    if (success)
    {
        expect(host.swapchain == VK_NULL_HANDLE && host.swap_image_count == 0 && !host.pending,
               "replacement clears stale presentation state");
        expect(vk_host_c_replace_surface(&host, VK_NULL_HANDLE) == 0 && !host.surface,
               "NULL detaches surface while retaining selected device");
        expect(destroyed_surfaces == 2, "detached surface released once");
        nekomote_vk_target target = {0};
        expect(vk_host_c_begin_frame(&host, 64, 64, 1, &target) == -1,
               "detached output cannot start a presenting frame");
    }
    else
    {
        __wrap_free(host.swap_images);
    }
    cannot_present = 0;
    expect(live_allocations == 0, "surface cases release host arrays");
}

int main(void)
{
    surface_replacement_case(FAIL_NONE, 0, 0);
    surface_replacement_case(FAIL_QUEUE_SUPPORT, 0, 0);
    surface_replacement_case(FAIL_DEVICE_IDLE, 0, 0);
    surface_replacement_case(FAIL_NONE, 1, 0);
    surface_replacement_case(FAIL_NONE, 0, 1);
    selection_case(FAIL_NONE, 0);
    selection_case(FAIL_DEVICE_READ, 0);
    selection_case(FAIL_EXTENSION_COUNT, 0);
    selection_case(FAIL_EXTENSION_READ, 0);
    selection_case(FAIL_QUEUE_SUPPORT, 0);
    for (unsigned allocation = 1; allocation <= 3; ++allocation)
        selection_case(FAIL_NONE, allocation);
    format_case(0);
    format_case(1);
    incremental_case();
    presentation_case(VK_SUCCESS, 0, 0);
    presentation_case(VK_SUBOPTIMAL_KHR, 0, 1);
    presentation_case(VK_ERROR_OUT_OF_DATE_KHR, 1, 1);
    presentation_case(VK_ERROR_SURFACE_LOST_KHR, -1, 0);
    multiple_devices = 1;
    for (reverse_devices = 0; reverse_devices < 2; ++reverse_devices)
    {
        pci_selection_case(NULL, 2);
        pci_selection_case("pci:0000:00:02.0", 1);
        pci_selection_case("pci:0000:03:00.0", 2);
        pci_selection_case("pci:0000:04:00.0", 0);
    }
    pci_selection_case("pci:0000:03:00.8", 0);
    cannot_present = 1;
    pci_selection_case("pci:0000:00:02.0", 0);
    cannot_present = 0;
    no_pci = 1;
    pci_selection_case("pci:0000:00:02.0", 0);
    no_pci = 0;
    no_properties2 = 1;
    pci_selection_case("pci:0000:00:02.0", 0);
    if (failures)
        return EXIT_FAILURE;
    puts("host_vulkan synthetic failure paths passed (no GPU/display)");
    return EXIT_SUCCESS;
}
