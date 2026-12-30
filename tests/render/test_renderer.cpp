#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include "geometry_fixture.hpp"
#include "index_reuse_fixture.hpp"
#ifdef NEKOMOTE_HAS_ABI
#include <nekomote/abi.h>
#endif
#include <nekomote/asset_io/image.hpp>
#include <nekomote/render_gl/renderer.hpp>
#include <nekomote/render_gl/ui_renderer.hpp>
#include <nekomote/ui/fps_overlay.hpp>
#include <nekomote/ui/layout.hpp>

#include <glad/gl.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
thread_local bool fail_allocations = false;
thread_local bool track_allocations = false;
thread_local std::size_t allocation_count = 0;
} // namespace
// Observe C++ allocations in the warmed project prepare/render path. Driver
// malloc and screenshot/test-framework allocations are outside this measurement.
void* operator new(std::size_t size)
{
    if (fail_allocations)
        throw std::bad_alloc();
    if (track_allocations)
        ++allocation_count;
    if (void* p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size)
{
    return ::operator new(size);
}
void operator delete(void* p) noexcept
{
    std::free(p);
}
void operator delete[](void* p) noexcept
{
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept
{
    std::free(p);
}

namespace
{
using namespace nekomote;
struct Context
{
    GLFWwindow* window{};
    Context()
    {
        if (!glfwInit())
            throw std::runtime_error("GLFW init failed");
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        const bool legacy = std::getenv("NEKOMOTE_TEST_GL2") != nullptr;
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, legacy ? 2 : 3);
        const bool gles = std::getenv("NEKOMOTE_TEST_GLES") != nullptr;
        glfwWindowHint(GLFW_CLIENT_API, gles ? GLFW_OPENGL_ES_API : GLFW_OPENGL_API);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, gles || legacy ? 0 : 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE,
                       gles || legacy ? GLFW_OPENGL_ANY_PROFILE : GLFW_OPENGL_CORE_PROFILE);
        glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
        window = glfwCreateWindow(64, 64, "GPU regression", nullptr, nullptr);
        if (!window)
        {
            glfwTerminate();
            throw std::runtime_error("GLFW context failed");
        }
        glfwMakeContextCurrent(window);
        if (legacy && glfwGetWindowAttrib(window, GLFW_CONTEXT_VERSION_MAJOR) != 2)
        {
            glfwDestroyWindow(window);
            glfwTerminate();
            SKIP("driver upgraded the requested GL/ES 2 context");
        }
    }
    ~Context()
    {
        glfwDestroyWindow(window);
        glfwTerminate();
    }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
};
struct Output
{
    GLuint framebuffer{}, texture{};
    Output()
    {
        glGenFramebuffers(1, &framebuffer);
        glGenTextures(1, &texture);
    }
    ~Output()
    {
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &texture);
    }
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    void resize(int w, int h)
    {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, std::getenv("NEKOMOTE_TEST_GL2") ? GL_RGBA : GL_RGBA8, w, h,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        REQUIRE(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    }
};
std::array<std::uint8_t, 4> pixel(const ImageRgba8& image, int x, int y)
{
    const auto i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                    static_cast<std::size_t>(x)) *
                   4;
    return {image.pixels[i], image.pixels[i + 1], image.pixels[i + 2], image.pixels[i + 3]};
}
const ImageRgba8 kAtlas{2, 2, {255, 0, 0, 128, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 0}};
const std::array<std::uint32_t, 12> kIndices{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
std::array<RenderVertex, 4> quad(float u0, float v0, float u1, float v1, float opacity = 1)
{
    return {{{0, 0, u0, v0, {1, 1, 1, opacity}},
             {64, 0, u1, v0, {1, 1, 1, opacity}},
             {64, 64, u1, v1, {1, 1, 1, opacity}},
             {0, 64, u0, v1, {1, 1, 1, opacity}}}};
}
} // namespace
TEST_CASE("GPU cropped atlas storage preserves filtering and original clamp edges", "[gpu][crop]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    struct HostRectangle
    {
        GLuint handle{0};
        HostRectangle()
        {
            glGenTextures(1, &handle);
            glActiveTexture(GL_TEXTURE0);
            if (!std::getenv("NEKOMOTE_TEST_GLES") && !std::getenv("NEKOMOTE_TEST_GL2"))
                glBindTexture(GL_TEXTURE_RECTANGLE, handle);
        }
        ~HostRectangle()
        {
            glDeleteTextures(1, &handle);
        }
    } host_rectangle;
    renderer.reserve({4, 6, 1, 4});
    ImageRgba8 cropped{7, 5, std::vector<std::uint8_t>(7 * 5 * 4, 0)};
    cropped.pixels[(2 * 7 + 3) * 4] = 240;
    cropped.pixels[(2 * 7 + 3) * 4 + 3] = 128;
    cropped.pixels[(1 * 7 + 2) * 4 + 3] = 1;
    cropped.pixels[(3 * 7 + 4) * 4 + 1] = 200; // transparent RGB
    for (const auto region : {TextureRegion{13, 11, 3, 2}, TextureRegion{13, 11, 0, 0}})
    {
        const bool edge = region.left == 0;
        if (edge)
        {
            cropped.pixels[0] = 220;
            cropped.pixels[3] = 180;
        }
        ImageRgba8 full{13, 11, std::vector<std::uint8_t>(13 * 11 * 4, 0)};
        for (int y = 0; y < cropped.height; ++y)
            std::copy_n(cropped.pixels.data() + y * cropped.width * 4, cropped.width * 4,
                        full.pixels.data() + ((y + region.top) * full.width + region.left) * 4);
        const TextureId original_id{edge ? 3U : 1U}, cropped_id{edge ? 4U : 2U};
        glActiveTexture(GL_TEXTURE0);
        GLint before = 0;
        const bool rectangle =
            !std::getenv("NEKOMOTE_TEST_GLES") && !std::getenv("NEKOMOTE_TEST_GL2");
        if (rectangle)
            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &before);
        renderer.upload_texture(original_id, full);
        renderer.upload_texture(cropped_id, cropped, region);
        GLint after = -1;
        if (rectangle)
        {
            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &after);
            REQUIRE(after == before);
        }
        for (const auto composition :
             {ColorComposition::PremultipliedOver, ColorComposition::ProtectedStraight})
            for (const bool outside : {false, true})
            {
                INFO("original edge=" << edge << "; outside=" << outside);
                const auto vertices = quad(outside ? -.5f : 0, outside ? -.5f : 0,
                                           outside ? 1.5f : 1, outside ? 1.5f : 1);
                std::array<DrawCommand, 1> commands{{{original_id, 0, 6, BlendMode::Over}}};
                RenderFrame frame{vertices, std::span(kIndices).first(6), commands, composition};
                output.resize(64, 64);
                renderer.prepare(frame);
                renderer.resize_output(64, 64);
                renderer.render({output.framebuffer, 64, 64}, {});
                const auto reference = renderer.capture({output.framebuffer, 64, 64});
                commands[0].texture = cropped_id;
                renderer.prepare(frame);
                renderer.render({output.framebuffer, 64, 64}, {});
                const auto actual = renderer.capture({output.framebuffer, 64, 64});
                if (rectangle)
                {
                    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &after);
                    REQUIRE(after == before);
                }
                unsigned max_error = 0;
                for (std::size_t i = 0; i < actual.pixels.size(); ++i)
                    max_error = std::max(
                        max_error, static_cast<unsigned>(std::abs(
                                       static_cast<int>(actual.pixels[i]) - reference.pixels[i])));
                INFO("RGBA max error=" << max_error);
                REQUIRE(max_error <= 1);
                allocation_count = 0;
                track_allocations = true;
                for (int i = 0; i < 16; ++i)
                {
                    renderer.prepare(frame);
                    renderer.render({output.framebuffer, 64, 64}, {});
                }
                track_allocations = false;
                REQUIRE(allocation_count == 0);
            }
    }
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("A GL base over black covers every pixel even with translucent texels", "[gpu][surface]")
{
    Context context;
    render_gl::Renderer base(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    const render_gl::Target target{output.framebuffer, 64, 64};
    base.reserve({4, 6, 2, 1});
    base.upload_texture(TextureId{1}, kAtlas);
    const auto vertices = quad(0, 0, 1, 1, .7f);
    const std::array<DrawCommand, 1> quad_command{{{TextureId{1}, 0, 6}}};
    const std::array<DrawCommand, 2> triangles{{{TextureId{1}, 0, 3}, {TextureId{1}, 3, 3}}};
    const std::array<std::uint32_t, 6> half{0, 1, 2, 0, 1, 2};
    // Poison the target first. Two separate triangle commands always use
    // the regular clear and blending path, even with full-screen bounds.
    const auto draw = [&](std::span<const std::uint32_t> indices,
                          std::span<const DrawCommand> commands, render_gl::View view)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, output.framebuffer);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(.9f, .2f, .7f, .5f);
        glClear(GL_COLOR_BUFFER_BIT);
        base.prepare({vertices, indices, commands, ColorComposition::PremultipliedOver});
        base.render(target, view);
        return base.capture(target);
    };
    for (const auto view :
         {render_gl::View{0, 0, 1, {0, 0, 0, 1}, .8f},
          render_gl::View{0, 0, 1, {0, 0, 0, 1}, 1, true},
          render_gl::View{0, 0, 1, {.1f, .1f, .1f, .5f}}, render_gl::View{2, 0, 1, {0, 0, 0, 1}}})
    {
        const auto full = std::span(kIndices).first(6);
        REQUIRE(draw(full, quad_command, view).pixels == draw(full, triangles, view).pixels);
        REQUIRE(draw(half, quad_command, view).pixels == draw(half, triangles, view).pixels);
    }
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("Retained GL surfaces restore moving foreground and controls by image age",
          "[gpu][surface]")
{
    Context context;
    render_gl::Renderer base(glfwGetProcAddress);
    auto model = base.create_peer();
    render_gl::UiRenderer ui;
    REQUIRE(ui.init(64, 64));
    Output first, second, reference;
    for (auto* out : {&first, &second, &reference})
        out->resize(64, 64);
    base.reserve({4, 6, 1, 1});
    model.reserve({4, 6, 1, 1});
    base.upload_texture(TextureId{1}, kAtlas);
    model.upload_texture(TextureId{1}, ImageRgba8{1, 1, {30, 100, 240, 160}});
    const auto vertices = quad(0, 0, 1, 1);
    const std::array<DrawCommand, 1> command{{{TextureId{1}, 0, 6}}};
    RenderFrame background{vertices, std::span(kIndices).first(6), command,
                           ColorComposition::PremultipliedOver};
    background.producer = std::make_shared<FrameProducer>();
    background.revision = 1;
    model.prepare(background);
    render_gl::SurfaceHistory history;
    const auto draw = [&](int step, render_gl::Target target)
    {
        base.render(target, {0, 0, 1, {0, 0, 0, 1}});
        if (step % 3 != 2)
            model.render(target, {step % 2 ? 39.f : 8.f, 7.f, .25f, {}, 1, step == 3},
                         render_gl::TargetContents::Preserve);
        ui.set_render_target(target.framebuffer, target.history);
        ui.begin_frame();
        if (step < 3 || step == 5)
        {
            ui.push_clip_rect(3, 4, 16, 16);
            ui.draw_solid_rect(0, 0, 64, 64, {0, 1, 0, .4f});
            ui.pop_clip_rect();
            ui.draw_solid_rect(53, 50, 5, 6, {1, 0, 0, .7f});
        }
        ui.end_frame();
        return base.capture(target);
    };
    std::array<std::uint8_t, 64 * 64 * 4> presented{};
    const std::array<std::uint32_t, 9> ages{0, 0, 2, 2, 2, 1, 2, 0, 99};
    for (std::size_t step = 0; step < ages.size(); ++step)
    {
        CAPTURE(step);
        if (step == 4)
        {
            background.producer = std::make_shared<FrameProducer>();
            background.revision = 1;
        }
        if (step == 6)
            ++background.revision;
        base.prepare(background);
        render_gl::Target target{step % 2 ? second.framebuffer : first.framebuffer, 64, 64};
        history.attach(target, ages[step]);
        REQUIRE_FALSE(history.damage());
        const auto image = draw(static_cast<int>(step), target);
        const auto damage = history.damage();
        REQUIRE(damage);
        // Step five offers age one on the wrong framebuffer. The other
        // full redraws cover new storage, changed producer and revision.
        REQUIRE((damage->front().width == 64) == (step != 2 && step != 3));
        REQUIRE(image.pixels ==
                draw(static_cast<int>(step), {reference.framebuffer, 64, 64}).pixels);
        // Simulate a compositor updating only the reported pixels on the
        // preceding image. capture() returns top-first rows, GL damage is
        // bottom-first. These differ when UI or the model disappears.
        for (const auto& r : *damage)
        {
            REQUIRE(r.x >= 0);
            REQUIRE(r.y >= 0);
            REQUIRE(r.width >= 0);
            REQUIRE(r.height >= 0);
            REQUIRE(r.width <= 64 - r.x);
            REQUIRE(r.height <= 64 - r.y);
            for (int y = r.y; y < r.y + r.height; ++y)
            {
                const auto offset = ((63 - y) * 64 + r.x) * 4;
                std::copy_n(image.pixels.data() + offset, r.width * 4, presented.data() + offset);
            }
        }
        REQUIRE(std::equal(presented.begin(), presented.end(), image.pixels.begin()));
    }
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("A host can reset vertex state before a cached model redraw", "[gpu][host]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({4, 6, 1, 1});
    renderer.upload_texture(TextureId{1}, kAtlas);
    const auto vertices = quad(0, 0, 1, 1);
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6}}};
    RenderFrame frame{vertices, std::span(kIndices).first(6),
                      commands, ColorComposition::PremultipliedOver,
                      {},       {},
                      1};
    frame.producer = std::make_shared<FrameProducer>();
    const render_gl::Target target{output.framebuffer, 64, 64};
    renderer.prepare(frame);
    renderer.render(target, {});
    const auto first = renderer.capture(target);
    REQUIRE(pixel(first, 12, 12)[3] > 0);

    // Qt Quick unbinds the element buffer of the *current* vertex array.
    // A core context needs a VAO of its own for that operation.
    GLuint host = 0;
    if (glfwGetWindowAttrib(context.window, GLFW_CONTEXT_VERSION_MAJOR) >= 3)
    {
        GLint current = -1;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &current);
        REQUIRE(current == 0);
        glGenVertexArrays(1, &host);
        glBindVertexArray(host);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(0);
    renderer.prepare(frame);
    renderer.render(target, {});
    REQUIRE(renderer.capture(target).pixels == first.pixels);
    if (host)
        glDeleteVertexArrays(1, &host);
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("GPU frame revisions gate reuse without weakening external frame validation", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    renderer.reserve({8, 12, 2, 1});
    renderer.upload_texture(TextureId{1}, kAtlas);
    output.resize(64, 64);
    auto vertices = quad(0, 0, 1, 1);
    std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    RenderFrame frame{vertices, std::span(kIndices).first(6),
                      commands, ColorComposition::PremultipliedOver,
                      {},       {},
                      41};
    frame.producer = std::make_shared<FrameProducer>();
    renderer.prepare(frame);
    commands[0].texture = TextureId{999};
    REQUIRE_NOTHROW(
        renderer.prepare(frame)); // Same immutable revision: no repeated validation/upload.
    ++frame.revision;
    REQUIRE_THROWS(renderer.prepare(frame));
    commands[0].texture = TextureId{1};
    renderer.prepare(frame);
    renderer.reserve({8, 12, 2, 1});
    commands[0].texture = TextureId{999};
    REQUIRE_THROWS(renderer.prepare(frame)); // reserve invalidates the previous revision gate.

    const auto producer = frame.producer;
    frame.producer.reset();
    REQUIRE_THROWS(renderer.prepare(frame));
    frame.producer = producer;
    frame.revision = 0;
    REQUIRE_THROWS(renderer.prepare(frame)); // External/zero-revision frames always validate.
    commands[0].texture = TextureId{1};
    vertices.back().color[3] = std::numeric_limits<float>::infinity();
    REQUIRE_THROWS_WITH(renderer.prepare(frame), "nonfinite vertex");
    vertices.back().color[3] = 1;
    vertices.front().v = std::numeric_limits<float>::quiet_NaN();
    REQUIRE_THROWS_WITH(renderer.prepare(frame), "nonfinite vertex");
    vertices.front().v = 0;
    REQUIRE_NOTHROW(renderer.prepare(frame));
    render_gl::View invalid_view{};
    invalid_view.alpha = std::numeric_limits<float>::quiet_NaN();
    REQUIRE_THROWS(renderer.render({output.framebuffer, 64, 64}, invalid_view));
}

