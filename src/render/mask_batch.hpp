#pragma once

#include <nekomote/render_frame.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "frame_validation.hpp"

namespace nekomote::render
{
struct MaskBounds
{
    Bounds source, content;
};

// Called after validating indices and command ranges. The same piece of geometry
// can contribute to multiple distinct masks and a colour draw. Share only its
// bounds within this frame, never the mask's union, clip or sampled coverage.
inline void collect_mask_bounds(const RenderFrame& frame, std::vector<MaskBounds>& bounds)
{
    bounds.clear();
    if (frame.masks.empty())
        return;

    struct Range
    {
        std::uint32_t first{}, count{};
        Bounds extent;
    };
    // A collision only causes another scan. Keep stack use independent of the
    // number of masks, and avoid carrying any references into the next frame.
    std::array<Range, 32> recent{};
    const auto include = [&](Bounds& group, const DrawCommand& command)
    {
        if (!command.index_count)
            return;
        auto& range = recent[(command.first_index / 3) % recent.size()];
        if (range.first != command.first_index || range.count != command.index_count)
        {
            PositionBounds extent;
            for (auto index : frame.indices.subspan(command.first_index, command.index_count))
            {
                const auto& vertex = frame.vertices[index];
                extent.include(vertex.x, vertex.y);
            }
            range = {command.first_index, command.index_count, extent.bounds()};
        }
        group.include(range.extent.left, range.extent.top);
        group.include(range.extent.right, range.extent.bottom);
    };
    for (const auto& mask : frame.masks)
    {
        auto& group = bounds.emplace_back();
        // Inverted masks cover content outside the source as well.
        if (!mask.inverted)
            for (const auto& draw :
                 frame.mask_commands.subspan(mask.first_command, mask.command_count))
                include(group.source, draw);
    }
    for (const auto& draw : frame.commands)
        if (draw.mask.valid())
            include(bounds[draw.mask.value - 1].content, draw);
}

struct Clip
{
    int x{0}, y{0}, width{0}, height{0};
};

// RGB5_A1 union blending leaves channels with zero source unchanged. Both shaders
// use 1 = green, 2 = red, 3 = blue. Zero disables masking.
struct MaskSlot
{
    MaskId id;
    Clip content, write, footprint;
    int channel;
    int offset_x;
};

enum class MaskPlacement
{
    Fixed,
    Horizontal
};

// Only mask generation moves ahead. Colour draws keep their original order,
// including repeated uses of a mask separated by unmasked draws.
class MaskBatch
{
  public:
    const MaskSlot* find(MaskId id) const noexcept
    {
        for (const auto& slot : slots())
            if (slot.id == id)
                return &slot;
        return nullptr;
    }

    std::span<const MaskSlot> slots() const noexcept
    {
        return {entries_.data(), count_};
    }

    // Start at the first missing mask. Stop before a conflict, so the caller
    // can consume a contiguous run using one freshly cleared attachment.
    template <class ClipFor>
    void build(std::span<const DrawCommand> remaining, int width, int height, int mask_width,
               int mask_height, ClipFor clip_for, MaskPlacement placement = MaskPlacement::Fixed)
    {
        count_ = 0;
        const auto x = [=](int v)
        { return static_cast<int>(std::int64_t{v} * mask_width / width); };
        const auto y = [=](int v)
        { return static_cast<int>(std::int64_t{v} * mask_height / height); };
        for (const auto& command : remaining)
        {
            const auto id = command.mask;
            if (!id.valid() || find(id))
                continue;
            const Clip r = clip_for(id);
            // Preserve the independent truncation of origin and extent used by
            // the reference rasterizer. The read footprint also includes edge
            // rounding and two guard texels for bilinear filtering.
            Clip write{x(r.x), y(r.y), x(r.width), y(r.height)};
            constexpr int border = 2;
            Clip footprint{write.x - border, write.y - border,
                           x(r.x + r.width) - write.x + 1 + 2 * border,
                           y(r.y + r.height) - write.y + 1 + 2 * border};
            int channel = free_channel(footprint);
            int offset = 0;
            if (!channel && placement == MaskPlacement::Horizontal)
            {
                offset = place_horizontal(footprint, mask_width, channel);
                write.x += offset;
                footprint.x += offset;
            }
            if (!channel)
                break;
            entries_[count_++] = {id, r, write, footprint, channel, offset};
            if (count_ == entries_.size())
                break;
        }
    }

  private:
    static bool overlap(Clip a, Clip b) noexcept
    {
        return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
               b.y < a.y + a.height;
    }

    int free_channel(Clip footprint) const noexcept
    {
        unsigned busy = 0;
        for (const auto& slot : slots())
            if (overlap(slot.footprint, footprint))
                busy |= 1u << slot.channel;
        for (int channel = 1; channel <= 3; ++channel)
            if (!(busy & (1u << channel)))
                return channel;
        return 0;
    }

    // Only try the two neighbours of an overlapping slot. Keep the entire
    // bilinear footprint in bounds at both positions so edge clamping is
    // unchanged. Content is always clipped at its original screen location.
    int place_horizontal(Clip area, int width, int& channel) const noexcept
    {
        if (area.x < 0 || area.x + area.width > width)
            return 0;
        for (const auto& slot : slots())
        {
            const auto& other = slot.footprint;
            if (!overlap(other, area))
                continue;
            for (int x : {other.x - area.width, other.x + other.width})
            {
                if (x < 0 || x + area.width > width)
                    continue;
                auto candidate = area;
                candidate.x = x;
                channel = free_channel(candidate);
                if (channel)
                    return x - area.x;
            }
        }
        return 0;
    }

    // Bound lookahead storage and conflict checks even for very large scenes.
    std::array<MaskSlot, 16> entries_;
    std::size_t count_{0};
};
} // namespace nekomote::render
