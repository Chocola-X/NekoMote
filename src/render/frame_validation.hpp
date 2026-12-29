#pragma once

#include <nekomote/render_frame.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace nekomote::render
{
// Reduce the whole stream without a branch per component or index. Validate
// even on index-buffer reuse, since the current vertex span can shrink.
inline std::uint32_t validate_geometry(const RenderFrame& frame)
{
    static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == 4);
    constexpr std::uint32_t exponent = 0x7f800000u;
    std::uint32_t invalid = 0;
    for (const auto& vertex : frame.vertices)
    {
        std::array<std::uint32_t, 8> words;
        static_assert(sizeof(words) == sizeof(vertex));
        std::memcpy(words.data(), &vertex, sizeof(vertex));
        for (const auto bits : words)
            invalid |= (bits & exponent) == exponent;
    }
    if (invalid)
        throw std::runtime_error("nonfinite vertex");

    std::uint32_t largest = 0;
    for (auto index : frame.indices)
        largest = std::max(largest, index);
    if (!frame.indices.empty() && largest >= frame.vertices.size())
        throw std::runtime_error("frame vertex index out of range");
    return largest;
}
} // namespace nekomote::render