TEST_CASE("GPU atlas orientation, alpha, host target and resize", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    renderer.reserve({8, 12, 2, 1});
    renderer.upload_texture(TextureId{1}, kAtlas);
    output.resize(64, 64);
    const auto vertices = quad(0, 0, 1, 1);
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    renderer.prepare({vertices, std::span(kIndices).first(6), commands});
    // Dirty host state must not leak into the owned render pass.
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 1, 1);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    renderer.render({output.framebuffer, 64, 64}, {});
    auto image = renderer.capture({output.framebuffer, 64, 64});
    // Pixel centres fall slightly between atlas texel centres under linear
    // filtering. Check the known quadrant and quantized alpha, not a nearest
    // sampling result that this renderer does not request.
    auto sample = pixel(image, 16, 16);
    REQUIRE(sample[0] > 240);
    REQUIRE(sample[1] < 8);
    REQUIRE(sample[2] < 8);
    REQUIRE(sample[3] >= 128);
    REQUIRE(sample[3] <= 134);
    sample = pixel(image, 48, 16);
    REQUIRE(sample[0] < 8);
    REQUIRE(sample[1] > 245);
    REQUIRE(sample[2] < 8);
    REQUIRE(sample[3] > 245);
    sample = pixel(image, 16, 48);
    REQUIRE(sample[0] < 8);
    REQUIRE(sample[1] < 8);
    REQUIRE(sample[2] > 245);
    REQUIRE(sample[3] > 245);
    REQUIRE(pixel(image, 48, 48)[3] == 0);
    output.resize(128, 128);
    renderer.render({output.framebuffer, 128, 128}, {0, 0, 2, {0, 0, 0, 0}});
    image = renderer.capture({output.framebuffer, 128, 128});
    sample = pixel(image, 32, 32);
    REQUIRE(sample[0] > 245);
    REQUIRE(sample[3] >= 128);
    REQUIRE(sample[3] <= 132);
    sample = pixel(image, 96, 32);
    REQUIRE(sample[0] < 4);
    REQUIRE(sample[1] > 250);
    REQUIRE(sample[3] > 250);
    REQUIRE(glGetError() == GL_NO_ERROR);
}
TEST_CASE("GPU preserves transparent draw order and warmed frames allocate no C++ heap", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({8, 12, 2, 1});
    renderer.upload_texture(TextureId{1}, kAtlas);
    auto red = quad(0.25f, 0.25f, 0.25f, 0.25f), green = quad(0.75f, 0.25f, 0.75f, 0.25f, 0.5f);
    std::array<RenderVertex, 8> vertices{};
    std::copy(red.begin(), red.end(), vertices.begin());
    std::copy(green.begin(), green.end(), vertices.begin() + 4);
    std::array<DrawCommand, 2> commands{
        {{TextureId{1}, 0, 6, BlendMode::Over}, {TextureId{1}, 6, 6, BlendMode::Over}}};
    RenderFrame frame{vertices, kIndices, commands};
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    auto image = renderer.capture({output.framebuffer, 64, 64});
    auto p = pixel(image, 32, 32);
    REQUIRE(p[3] >= 191);
    REQUIRE(p[3] <= 192);
    REQUIRE(p[0] >= 84);
    REQUIRE(p[0] <= 86);
    REQUIRE(p[1] >= 169);
    REQUIRE(p[1] <= 171);
    std::swap(commands[0], commands[1]);
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    p = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(p[0] >= 169);
    REQUIRE(p[1] <= 86);
    for (int i = 0; i < 120; ++i)
    {
        renderer.prepare(frame);
        renderer.render({output.framebuffer, 64, 64}, {});
    }
    allocation_count = 0;
    track_allocations = true;
    for (int i = 0; i < 100; ++i)
    {
        renderer.prepare(frame);
        renderer.render({output.framebuffer, 64, 64}, {});
    }
    track_allocations = false;
    REQUIRE(allocation_count == 0);
    REQUIRE(glGetError() == GL_NO_ERROR);
}
TEST_CASE("GPU rejects bad frames and supports repeated resource lifetimes", "[gpu]")
{
    Context context;
    for (int i = 0; i < 12; ++i)
    {
        render_gl::Renderer renderer(glfwGetProcAddress);
        renderer.reserve({4, 6, 1, 1});
        renderer.upload_texture(TextureId{1}, kAtlas);
        REQUIRE_THROWS(renderer.upload_texture(TextureId{1}, kAtlas));
        const auto vertices = quad(0, 0, 1, 1);
        const std::array<DrawCommand, 1> commands{{{TextureId{99}, 0, 6, BlendMode::Over}}};
        REQUIRE_THROWS(renderer.prepare({vertices, std::span(kIndices).first(6), commands}));
        renderer.prepare({{}, {}, {}});
        renderer.render({0, 64, 64}, {});
        renderer.render({0, 0, 0}, {});
        REQUIRE(glGetError() == GL_NO_ERROR);
    }
}

