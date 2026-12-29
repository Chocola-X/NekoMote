#pragma once

#include <nekomote/image.hpp>
#include <nekomote/render_frame.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace nekomote::render_gl
{
using GlProc = void (*)();
using GlLoader = GlProc (*)(const char*);
// Native framebuffer handle is restricted to this host/backend boundary.
// Renderer owns no window/context. Every method and destruction require the
// same current GL context on its owning graphics thread. Host restores state
// when sharing a context; this backend owns the state during render calls.
struct Target
{
    std::uint32_t framebuffer{0};
    int width{0}, height{0};
};
struct View
{
    float origin_x{0}, origin_y{0}, scale{1};
    std::array<float, 4> clear{0, 0, 0, 0}; // premultiplied target clear
    float alpha{1};                         // global alpha multiplier for all drawn fragments
    bool flip_x{false};                     // mirror model horizontally about output center
};
enum class TargetContents
{
    Clear,
    Preserve
};
struct Capacity
{
    std::size_t vertices{0}, indices{0}, commands{0}, textures{0};
    std::size_t mask_commands{0}, masks{0};
};
class Renderer
{
  public:
    // Desktop GL 3.3 core, GL 2.x with ARB/EXT_framebuffer_object or ES 2.0+.
    // ES 2 requires highp fragment floats. The current context selects the shader dialect.
    // ES 2 uses 16-bit element indices. Group compositions require RGBA8 and RGB5_A1.
    explicit Renderer(GlLoader loader);
    ~Renderer();
    Renderer(Renderer&&) noexcept;
    Renderer& operator=(Renderer&&) noexcept;
    // Peers share programs and may reuse same-size scratch attachments between
    // serial passes. Prepared geometry, textures and resize state are independent.
    // All peers use the same serial graphics thread and completion contract;
    // the source may die first. The final peer must be
    // destroyed before its context/device. No global or cross-context cache.
    Renderer create_peer() const;
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    // Reserves capacity once; prepare rejects larger frames instead of allocating.
    void reserve(Capacity capacity);
    void upload_texture(TextureId id, ImageViewRgba8 image, TextureRegion region = {});
    // Retain an immutable image from the same peer family under a local ID.
    // Counts against reserve(). The source remains usable and may die first.
    void retain_texture(const Renderer& peer, TextureId source, TextureId destination);
    void prepare(RenderFrame frame);
    // Combined preparation and resize for a horizontally centered, unit-scale
    // view (either mirror direction). Recheck every frame. A compact target
    // grows if the pose goes beyond it.
    // Unit permits omission of the group colour attachment. Prepare again
    // with Variable before applying a fade. ProtectedStraight always isolates.
    void prepare_centered(RenderFrame frame, int width, int height,
                          GroupAlpha alpha = GroupAlpha::Variable);
    // Explicit resource-retirement boundary after a successful prepare, before
    // render. Keeps textures referenced by normal or mask commands in that
    // prepared frame; drops the other local bindings. Shared images survive
    // while another peer retains them. Uses the same context/thread and
    // completion contract as prepare. No allocation; returns bindings dropped.
    std::size_t release_unused_textures();
    // Explicit loading/resize boundary. Group compositions need a matching
    // RGBA8 intermediate. Repeated unchanged dimensions retain GPU storage.
    void resize_output(int width, int height);
    // Preserve composites over existing target pixels. The isolated model
    // intermediate is always independently cleared, regardless of this choice.
    // On GL 3.3 / ES 3.0 the private VAO is unbound on return. A host may
    // safely reset its vertex state before asking for the same pose again.
    void render(Target target, const View& view, TargetContents contents = TargetContents::Clear);
    // Diagnostic GPU readback only; omitted from render/benchmark paths.
    ImageRgba8 capture(Target target);
    std::string diagnostics() const;

  private:
    void resize_intermediates(int width, int height, int color_width);
    struct Impl;
    explicit Renderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
} // namespace nekomote::render_gl
