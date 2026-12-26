#pragma once

#include <initializer_list>
#include <optional>
#include <string_view>

namespace nekomote
{
// Launch preference. OpenGL negotiates GL contexts only, never Vulkan.
enum class GraphicsBackend
{
    OpenGL,
    OpenGL33,
    OpenGL2,
    Gles3,
    Gles2,
    Vulkan
};

constexpr const char* backend_name(GraphicsBackend backend) noexcept
{
    switch (backend)
    {
        case GraphicsBackend::OpenGL:
            return "opengl";
        case GraphicsBackend::OpenGL33:
            return "opengl33";
        case GraphicsBackend::OpenGL2:
            return "opengl2";
        case GraphicsBackend::Gles3:
            return "gles3";
        case GraphicsBackend::Gles2:
            return "gles2";
        case GraphicsBackend::Vulkan:
            return "vulkan";
    }
    return "";
}

constexpr std::optional<GraphicsBackend> graphics_backend(std::string_view name) noexcept
{
    for (auto backend :
         {GraphicsBackend::OpenGL, GraphicsBackend::OpenGL33, GraphicsBackend::OpenGL2,
          GraphicsBackend::Gles3, GraphicsBackend::Gles2, GraphicsBackend::Vulkan})
        if (name == backend_name(backend))
            return backend;
    return std::nullopt;
}
} // namespace nekomote