TEST_CASE("Centered GL output preserves pixels and grows for either mirror direction", "[gpu]")
{
    if (std::getenv("NEKOMOTE_TEST_GL2") || std::getenv("NEKOMOTE_TEST_GLES"))
        return;
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    GLint maximum = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum);
    if (maximum < 3840)
        SKIP("4K texture unavailable");
    auto reference = renderer.create_peer();
    Output output;
    output.resize(3840, 64);
    const render_gl::Target target{output.framebuffer, 3840, 64};
    for (auto* r : {&renderer, &reference})
    {
        r->reserve({4, 6, 1, 1});
        r->upload_texture(TextureId{1}, kAtlas);
    }
    const std::array<DrawCommand, 1> commands{
        {{TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::PreserveTranslucent}}};
    for (float displacement : {883.25f, -1234.5f, 0.25f})
    {
        auto vertices = quad(0, 0, 1, 1);
        for (auto& vertex : vertices)
            vertex.x += displacement;
        const RenderFrame frame{vertices, std::span(kIndices).first(6), commands,
                                ColorComposition::ProtectedStraight};
        reference.prepare(frame);
        reference.resize_output(3840, 64);
        renderer.prepare_centered(frame, 3840, 64);
        if (displacement == 883.25f)
            REQUIRE_THROWS(renderer.render(target, {1920, 0, 2}));
        for (bool mirror : {false, true})
        {
            const render_gl::View view{1920, 0, 1, {.1f, .2f, .3f, 1}, .7f, mirror};
            reference.render(target, view);
            const auto expected = reference.capture(target);
            renderer.render(target, view);
            REQUIRE(renderer.capture(target).pixels == expected.pixels);
            GLint viewport[4]{};
            glGetIntegerv(GL_VIEWPORT, viewport);
            REQUIRE(viewport[2] == target.width);
        }
        if (displacement != 883.25f)
            REQUIRE_NOTHROW(renderer.render(target, {1920, 0, 2}));
    }
}

TEST_CASE("GPU protected straight colour differs from ordinary premultiplied over", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({8, 12, 2, 2});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 128}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 255, 0, 255}});
    const auto red = quad(0.5f, 0.5f, 0.5f, 0.5f);
    auto green = quad(0.5f, 0.5f, 0.5f, 0.5f, 0.5f);
    std::array<RenderVertex, 8> vertices{};
    std::copy(red.begin(), red.end(), vertices.begin());
    std::copy(green.begin(), green.end(), vertices.begin() + 4);
    std::array<DrawCommand, 2> commands{
        {{TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::PreserveTranslucent},
         {TextureId{2}, 6, 6, BlendMode::Over, ColorProtection::PreserveTranslucent}}};
    RenderFrame frame{vertices, kIndices, commands, ColorComposition::ProtectedStraight};
    renderer.prepare(frame);
    REQUIRE_THROWS(renderer.render({output.framebuffer, 64, 64}, {}));
    renderer.resize_output(64, 64);
    GLint green_bits = 0;
    if (std::getenv("NEKOMOTE_TEST_GL2"))
        glGetIntegerv(GL_GREEN_BITS, &green_bits);
    else
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                              GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE, &green_bits);
    INFO("mask attachment green bits=" << green_bits);
    renderer.render({output.framebuffer, 64, 64}, {});
    auto sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[0] >= 63);
    REQUIRE(sample[0] <= 65);
    REQUIRE(sample[1] >= 190);
    REQUIRE(sample[1] <= 192);
    REQUIRE(sample[3] >= 191);
    REQUIRE(sample[3] <= 192);
    frame.commands = std::span(commands).first(1);
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[0] == 255);
    REQUIRE(sample[3] == 128);
    commands[0].protection = ColorProtection::None;
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[0] >= 127);
    REQUIRE(sample[0] <= 129);
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("Premultiplied groups restore the host after masking and fade only once", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({4, 6, 2, 3, 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 128}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 255, 0, 128}});
    renderer.upload_texture(TextureId{3}, ImageRgba8{1, 1, {255, 255, 255, 255}});
    const auto vertices = quad(0, 0, 1, 1);
    std::array<DrawCommand, 2> commands{
        {{TextureId{1}, 0, 6},
         {TextureId{2}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<DrawCommand, 1> sources{{{TextureId{3}, 0, 6}}};
    const std::array<MaskDefinition, 1> masks{{{0, 1}}};
    RenderFrame frame{vertices, std::span(kIndices).first(6),
                      commands, ColorComposition::PremultipliedGroup,
                      sources,  masks};
    const render_gl::Target target{output.framebuffer, 64, 64};
    for (const auto alpha : {1.f, .5f, 0.f, 1.f, .5f})
    {
        renderer.prepare_centered(frame, 64, 64,
                                  alpha == 1.f ? GroupAlpha::Unit : GroupAlpha::Variable);
        if (alpha == 1.f)
            REQUIRE_THROWS(renderer.render(target, {0, 0, 1, {}, .5f}));
        render_gl::View view;
        view.alpha = alpha;
        renderer.render(target, view);
        const auto sample = pixel(renderer.capture(target), 32, 32);
        REQUIRE(std::abs(int(sample[3]) - int(192 * alpha)) <= 1);
        if (alpha > 0)
        {
            REQUIRE(std::abs(int(sample[0]) - 85) <= 2);
            REQUIRE(std::abs(int(sample[1]) - 170) <= 2);
        }
    }
    commands[0].protection = ColorProtection::PreserveTranslucent;
    REQUIRE_THROWS(renderer.prepare(frame));
}

TEST_CASE("GPU multiply preserves alpha, weights opacity and restores ordinary over", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.resize_output(64, 64);
    renderer.reserve({8, 12, 3, 4});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {200, 100, 50, 255}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {128, 64, 255, 128}});
    renderer.upload_texture(TextureId{3}, ImageRgba8{1, 1, {255, 0, 0, 128}});
    renderer.upload_texture(TextureId{4}, ImageRgba8{1, 1, {200, 100, 50, 128}});
    const auto background = quad(0.5f, 0.5f, 0.5f, 0.5f);
    const auto multiply = quad(0.5f, 0.5f, 0.5f, 0.5f, 0.5f);
    std::array<RenderVertex, 8> vertices{};
    std::copy(background.begin(), background.end(), vertices.begin());
    std::copy(multiply.begin(), multiply.end(), vertices.begin() + 4);
    std::array<DrawCommand, 3> commands{{{TextureId{1}, 0, 6, BlendMode::Over},
                                         {TextureId{2}, 6, 6, BlendMode::Multiply},
                                         {TextureId{3}, 0, 6, BlendMode::Over}}};
    RenderFrame frame{vertices, kIndices, std::span(commands).first(2),
                      ColorComposition::ProtectedStraight};
    renderer.prepare(frame);
    renderer.resize_output(64, 64);
    renderer.render({output.framebuffer, 64, 64}, {});
    auto sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    // Source RGB is lerped against white using texture alpha * node opacity.
    REQUIRE(sample[0] >= 174);
    REQUIRE(sample[0] <= 176);
    REQUIRE(sample[1] >= 80);
    REQUIRE(sample[1] <= 82);
    REQUIRE(sample[2] == 50);
    REQUIRE(sample[3] == 255);
    render_gl::View faded{};
    faded.alpha = 0.5f;
    renderer.render({output.framebuffer, 64, 64}, faded);
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[0] >= 173);
    REQUIRE(sample[0] <= 177);
    REQUIRE(sample[3] >= 127);
    REQUIRE(sample[3] <= 128);

    // Following Over must use straight shader RGB again, even across frames.
    frame.commands = commands;
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[0] >= 214);
    REQUIRE(sample[0] <= 216);
    REQUIRE(sample[1] >= 39);
    REQUIRE(sample[1] <= 41);
    REQUIRE(sample[3] == 255);
    allocation_count = 0;
    track_allocations = true;
    for (int i = 0; i < 100; ++i)
    {
        renderer.prepare(frame);
        renderer.render({output.framebuffer, 64, 64}, {});
    }
    track_allocations = false;
    REQUIRE(allocation_count == 0);
    commands[0].texture = TextureId{4};
    frame.commands = std::span(commands).first(2);
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[3] == 128); // Multiply must not accumulate source alpha.
    REQUIRE(sample[0] >= 86);
    REQUIRE(sample[0] <= 89);
    frame.commands = std::span(commands).subspan(1, 1);
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32)[3] == 0);
    commands[1].protection = ColorProtection::PreserveTranslucent;
    REQUIRE_THROWS(renderer.prepare(frame));
    commands[1].protection = ColorProtection::None;
    frame.composition = ColorComposition::PremultipliedOver;
    REQUIRE_THROWS(renderer.prepare(frame));
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("GPU alpha masks union with observed five-bit precision and reuse resized resources",
          "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({8, 12, 1, 2, 2, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 128}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 255, 0, 255}});
    auto vertices = quad(0.5f, 0.5f, 0.5f, 0.5f);
    std::array<DrawCommand, 1> commands{
        {{TextureId{2}, 0, 6, BlendMode::Over, ColorProtection::PreserveTranslucent, MaskId{1}}}};
    std::array<DrawCommand, 2> mask_commands{
        {{TextureId{1}, 0, 6, BlendMode::Over}, {TextureId{1}, 0, 6, BlendMode::Over}}};
    std::array<MaskDefinition, 1> masks{{{0, 2}}};
    RenderFrame frame{vertices,      std::span(kIndices).first(6),
                      commands,      ColorComposition::ProtectedStraight,
                      mask_commands, masks};
    renderer.prepare(frame);
    renderer.resize_output(64, 64);
    GLint green_bits = 0;
    if (std::getenv("NEKOMOTE_TEST_GL2"))
        glGetIntegerv(GL_GREEN_BITS, &green_bits);
    else
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                              GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE, &green_bits);
    INFO("mask attachment green bits=" << green_bits);
    renderer.render({output.framebuffer, 64, 64}, {});
    auto sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[1] == 255);
    INFO("mask alpha=" << static_cast<int>(sample[3]));
    REQUIRE(sample[3] >= 197);
    REQUIRE(sample[3] <= 198); // quantized union: 16/31 then 24/31; sampling rounds to RGBA8
    // Complement the union once, not each source before blending.
    masks[0].inverted = true;
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[3] >= 57);
    REQUIRE(sample[3] <= 58);
    masks[0].command_count = 0;
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    sample = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
    REQUIRE(sample[3] == 255);
    masks[0].inverted = false;
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32)[3] == 0);
    masks[0].command_count = 2;
    renderer.prepare(frame);
    for (int i = 0; i < 120; ++i)
        renderer.render({output.framebuffer, 64, 64}, {});
    allocation_count = 0;
    track_allocations = true;
    for (int i = 0; i < 100; ++i)
    {
        renderer.prepare(frame);
        renderer.resize_output(64, 64);
        renderer.render({output.framebuffer, 64, 64}, {});
    }
    track_allocations = false;
    REQUIRE(allocation_count == 0);
    output.resize(128, 128);
    REQUIRE_THROWS(renderer.render({output.framebuffer, 128, 128}, {}));
    renderer.resize_output(128, 128);
    renderer.render({output.framebuffer, 128, 128}, {0, 0, 2, {}});
    sample = pixel(renderer.capture({output.framebuffer, 128, 128}), 64, 64);
    REQUIRE(sample[3] >= 197);
    REQUIRE(sample[3] <= 198);
    masks[0] = {2, 1};
    REQUIRE_THROWS(renderer.prepare(frame));
    masks[0] = {0, 2};
    mask_commands[0].mask = MaskId{1};
    REQUIRE_THROWS(renderer.prepare(frame)); // recursive mask reads are explicitly unsupported
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("Small masked highlights share the group clip at reduced mask resolution", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(800, 1080);
    renderer.reserve({12, 18, 3, 2, 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 255}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 0, 0, 255}});
    auto color = quad(0, 0, 1, 1);
    color[0].x = color[3].x = 447;
    color[1].x = color[2].x = 455;
    color[0].y = color[1].y = 545;
    color[2].y = color[3].y = 572;
    auto mask = quad(0, 0, 1, 1);
    mask[1].x = mask[2].x = 800;
    mask[2].y = mask[3].y = 1080;
    std::array<RenderVertex, 12> vertices{};
    std::copy(color.begin(), color.end(), vertices.begin());
    std::copy(mask.begin(), mask.end(), vertices.begin() + 4);
    for (std::size_t i = 0; i < 4; ++i)
    {
        vertices[i + 8] = mask[i];
        vertices[i + 8].color[3] = 0;
    }
    const std::array<DrawCommand, 3> commands{
        {{TextureId{1}, 12, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{1}, 0, 0, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<std::uint32_t, 18> indices{0, 1, 2, 0, 2, 3,  4, 5,  6,
                                                4, 6, 7, 8, 9, 10, 8, 10, 11};
    const std::array<DrawCommand, 1> mask_commands{{{TextureId{2}, 6, 6, BlendMode::Over}}};
    const std::array<MaskDefinition, 1> masks{{{0, 1}}};
    renderer.prepare(
        {vertices, indices, commands, ColorComposition::ProtectedStraight, mask_commands, masks});
    renderer.resize_output(800, 1080);
    render_gl::View view;
    renderer.render({output.framebuffer, 800, 1080}, view);
    REQUIRE(pixel(renderer.capture({output.framebuffer, 800, 1080}), 454, 550) ==
            std::array<std::uint8_t, 4>{255, 0, 0, 255});
    view.flip_x = true;
    renderer.render({output.framebuffer, 800, 1080}, view);
    REQUIRE(pixel(renderer.capture({output.framebuffer, 800, 1080}), 345, 550) ==
            std::array<std::uint8_t, 4>{255, 0, 0, 255});
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("GL overlapping masks preserve independent unions across channel exhaustion", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(71, 69);
    renderer.reserve({4, 6, 5, 5, 5, 4});
    const auto vertices = quad(0, 0, 1, 1);

    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 255}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 0, 0, 0}});
    renderer.upload_texture(TextureId{3}, ImageRgba8{1, 1, {0, 0, 0, 128}});
    renderer.upload_texture(TextureId{4}, ImageRgba8{1, 1, {255, 255, 255, 255}});
    const std::array<DrawCommand, 5> sources{{{TextureId{1}, 0, 6},
                                              {TextureId{2}, 0, 6},
                                              {TextureId{3}, 0, 6},
                                              {TextureId{3}, 0, 6},
                                              {TextureId{2}, 0, 6}}};
    const std::array<MaskDefinition, 4> masks{{{0, 1}, {1, 1}, {2, 2}, {4, 1}}};
    // Full red, invisible white, then white at 24/31 coverage. Revisit the
    // empty mask before forcing another overlapping mask into fresh storage.
    const std::array<DrawCommand, 5> commands{
        {{TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{4}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{2}},
         {TextureId{4}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{3}},
         {TextureId{4}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{2}},
         {TextureId{4}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{4}}}};
    const RenderFrame frame{vertices, std::span(kIndices).first(6),
                            commands, ColorComposition::ProtectedStraight,
                            sources,  masks};
    renderer.prepare(frame);
    renderer.resize_output(71, 69);
    const render_gl::Target target{output.framebuffer, 71, 69};
    renderer.render(target, {});
    const auto color = pixel(renderer.capture(target), 32, 32);
    REQUIRE(color[0] == 255);
    REQUIRE(color[1] >= 197);
    REQUIRE(color[1] <= 198);
    REQUIRE(color[2] == color[1]);
    REQUIRE(color[3] == 255);

    // The fourth union must sample its own left half. At these origins it
    // fits on the right, on the left, or touches the edge and needs a new batch.
    renderer.upload_texture(TextureId{5}, ImageRgba8{2, 1, {0, 0, 0, 255, 0, 0, 0, 0}});
    auto split = sources;
    split.back().texture = TextureId{5};
    renderer.prepare({vertices, std::span(kIndices).first(6), commands,
                      ColorComposition::ProtectedStraight, split, masks});
    output.resize(259, 69);
    renderer.resize_output(259, 69);
    const render_gl::Target wide{output.framebuffer, 259, 69};
    for (int x : {24, 112, 0})
    {
        renderer.render(wide, {static_cast<float>(x), 0, 1});
        const auto image = renderer.capture(wide);
        REQUIRE(pixel(image, x + 8, 32) == std::array<std::uint8_t, 4>{255, 255, 255, 255});
        REQUIRE(pixel(image, x + 56, 32) == color);
    }
}

