#pragma once

#include <cstdint>

namespace nekomote::model
{
enum class PoseKind
{
    Parameters,
    Mesh
};
enum class PoseCurve
{
    Linear,
    Smooth
};
// Duration in author ticks. Zero cancels any unfinished transition.
struct PoseTransition
{
    PoseKind kind{PoseKind::Parameters};
    std::uint32_t ticks{0};
    PoseCurve curve{PoseCurve::Smooth};

    constexpr bool valid() const noexcept
    {
        return (kind == PoseKind::Parameters || kind == PoseKind::Mesh) &&
               (curve == PoseCurve::Linear || curve == PoseCurve::Smooth) && ticks <= 3600000;
    }
};
} // namespace nekomote::model
