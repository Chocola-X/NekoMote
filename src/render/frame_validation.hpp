#pragma once

#include <nekomote/render_frame.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>

namespace nekomote::render
{
struct Bounds
{
    float left{std::numeric_limits<float>::infinity()};
    float top{std::numeric_limits<float>::infinity()};
    float right{-std::numeric_limits<float>::infinity()};
    float bottom{-std::numeric_limits<float>::infinity()};
    void include(float x, float y) noexcept
    {
        left = std::min(left, x);
        right = std::max(right, x);
        top = std::min(top, y);
        bottom = std::max(bottom, y);
    }
};

// Use one pair of lanes for each referenced XY position. Equal values
// retain the earlier operand, including signed zero.
class PositionBounds
{
  public:
    void include(float x, float y) noexcept
    {
        const Position point{x, y};
        low_ = point < low_ ? point : low_;
        high_ = point > high_ ? point : high_;
    }
    Bounds bounds() const noexcept
    {
        return {low_[0], low_[1], high_[0], high_[1]};
    }

  private:
    using Position [[gnu::vector_size(2 * sizeof(float))]] = float;
    static constexpr float kInfinity = std::numeric_limits<float>::infinity();
    Position low_{kInfinity, kInfinity}, high_{-kInfinity, -kInfinity};
};

// Reduce each vertex component independently. This avoids a serial reduction
// over all eight components and lets the compiler use packed comparisons.
// Bounds are needed for straight-alpha composition and retained surfaces.
template <bool CollectBounds>
Bounds validate_vertices(std::span<const RenderVertex> vertices)
{
    static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == 4);
    constexpr std::uint32_t exponent = 0x7f800000u;
    std::array<std::uint32_t, 8> invalid{};
    PositionBounds bounds;
    for (const auto& vertex : vertices)
    {
        std::array<std::uint32_t, 8> words;
        static_assert(sizeof(words) == sizeof(vertex));
        std::memcpy(words.data(), &vertex, sizeof(vertex));
        for (std::size_t i = 0; i < words.size(); ++i)
            invalid[i] |= (words[i] & exponent) == exponent;
        if constexpr (CollectBounds)
            bounds.include(vertex.x, vertex.y);
    }
    if (std::any_of(invalid.begin(), invalid.end(), [](auto v) { return v != 0; }))
        throw std::runtime_error("nonfinite vertex");
    return bounds.bounds();
}

enum class GeometryBounds
{
    StraightOnly,
    All
};

// Reduce the whole stream without a branch per component or index. Validate
// even on index-buffer reuse, since the current vertex span can shrink.
inline Bounds
validate_geometry(const RenderFrame& frame,
                  std::uint32_t index_limit = std::numeric_limits<std::uint32_t>::max(),
                  GeometryBounds collect = GeometryBounds::StraightOnly)
{
    const auto bounds =
        collect == GeometryBounds::All || frame.composition == ColorComposition::ProtectedStraight
            ? validate_vertices<true>(frame.vertices)
            : validate_vertices<false>(frame.vertices);
    if (frame.indices.empty())
        return bounds;
    if (frame.vertices.empty())
        throw std::runtime_error("frame indices without vertices");
    // Independent comparisons avoid a loop-carried maximum. ES2 also needs
    // every index to fit in the device's 16-bit element buffer.
    const auto last =
        static_cast<std::uint32_t>(std::min<std::size_t>(frame.vertices.size() - 1, index_limit));
    std::uint32_t out_of_range = 0;
    for (auto index : frame.indices)
        out_of_range |= index > last;
    if (out_of_range)
        throw std::runtime_error("frame vertex index out of range");
    return bounds;
}
} // namespace nekomote::render
