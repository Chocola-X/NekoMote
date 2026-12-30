#include <nekomote/render_gl/renderer.hpp>

#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include "frame_validation.hpp"
#include "mask_batch.hpp"
#include "shader_source.hpp"

namespace nekomote::render_gl
{
namespace
{
// Qt resets its 2D bindings after our pass. Preserve the additional rectangle
// namespace ourselves, including on upload/render failure, so the host does
// not need to know which atlas sampling representation we use.
struct RectangleBinding
{
    GLint active{GL_TEXTURE0}, previous{0};
    bool enabled;
    explicit RectangleBinding(GLenum atlas_target) : enabled(atlas_target == GL_TEXTURE_RECTANGLE)
    {
        if (!enabled)
            return;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previous);
    }
    ~RectangleBinding()
    {
        if (!enabled)
            return;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_RECTANGLE, static_cast<GLuint>(previous));
        glActiveTexture(static_cast<GLenum>(active));
    }
};
constexpr const char* kVertexShader = R"(ATTR(0) vec2 position;
ATTR(1) vec2 uv;
ATTR(2) vec4 color;
uniform vec2 output_size;
uniform vec3 view;
uniform int flip_x;
uniform vec2 projection;
VERT_OUT vec2 texture_uv;
VERT_OUT vec4 vertex_color;
void main() {
    vec2 centered=position*view.z+(view.xy-output_size*0.5);
    if (flip_x != 0) centered.x=-centered.x;
    gl_Position=vec4(centered*projection,0.0,1.0);
    texture_uv=uv;
    vertex_color=color;
})";
constexpr const char* kFragmentShader = R"(FRAG_IN vec2 texture_uv;
FRAG_IN vec4 vertex_color;
#if defined(GL_ES) || __VERSION__ < 130
uniform sampler2D atlas;
uniform vec2 atlas_extent;
#if __VERSION__ < 130
uniform vec2 atlas_storage;
#endif
#else
uniform sampler2DRect atlas;
#endif
uniform vec4 atlas_texels;
uniform int premultiply;
uniform int protection_pass;
uniform int mask_write;
uniform int use_mask;
uniform sampler2D alpha_mask;
uniform vec3 mask_view; // output size in pixels, then normalized X offset
uniform float global_alpha;
FRAG_OUT
void main() {
    vec2 texels=texture_uv*atlas_texels.xy+atlas_texels.zw;
#if defined(GL_ES) || __VERSION__ < 130
    // Binary scaling preserves the original texel position without a
    // rectangle sampler. Clamp to the uploaded crop, excluding storage padding.
#if __VERSION__ >= 130
    vec2 atlas_storage=vec2(textureSize(atlas,0));
#endif
    vec4 sampled=SAMPLE(atlas,clamp(texels,vec2(0.5),atlas_extent-vec2(0.5)) /
                                atlas_storage);
#else
    vec4 sampled=SAMPLE(atlas,texels);
#endif
    if (mask_write != 0) {
        frag=vec4(mask_write==2 ? sampled.a : 0.0, mask_write==1 ? sampled.a : 0.0,
                  mask_write==3 ? sampled.a : 0.0, 0.0);
        return;
    }
    vec4 color=sampled*vertex_color;
    color.a*=global_alpha;
    if (use_mask != 0) {
        // Normalize before adding the offset to preserve sub-texel rounding.
        vec2 mask_uv=gl_FragCoord.xy/mask_view.xy;
        mask_uv.x+=mask_view.z;
        vec3 m=SAMPLE(alpha_mask,mask_uv).rgb;
        int channel = use_mask < 0 ? -use_mask : use_mask;
        float coverage = channel == 1 ? m.g : (channel == 2 ? m.r : m.b);
        color.a *= use_mask < 0 ? 1.0 - coverage : coverage;
    }
    if (protection_pass != 0 && color.a < 0.0000001) discard;
    // A full base over opaque black yields premultiplied RGB and alpha 1.
    frag=vec4(premultiply != 0 ? color.rgb*color.a : color.rgb,premultiply == 2 ? 1.0 : color.a);
})";
constexpr const char* kBlitVertex = R"(
#if __VERSION__ < 130
attribute vec2 position;
#endif
VERT_OUT vec2 texture_uv;
void main() {
#if __VERSION__ < 130
    vec2 p=position;
#else
    vec2 p=vec2((gl_VertexID << 1) & 2,gl_VertexID & 2);
#endif
    texture_uv=p;
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
})";
constexpr const char* kBlitFragment = R"(FRAG_IN vec2 texture_uv;
uniform sampler2D scene;
uniform int premultiplied;
uniform float global_alpha;
FRAG_OUT
void main() {
    vec4 c=SAMPLE(scene,texture_uv);
    if (premultiplied != 0) {
        frag=c*global_alpha;
        return;
    }
    c.a*=global_alpha;
    if(c.a<=0.003) discard;
    frag=vec4(c.rgb*c.a,c.a);
})";
struct Shader
{
    GLuint handle;
    explicit Shader(GLenum type) : handle(glCreateShader(type))
    {
    }
    ~Shader()
    {
        if (handle)
            glDeleteShader(handle);
    }
    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;
    void compile(const char* source)
    {
        set_shader_source(handle, source);
        glCompileShader(handle);
        GLint ok = 0;
        glGetShaderiv(handle, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[2048]{};
            glGetShaderInfoLog(handle, 2048, nullptr, log);
            throw std::runtime_error(log);
        }
    }
};
GLuint link_program(const char* vertex_source, const char* fragment_source)
{
    Shader vertex(GL_VERTEX_SHADER), fragment(GL_FRAGMENT_SHADER);
    vertex.compile(vertex_source);
    fragment.compile(fragment_source);
    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex.handle);
    glAttachShader(program, fragment.handle);
    glBindAttribLocation(program, 0, "position");
    glBindAttribLocation(program, 1, "uv");
    glBindAttribLocation(program, 2, "color");
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[2048]{};
        glGetProgramInfoLog(program, 2048, nullptr, log);
        glDeleteProgram(program);
        throw std::runtime_error(log);
    }
    return program;
}
struct Intermediate
{
    GLuint framebuffer{0}, texture{0};
    int width{0}, height{0};
    ~Intermediate()
    {
        if (framebuffer)
            glDeleteFramebuffers(1, &framebuffer);
        if (texture)
            glDeleteTextures(1, &texture);
    }
    Intermediate() = default;
    Intermediate(const Intermediate&) = delete;
    Intermediate& operator=(const Intermediate&) = delete;
};
void check_gl(const char* operation)
{
    const auto error = glGetError();
    if (error != GL_NO_ERROR)
        throw std::runtime_error(std::string(operation) + ": GL error " + std::to_string(error));
}
bool has_pixel_buffers(ShaderApi api)
{
    return api == ShaderApi::Es3 || (api != ShaderApi::Es2 && GLAD_GL_VERSION_2_1);
}
std::shared_ptr<Intermediate> intermediate(int width, int height, GLenum type, ShaderApi api)
{
    auto target = std::make_shared<Intermediate>();
    target->width = width;
    target->height = height;
    glGenTextures(1, &target->texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, target->texture);
    if (has_pixel_buffers(api))
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    const GLint format = api == ShaderApi::Es2      ? GL_RGBA
                         : type == GL_UNSIGNED_BYTE ? GL_RGBA8
                                                    : GL_RGB5_A1;
    glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, GL_RGBA, type, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &target->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target->texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        throw std::runtime_error("incomplete intermediate");
    check_gl("allocate intermediate");
    return target;
}
int floor_power_two(int value) noexcept
{
    int result = 1;
    while (result <= value / 2)
        result *= 2;
    return result;
}
GLsizeiptr byte_size(std::size_t count, std::size_t element)
{
    if (count > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) / element)
        throw std::runtime_error("GPU buffer size exceeds representable range");
    return static_cast<GLsizeiptr>(count * element);
}
} // namespace
namespace
{
using render::Bounds;
using render::Clip;
using render::MaskBounds;
Clip clip(const Bounds& bounds, Target target, const View& view) noexcept
{
    if (!std::isfinite(bounds.left))
        return {};
    constexpr float kMaskBorderPixels = 2;
    const auto integer_bound = [](float value, int maximum)
    { return static_cast<int>(std::clamp(value, 0.0f, static_cast<float>(maximum))); };
    const int x = integer_bound(
        std::floor(bounds.left * view.scale + view.origin_x) - kMaskBorderPixels, target.width);
    const int y =
        integer_bound(static_cast<float>(target.height) -
                          std::ceil(bounds.bottom * view.scale + view.origin_y) - kMaskBorderPixels,
                      target.height);
    const int right = integer_bound(
        std::ceil(bounds.right * view.scale + view.origin_x) + kMaskBorderPixels, target.width);
    const int top =
        integer_bound(static_cast<float>(target.height) -
                          std::floor(bounds.top * view.scale + view.origin_y) + kMaskBorderPixels,
                      target.height);
    int clip_x = x, clip_right = right;
    if (view.flip_x)
    {
        clip_x = target.width - right;
        clip_right = target.width - x;
    }
    return {clip_x, y, std::max(0, clip_right - clip_x), std::max(0, top - y)};
}
Clip intersect(Clip a, Clip b) noexcept
{
    const int x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0, std::min(a.x + a.width, b.x + b.width) - x),
            std::max(0, std::min(a.y + a.height, b.y + b.height) - y)};
}
} // namespace
struct Renderer::Impl
{
    struct Programs
    {
        // Peers draw serially. Each pass clears its scratch attachments before
        // use. A background-only peer must not keep a previous output alive.
        std::weak_ptr<Intermediate> last_color, last_mask;
        ShaderApi api{ShaderApi::Desktop};
        GLuint blit_vbo{0};
        GLenum atlas_target{GL_TEXTURE_RECTANGLE};
        bool srgb_control{true};
        GLuint program{0}, blit_program{0};
        GLint premultiply{-1}, protection_pass{-1}, mask_write{-1}, use_mask{-1}, mask_view{-1};
        GLint global_alpha{-1}, blit_global_alpha{-1}, blit_premultiplied{-1};
        GLint output_size{-1}, view{-1}, projection{-1}, flip_x{-1}, atlas_texels{-1},
            atlas_extent{-1}, atlas_storage{-1};
        ~Programs()
        {
            if (blit_vbo)
                glDeleteBuffers(1, &blit_vbo);
            if (program)
                glDeleteProgram(program);
            if (blit_program)
                glDeleteProgram(blit_program);
        }
    };
    // Destroyed after all per-model GPU resources, even when the source dies first.
    std::shared_ptr<Programs> shared;
    explicit Impl(std::shared_ptr<Programs> programs) : shared(std::move(programs))
    {
    }
    std::vector<std::uint16_t> short_indices;
    bool legacy() const noexcept
    {
        return legacy_shader(shared->api);
    }
    bool es2() const noexcept
    {
        return shared->api == ShaderApi::Es2;
    }
    std::size_t index_size() const noexcept
    {
        return es2() ? sizeof(std::uint16_t) : sizeof(std::uint32_t);
    }
    void draw_elements(const DrawCommand& command) const
    {
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(command.index_count),
                       es2() ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT,
                       reinterpret_cast<const void*>(
                           static_cast<std::uintptr_t>(command.first_index) * index_size()));
    }
    GLuint vao{0}, vbo{0}, ebo{0};
    ColorComposition composition{ColorComposition::PremultipliedOver};
    std::shared_ptr<Intermediate> color_target, mask_target;
    int output_width{0}, output_height{0};
    bool centered_ready{false};
    float horizontal_extent{0};
    struct AtlasImage
    {
        GLuint handle{0};
        std::array<float, 2> storage{};
        AtlasImage() = default;
        AtlasImage(const AtlasImage&) = delete;
        AtlasImage& operator=(const AtlasImage&) = delete;
        ~AtlasImage()
        {
            if (handle)
                glDeleteTextures(1, &handle);
        }
    };
    struct Texture
    {
        TextureId id;
        std::shared_ptr<const AtlasImage> image;
        std::array<float, 4> texel_transform;
        std::array<float, 2> extent;
    };
    std::vector<Texture> textures;
    std::vector<DrawCommand> commands, mask_commands;
    std::vector<MaskDefinition> masks;
    std::vector<MaskBounds> mask_bounds;
    Bounds coverage;
    bool base_quad{};
    std::size_t mask_command_capacity{0}, mask_capacity{0};
    std::size_t vertex_capacity{0}, index_capacity{0}, command_capacity{0}, texture_capacity{0};
    std::uint64_t prepared_revision{0};
    std::uint64_t prepared_index_revision{0};
    std::size_t prepared_index_count{0};
    std::shared_ptr<const FrameProducer> prepared_producer;
    bool has_prepared_frame{false};
    ~Impl()
    {
        if (ebo)
            glDeleteBuffers(1, &ebo);
        if (vbo)
            glDeleteBuffers(1, &vbo);
        if (vao)
            glDeleteVertexArrays(1, &vao);
    }
    void initialize_geometry()
    {
        if (!legacy())
            glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glGenBuffers(1, &ebo);
        if (vao)
        {
            glBindVertexArray(vao);
            bind_attributes();
            glBindVertexArray(0);
        }
    }
    // GL 2.x and ES 2.0 share attribute state with UI, peers and the host.
    void bind_attributes() const
    {
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(RenderVertex), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(RenderVertex),
                              reinterpret_cast<const void*>(offsetof(RenderVertex, u)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(RenderVertex),
                              reinterpret_cast<const void*>(offsetof(RenderVertex, color)));
    }
    void bind_texture(TextureId id, TextureId& uv_texture) const
    {
        if (id == uv_texture)
            return;
        const auto it = std::find_if(textures.begin(), textures.end(),
                                     [id](const Texture& t) { return t.id == id; });
        glBindTexture(shared->atlas_target, it->image->handle);
        glUniform4fv(shared->atlas_texels, 1, it->texel_transform.data());
        if (shared->atlas_target == GL_TEXTURE_2D)
            glUniform2fv(shared->atlas_extent, 1, it->extent.data());
        if (legacy())
            glUniform2fv(shared->atlas_storage, 1, it->image->storage.data());
        uv_texture = id;
    }
    const Texture* find_texture(TextureId id) const
    {
        const auto it = std::find_if(textures.begin(), textures.end(),
                                     [id](const Texture& t) { return t.id == id; });
        return it == textures.end() ? nullptr : &*it;
    }
    void check_texture_slot(TextureId id) const
    {
        if (!id.valid() || find_texture(id) || textures.size() >= texture_capacity)
            throw std::runtime_error("invalid, duplicate or excessive texture ID");
    }
};
Renderer::Renderer(GlLoader loader)
    : impl_(std::make_unique<Impl>(std::make_shared<Impl::Programs>()))
{
    if (!loader)
        throw std::runtime_error("missing OpenGL function loader");
    const auto get_string = reinterpret_cast<PFNGLGETSTRINGPROC>(loader("glGetString"));
    const auto* version =
        get_string ? reinterpret_cast<const char*>(get_string(GL_VERSION)) : nullptr;
    if (!version)
        throw std::runtime_error("OpenGL requires a current context");
    const bool gles = std::strncmp(version, "OpenGL ES", 9) == 0;
    // Merged glad retains pointers from earlier loads. Its extension probe
    // chooses the GL 3 enumeration API solely from this pointer's presence.
    if (std::strncmp(version, "OpenGL ES 2.", 12) == 0 || version[0] == '2')
        glad_glGetStringi = nullptr;
    if (gles ? (!gladLoadGLES2(loader) || !GLAD_GL_ES_VERSION_2_0)
             : (!gladLoadGL(loader) || !GLAD_GL_VERSION_2_0))
        throw std::runtime_error("OpenGL 2.0 or OpenGL ES 2.0 required");
    auto& p = *impl_;
    p.shared->api = shader_api();
    if (!gles && !GLAD_GL_VERSION_3_0 && !GLAD_GL_ARB_framebuffer_object)
    {
        if (!GLAD_GL_EXT_framebuffer_object)
            throw std::runtime_error("OpenGL 2.x requires ARB or EXT framebuffer_object");
        // EXT exposes suffixed names. Only the common GL_FRAMEBUFFER subset
        // is used by the legacy path, including capture and UI.
        glBindFramebuffer = glBindFramebufferEXT;
        glGenFramebuffers = glGenFramebuffersEXT;
        glDeleteFramebuffers = glDeleteFramebuffersEXT;
        glFramebufferTexture2D = glFramebufferTexture2DEXT;
        glCheckFramebufferStatus = glCheckFramebufferStatusEXT;
    }
    if (!glBindFramebuffer || !glGenFramebuffers || !glDeleteFramebuffers ||
        !glFramebufferTexture2D || !glCheckFramebufferStatus)
        throw std::runtime_error("incomplete GL framebuffer entry points");
    if (p.es2())
    {
        GLint range[2]{}, precision{};
        glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &precision);
        if (!precision)
            throw std::runtime_error(
                "OpenGL ES 2.0 requires highp fragment floats for atlas sampling");
    }
    if (p.legacy())
    {
        constexpr GLfloat triangle[] = {0, 0, 2, 0, 0, 2};
        glGenBuffers(1, &p.shared->blit_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, p.shared->blit_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_STATIC_DRAW);
    }
    p.shared->atlas_target = gles || p.legacy() ? GL_TEXTURE_2D : GL_TEXTURE_RECTANGLE;
    p.shared->srgb_control =
        gles ? GLAD_GL_EXT_sRGB_write_control
             : GLAD_GL_VERSION_3_0 || GLAD_GL_ARB_framebuffer_sRGB || GLAD_GL_EXT_framebuffer_sRGB;
    p.shared->program = link_program(kVertexShader, kFragmentShader);
    p.shared->blit_program = link_program(kBlitVertex, kBlitFragment);
    glUseProgram(p.shared->blit_program);
    glUniform1i(glGetUniformLocation(p.shared->blit_program, "scene"), 0);
    p.shared->blit_premultiplied = glGetUniformLocation(p.shared->blit_program, "premultiplied");
    p.shared->blit_global_alpha = glGetUniformLocation(p.shared->blit_program, "global_alpha");
    p.shared->premultiply = glGetUniformLocation(p.shared->program, "premultiply");
    p.shared->protection_pass = glGetUniformLocation(p.shared->program, "protection_pass");
    p.shared->mask_write = glGetUniformLocation(p.shared->program, "mask_write");
    p.shared->use_mask = glGetUniformLocation(p.shared->program, "use_mask");
    p.shared->mask_view = glGetUniformLocation(p.shared->program, "mask_view");
    p.shared->global_alpha = glGetUniformLocation(p.shared->program, "global_alpha");
    p.shared->output_size = glGetUniformLocation(p.shared->program, "output_size");
    p.shared->view = glGetUniformLocation(p.shared->program, "view");
    p.shared->projection = glGetUniformLocation(p.shared->program, "projection");
    p.shared->flip_x = glGetUniformLocation(p.shared->program, "flip_x");
    p.shared->atlas_texels = glGetUniformLocation(p.shared->program, "atlas_texels");
    if (p.legacy())
        p.shared->atlas_storage = glGetUniformLocation(p.shared->program, "atlas_storage");
    p.shared->atlas_extent = glGetUniformLocation(p.shared->program, "atlas_extent");
    glUseProgram(p.shared->program);
    glUniform1i(glGetUniformLocation(p.shared->program, "atlas"), 0);
    glUniform1i(glGetUniformLocation(p.shared->program, "alpha_mask"), 1);
    p.initialize_geometry();
    check_gl("renderer initialize");
}
Renderer::~Renderer() = default;
Renderer::Renderer(Renderer&&) noexcept = default;
Renderer& Renderer::operator=(Renderer&&) noexcept = default;
Renderer::Renderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl))
{
}
Renderer Renderer::create_peer() const
{
    auto peer = std::make_unique<Impl>(impl_->shared);
    peer->initialize_geometry();
    check_gl("initialize peer geometry");
    return Renderer(std::move(peer));
}
void Renderer::reserve(Capacity capacity)
{
    const auto [vertices, indices, commands, textures, mask_commands, masks] = capacity;
    auto& p = *impl_;
    p.mask_bounds.reserve(masks);
    p.mask_commands.reserve(mask_commands);
    p.masks.reserve(masks);
    p.mask_command_capacity = mask_commands;
    p.mask_capacity = masks;
    p.commands.reserve(commands);
    p.textures.reserve(textures);
    // BufferData can replace storage before check_gl reports an error.
    p.prepared_producer.reset();
    p.prepared_revision = 0;
    p.has_prepared_frame = false;
    glBindBuffer(GL_ARRAY_BUFFER, p.vbo);
    glBufferData(GL_ARRAY_BUFFER, byte_size(vertices, sizeof(RenderVertex)), nullptr,
                 GL_DYNAMIC_DRAW);
    if (p.es2() && p.short_indices.size() < indices)
        p.short_indices.resize(indices);
    // Buffer storage is independent of the upload target. ARRAY_BUFFER
    // leaves the current VAO's element binding untouched.
    glBindBuffer(GL_ARRAY_BUFFER, p.ebo);
    glBufferData(GL_ARRAY_BUFFER, byte_size(indices, p.index_size()), nullptr, GL_DYNAMIC_DRAW);
    check_gl("reserve buffers");
    p.vertex_capacity = vertices;
    p.index_capacity = indices;
    p.command_capacity = commands;
    p.texture_capacity = textures;
}
void Renderer::upload_texture(TextureId id, ImageViewRgba8 image, TextureRegion region)
{
    auto& p = *impl_;
    p.check_texture_slot(id);
    GLint max_size = 0;
    glGetIntegerv(p.shared->atlas_target == GL_TEXTURE_RECTANGLE ? GL_MAX_RECTANGLE_TEXTURE_SIZE
                                                                 : GL_MAX_TEXTURE_SIZE,
                  &max_size);
    if (image.width <= 0 || image.height <= 0 || image.width > max_size ||
        image.height > max_size ||
        image.pixels.size() !=
            static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4)
        throw std::runtime_error("invalid or unsupported texture dimensions");
    if (!region.valid_for(image.width, image.height))
        throw std::runtime_error("invalid texture crop region");
    auto atlas = std::make_shared<Impl::AtlasImage>();
    const RectangleBinding rectangle_binding(p.shared->atlas_target);
    glGenTextures(1, &atlas->handle);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(p.shared->atlas_target, atlas->handle);
    if (has_pixel_buffers(p.shared->api))
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    if (!p.es2())
    {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (p.shared->atlas_target == GL_TEXTURE_2D)
    {
        // ES and GL 2 use normalized samplers. Power-of-two storage gives exact
        // binary scaling; arbitrary crop dimensions caused mask-amplified errors.
        const auto storage_size = [max_size](int value)
        {
            int result = 1;
            while (result < value)
            {
                if (result > max_size / 2)
                    throw std::runtime_error("GL atlas padding exceeds texture limits");
                result *= 2;
            }
            return result;
        };
        const int width = storage_size(image.width), height = storage_size(image.height);
        atlas->storage = {static_cast<float>(width), static_cast<float>(height)};
        glTexImage2D(GL_TEXTURE_2D, 0, p.es2() ? GL_RGBA : GL_RGBA8, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, image.width, image.height, GL_RGBA,
                        GL_UNSIGNED_BYTE, image.pixels.data());
    }
    else
        glTexImage2D(p.shared->atlas_target, 0, GL_RGBA8, image.width, image.height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, image.pixels.data());
    glTexParameteri(p.shared->atlas_target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(p.shared->atlas_target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(p.shared->atlas_target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(p.shared->atlas_target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    check_gl("upload texture");
    p.textures.push_back({id,
                          std::move(atlas),
                          region.texel_transform(image.width, image.height),
                          {static_cast<float>(image.width), static_cast<float>(image.height)}});
}
void Renderer::retain_texture(const Renderer& peer, TextureId source, TextureId destination)
{
    auto& p = *impl_;
    if (p.shared != peer.impl_->shared)
        throw std::runtime_error("texture source is not in this renderer family");
    p.check_texture_slot(destination);
    const auto* texture = peer.impl_->find_texture(source);
    if (!texture)
        throw std::runtime_error("texture source is unavailable");
    p.textures.push_back({destination, texture->image, texture->texel_transform, texture->extent});
}
void Renderer::prepare(RenderFrame frame)
{
    auto& p = *impl_;
    if (p.has_prepared_frame && frame.producer && frame.producer == p.prepared_producer &&
        frame.revision != 0 && frame.revision == p.prepared_revision)
        return;
    const bool reuse_indices = p.has_prepared_frame && frame.producer &&
                               frame.producer == p.prepared_producer && frame.revision != 0 &&
                               frame.index_revision != 0 &&
                               frame.index_revision == p.prepared_index_revision &&
                               frame.indices.size() == p.prepared_index_count;
    // A failed upload may have changed buffers before reporting its error.
    // Never let the last successful token authorize reuse after that failure.
    p.prepared_producer.reset();
    p.prepared_revision = 0;
    p.has_prepared_frame = false;
    p.centered_ready = false;
    if (frame.composition != ColorComposition::PremultipliedOver &&
        frame.composition != ColorComposition::PremultipliedGroup &&
        frame.composition != ColorComposition::ProtectedStraight)
        throw std::runtime_error("unsupported color composition");
    if (frame.vertices.size() > p.vertex_capacity || frame.indices.size() > p.index_capacity ||
        frame.commands.size() > p.command_capacity ||
        frame.mask_commands.size() > p.mask_command_capacity ||
        frame.masks.size() > p.mask_capacity)
        throw std::runtime_error("frame exceeds reserved capacity");
    p.coverage =
        render::validate_geometry(frame, p.es2() ? std::numeric_limits<std::uint16_t>::max()
                                                 : std::numeric_limits<std::uint32_t>::max());
    if (frame.composition == ColorComposition::ProtectedStraight &&
        p.shared->api == ShaderApi::Desktop)
    {
        p.horizontal_extent = std::max({0.f, -p.coverage.left, p.coverage.right});
    }
    if (p.es2())
    {
        if (!reuse_indices)
            std::transform(frame.indices.begin(), frame.indices.end(), p.short_indices.begin(),
                           [](auto index) { return static_cast<std::uint16_t>(index); });
    }
    const auto validate = [&p, &frame](const DrawCommand& command)
    {
        if (!p.find_texture(command.texture) || command.first_index > frame.indices.size() ||
            command.index_count > frame.indices.size() - command.first_index ||
            command.index_count > static_cast<std::uint32_t>(std::numeric_limits<GLsizei>::max()))
            throw std::runtime_error("invalid draw command");
        if (command.protection != ColorProtection::None &&
            (command.protection != ColorProtection::PreserveTranslucent ||
             frame.composition != ColorComposition::ProtectedStraight))
            throw std::runtime_error("color protection requires straight composition");
        if (command.blend != BlendMode::Over &&
            (command.blend != BlendMode::Multiply ||
             frame.composition == ColorComposition::PremultipliedOver ||
             command.protection != ColorProtection::None))
            throw std::runtime_error("unsupported blend mode");
        if (command.mask.valid() && (command.mask.value > frame.masks.size() ||
                                     frame.composition == ColorComposition::PremultipliedOver))
            throw std::runtime_error("invalid mask reference");
    };
    for (const auto& command : frame.commands)
        validate(command);
    for (const auto& command : frame.mask_commands)
    {
        validate(command);
        if (command.mask.valid() || command.protection != ColorProtection::None ||
            command.blend != BlendMode::Over)
            throw std::runtime_error("nested mask commands are unverified");
    }
    for (const auto& mask : frame.masks)
        if (mask.first_command > frame.mask_commands.size() ||
            mask.command_count > frame.mask_commands.size() - mask.first_command)
            throw std::runtime_error("invalid mask command range");
    p.base_quad = render::is_base_quad(frame, p.coverage);
    render::collect_mask_bounds(frame, p.mask_bounds);

    glBindBuffer(GL_ARRAY_BUFFER, p.vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, byte_size(frame.vertices.size(), sizeof(RenderVertex)),
                    frame.vertices.data());
    if (!reuse_indices)
    {
        glBindBuffer(GL_ARRAY_BUFFER, p.ebo);
        glBufferSubData(GL_ARRAY_BUFFER, 0, byte_size(frame.indices.size(), p.index_size()),
                        p.es2() ? static_cast<const void*>(p.short_indices.data())
                                : frame.indices.data());
    }
    p.commands.assign(frame.commands.begin(), frame.commands.end());
    p.mask_commands.assign(frame.mask_commands.begin(), frame.mask_commands.end());
    p.masks.assign(frame.masks.begin(), frame.masks.end());
    p.composition = frame.composition;
    check_gl("prepare frame");
    p.prepared_producer = frame.producer;
    p.prepared_revision = frame.revision;
    p.prepared_index_revision = frame.index_revision;
    p.prepared_index_count = frame.indices.size();
    p.has_prepared_frame = true;
}
std::size_t Renderer::release_unused_textures()
{
    auto& p = *impl_;
    std::size_t released = 0;
    for (auto texture = p.textures.begin(); texture != p.textures.end();)
    {
        const auto referenced = [id = texture->id](const DrawCommand& command)
        { return command.texture == id; };
        if (std::any_of(p.commands.begin(), p.commands.end(), referenced) ||
            std::any_of(p.mask_commands.begin(), p.mask_commands.end(), referenced))
        {
            ++texture;
            continue;
        }
        texture = p.textures.erase(texture);
        ++released;
    }
    return released;
}
void Renderer::prepare_centered(RenderFrame frame, int width, int height, GroupAlpha alpha)
{
    prepare(frame);
    auto& p = *impl_;
    if (p.composition == ColorComposition::PremultipliedOver || width <= 0 || height <= 0)
        return;
    if (p.composition == ColorComposition::PremultipliedGroup && alpha == GroupAlpha::Unit)
    {
        resize_intermediates(width, height, 0);
        return;
    }
    if (p.color_target && p.output_width == width && p.color_target->height == height &&
        p.color_target->width == width)
        return;

    // Keep the raster origin unchanged. Translating a centered viewport changes
    // interpolation at translucent edges. Leave the entire mask grid untouched.
    constexpr int minimum_width = 3840;
    constexpr float filter_margin = 2;
    int color_width = width;
    if (p.shared->api == ShaderApi::Desktop && width >= minimum_width && width % 4 == 0)
    {
        const float extent = static_cast<float>(width / 4) - filter_margin;
        if (p.composition == ColorComposition::ProtectedStraight
                ? p.horizontal_extent <= extent
                : std::all_of(frame.vertices.begin(), frame.vertices.end(),
                              [extent](const RenderVertex& v) { return std::abs(v.x) <= extent; }))
            color_width -= width / 4;
    }
    resize_intermediates(width, height, color_width);
    p.centered_ready = true;
}
void Renderer::resize_output(int width, int height)
{
    resize_intermediates(width, height, width);
}
void Renderer::resize_intermediates(int width, int height, int color_width)
{
    auto& p = *impl_;
    if (p.composition == ColorComposition::PremultipliedOver || width <= 0 || height <= 0)
        return;
    const bool same_size = p.output_width == width && p.output_height == height;
    if (same_size)
    {
        if (!color_width)
        {
            p.color_target.reset();
            return;
        }
        if (p.color_target && p.color_target->width >= color_width)
            return;
    }
    GLint maximum = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum);
    if (width > maximum || height > maximum)
        throw std::runtime_error("output exceeds GPU texture dimensions");
    auto color = color_width ? p.shared->last_color.lock() : nullptr;
    if (color_width && (!color || color->width != color_width || color->height != height))
    {
        color = intermediate(color_width, height, GL_UNSIGNED_BYTE, p.shared->api);
        if (p.es2())
        {
            for (const GLenum channel : {GL_RED_BITS, GL_GREEN_BITS, GL_BLUE_BITS, GL_ALPHA_BITS})
            {
                GLint bits = 0;
                glGetIntegerv(channel, &bits);
                if (bits != 8)
                    throw std::runtime_error("OpenGL ES 2.0 requires RGBA8 color storage");
            }
        }
    }
    const auto mask_width = floor_power_two(width);
    const auto mask_height = floor_power_two(height);
    auto mask = same_size ? p.mask_target : p.shared->last_mask.lock();
    if (!mask || mask->width != mask_width || mask->height != mask_height)
    {
        // Each independent union needs the reference five-bit storage precision.
        mask = intermediate(mask_width, mask_height, GL_UNSIGNED_SHORT_5_5_5_1, p.shared->api);
        constexpr std::array<GLenum, 3> legacy_bits{GL_RED_BITS, GL_GREEN_BITS, GL_BLUE_BITS};
        constexpr std::array<GLenum, 3> attachment_bits{GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE,
                                                        GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE,
                                                        GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE};
        for (std::size_t i = 0; i < legacy_bits.size(); ++i)
        {
            GLint bits = 0;
            if (p.legacy())
                glGetIntegerv(legacy_bits[i], &bits);
            else
                glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      attachment_bits[i], &bits);
            if (bits != 5)
                throw std::runtime_error("five-bit RGB mask coverage attachment unsupported");
        }
    }
    p.output_width = width;
    p.output_height = height;
    if (color)
        p.shared->last_color = color;
    p.shared->last_mask = mask;
    p.color_target = std::move(color);
    p.mask_target = std::move(mask);
}
void Renderer::render(Target target, const View& view, TargetContents contents)
{
    if (contents != TargetContents::Clear && contents != TargetContents::Preserve)
        throw std::runtime_error("invalid target contents policy");
    if (target.width <= 0 || target.height <= 0)
        return; // minimized output
    if (!std::isfinite(view.origin_x) || !std::isfinite(view.origin_y) ||
        !std::isfinite(view.scale) || view.scale <= 0 || !std::isfinite(view.alpha) ||
        view.alpha < 0.0F || view.alpha > 1.0F ||
        std::any_of(view.clear.begin(), view.clear.end(),
                    [](float value) { return !std::isfinite(value); }))
        throw std::runtime_error("invalid output view");
    const auto& p = *impl_;
    TextureId uv_texture; // Cache only within this pass; host state may change between calls.
    const bool straight = p.composition == ColorComposition::ProtectedStraight;
    const bool grouped = p.composition == ColorComposition::PremultipliedGroup;
    const bool isolated = straight || (grouped && view.alpha < 1);
    if ((straight || grouped) &&
        (!p.mask_target || p.output_width != target.width || p.output_height != target.height ||
         (isolated && !p.color_target)))
        throw std::runtime_error("group composition requires explicit output resize");
    const bool compact = isolated && p.color_target->width < target.width;
    if (compact && (!p.centered_ready || view.origin_x != static_cast<float>(target.width) * 0.5f ||
                    view.scale != 1.0f))
        throw std::runtime_error("compact output requires centered preparation and unit scale");
    // Replay a stable, single-texture base only in the regions previously
    // covered by foreground. A solid clear can still report presentation damage.
    const bool restore_base = target.history && contents == TargetContents::Clear &&
                              p.composition == ColorComposition::PremultipliedOver &&
                              p.commands.size() == 1 && !p.commands.front().mask.valid() &&
                              p.prepared_revision && p.prepared_producer;
    const bool opaque_base = contents == TargetContents::Clear && p.base_quad &&
                             view.origin_x == 0 && view.origin_y == 0 && view.scale == 1 &&
                             view.clear == std::array<float, 4>{0, 0, 0, 1} &&
                             p.coverage.right == static_cast<float>(target.width) &&
                             p.coverage.bottom == static_cast<float>(target.height);
    SurfaceHistory::Regions restore{};
    if (restore_base)
    {
        const auto* texture = p.find_texture(p.commands.front().texture);
        if (!texture)
            throw std::runtime_error("prepared base texture is unavailable");
        restore = target.history->restore(target, view, p.prepared_revision, p.prepared_producer,
                                          texture->image);
    }
    else if (target.history)
    {
        if (contents == TargetContents::Clear)
            target.history->restore(target, {0, 0, 1, view.clear}, 0, {}, {});
        target.history->cover_model(clip(p.coverage, target, view));
    }
    const RectangleBinding rectangle_binding(p.shared->atlas_target);
    const GLuint color_fbo = isolated ? p.color_target->framebuffer : target.framebuffer;
    glBindFramebuffer(GL_FRAMEBUFFER, color_fbo);
    glViewport(0, 0, target.width, target.height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    if (p.shared->srgb_control)
        glDisable(GL_FRAMEBUFFER_SRGB);
    glDisable(GL_DITHER);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (isolated)
        glClearColor(0, 0, 0, 0);
    else
        glClearColor(view.clear[0], view.clear[1], view.clear[2], view.clear[3]);
    if (restore_base)
        glEnable(GL_SCISSOR_TEST);
    else if (!opaque_base && (isolated || contents == TargetContents::Clear))
        glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(p.shared->program);
    if (p.legacy())
        p.bind_attributes();
    else
    {
        glBindVertexArray(p.vao);
        glBindSampler(0, 0);
        glBindSampler(1, 0);
    }
    glActiveTexture(GL_TEXTURE0);
    glUniform2f(p.shared->output_size, static_cast<float>(target.width),
                static_cast<float>(target.height));
    glUniform3f(p.shared->view, view.origin_x, view.origin_y, view.scale);
    glUniform1i(p.shared->flip_x, view.flip_x ? 1 : 0);
    glUniform2f(p.shared->projection, 2.0f / static_cast<float>(target.width),
                -2.0f / static_cast<float>(target.height));
    int premultiply = straight ? 0 : (opaque_base ? 2 : 1);
    glUniform1i(p.shared->premultiply, premultiply);
    glUniform1i(p.shared->protection_pass, 0);
    glUniform1i(p.shared->mask_write, 0);
    glUniform1i(p.shared->use_mask, 0);
    glUniform1f(p.shared->global_alpha, isolated ? 1.0f : view.alpha);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    // Only cache state inside this pass. Mask generation and protection
    // temporarily override the blend function for the next colour draw.
    bool masked = false;
    bool blend_dirty = true;
    BlendMode blend = BlendMode::Over;
    render::MaskBatch batch;
    const auto clip_for = [&](MaskId id)
    {
        const auto& bounds = p.mask_bounds[id.value - 1];
        const auto content = clip(bounds.content, target, view);
        return p.masks[id.value - 1].inverted
                   ? content
                   : intersect(clip(bounds.source, target, view), content);
    };
    const std::span<const DrawCommand> commands{p.commands};
    for (std::size_t pos = 0; pos < commands.size(); ++pos)
    {
        const auto& command = commands[pos];
        if (!command.index_count)
            continue;
        if (command.mask.valid())
        {
            masked = true;
            const auto* slot = batch.find(command.mask);
            if (!slot)
            {
                blend_dirty = true;
                batch.build(commands.subspan(pos), target.width, target.height,
                            p.mask_target->width, p.mask_target->height, clip_for,
                            render::MaskPlacement::Horizontal);
                slot = &batch.slots().front();
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, 0); // avoid read/write feedback on the scratch mask
                glActiveTexture(GL_TEXTURE0);
                glBindFramebuffer(GL_FRAMEBUFFER, p.mask_target->framebuffer);
                glViewport(0, 0, p.mask_target->width, p.mask_target->height);
                glDisable(GL_SCISSOR_TEST);
                glClearColor(0, 0, 0, 0);
                glClear(GL_COLOR_BUFFER_BIT);
                glEnable(GL_SCISSOR_TEST);
                glUniform1i(p.shared->use_mask, 0);
                glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE);
                // Move only the mask writes, by whole texels. Each colour
                // draw keeps its original viewport and scissor below.
                int offset = 0;
                for (const auto& entry : batch.slots())
                {
                    if (offset != entry.offset_x)
                    {
                        offset = entry.offset_x;
                        glViewport(offset, 0, p.mask_target->width, p.mask_target->height);
                    }
                    const auto& clip_rect = entry.write;
                    glScissor(clip_rect.x, clip_rect.y, clip_rect.width, clip_rect.height);
                    glUniform1i(p.shared->mask_write, entry.channel);
                    const auto& definition = p.masks[entry.id.value - 1];
                    for (std::uint32_t i = 0; i < definition.command_count; ++i)
                    {
                        const auto& draw = p.mask_commands[definition.first_command + i];
                        p.bind_texture(draw.texture, uv_texture);
                        p.draw_elements(draw);
                    }
                }
                glBindFramebuffer(GL_FRAMEBUFFER, color_fbo);
                glViewport(0, 0, target.width, target.height);
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, p.mask_target->texture);
                glActiveTexture(GL_TEXTURE0);
                glUniform1i(p.shared->mask_write, 0);
            }
            glEnable(GL_SCISSOR_TEST);
            const auto& r = slot->content;
            glUniform3f(p.shared->mask_view, static_cast<float>(target.width),
                        static_cast<float>(target.height),
                        static_cast<float>(slot->offset_x) /
                            static_cast<float>(p.mask_target->width));
            glScissor(r.x, r.y, r.width, r.height);
            glUniform1i(p.shared->use_mask,
                        p.masks[command.mask.value - 1].inverted ? -slot->channel : slot->channel);
        }
        else if (masked)
        {
            masked = false;
            glDisable(GL_SCISSOR_TEST);
            glUniform1i(p.shared->use_mask, 0);
        }
        p.bind_texture(command.texture, uv_texture);
        const int command_premultiply =
            opaque_base ? 2 : (command.blend == BlendMode::Multiply || !straight ? 1 : 0);
        if (command_premultiply != premultiply)
        {
            premultiply = command_premultiply;
            glUniform1i(p.shared->premultiply, premultiply);
        }
        if (straight && command.protection == ColorProtection::PreserveTranslucent)
        {
            blend_dirty = true;
            glUniform1i(p.shared->protection_pass, 1);
            glBlendFuncSeparate(GL_ONE_MINUS_DST_ALPHA, GL_DST_ALPHA, GL_ZERO, GL_ONE);
            p.draw_elements(command);
            glUniform1i(p.shared->protection_pass, 0);
        }
        if (blend_dirty || blend != command.blend)
        {
            blend_dirty = false;
            blend = command.blend;
            if (blend == BlendMode::Multiply)
                // Source V6: opacity-weighted multiply changes RGB only; global alpha
                // remains a final composite operation, as for ordinary straight draws.
                glBlendFuncSeparate(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            else
                glBlendFuncSeparate(straight ? GL_SRC_ALPHA : GL_ONE, GL_ONE_MINUS_SRC_ALPHA,
                                    GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        }
        if (restore_base)
        {
            for (const auto area : restore)
            {
                if (!area.width || !area.height)
                    continue;
                glScissor(area.x, area.y, area.width, area.height);
                if (!opaque_base)
                    glClear(GL_COLOR_BUFFER_BIT);
                p.draw_elements(command);
            }
        }
        else
            p.draw_elements(command);
    }
    if (masked || restore_base)
        glDisable(GL_SCISSOR_TEST);
    if (isolated)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
        if (contents == TargetContents::Clear)
        {
            glClearColor(view.clear[0], view.clear[1], view.clear[2], view.clear[3]);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glUseProgram(p.shared->blit_program);
        glBindTexture(GL_TEXTURE_2D, p.color_target->texture);
        glUniform1f(p.shared->blit_global_alpha, view.alpha);
        glUniform1i(p.shared->blit_premultiplied, grouped ? 1 : 0);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (p.legacy())
        {
            glBindBuffer(GL_ARRAY_BUFFER, p.shared->blit_vbo);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            glDisableVertexAttribArray(1);
            glDisableVertexAttribArray(2);
        }
        if (compact)
            glViewport(0, 0, p.color_target->width, target.height);
        // A centered unit view and its mirror share the same horizontal bounds.
        // Keep the viewport and clear unchanged, including the filtering gutter.
        const bool crop = straight && p.shared->api == ShaderApi::Desktop &&
                          view.origin_x == static_cast<float>(target.width) * .5f &&
                          view.scale == 1.0f;
        if (crop)
        {
            const int margin =
                static_cast<int>(std::max(0.f, view.origin_x - p.horizontal_extent - 2.f));
            glEnable(GL_SCISSOR_TEST);
            glScissor(margin, 0, target.width - 2 * margin, target.height);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (crop)
            glDisable(GL_SCISSOR_TEST);
        if (compact)
            glViewport(0, 0, target.width, target.height);
    }
    // A shared host (e.g. Qt Quick) may clear the active VAO's index binding
    // when resetting its GL state. Keep the model VAO private between calls,
    // including repeated renders that need no vertex or index upload.
    if (p.vao)
        glBindVertexArray(0);
    // Surface draw/blit failures at the call boundary, before a host accepts the
    // frame. No pixel readback or explicit completion wait is needed.
    check_gl("render frame");
}
ImageRgba8 Renderer::capture(Target target)
{
    if (target.width <= 0 || target.height <= 0)
        throw std::runtime_error("cannot capture empty target");
    ImageRgba8 image;
    image.width = target.width;
    image.height = target.height;
    image.pixels.resize(static_cast<std::size_t>(target.width) *
                        static_cast<std::size_t>(target.height) * 4);
    glBindFramebuffer(impl_->legacy() ? GL_FRAMEBUFFER : GL_READ_FRAMEBUFFER, target.framebuffer);
    if (has_pixel_buffers(impl_->shared->api))
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (!impl_->es2())
    {
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, target.width, target.height, GL_RGBA, GL_UNSIGNED_BYTE, image.pixels.data());
    check_gl("capture");
    const auto stride = static_cast<std::size_t>(target.width) * 4;
    for (int y = 0; y < target.height / 2; ++y)
        std::swap_ranges(
            image.pixels.begin() +
                static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * stride),
            image.pixels.begin() +
                static_cast<std::ptrdiff_t>((static_cast<std::size_t>(y) + 1) * stride),
            image.pixels.begin() + static_cast<std::ptrdiff_t>(
                                       static_cast<std::size_t>(target.height - 1 - y) * stride));
    // PNG carries straight alpha. Readback is premultiplied; unassociate only in
    // this diagnostic path so transparent fringes can be compared correctly.
    for (std::size_t i = 0; i < image.pixels.size(); i += 4)
    {
        const auto alpha = image.pixels[i + 3];
        if (alpha)
            for (std::size_t c = 0; c < 3; ++c)
                image.pixels[i + c] = static_cast<std::uint8_t>(std::min(
                    255U,
                    (static_cast<unsigned>(image.pixels[i + c]) * 255U + alpha / 2U) / alpha));
    }
    return image;
}
std::string Renderer::diagnostics() const
{
    return std::string(reinterpret_cast<const char*>(glGetString(GL_VENDOR))) + " | " +
           reinterpret_cast<const char*>(glGetString(GL_RENDERER)) + " | " +
           reinterpret_cast<const char*>(glGetString(GL_VERSION));
}
} // namespace nekomote::render_gl
