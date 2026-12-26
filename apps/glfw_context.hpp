#pragma once

#include <nekomote/host_gpu/gl_context.hpp>

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

namespace nekomote::host_gpu
{
inline GLFWwindow* create_gl_window(GraphicsBackend preference, int width, int height,
                                    const char* title)
{
    GLFWwindow* window = nullptr;
    glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
    create_gl_context(
        preference,
        [&](GlRequest request)
        {
            glfwWindowHint(GLFW_CLIENT_API, request.es ? GLFW_OPENGL_ES_API : GLFW_OPENGL_API);
            glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, request.major);
            glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, request.minor);
            glfwWindowHint(GLFW_OPENGL_PROFILE, request.backend == GraphicsBackend::OpenGL33
                                                    ? GLFW_OPENGL_CORE_PROFILE
                                                    : GLFW_OPENGL_ANY_PROFILE);
            window = glfwCreateWindow(width, height, title, nullptr, nullptr);
            return window != nullptr;
        });
    return window;
}
} // namespace nekomote::host_gpu