TEST_CASE("Opacity-zero source vertices retain full texture mask coverage", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({8, 12, 1, 2, 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 255}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 255, 0, 255}});
    const auto color = quad(0, 0, 1, 1);
    const auto mask = quad(0, 0, 1, 1, 0);
    std::array<RenderVertex, 8> vertices;
    std::copy(color.begin(), color.end(), vertices.begin());
    std::copy(mask.begin(), mask.end(), vertices.begin() + 4);
    std::array<DrawCommand, 1> commands{
        {{TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    std::array<DrawCommand, 1> mask_commands{{{TextureId{2}, 6, 6, BlendMode::Over}}};
    std::array<MaskDefinition, 1> masks{{{0, 1}}};
    renderer.prepare(
        {vertices, kIndices, commands, ColorComposition::ProtectedStraight, mask_commands, masks});
    renderer.resize_output(64, 64);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32) ==
            std::array<unsigned char, 4>{255, 0, 0, 255});
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("Model compositing preserves a host background in all composition modes", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.resize_output(64, 64);
    renderer.reserve({4, 6, 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 128}});
    const auto vertices = quad(0, 0, 1, 1);
    std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    for (const auto composition :
         {ColorComposition::PremultipliedOver, ColorComposition::ProtectedStraight,
          ColorComposition::PremultipliedGroup})
    {
        commands[0].protection = composition == ColorComposition::ProtectedStraight
                                     ? ColorProtection::PreserveTranslucent
                                     : ColorProtection::None;
        renderer.prepare({vertices, std::span(kIndices).first(6), commands, composition});
        renderer.resize_output(64, 64);
        glBindFramebuffer(GL_FRAMEBUFFER, output.framebuffer);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        renderer.render({output.framebuffer, 64, 64}, {}, render_gl::TargetContents::Preserve);
        auto p = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
        REQUIRE(p[0] >= 127);
        REQUIRE(p[0] <= 129);
        REQUIRE(p[1] == 0);
        REQUIRE(p[2] >= 126);
        REQUIRE(p[2] <= 128);
        REQUIRE(p[3] == 255);
        renderer.render({output.framebuffer, 64, 64}, {});
        p = pixel(renderer.capture({output.framebuffer, 64, 64}), 32, 32);
        REQUIRE(p[2] == 0);
        REQUIRE(p[3] == 128);
    }
}

