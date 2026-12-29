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
inline void validate_geometry(const RenderFrame& frame,
                              std::uint32_t index_limit = std::numeric_limits<std::uint32_t>::max())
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

    if (frame.indices.empty())
        return;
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
}
} // namespace nekomote::render
