// Implementation TU for nekomote_model. Most of the core is header-only
// constexpr; this translation unit exists to verify the library compiles and
// to host any non-trivial out-of-line definitions added in later phases.

#include <nekomote/math.hpp>
#include <nekomote/model/asset.hpp>
#include <nekomote/types.hpp>
#include <nekomote/units.hpp>

#include <algorithm>
#include <cmath>
#include <functional>

namespace nekomote
{

// Explicit instantiation of a small helper ensures the headers are consumed by
// the compiler even when all users are header-only, guarding against drift
// between declarations and includes.
namespace detail
{
[[maybe_unused]] constexpr bool kMathHeadersCompileCheck = []() consteval
{
    Vec2 v{1.0f, 2.0f};
    Mat3 m = Mat3::translate(1.0f, 2.0f);
    Vec2 r = transform_point(m, v);
    return r.x == 2.0f && r.y == 4.0f;
}
();

[[maybe_unused]] constexpr bool kUnitsHeadersCompileCheck = []() consteval
{
    Seconds s{1.0f};
    Alpha a{0.5f};
    Radians rad = degrees_to_radians(180.0f);
    return s.value == 1.0f && a.value == 0.5f && rad.value > 3.14f;
}
();
} // namespace detail

} // namespace nekomote

namespace nekomote::model
{
const char* morph_error(const Layer& layer) noexcept
{
    if (layer.type != kMorphLayer)
        return layer.morph ? "morph on non-triangle layer" : nullptr;
    if (!layer.morph || !layer.children.empty() || layer.mesh_combine || layer.mesh_division ||
        layer.mesh_transform || layer.frame_list.empty())
        return "invalid triangle layer";
    for (const auto& frame : layer.frame_list)
        if (frame.type != 0 &&
            (!frame.content.has_value() || frame.content.data.mesh.has_value() ||
             !frame.content.data.src.has_value() || !frame.content.data.icon.has_value()))
            return "invalid triangle sprite frame";
    const auto& m = *layer.morph;
    const auto n = m.positions.size();
    if (n < 6 || n > 2000000 || n % 2 || m.uv.size() != n || m.indices.empty() ||
        m.indices.size() > 6000000 || m.indices.size() % 3 ||
        std::any_of(m.indices.begin(), m.indices.end(), [n](auto i) { return i >= n / 2; }))
        return "invalid triangle topology";
    if (m.rank > kMaxMorphRank || m.deltas.size() != n * m.rank ||
        (m.rank == 0) != m.times.empty() || m.times.size() > 1000000 ||
        m.weight_bits.size() != m.rank || (!m.times.empty() && m.times.back() > (1u << 24)) ||
        std::adjacent_find(m.times.begin(), m.times.end(), std::greater_equal<>()) != m.times.end())
        return "invalid morph dimensions or times";
    std::size_t bits = 0;
    for (const auto width : m.weight_bits)
    {
        if (!width || width > 16)
            return "invalid morph column width";
        bits += width;
    }
    const auto bytes = ((bits + 7) / 8) * m.times.size();
    if (m.weights.size() != (bytes ? bytes + 2 : 0) ||
        (bytes && (m.weights[bytes] || m.weights[bytes + 1])))
        return "invalid packed morph weights";
    const auto invalid = [](float x) { return !std::isfinite(x) || std::abs(x) > 1e8f; };
    if (std::any_of(m.positions.begin(), m.positions.end(), invalid) ||
        std::any_of(m.deltas.begin(), m.deltas.end(), invalid) ||
        std::any_of(m.uv.begin(), m.uv.end(), [](float x) { return !(x >= 0 && x <= 1); }))
        return "invalid morph coordinate";
    return nullptr;
}
} // namespace nekomote::model