#ifdef NEKOMOTE_HAS_ABI
TEST_CASE("C renderer validates real handles and cannot reuse failed frames", "[gpu][abi]")
{
    Context context;
    auto* renderer = nekomote_renderer_create(glfwGetProcAddress);
    REQUIRE(renderer);
    const std::unique_ptr<nekomote_renderer, decltype(&nekomote_renderer_destroy)> owner(
        renderer, nekomote_renderer_destroy);
    Output output;
    output.resize(64, 64);
    const std::array<std::uint8_t, 4> red{255, 0, 0, 255};
    REQUIRE(nekomote_renderer_reserve(renderer, {0, 0, 0, 1, 0, 0}) == NEKOMOTE_OK);
    REQUIRE(nekomote_renderer_upload_texture(renderer, 1, 1, 1, red.data(), 3) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_renderer_upload_texture(renderer, 1, -1, 1, red.data(), 4) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_renderer_upload_texture(renderer, 1, 1, 1, red.data(), 4) == NEKOMOTE_OK);
    REQUIRE(nekomote_renderer_resize_output(renderer, 0, 64) == NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_renderer_resize_output(renderer, 64, 64) == NEKOMOTE_OK);
    std::array<nekomote_vertex, 4> vertices{{{0, 0, 0, 0, {1, 1, 1, 1}},
                                             {64, 0, 1, 0, {1, 1, 1, 1}},
                                             {64, 64, 1, 1, {1, 1, 1, 1}},
                                             {0, 64, 0, 1, {1, 1, 1, 1}}}};
    nekomote_draw_command command{1, 0, 6, NEKOMOTE_BLEND_OVER, NEKOMOTE_PROTECTION_NONE, 0};
    nekomote_render_frame frame{vertices.data(),
                                vertices.size(),
                                kIndices.data(),
                                6,
                                &command,
                                1,
                                NEKOMOTE_COMPOSITION_PREMULTIPLIED_OVER,
                                nullptr,
                                0,
                                nullptr,
                                0};
    // No reserve yet: the copy must allocate, and the C entry must contain OOM.
    fail_allocations = true;
    const auto failure = nekomote_renderer_prepare(renderer, frame);
    fail_allocations = false;
    REQUIRE(failure == NEKOMOTE_ERROR_OUT_OF_MEMORY);
    REQUIRE(nekomote_last_error() == NEKOMOTE_ERROR_OUT_OF_MEMORY);
    REQUIRE(nekomote_error_message());
    REQUIRE(nekomote_renderer_reserve(renderer, {4, 6, 1, 1, 0, 0}) == NEKOMOTE_OK);
    // The host may overwrite both arrays immediately after prepare. The
    // render below must still cover the centre of the target in red.
    auto scratch_vertices = vertices;
    auto scratch_indices = kIndices;
    auto scratch = frame;
    scratch.vertices = scratch_vertices.data();
    scratch.indices = scratch_indices.data();
    REQUIRE(nekomote_renderer_prepare(renderer, scratch) == NEKOMOTE_OK);
    scratch_vertices.fill({});
    scratch_indices.fill(0);
    nekomote_render_view view{};
    view.scale = view.alpha = 1;
    const nekomote_render_target target{output.framebuffer, 64, 64};
    // A real incomplete GPU target must produce a renderer error, not ABI OK.
    Output incomplete;
    REQUIRE(nekomote_renderer_render(renderer, {incomplete.framebuffer, 64, 64}, view,
                                     NEKOMOTE_TARGET_CLEAR) == NEKOMOTE_ERROR_RENDERER);
    REQUIRE(std::string(nekomote_error_message()).find("render frame: GL error") !=
            std::string::npos);
    REQUIRE(glGetError() == GL_NO_ERROR);
    REQUIRE(nekomote_renderer_render(renderer, target, view, NEKOMOTE_TARGET_CLEAR) == NEKOMOTE_OK);
    render_gl::Renderer inspector(glfwGetProcAddress);
    REQUIRE(pixel(inspector.capture({output.framebuffer, 64, 64}), 32, 32) == red);
    for (const auto invalid : {0, 1, 2, 3, 4, 5, 6})
    {
        auto bad = frame;
        auto bad_command = command;
        bad.commands = &bad_command;
        if (invalid == 0)
            bad_command.blend = static_cast<nekomote_blend_mode>(999);
        else if (invalid == 1)
            bad_command.protection = static_cast<nekomote_color_protection>(999);
        else if (invalid == 2)
            bad.composition = static_cast<nekomote_color_composition>(999);
        else if (invalid == 3)
            bad.vertices = nullptr;
        else if (invalid == 4)
            bad.vertex_count = std::numeric_limits<std::size_t>::max();
        else if (invalid == 5)
            bad.index_count = std::numeric_limits<std::size_t>::max();
        else
            bad.command_count = std::numeric_limits<std::size_t>::max();
        REQUIRE(nekomote_renderer_prepare(renderer, bad) == NEKOMOTE_ERROR_INVALID_INPUT);
        glBindFramebuffer(GL_FRAMEBUFFER, output.framebuffer);
        glClearColor(1, 1, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        REQUIRE(nekomote_renderer_render(renderer, target, view, NEKOMOTE_TARGET_PRESERVE) ==
                NEKOMOTE_ERROR_RENDERER);
        REQUIRE(pixel(inspector.capture({output.framebuffer, 64, 64}), 32, 32) ==
                std::array<std::uint8_t, 4>{255, 255, 255, 255});
        REQUIRE(nekomote_renderer_prepare(renderer, frame) == NEKOMOTE_OK);
    }
    allocation_count = 0;
    track_allocations = true;
    for (int i = 0; i < 100; ++i)
    {
        (void)nekomote_renderer_prepare(renderer, frame);
        (void)nekomote_renderer_render(renderer, target, view, NEKOMOTE_TARGET_CLEAR);
    }
    track_allocations = false;
    REQUIRE(allocation_count == 0);
    // The C frame carries polarity without changing the mask definition's size.
    REQUIRE(nekomote_renderer_reserve(renderer, {4, 6, 1, 1, 1, 1}) == NEKOMOTE_OK);
    const auto source = command;
    command.mask = 1;
    nekomote_mask_definition mask{NEKOMOTE_MASK_INVERTED, 1};
    frame.composition = NEKOMOTE_COMPOSITION_PROTECTED_STRAIGHT;
    frame.mask_commands = &source;
    frame.mask_command_count = 1;
    frame.masks = &mask;
    frame.mask_count = 1;
    REQUIRE(nekomote_renderer_prepare(renderer, frame) == NEKOMOTE_OK);
    REQUIRE(nekomote_renderer_resize_output(renderer, 64, 64) == NEKOMOTE_OK);
    REQUIRE(nekomote_renderer_render(renderer, target, view, NEKOMOTE_TARGET_CLEAR) == NEKOMOTE_OK);
    REQUIRE(pixel(inspector.capture({output.framebuffer, 64, 64}), 32, 32)[3] == 0);
    mask.first_command = 0;
    REQUIRE(nekomote_renderer_prepare(renderer, frame) == NEKOMOTE_OK);
    REQUIRE(nekomote_renderer_render(renderer, target, view, NEKOMOTE_TARGET_CLEAR) == NEKOMOTE_OK);
    REQUIRE(pixel(inspector.capture({output.framebuffer, 64, 64}), 32, 32) == red);
    REQUIRE(nekomote_renderer_prepare(renderer, {}) == NEKOMOTE_OK);
    REQUIRE(glGetError() == GL_NO_ERROR);
}
#endif

TEST_CASE("UI text culling matches raster scissoring at fractional clip edges", "[gpu][ui]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    render_gl::UiRenderer ui;
    REQUIRE(ui.init(64, 64));
    REQUIRE(ui.init_font("", 36));
    REQUIRE(ui.font()->prepare_text("AVgj f"));
    ui.set_render_target(output.framebuffer);
    bool saw_visible = false, saw_invisible = false;
    const auto paint = [&](float x, float y, bool cull)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, output.framebuffer);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        ui.begin_frame();
        ui.push_clip_rect(10.75f, 11.5f, 35.75f, 26.5f);
        if (!cull)
        {
            // Keep the GPU clip but bypass the CPU culling state, giving a
            // raster reference with the same integer scissor and real glyphs.
            std::array<GLint, 4> clip;
            glGetIntegerv(GL_SCISSOR_BOX, clip.data());
            ui.pop_clip_rect();
            glEnable(GL_SCISSOR_TEST);
            glScissor(clip[0], clip[1], clip[2], clip[3]);
        }
        ui.draw_text(x, y, "AVgj f", 16, {1, 1, 1, 1});
        ui.pop_clip_rect();
        // Pop must restore ordinary unscissored text on the same frame.
        ui.draw_text(2, 48, "f", 12, {1, 0, 0, 1});
        ui.end_frame();
        return reader.capture({output.framebuffer, 64, 64});
    };
    const std::array<std::array<float, 2>, 9> positions{{
        {-200, -70},
        {-60, 15},
        {-4, 15},
        {5, 5},
        {5, 10.75f},
        {11.25f, 20},
        {11.25f, 37.75f},
        {11.25f, 39.25f},
        {11.25f, 95},
    }};
    for (const auto& position : positions)
    {
        const auto reference = paint(position[0], position[1], false);
        const auto candidate = paint(position[0], position[1], true);
        REQUIRE(candidate.pixels == reference.pixels);
        // The scissored text is white, the pop sentinel is red.
        bool visible = false;
        for (std::size_t i = 1; i < reference.pixels.size(); i += 4)
            visible = visible || reference.pixels[i] != 0;
        saw_visible = saw_visible || visible;
        saw_invisible = saw_invisible || !visible;
    }
    REQUIRE(saw_visible);
    REQUIRE(saw_invisible);
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("UI draws to its explicit host target and reinitializes its font", "[gpu][ui]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output, sentinel;
    output.resize(64, 64);
    sentinel.resize(64, 64);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    render_gl::UiRenderer ui;
    nekomote::ui::Context layout;
    layout.init(&ui);
    nekomote::ui::IconState icon;
    nekomote::ui::SidebarState sidebar;
    const auto paint = [&]
    {
        ui.begin_frame();
        // Include the idle layout/recovery checks in the warmed allocation
        // measurement. Cover them with red so the host-target assertion remains
        // independent of the control styling.
        layout.toggle_icon(icon, 0);
        layout.sidebar(sidebar, 1.0f / 60.0f);
        ui.draw_solid_rect(0, 0, 64, 64, {1, 0, 0, 1});
        ui.draw_text(4, 4, "菜单 UI", 16, {1, 1, 1, 1});
        layout.end_frame();
        ui.end_frame();
    };
    for (int generation = 0; generation < 2; ++generation)
    {
        REQUIRE(ui.init(64, 64));
        REQUIRE(ui.init_font("", 36));
        REQUIRE(ui.font()->prepare_text("菜单 UI"));
        ui.set_render_target(output.framebuffer);
        // A host or resource upload may leave another FBO bound.
        glBindFramebuffer(GL_FRAMEBUFFER, sentinel.framebuffer);
        paint();
        const auto image = reader.capture({output.framebuffer, 64, 64});
        REQUIRE(pixel(image, 32, 50) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
        std::size_t glyph_pixels = 0;
        for (std::size_t i = 0; i < image.pixels.size(); i += 4)
            glyph_pixels += image.pixels[i + 1] > 0;
        REQUIRE(glyph_pixels > 50);
        REQUIRE(pixel(reader.capture({sentinel.framebuffer, 64, 64}), 32, 50) ==
                std::array<std::uint8_t, 4>{0, 255, 0, 255});
        for (int frame = 0; frame < 10; ++frame)
            paint();
        allocation_count = 0;
        track_allocations = true;
        for (int frame = 0; frame < 120; ++frame)
            paint();
        track_allocations = false;
        REQUIRE(allocation_count == 0);
        ui.reset();
    }
}

TEST_CASE("UI retains antialiased edges for zero-radius rounded rectangles", "[gpu][ui]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    render_gl::UiRenderer ui;
    REQUIRE(ui.init(64, 64));
    ui.set_render_target(output.framebuffer);
    for (float x : {16.0f, 16.25f})
    {
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        ui.begin_frame();
        ui.draw_rounded_rect(x, 16, 32, 32, 0, {1, 1, 1, 1}, {0, 0, 0, 0}, 0);
        ui.end_frame();
        const auto image = reader.capture({output.framebuffer, 64, 64});
        REQUIRE(pixel(image, 32, 32)[3] == 255);
        REQUIRE(pixel(image, 16, 32)[3] > 128);
        REQUIRE(pixel(image, 16, 32)[3] < 220);
    }
}

TEST_CASE("UI queued text survives atlas growth during another draw", "[gpu][ui][font]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(512, 128);
    std::string incoming;
    for (char c = '!'; c <= '~'; ++c)
        incoming.push_back(c);
    const std::string pending(160, 'A');
    const auto paint = [&](bool flush_before_growth)
    {
        render_gl::UiRenderer ui;
        REQUIRE(ui.init(512, 128));
        REQUIRE(ui.init_font("", 256));
        ui.set_render_target(output.framebuffer);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        ui.begin_frame();
        ui.draw_text(2, 2, pending.c_str(), 14, {1, 0, 0, 1});
        if (flush_before_growth)
        {
            ui.push_clip_rect(0, 0, 512, 128);
            ui.pop_clip_rect();
        }
        ui.set_global_alpha(.5f);
        ui.draw_text(2, 36, incoming.c_str(), 14, {0, 1, 1, 1});
        REQUIRE(ui.font()->texture_height() > 1024);
        ui.end_frame();
        return reader.capture({output.framebuffer, 512, 128});
    };
    const auto reference = paint(true), batched = paint(false);
    REQUIRE(batched.pixels == reference.pixels);
    REQUIRE(std::any_of(batched.pixels.begin(), batched.pixels.end(),
                        [](auto value) { return value != 0; }));
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("UI flushes queued resource and viewport users before changes", "[gpu][ui]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(128, 128);
    const auto paint = [&](bool explicit_flush)
    {
        render_gl::UiRenderer ui;
        REQUIRE(ui.init(128, 128));
        REQUIRE(ui.init_font("", 36));
        REQUIRE(ui.font()->prepare_text("AAA"));
        const ImageRgba8 icon{1, 1, {0, 255, 0, 255}};
        const auto texture = ui.upload_icon(icon);
        REQUIRE(texture != 0);
        ui.set_render_target(output.framebuffer);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        ui.begin_frame();
        const auto flush = [&]
        {
            if (explicit_flush)
            {
                ui.push_clip_rect(0, 0, 128, 128);
                ui.pop_clip_rect();
            }
        };
        ui.draw_icon(90, 4, 24, 24, texture, {1, 1, 1, 1});
        flush();
        ui.destroy_icon(texture);
        ui.draw_text(2, 2, "AAA", 18, {1, 0, 0, 1});
        flush();
        REQUIRE(ui.init_font("", 48));
        REQUIRE(ui.font()->prepare_text("BBB"));
        ui.set_global_alpha(.5f);
        ui.draw_text(2, 50, "BBB", 18, {0, 0, 1, 1});
        flush();
        ui.resize(256, 256);
        ui.end_frame();
        return reader.capture({output.framebuffer, 128, 128});
    };
    const auto reference = paint(true), batched = paint(false);
    REQUIRE(batched.pixels == reference.pixels);
    REQUIRE(pixel(batched, 100, 16) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("UI target changes take effect at the next begin frame", "[gpu][ui]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output first, second;
    first.resize(64, 64);
    second.resize(64, 64);
    render_gl::UiRenderer ui;
    REQUIRE(ui.init(64, 64));
    ui.set_render_target(first.framebuffer);
    ui.begin_frame();
    ui.draw_solid_rect(0, 0, 64, 64, {1, 0, 0, 1});
    ui.set_render_target(second.framebuffer);
    ui.end_frame();
    REQUIRE(pixel(reader.capture({first.framebuffer, 64, 64}), 32, 32) ==
            std::array<std::uint8_t, 4>{255, 0, 0, 255});
    ui.begin_frame();
    ui.draw_solid_rect(0, 0, 64, 64, {0, 0, 1, 1});
    ui.end_frame();
    REQUIRE(pixel(reader.capture({second.framebuffer, 64, 64}), 32, 32) ==
            std::array<std::uint8_t, 4>{0, 0, 255, 255});
}

TEST_CASE("UI preserves colors when batches switch between constant and mixed attributes",
          "[gpu][ui][batching]")
{
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(128, 128);
    const auto paint = [&](bool flush_each_draw)
    {
        render_gl::UiRenderer ui;
        REQUIRE(ui.init(128, 128));
        REQUIRE(ui.init_font("", 36));
        REQUIRE(ui.font()->prepare_text("ABC"));
        ui.set_render_target(output.framebuffer);
        ui.begin_frame();
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        const auto flush = [&]
        {
            if (flush_each_draw)
            {
                ui.push_clip_rect(0, 0, 128, 128);
                ui.pop_clip_rect();
            }
        };
        for (int group = 0; group < 3; ++group)
        {
            const float y = static_cast<float>(group) * 40;
            const ui::Color first{1, 0, 0, 1};
            const ui::Color last = group == 1 ? ui::Color{0, 1, 0, 1} : first;
            ui.set_global_alpha(1);
            ui.draw_solid_rect(2, y + 2, 18, 10, first);
            flush();
            ui.draw_arrow(32, y + 7, 5, false, first);
            flush();
            ui.draw_solid_rect(42, y + 2, 18, 10, last);
            flush();
            ui.draw_text(2, y + 16, "A", 14, first);
            flush();
            ui.draw_text(22, y + 16, "B", 14, first);
            flush();
            ui.set_global_alpha(group == 1 ? .5f : 1.0f);
            ui.draw_text(42, y + 16, "C", 14, last);
            flush();
        }
        ui.end_frame();
        return reader.capture({output.framebuffer, 128, 128});
    };
    const auto reference = paint(true), batched = paint(false);
    REQUIRE(batched.pixels == reference.pixels);
    REQUIRE(pixel(batched, 10, 5) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    REQUIRE(pixel(batched, 50, 45) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("UI batches consecutive text, solid rects and arrows into minimal GPU draw calls",
          "[gpu][ui][batching]")
{
    Context context;
    // Resolve entry points for this context, including when this case runs alone.
    render_gl::Renderer loader(glfwGetProcAddress);
    Output output;
    output.resize(400, 600);
    render_gl::UiRenderer ui;
    REQUIRE(ui.init(400, 600));
    REQUIRE(ui.init_font("", 24));
    std::string charset;
    for (int i = 0; i < 30; ++i)
        charset += "Item " + std::to_string(i) + " ";
    REQUIRE(ui.font()->prepare_text(charset.c_str()));
    ui.set_render_target(output.framebuffer);

    ui.begin_frame();
    ui.push_clip_rect(10, 10, 380, 580);
    // 10 solid rects and 5 arrows of various colors
    for (int i = 0; i < 10; ++i)
        ui.draw_solid_rect(20, 20 + static_cast<float>(i) * 10, 100, 8,
                           {0.1f * static_cast<float>(i), 0.5f, 0.8f, 1.0f});
    for (int i = 0; i < 5; ++i)
        ui.draw_arrow(150 + static_cast<float>(i) * 20, 30, 6.0f, i % 2 == 0,
                      {0.9f, 0.2f * static_cast<float>(i), 0.1f, 1.0f});
    // Switching to text should flush the triangle batch (draw call 1)
    for (int i = 0; i < 20; ++i)
    {
        const std::string label = "Item " + std::to_string(i);
        ui.draw_text(20, 150 + static_cast<float>(i) * 18, label.c_str(), 14,
                     {0.2f, 0.8f, 0.1f * static_cast<float>(i % 10), 1.0f});
    }
    // Identical rounded rectangles retain their antialiasing shader in batch 3.
    for (int i = 0; i < 5; ++i)
        ui.draw_rounded_rect(200, 150 + static_cast<float>(i) * 20, 120, 16, 0.0f,
                             {0.8f, 0.3f, 0.4f, 0.5f}, {0, 0, 0, 0}, 0);
    ui.pop_clip_rect(); // flushes batch 3 (draw call 3)
    ui.end_frame();

    REQUIRE(ui.draw_call_count() == 3);

    // Verify steady-state zero allocation
    for (int i = 0; i < 10; ++i)
    {
        ui.begin_frame();
        ui.push_clip_rect(10, 10, 380, 580);
        for (int j = 0; j < 5; ++j)
            ui.draw_solid_rect(20, 20 + static_cast<float>(j) * 10, 100, 8, {1, 1, 1, 1});
        for (int j = 0; j < 10; ++j)
            ui.draw_text(20, 150 + static_cast<float>(j) * 18, "Item 1", 14, {1, 1, 1, 1});
        ui.pop_clip_rect();
        ui.end_frame();
    }
    allocation_count = 0;
    track_allocations = true;
    for (int frame = 0; frame < 120; ++frame)
    {
        ui.begin_frame();
        ui.push_clip_rect(10, 10, 380, 580);
        for (int j = 0; j < 5; ++j)
            ui.draw_solid_rect(20, 20 + static_cast<float>(j) * 10, 100, 8, {1, 1, 1, 1});
        for (int j = 0; j < 10; ++j)
            ui.draw_text(20, 150 + static_cast<float>(j) * 18, "Item 1", 14, {1, 1, 1, 1});
        ui.pop_clip_rect();
        ui.end_frame();
    }
    track_allocations = false;
    REQUIRE(allocation_count == 0);
}

#ifdef NEKOMOTE_HAS_ABI
TEST_CASE("Wallpaper ABI initializes the background and UI with early or late output size",
          "[gpu][abi][integration]")
{
    const auto source = std::filesystem::absolute("assets/characters/chocola/date-a");
    if (!std::filesystem::exists(source / "model.nkm"))
        SKIP("real asset integration unavailable: chocola/date-a");
    struct Assets
    {
        std::filesystem::path path =
            std::filesystem::temp_directory_path() /
            ("nekomote-ui-late-size-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        ~Assets()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } assets;
    std::filesystem::create_directories(assets.path / "characters" / "chocola");
    std::filesystem::create_directories(assets.path / "backgrounds");
    std::filesystem::create_directories(assets.path / "icons");
    std::filesystem::create_directory_symlink(source,
                                              assets.path / "characters" / "chocola" / "date-a");
    REQUIRE(
        asset_io::write_png(assets.path / "backgrounds/bg.png", ImageRgba8{1, 1, {0, 180, 0, 255}})
            .empty());
    REQUIRE(
        asset_io::write_png(assets.path / "icons/toggle.png", ImageRgba8{1, 1, {255, 0, 255, 255}})
            .empty());
    bool early_size = false;
    int expected_background = 0;
    SECTION("Qt Quick supplies the output size before loading a different library")
    {
        early_size = true;
        std::ofstream(assets.path / "panel.json")
            << R"({"version":1,"character":"other/suit","background":"old","fit":true,"fps":120})";
    }
    SECTION("Qt Quick starts a library without backgrounds on black")
    {
        early_size = true;
        expected_background = -1;
        std::filesystem::remove(assets.path / "backgrounds/bg.png");
        std::ofstream(assets.path / "panel.json") << R"({"version":1,"fps":120})";
    }
    SECTION("late output size with a saved background")
    {
        std::ofstream(assets.path / "panel.json")
            << R"({"version":1,"character":"chocola/date-a","background":"bg","fit":true,"fps":120})";
    }
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)> wallpaper{
        nekomote_wallpaper_create(glfwGetProcAddress), nekomote_wallpaper_destroy};
    REQUIRE(wallpaper);
    REQUIRE(nekomote_wallpaper_set_config_path(
                wallpaper.get(), (assets.path / "panel.json").c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_no_save(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_muted(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wallpaper.get(), assets.path.c_str()) == NEKOMOTE_OK);
    if (early_size)
        REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), 64, 64) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_load_initial(wallpaper.get()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_current_background(wallpaper.get()) == expected_background);
    REQUIRE(nekomote_wallpaper_fps_limit(wallpaper.get()) == 120);
    REQUIRE(nekomote_wallpaper_pointer_move(wallpaper.get(), 0, 0, UINT64_MAX) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_gaze_target(wallpaper.get(),
                                               std::numeric_limits<double>::quiet_NaN(),
                                               0) == NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_gaze_target(wallpaper.get(), -200, 500) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_clear_gaze_target(wallpaper.get()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_mouse_button(wallpaper.get(), 0, 99, 1000) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_mouse_button(wallpaper.get(), 0, NEKOMOTE_MOUSE_PRESS, UINT64_MAX) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    if (!early_size)
        REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), 64, 64) == NEKOMOTE_OK);
    nekomote_wallpaper_set_render_target(wallpaper.get(), output.framebuffer);
    REQUIRE(nekomote_wallpaper_set_gl_surface_target(nullptr, output.framebuffer, 0) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    for (int generation = 0; generation < 2; ++generation)
    {
        nekomote_surface_damage damage{};
        REQUIRE(nekomote_wallpaper_set_gl_surface_target(wallpaper.get(), output.framebuffer, 0) ==
                NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_get_surface_damage(wallpaper.get(), &damage) ==
                NEKOMOTE_ERROR_INVALID_INPUT);
        REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_get_surface_damage(wallpaper.get(), &damage) == NEKOMOTE_OK);
        REQUIRE(damage.regions[0].width == 64);
        REQUIRE(damage.regions[0].height == 64);
        const auto corner = pixel(reader.capture({output.framebuffer, 64, 64}), 1, 1);
        REQUIRE(corner[0] == 0);
        REQUIRE(corner[1] == (expected_background < 0 ? 0 : 180));
        REQUIRE(corner[2] == 0);
        REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0) == NEKOMOTE_OK);
        const auto icon = pixel(reader.capture({output.framebuffer, 64, 64}), 34, 30);
        REQUIRE(icon[0] > 200);
        REQUIRE(icon[2] > 200);
        if (generation == 0)
        {
            // Even a retained output must advance on every callback. At
            // 120 Hz two callbacks accumulate one authored animation tick.
            REQUIRE_FALSE(nekomote_wallpaper_paused(wallpaper.get()));
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0) == NEKOMOTE_OK);
            REQUIRE_FALSE(nekomote_wallpaper_needs_render(wallpaper.get()));
            REQUIRE(nekomote_wallpaper_seconds_until_update(nullptr) == 0);
            const auto wait = nekomote_wallpaper_seconds_until_update(wallpaper.get());
            REQUIRE(std::abs(wait - 1.0 / 60) < 1e-8);
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 120) == NEKOMOTE_OK);
            REQUIRE_FALSE(nekomote_wallpaper_needs_render(wallpaper.get()));
            const auto remaining = nekomote_wallpaper_seconds_until_update(wallpaper.get());
            REQUIRE(std::abs(remaining - 1.0 / 120) < 1e-8);
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), remaining) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()));
            REQUIRE(nekomote_wallpaper_seconds_until_update(wallpaper.get()) == 0);
            REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0) == NEKOMOTE_OK);
            REQUIRE_FALSE(nekomote_wallpaper_needs_render(wallpaper.get()));
        }
        REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), -1) == NEKOMOTE_ERROR_INVALID_INPUT);
        REQUIRE(nekomote_wallpaper_set_paused(wallpaper.get(), 1) == NEKOMOTE_OK);
        const auto draw_still = [&]
        {
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_get_surface_damage(wallpaper.get(), &damage) ==
                    NEKOMOTE_ERROR_INVALID_INPUT);
            REQUIRE(nekomote_wallpaper_set_gl_surface_target(wallpaper.get(), output.framebuffer,
                                                             1) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 1.f / 60) == NEKOMOTE_OK);
        };
        draw_still();
        const auto retained = reader.capture({output.framebuffer, 64, 64});
        glBindFramebuffer(GL_FRAMEBUFFER, output.framebuffer);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.9f, 0.1f, 0.6f, 0.7f);
        glClear(GL_COLOR_BUFFER_BIT);
        nekomote_wallpaper_set_render_target(wallpaper.get(), output.framebuffer);
        REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_get_surface_damage(wallpaper.get(), &damage) ==
                NEKOMOTE_ERROR_INVALID_INPUT);
        REQUIRE(reader.capture({output.framebuffer, 64, 64}).pixels == retained.pixels);
        draw_still();
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 0);
        REQUIRE(nekomote_wallpaper_seconds_until_update(wallpaper.get()) == 0);
        REQUIRE(nekomote_wallpaper_set_ui_open(wallpaper.get(), 1) == NEKOMOTE_OK);
        draw_still();
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 1);
        for (int i = 0; i < 30; ++i)
            draw_still();
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 0);
        // An open, settled panel can also be retained while playing.
        REQUIRE(nekomote_wallpaper_set_paused(wallpaper.get(), 0) == NEKOMOTE_OK);
        draw_still();
        REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0) == NEKOMOTE_OK);
        REQUIRE_FALSE(nekomote_wallpaper_needs_render(wallpaper.get()));
        REQUIRE(nekomote_wallpaper_set_paused(wallpaper.get(), 1) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_set_ui_open(wallpaper.get(), 0) == NEKOMOTE_OK);
        draw_still();
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 1);
        for (int i = 0; i < 30; ++i)
            draw_still();
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 0);
        REQUIRE(nekomote_wallpaper_fit(wallpaper.get()) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 1);
        draw_still();
        REQUIRE(nekomote_wallpaper_needs_render(wallpaper.get()) == 0);
        nekomote_wallpaper_reset_gl(wallpaper.get());
        if (generation == 0)
            REQUIRE(nekomote_wallpaper_load_initial(wallpaper.get()) == NEKOMOTE_OK);
    }
    // An optional file that exists but is damaged must report failure, and a
    // corrected file must permit retry without retaining partial UI resources.
    {
        std::ofstream broken(assets.path / "icons/toggle.png", std::ios::trunc);
        broken << "damaged PNG";
    }
    REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0) == NEKOMOTE_ERROR_RENDERER);
    REQUIRE(
        asset_io::write_png(assets.path / "icons/toggle.png", ImageRgba8{1, 1, {255, 0, 255, 255}})
            .empty());
    REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0) == NEKOMOTE_OK);
}
TEST_CASE("An off-output gaze sample renders the same pose as the matching local point",
          "[gpu][abi][integration]")
{
    const auto directory = std::filesystem::absolute("assets/characters/chocola/date-a");
    if (!std::filesystem::exists(directory / "model.nkm"))
        SKIP("real asset integration unavailable: chocola/date-a");
    Context context;
    render_gl::Renderer reader(glfwGetProcAddress);
    Output output;
    output.resize(640, 480);
    const auto capture = [&](auto input)
    {
        std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)> wallpaper{
            nekomote_wallpaper_create(glfwGetProcAddress), nekomote_wallpaper_destroy};
        REQUIRE(wallpaper);
        REQUIRE(nekomote_wallpaper_set_seed(wallpaper.get(), 1) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), 640, 480) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_load_model(wallpaper.get(), (directory / "model.nkm").c_str(),
                                              (directory / "session.nks.json").c_str()) ==
                NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_fit(wallpaper.get()) == NEKOMOTE_OK);
        input(wallpaper.get());
        for (int i = 0; i < 75; ++i)
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 60) == NEKOMOTE_OK);
        nekomote_wallpaper_set_render_target(wallpaper.get(), output.framebuffer);
        REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
        return reader.capture({output.framebuffer, 640, 480});
    };
    const auto reference = capture(
        [](nekomote_wallpaper* wallpaper)
        { REQUIRE(nekomote_wallpaper_pointer_move(wallpaper, -180, 200, 1) == NEKOMOTE_OK); });
    const auto no_input = capture([](nekomote_wallpaper*) {});
    const auto external = capture(
        [](nekomote_wallpaper* wallpaper)
        {
            REQUIRE(nekomote_wallpaper_pointer_move(wallpaper, 600, 200, 1) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_set_gaze_target(wallpaper, -180, 200) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_pointer_leave(wallpaper) == NEKOMOTE_OK);
        });
    REQUIRE(external.pixels != no_input.pixels);
    REQUIRE(external.pixels == reference.pixels);
}

