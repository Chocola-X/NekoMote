#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <cstdint>
#include <string_view>

namespace nekomote::host_gpu
{
inline bool egl_extension(EGLDisplay display, std::string_view name) noexcept
{
    const auto* extensions =
        display == EGL_NO_DISPLAY ? nullptr : eglQueryString(display, EGL_EXTENSIONS);
    std::string_view names = extensions ? extensions : "";
    while (!names.empty())
    {
        const auto end = names.find(' ');
        if (names.substr(0, end) == name)
            return true;
        if (end == std::string_view::npos)
            break;
        names.remove_prefix(end + 1);
    }
    return false;
}
inline bool supports_buffer_age(EGLDisplay display) noexcept
{
    return egl_extension(display, "EGL_EXT_buffer_age");
}

// Query the acquired draw buffer before the first draw to the window.
// A missing or discarded buffer always needs a full redraw.
inline std::uint32_t buffer_age(EGLDisplay display, EGLSurface surface) noexcept
{
    EGLint age{};
    if (surface == EGL_NO_SURFACE || !eglQuerySurface(display, surface, EGL_BUFFER_AGE_EXT, &age) ||
        age <= 0)
        return 0;
    return static_cast<std::uint32_t>(age);
}
} // namespace nekomote::host_gpu
