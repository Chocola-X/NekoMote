#include <nekomote/render_surface.hpp>

#include <algorithm>

namespace nekomote::render
{
namespace
{
bool empty(Clip rect) noexcept
{
    return !rect.width || !rect.height;
}

// All inputs are clipped to the framebuffer and have non-negative offsets.
int right(Clip rect) noexcept
{
    return rect.x + rect.width;
}
int bottom(Clip rect) noexcept
{
    return rect.y + rect.height;
}

std::int64_t pixels(Clip rect) noexcept
{
    return std::int64_t{rect.width} * rect.height;
}
} // namespace

void SurfaceHistory::include(Clip& area, Clip rect) noexcept
{
    if (empty(rect))
        return;
    if (empty(area))
    {
        area = rect;
        return;
    }
    const auto x = std::min(area.x, rect.x);
    const auto y = std::min(area.y, rect.y);
    area = {x, y, std::max(right(area), right(rect)) - x, std::max(bottom(area), bottom(rect)) - y};
}

void SurfaceHistory::begin(std::uint32_t image_age) noexcept
{
    current_ = (current_ + 1) % frames_.size();
    previous_ = image_age && image_age <= frames_.size()
                    ? frames_[(current_ + frames_.size() - image_age) % frames_.size()]
                    : Entry{};
    // Without an initial Clear we cannot account for every pixel in this frame.
    frames_[current_] = {};
}

SurfaceHistory::Regions
SurfaceHistory::restore_image(std::uint64_t framebuffer, int width, int height, TargetOrigin origin,
                              const View& base, std::uint64_t revision,
                              const std::shared_ptr<const FrameProducer>& producer,
                              const std::shared_ptr<const void>& image) noexcept
{
    const bool same = origin_ == origin && width_ == width && height_ == height && base_ == base &&
                      revision_ == revision &&
                      (!revision || (producer_.lock() == producer && image_.lock() == image));
    if (!same)
    {
        origin_ = origin;
        width_ = width;
        height_ = height;
        base_ = base;
        revision_ = revision;
        producer_ = producer;
        image_ = image;
        // A changed base invalidates every image, including the ones that
        // were not reacquired during a fade. Never keep old textures alive.
        frames_ = {};
    }
    frames_[current_] = {framebuffer, {}};
    // Consume the old image once, retaining the restored pixels for damage().
    const bool reuse = same && previous_.framebuffer == framebuffer;
    previous_.framebuffer = 0;
    auto& [model, first, second] = previous_.regions;
    if (!reuse)
    {
        previous_.regions = {};
        model = {0, 0, width, height};
        return previous_.regions;
    }
    // A translucent base must not be drawn twice at an intersection. A
    // merge can also bring the third area inside the new bounding box.
    const auto merge = [](Clip& a, Clip& b)
    {
        if (empty(a) || empty(b) || a.x >= right(b) || b.x >= right(a) || a.y >= bottom(b) ||
            b.y >= bottom(a))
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
        regions[0] = {0, 0, width_, height_};
        return regions;
    }
    for (std::size_t i = 0; i < regions.size(); ++i)
    {
        include(regions[i], frame.regions[i]);
        include(regions[i], last.regions[i]);
    }
    const auto& area = regions[0];
    for (std::size_t i = 1; i < regions.size(); ++i)
    {
        auto& ui = regions[i];
        if (area.x <= ui.x && area.y <= ui.y && right(area) >= right(ui) &&
            bottom(area) >= bottom(ui))
            ui = {};
    }
    return regions;
}
void SurfaceHistory::cover_model(Clip rect) noexcept
{
    include(frames_[current_].regions[0], rect);
}
void SurfaceHistory::cover_ui(Clip rect) noexcept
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
} // namespace nekomote::render