TEST_CASE("Wallpaper ABI ignores asset-local config and uses the XDG config directory",
          "[gpu][abi][integration]")
{
    const auto source = std::filesystem::absolute("assets/characters/chocola/date-a");
    if (!std::filesystem::exists(source / "model.nkm"))
        SKIP("real asset integration unavailable: chocola/date-a");
    if (::geteuid() == 0)
        SKIP("read-only permission scenario requires an unprivileged user");
    struct Fixture
    {
        std::filesystem::path path =
            std::filesystem::temp_directory_path() /
            ("nekomote-config-probe-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::optional<std::string> home, xdg;
        Fixture()
        {
            if (const auto* value = std::getenv("HOME"))
                home = value;
            if (const auto* value = std::getenv("XDG_CONFIG_HOME"))
                xdg = value;
        }
        ~Fixture()
        {
            if (home)
                ::setenv("HOME", home->c_str(), 1);
            else
                ::unsetenv("HOME");
            if (xdg)
                ::setenv("XDG_CONFIG_HOME", xdg->c_str(), 1);
            else
                ::unsetenv("XDG_CONFIG_HOME");
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } fixture;
    const auto assets = fixture.path / "assets";
    std::filesystem::create_directories(assets / "characters/chocola");
    std::filesystem::create_directory_symlink(source, assets / "characters/chocola/date-a");
    const auto configuration = fixture.path / "configuration";
    REQUIRE(::setenv("XDG_CONFIG_HOME", configuration.c_str(), 1) == 0);
    Context context;
    render_gl::Renderer loader(glfwGetProcAddress);
    std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)> wallpaper{
        nekomote_wallpaper_create(glfwGetProcAddress), nekomote_wallpaper_destroy};
    REQUIRE(wallpaper);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wallpaper.get(), assets.c_str()) == NEKOMOTE_OK);
    REQUIRE_FALSE(std::filesystem::exists(assets / "config.json"));
    {
        std::ofstream config(assets / "config.json");
        config << "{}";
    }
    std::filesystem::permissions(assets / "config.json", std::filesystem::perms::owner_read);
    REQUIRE(::unsetenv("HOME") == 0);
    REQUIRE(::unsetenv("XDG_CONFIG_HOME") == 0);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wallpaper.get(), assets.c_str()) ==
            NEKOMOTE_ERROR_IO);
    REQUIRE(std::string(nekomote_error_message()).find("HOME") != std::string::npos);
    std::filesystem::remove(assets / "config.json");
    std::filesystem::create_directory(assets / "config.json");
    REQUIRE(nekomote_wallpaper_set_assets_dir(wallpaper.get(), assets.c_str()) ==
            NEKOMOTE_ERROR_IO);
    REQUIRE(::setenv("XDG_CONFIG_HOME", configuration.c_str(), 1) == 0);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wallpaper.get(), assets.c_str()) == NEKOMOTE_OK);
    REQUIRE_FALSE(std::filesystem::exists(configuration / "nekomote/panel.json"));
}
#endif

