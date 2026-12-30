#pragma once

#include <array>
#include <cstddef>

namespace nekomote::runtime::detail
{
struct PatchControl
{
    double x{0}, y{0};
};
using PreparedPatch = std::array<PatchControl, 16>;

template <class T>
inline std::array<T, 4> bernstein(const T& t) noexcept
{
    const T s = 1.0 - t;
    return {s * s * s, 3.0 * t * s * s, 3.0 * t * t * s, t * t * t};
}

// Keep the same row-major double accumulation for stored float controls and
// controls promoted once by scene evaluation. Reassociation changes saved bits.
template <typename Point, std::size_t Count>
std::array<std::array<double, 2>, Count>
evaluate_batch(const std::array<Point, 16>& patch,
               const std::array<PatchControl, Count>& uv) noexcept
{
    std::array<std::array<double, 4>, Count> bx, by;
    for (std::size_t i = 0; i < Count; ++i)
    {
        bx[i] = bernstein(uv[i].x);
        by[i] = bernstein(uv[i].y);
    }
    std::array<std::array<double, 2>, Count> result{};
    for (std::size_t y = 0; y < 4; ++y)
        for (std::size_t x = 0; x < 4; ++x)
            for (std::size_t i = 0; i < Count; ++i)
            {
                const double weight = bx[i][x] * by[i][y];
                result[i][0] += static_cast<double>(patch[y * 4 + x].x) * weight;
                result[i][1] += static_cast<double>(patch[y * 4 + x].y) * weight;
            }
    return result;
}

template <typename Point>
std::array<double, 2> evaluate_precise(const std::array<Point, 16>& patch, double u,
                                       double v) noexcept
{
    return evaluate_batch(patch, std::array{PatchControl{u, v}})[0];
}
} // namespace nekomote::runtime::detail
