#include <nekomote/render_vk/renderer.hpp>

#include <algorithm>

namespace nekomote::render_vk
{
namespace
{
bool empty(VkRect2D rect) noexcept
{
    return rect.extent.width == 0 || rect.extent.height == 0;
}

// All inputs are clipped to the framebuffer and have non-negative offsets.
std::uint32_t right(VkRect2D rect) noexcept
{
    return static_cast<std::uint32_t>(rect.offset.x) + rect.extent.width;
}
std::uint32_t bottom(VkRect2D rect) noexcept
{
    return static_cast<std::uint32_t>(rect.offset.y) + rect.extent.height;
}

std::uint64_t pixels(VkRect2D rect) noexcept
{
    return std::uint64_t{rect.extent.width} * rect.extent.height;
}

} // namespace

void SurfaceHistory::include(VkRect2D& area, VkRect2D rect) noexcept
{
    if (empty(rect))
        return;
    if (empty(area))
    {
        area = rect;
        return;
    }
    const auto x = std::min(area.offset.x, rect.offset.x);
    const auto y = std::min(area.offset.y, rect.offset.y);
    area = {{x, y},
            {std::max(right(area), right(rect)) - static_cast<std::uint32_t>(x),
             std::max(bottom(area), bottom(rect)) - static_cast<std::uint32_t>(y)}};
}

void SurfaceHistory::attach(Target& target, std::uint32_t image_age) noexcept
{
    current_ = (current_ + 1) % frames_.size();
    previous_ = image_age && image_age <= frames_.size()
                    ? frames_[(current_ + frames_.size() - image_age) % frames_.size()]
                    : Entry{};
    // Without an initial Clear we cannot account for every pixel in this frame.
    frames_[current_] = {};
    target.history = this;
}

SurfaceHistory::Regions
SurfaceHistory::restore(const Target& target, const View& base, std::uint64_t revision,
                        const std::shared_ptr<const FrameProducer>& producer,
                        const std::shared_ptr<const void>& image) noexcept
{
    const bool same = origin_ == target.origin && width_ == target.width &&
                      height_ == target.height && base_ == base && revision_ == revision &&
                      (!revision || (producer_.lock() == producer && image_.lock() == image));
    if (!same)
    {
        origin_ = target.origin;
        width_ = target.width;
        height_ = target.height;
        base_ = base;
        revision_ = revision;
        producer_ = producer;
        image_ = image;
        // A changed base invalidates every image, including the ones that
        // were not reacquired during a fade. Never keep old textures alive.
        frames_ = {};
    }
    frames_[current_] = {target.framebuffer, {}};
    // Consume the old image once, retaining the restored pixels for damage().
    const bool reuse = same && previous_.framebuffer == target.framebuffer;
    previous_.framebuffer = VK_NULL_HANDLE;
    auto& [model, first, second] = previous_.regions;
    if (!reuse)
    {
        previous_.regions = {};
        model = {
            {0, 0},
            {static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height)}};
        return previous_.regions;
    }
    // A translucent base must not be drawn twice at an intersection. A
    // merge can also bring the third area inside the new bounding box.
    const auto merge = [](VkRect2D& a, VkRect2D& b)
    {
        if (empty(a) || empty(b) || static_cast<std::uint32_t>(a.offset.x) >= right(b) ||
            static_cast<std::uint32_t>(b.offset.x) >= right(a) ||
            static_cast<std::uint32_t>(a.offset.y) >= bottom(b) ||
            static_cast<std::uint32_t>(b.offset.y) >= bottom(a))
            return false;
        include(a, b);
        b = {};
        return true;
    };
    merge(first, second);
    merge(model, first);
    if (merge(model, second))
        merge(model, first);
    return previous_.regions;
}

std::optional<SurfaceHistory::Regions> SurfaceHistory::damage() const noexcept
{
    const auto& frame = frames_[current_];
    if (!frame.framebuffer)
        return std::nullopt;
    // The image just restored can be several frames old. In addition to
    // changes on that image, include the foreground actually shown last
    // frame. The base is identical or restore() requested a full redraw.
    const auto& last = frames_[(current_ + frames_.size() - 1) % frames_.size()];
    auto regions = previous_.regions;
    if (!last.framebuffer)
    {
        regions = {};
        regions[0].extent = {static_cast<std::uint32_t>(width_),
                             static_cast<std::uint32_t>(height_)};
        return regions;
    }
    for (std::size_t i = 0; i < regions.size(); ++i)
    {
        include(regions[i], frame.regions[i]);
        include(regions[i], last.regions[i]);
    }
    // The restored region can already include an open panel or the full image.
    const auto& area = regions[0];
    for (std::size_t i = 1; i < regions.size(); ++i)
    {
        auto& ui = regions[i];
        if (area.offset.x <= ui.offset.x && area.offset.y <= ui.offset.y &&
            right(area) >= right(ui) && bottom(area) >= bottom(ui))
            ui = {};
    }
    return regions;
}

void SurfaceHistory::cover_model(VkRect2D rect) noexcept
{
    include(frames_[current_].regions[0], rect);
}
void SurfaceHistory::cover_ui(VkRect2D rect) noexcept
{
    auto& first = frames_[current_].regions[1];
    auto& second = frames_[current_].regions[2];
    if (empty(first))
    {
        first = rect;
        return;
    }
    // Grow the area that adds fewer pixels. The common single-icon frame
    // needs no classification and a third UI island still fits in two bounds.
    auto a = first;
    auto b = second;
    include(a, rect);
    include(b, rect);
    if (pixels(a) - pixels(first) <= pixels(b) - pixels(second))
        first = a;
    else
        second = b;
}
} // namespace nekomote::render_vk