TEST_CASE("Scratch masks survive ordinary draws and rebuild after another mask", "[gpu][mask]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    Output output;
    output.resize(64, 64);
    renderer.reserve({8, 12, 6, 2, 1, 2});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 255}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 255, 0, 255}});
    auto left = quad(.5f, .5f, .5f, .5f);
    left[1].x = left[2].x = 24;
    const auto full = quad(.5f, .5f, .5f, .5f);
    std::array<RenderVertex, 8> vertices{};
    std::copy(left.begin(), left.end(), vertices.begin());
    std::copy(full.begin(), full.end(), vertices.begin() + 4);
    const std::array<DrawCommand, 6> commands{
        {{TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{2}, 6, 6, BlendMode::Over},
         {TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{1}, 0, 0, BlendMode::Over, ColorProtection::None, MaskId{2}},
         {TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{2}},
         {TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<DrawCommand, 1> sources{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    std::array<MaskDefinition, 2> masks{{{0, 1}, {0, 0}}};
    const RenderFrame frame{vertices, std::span(kIndices).first(12),
                            commands, ColorComposition::ProtectedStraight,
                            sources,  masks};
    renderer.prepare(frame);
    renderer.resize_output(64, 64);
    for (const bool flip : {false, true})
    {
        render_gl::View view;
        view.flip_x = flip;
        renderer.render({output.framebuffer, 64, 64}, view);
        const auto image = renderer.capture({output.framebuffer, 64, 64});
        REQUIRE(pixel(image, flip ? 56 : 8, 32) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
        REQUIRE(pixel(image, flip ? 8 : 56, 32) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
    }
    masks[0].command_count = 0;
    renderer.prepare(frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(pixel(renderer.capture({output.framebuffer, 64, 64}), 8, 32) ==
            std::array<std::uint8_t, 4>{0, 255, 0, 255});
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("Peer background texture survives its source and is retired after the fade",
          "[gpu][background][lifecycle]")
{
    Context context;
    auto source = std::make_unique<render_gl::Renderer>(glfwGetProcAddress);
    auto renderer = source->create_peer();
    Output output;
    output.resize(64, 64);
    source->reserve({0, 0, 0, 1});
    source->upload_texture(TextureId{7}, ImageRgba8{1, 1, {255, 0, 0, 255}});
    renderer.reserve({8, 12, 2, 2});
    {
        render_gl::Renderer unrelated(glfwGetProcAddress);
        unrelated.reserve({0, 0, 0, 1});
        unrelated.upload_texture(TextureId{7}, ImageRgba8{1, 1, {0, 255, 0, 255}});
        REQUIRE_THROWS(renderer.retain_texture(unrelated, TextureId{7}, TextureId{1}));
    }
    REQUIRE_THROWS(renderer.retain_texture(*source, TextureId{6}, TextureId{1}));
    renderer.retain_texture(*source, TextureId{7}, TextureId{1});
    REQUIRE_THROWS(renderer.retain_texture(*source, TextureId{7}, TextureId{1}));
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 0, 255, 255}});
    source.reset();
    const auto old_quad = quad(.5f, .5f, .5f, .5f);
    const auto next_quad = quad(.5f, .5f, .5f, .5f, .5f);
    std::array<RenderVertex, 8> vertices{};
    std::copy(old_quad.begin(), old_quad.end(), vertices.begin());
    std::copy(next_quad.begin(), next_quad.end(), vertices.begin() + 4);
    const std::array<DrawCommand, 2> transition{
        {{TextureId{1}, 0, 6, BlendMode::Over}, {TextureId{2}, 6, 6, BlendMode::Over}}};
    renderer.prepare({vertices, kIndices, transition});
    renderer.render({output.framebuffer, 64, 64}, {});
    const auto fading = renderer.capture({output.framebuffer, 64, 64});
    REQUIRE(renderer.release_unused_textures() == 0);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(renderer.capture({output.framebuffer, 64, 64}).pixels == fading.pixels);
    const auto center = pixel(fading, 32, 32);
    REQUIRE(center[0] >= 127);
    REQUIRE(center[2] >= 127);

    const std::array<DrawCommand, 1> settled{{{TextureId{2}, 0, 6, BlendMode::Over}}};
    const RenderFrame settled_frame{old_quad, std::span(kIndices).first(6), settled};
    renderer.prepare(settled_frame);
    renderer.render({output.framebuffer, 64, 64}, {});
    const auto complete = renderer.capture({output.framebuffer, 64, 64});
    REQUIRE(renderer.release_unused_textures() == 1);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(renderer.capture({output.framebuffer, 64, 64}).pixels == complete.pixels);
    REQUIRE(pixel(complete, 32, 32) == std::array<std::uint8_t, 4>{0, 0, 255, 255});
    REQUIRE_THROWS(renderer.prepare({vertices, kIndices, transition}));
    REQUIRE(renderer.release_unused_textures() == 0);
    renderer.render({output.framebuffer, 64, 64}, {});
    REQUIRE(renderer.capture({output.framebuffer, 64, 64}).pixels == complete.pixels);

    // Retired IDs and capacity are reusable across repeated background changes.
    for (int cycle = 0; cycle < 12; ++cycle)
    {
        renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {0, 255, 0, 255}});
        renderer.prepare(settled_frame);
        REQUIRE(renderer.release_unused_textures() == 1);
    }
    allocation_count = 0;
    track_allocations = true;
    std::size_t released = 0;
    for (int frame = 0; frame < 120; ++frame)
        released += renderer.release_unused_textures();
    track_allocations = false;
    REQUIRE(released == 0);
    REQUIRE(allocation_count == 0);
    renderer.prepare({});
    REQUIRE(renderer.release_unused_textures() == 1);
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("Texture retirement retains textures used only by mask sources",
          "[gpu][background][lifecycle][mask]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    renderer.reserve({4, 6, 1, 2, 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 255, 255, 255}});
    renderer.upload_texture(TextureId{2}, ImageRgba8{1, 1, {0, 0, 255, 255}});
    const auto vertices = quad(.5f, .5f, .5f, .5f);
    const std::array<DrawCommand, 1> commands{
        {{TextureId{2}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<DrawCommand, 1> sources{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    const std::array<MaskDefinition, 1> masks{{{0, 1}}};
    renderer.prepare({vertices, std::span(kIndices).first(6), commands,
                      ColorComposition::ProtectedStraight, sources, masks});
    REQUIRE(renderer.release_unused_textures() == 0);
    renderer.prepare({});
    REQUIRE(renderer.release_unused_textures() == 2);
}

TEST_CASE("Renderer peers isolate frame state and outlive their program source", "[gpu][peer]")
{
    Context context;
    auto source = std::make_unique<render_gl::Renderer>(glfwGetProcAddress);
    source->reserve({4, 6, 1, 1});
    source->upload_texture(TextureId{1}, kAtlas);
    auto peer = source->create_peer();
    peer.reserve({4, 6, 1, 1});
    const ImageRgba8 wide{3, 1, {255, 40, 0, 128, 0, 255, 90, 255, 30, 0, 255, 200}};
    peer.upload_texture(TextureId{1}, wide);
    const auto a_vertices = quad(.5f, .5f, 1.5f, 1.5f, .8f);
    const auto b_vertices = quad(.5f, .5f, 2.5f, .5f, .6f);
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    const RenderFrame a{a_vertices, std::span(kIndices).first(6), commands,
                        ColorComposition::ProtectedStraight};
    const RenderFrame b{b_vertices, std::span(kIndices).first(6), commands};
    const render_gl::View a_view{3, -2, .9f, {.1f, .2f, .3f, 1}, .7f, false};
    const render_gl::View b_view{-4, 2, .8f, {.3f, .1f, .2f, 1}, .4f, true};
    Output output;
    const auto draw = [&](render_gl::Renderer& renderer, RenderFrame frame,
                          const render_gl::View& view, int width, int height)
    {
        output.resize(width, height);
        renderer.prepare(frame);
        renderer.resize_output(width, height);
        renderer.render({output.framebuffer, width, height}, view);
        return renderer.capture({output.framebuffer, width, height});
    };
    const auto expected_a = draw(*source, a, a_view, 64, 64);
    auto faded = b;
    faded.composition = ColorComposition::PremultipliedGroup;
    const auto expected_fade = draw(peer, faded, b_view, 64, 64);
    REQUIRE(draw(*source, a, a_view, 64, 64).pixels == expected_a.pixels);
    REQUIRE(draw(peer, faded, b_view, 64, 64).pixels == expected_fade.pixels);
    const auto expected_b = draw(peer, b, b_view, 48, 32);
    REQUIRE(draw(peer, faded, b_view, 48, 32).width == 48);
    REQUIRE(draw(*source, a, a_view, 64, 64).pixels == expected_a.pixels);
    {
        auto failed = source->create_peer();
        failed.reserve({4, 6, 1, 1});
        REQUIRE_THROWS(failed.upload_texture(TextureId{1}, ImageRgba8{0, 1, {}}));
    }
    REQUIRE(draw(*source, a, a_view, 64, 64).pixels == expected_a.pixels);
    REQUIRE(draw(peer, faded, b_view, 64, 64).pixels == expected_fade.pixels);
    source.reset();
    REQUIRE(draw(peer, faded, b_view, 64, 64).pixels == expected_fade.pixels);
    REQUIRE(draw(peer, b, b_view, 48, 32).pixels == expected_b.pixels);
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("GPU renderer distinguishes independent geometry producers at the same revision", "[gpu]")
{
    Context context;
    auto scene = test::sprite_scene();
    REQUIRE(scene.scene);
    runtime::GeometryInstance first(*scene.scene), second(*scene.scene);
    REQUIRE(first.evaluate());
    REQUIRE(first.build_frame());
    REQUIRE(second.set_origin({16, 0}));
    REQUIRE(second.evaluate());
    REQUIRE(second.build_frame());
    REQUIRE(first.frame().revision == second.frame().revision);
    render_gl::Renderer renderer(glfwGetProcAddress);
    renderer.reserve({4, 6, 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 255, 255, 255}});
    Output output;
    output.resize(64, 64);
    const auto draw = [&](RenderFrame frame)
    {
        renderer.prepare(frame);
        renderer.resize_output(64, 64);
        renderer.render({output.framebuffer, 64, 64}, {32, 32, 1, {0, 0, 0, 0}});
        return renderer.capture({output.framebuffer, 64, 64});
    };
    const auto before = draw(first.frame());
    const auto after = draw(second.frame());
    // A driver error is reported after prepare has already changed the buffers.
    glEnable(static_cast<GLenum>(0xFFFFFFFFu));
    REQUIRE_THROWS(renderer.prepare(first.frame()));
    REQUIRE(draw(second.frame()).pixels == after.pixels);
    REQUIRE(pixel(before, 36, 36)[3] == 255);
    REQUIRE(pixel(after, 36, 36)[3] == 0);
    REQUIRE(draw(first.frame()).pixels == before.pixels);
    glEnable(static_cast<GLenum>(0xFFFFFFFFu));
    REQUIRE_THROWS(renderer.reserve({4, 6, 1, 1}));
    REQUIRE(draw(first.frame()).pixels == before.pixels);
}

TEST_CASE("GPU index revisions preserve animation, validation and resource invalidation", "[gpu]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    const auto reserve = [&] { renderer.reserve({8, 12, 1, 1}); };
    reserve();
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 255, 255, 255}});
    Output output;
    output.resize(64, 64);
    test::check_index_reuse(
        [&](RenderFrame frame)
        {
            renderer.prepare(frame);
            renderer.render({output.framebuffer, 64, 64}, {});
            return renderer.capture({output.framebuffer, 64, 64});
        },
        [&](RenderFrame frame) { renderer.prepare(frame); }, reserve);
}

TEST_CASE("FPS outline stays in one text batch without warmed C++ allocations", "[gpu][ui][fps]")
{
    Context context;
    render_gl::Renderer loader(glfwGetProcAddress);
    Output output;
    output.resize(320, 180);
    render_gl::UiRenderer painter;
    REQUIRE(painter.init(320, 180));
    REQUIRE(painter.init_font("", 36));
    REQUIRE(painter.font()->prepare_text("0123456789. FPS"));
    painter.set_render_target(output.framebuffer);
    for (int i = 0; i < 10; ++i)
    {
        painter.begin_frame();
        ui::draw_fps_overlay(painter, application::FpsPosition::TopLeft, 99999.9);
        painter.end_frame();
    }
    allocation_count = 0;
    track_allocations = true;
    for (int i = 0; i < 120; ++i)
    {
        painter.begin_frame();
        ui::draw_fps_overlay(painter, application::FpsPosition::BottomRight, 59.0 + i * 0.1);
        painter.end_frame();
    }
    track_allocations = false;
    REQUIRE(allocation_count == 0);
    REQUIRE(painter.draw_call_count() == 1);
    REQUIRE(glGetError() == GL_NO_ERROR);
}

TEST_CASE("GPU element indices at the unsigned short boundary", "[gpu][index]")
{
    Context context;
    render_gl::Renderer renderer(glfwGetProcAddress);
    std::vector<RenderVertex> vertices(65537);
    auto corners = quad(0.5f, 0.5f, 0.5f, 0.5f);
    std::copy(corners.begin(), corners.end(), vertices.begin() + 65532);
    vertices.back() = corners.back();
    std::array<std::uint32_t, 6> indices{65532, 65533, 65534, 65532, 65534, 65535};
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6}}};
    renderer.reserve({vertices.size(), indices.size(), 1, 1});
    renderer.upload_texture(TextureId{1}, ImageRgba8{1, 1, {255, 0, 0, 255}});
    Output output;
    output.resize(64, 64);
    const auto draw = [&]
    {
        renderer.prepare({vertices, indices, commands});
        renderer.render({output.framebuffer, 64, 64}, {});
        REQUIRE(pixel(renderer.capture({output.framebuffer, 64, 64}), 12, 48)[0] == 255);
    };
    draw();
    indices.back() = 65536;
    if (std::getenv("NEKOMOTE_TEST_GL2") && std::getenv("NEKOMOTE_TEST_GLES"))
    {
        REQUIRE_THROWS_AS(renderer.prepare({vertices, indices, commands}), std::runtime_error);
        indices.back() = 65535;
    }
    draw();
}
