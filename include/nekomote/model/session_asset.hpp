#pragma once

#include <nekomote/math.hpp>
#include <nekomote/model/pose_transition.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace nekomote::model
{
inline constexpr std::uint32_t kSessionAssetVersion = 2;
// Profile and regions are in authored model units, Y down. Output conversion
// includes both the asset's author scale and the instance's scale/placement.
struct TouchEllipse
{
    Vec2 center;
    Vec2 radius;
    // Neutral-pose sprite labels, in preference order. Empty is a fixed ellipse.
    std::vector<std::string> follow{};
};
// Triangulated polygon in model units. Optional keys interpolate vertices
// from the base pose at parameter zero, with fixed topology.
struct TouchKey
{
    float time;
    std::vector<Vec2> vertices;
};
struct TouchMesh
{
    std::vector<Vec2> vertices;
    std::vector<std::uint32_t> indices;
    std::string variable;
    std::vector<TouchKey> keys;
};
struct TouchRegion
{
    std::string name;
    std::variant<TouchEllipse, TouchMesh> shape;
};
struct InteractionProfile
{
    std::optional<float> eye;
    std::vector<TouchRegion> regions;
};
struct SessionVariable
{
    std::string label;
    float target{0};
    float author_frames{0};
    float easing{0};
};
struct SessionAction
{
    std::string main_timeline;
    std::array<std::string, 6> difference_slots;
    std::vector<SessionVariable> variables;
    PoseTransition transition{};
};
struct ReactionBeat
{
    std::uint32_t author_tick{0};
    SessionAction action;
};
struct ReactionAsset
{
    std::string label;
    std::vector<std::size_t> zones;
    SessionAction action;
    SessionAction recovery;
    std::vector<ReactionBeat> beats;
    // Audio path is relative to the session asset directory. It is a resource
    // reference; model data does not load files or talk to devices.
    std::string audio_path;
    std::uint32_t duration_ticks{0};
    std::uint32_t recovery_ticks{0};
};
struct SessionAsset
{
    std::string model;
    InteractionProfile interaction;
    std::string idle_timeline;
    float talk_max{5};
    std::vector<ReactionAsset> reactions;
};
} // namespace nekomote::model
