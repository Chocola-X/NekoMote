#pragma once

#include <nekomote/graphics_backend.hpp>

#include <cstdio>
#include <stdexcept>

namespace nekomote::host_gpu
{
struct GlRequest
{
    GraphicsBackend backend;
    int major, minor;
    bool es;
};

// Hosts own native handles. A failed attempt must release partial state.
// Once a context is selected, GPU identity and renderer errors are terminal.
template <typename Create>
GraphicsBackend create_gl_context(GraphicsBackend preference, Create create)
{
    constexpr GlRequest requests[] = {{GraphicsBackend::OpenGL33, 3, 3, false},
                                      {GraphicsBackend::Gles3, 3, 0, true},
                                      {GraphicsBackend::OpenGL2, 2, 0, false},
                                      {GraphicsBackend::Gles2, 2, 0, true}};
    for (auto request : requests)
    {
        if (preference != GraphicsBackend::OpenGL && preference != request.backend)
            continue;
        if (create(request))
            return request.backend;
        std::fprintf(stderr, "[host_gpu] context unavailable: %s\n", backend_name(request.backend));
    }
    throw std::runtime_error("cannot create requested GL context");
}
} // namespace nekomote::host_gpu
