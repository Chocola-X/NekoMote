#pragma once

#include <glad/gl.h>

#include <cstring>

namespace nekomote::render_gl
{
// Resolve the dialect only at initialization, with the owning context current.
enum class ShaderApi
{
    Desktop,
    Gl2,
    Es2,
    Es3
};

inline bool legacy_shader(ShaderApi api)
{
    return api == ShaderApi::Gl2 || api == ShaderApi::Es2;
}

inline ShaderApi shader_api()
{
    const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    if (!version || std::strncmp(version, "OpenGL ES", 9) != 0)
        return GLAD_GL_VERSION_3_3 ? ShaderApi::Desktop : ShaderApi::Gl2;
    return std::strncmp(version, "OpenGL ES 2.", 12) == 0 ? ShaderApi::Es2 : ShaderApi::Es3;
}

inline void set_shader_source(GLuint shader, const char* body)
{
    const auto api = shader_api();
    const char* version = api == ShaderApi::Desktop ? "#version 330 core\n"
                          : api == ShaderApi::Gl2   ? "#version 110\n"
                          : api == ShaderApi::Es2   ? "#version 100\n"
                                                    : "#version 300 es\n";
    // GLSL 1.10 and ES 1.00 use link-time attribute bindings and a built-in color output.
    constexpr const char* declarations = R"(
#ifdef GL_ES
precision highp float;
precision highp int;
precision highp sampler2D;
#endif
#if __VERSION__ < 130
#define ATTR(n) attribute
#define VERT_OUT varying
#define FRAG_IN varying
#define FRAG_OUT
#define frag gl_FragColor
#define SAMPLE texture2D
#else
#define ATTR(n) layout(location=n) in
#define VERT_OUT out
#define FRAG_IN in
#define FRAG_OUT out vec4 frag;
#define SAMPLE texture
#endif
)";
    const char* sources[] = {version, declarations, body};
    glShaderSource(shader, 3, sources, nullptr);
}
} // namespace nekomote::render_gl
