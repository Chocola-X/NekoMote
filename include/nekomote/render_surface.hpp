#pragma once

#include <nekomote/render_frame.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace nekomote::render
{
// Integer coordinates in physical framebuffer rows, clipped to the output.
struct Clip
{
    int x{0}, y{0}, width{0}, height{0};
};

enum class TargetOrigin
{
    BottomLeft,
    TopLeft
};

struct View
{
    float origin_x{0}, origin_y{0}, scale{1};
    std::array<float, 4> clear{0, 0, 0, 0}; // premultiplied target clear
    float alpha{1};                         // global fragment opacity
    bool flip_x{false};                     // mirror horizontally about output center
    bool operator==(const View&) const = default;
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

// One per surface. The host attaches the acquired image exactly once, then
// uses the same target for Clear, Preserve and UI draws. No GPU object is
// owned. Age N means the intact result from N surface frames ago. Offscreen
// frames do not count. Use zero for a new, invalidated or discarded image.
class SurfaceHistory
{
  public:
    template <typename Target>
    void attach(Target& target, std::uint32_t image_age) noexcept
    {
        begin(image_age);
        target.history = this;
    }

    // Losing a surface or drawing untracked invalidates the image history.
    void invalidate() noexcept
    {
        if (width_)
            *this = {};
    }

    // Both changes to this image and damage relative to the previous
    // presentation. Empty until the first Clear. Two separate UI regions
    // keep distant controls from forcing a full-surface redraw.
    using Regions = std::array<Clip, 3>;
    std::optional<Regions> damage() const noexcept;

    // Backends restore only previous foreground pixels on a matching base.
    // A revisioned base must have the same producer and texture storage.
    template <typename Target>
    Regions restore(const Target& target, const View& base, std::uint64_t revision,
                    const std::shared_ptr<const FrameProducer>& producer,
                    const std::shared_ptr<const void>& image) noexcept
    {
        return restore_image(target.image_key(), target.width, target.height, target.origin, base,
                             revision, producer, image);
    }
    static void include(Clip& area, Clip rect) noexcept;
    void cover_model(Clip rect) noexcept;
    void cover_ui(Clip rect) noexcept;

  private:
    struct Entry
    {
        std::uint64_t framebuffer{};
        Regions regions{};
    };
    std::array<Entry, 8> frames_{};
    std::size_t current_{0};
    Entry previous_{};
    int width_{0}, height_{0};
    TargetOrigin origin_{};
    View base_{};
    std::uint64_t revision_{0};
    std::weak_ptr<const FrameProducer> producer_;
    std::weak_ptr<const void> image_;

    void begin(std::uint32_t image_age) noexcept;
    Regions restore_image(std::uint64_t framebuffer, int width, int height, TargetOrigin origin,
                          const View& base, std::uint64_t revision,
                          const std::shared_ptr<const FrameProducer>& producer,
                          const std::shared_ptr<const void>& image) noexcept;
};
} // namespace nekomote::render
