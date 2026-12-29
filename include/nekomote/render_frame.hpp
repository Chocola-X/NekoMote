#pragma once

#include <nekomote/types.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace nekomote
{
// Pixel/model XY with Y down; top-left normalized UV; straight colour/opacity.
struct RenderVertex
{
    float x{0}, y{0}, u{0}, v{0};
    std::array<float, 4> color{1, 1, 1, 1};
};
enum class BlendMode
{
    Over,
    Add,
    // Opacity-weighted RGB multiply preserving destination alpha. Supported in
    // a group with no color protection; alpha is composited once at
    // the whole-model boundary.
    Multiply,
    Screen
};
enum class ColorProtection
{
    None,
    PreserveTranslucent
};
enum class ColorComposition
{
    PremultipliedOver,
    ProtectedStraight,
    // Triangle artwork uses premultiplied source-over and destination multiply.
    // At full strength draw onto the target. During a fade isolate the group
    // and apply opacity once after all of its overlapping layers are drawn.
    PremultipliedGroup
};
// At unit global alpha, PremultipliedGroup needs only the mask attachment.
// Variable reserves storage for a later fade. ProtectedStraight always isolates.
enum class GroupAlpha
{
    Unit,
    Variable
};

struct MaskTag
{
};
using MaskId = Id<MaskTag>;
struct DrawCommand
{
    TextureId texture;
    std::uint32_t first_index{0}, index_count{0};
    BlendMode blend{BlendMode::Over};
    ColorProtection protection{ColorProtection::None};
    MaskId mask{};
};
// Union of sampled alpha, generated on a zero-cleared attachment. A group of IDs
// may share independent five-bit channels or disjoint filtered regions. Mask commands
// use texture alpha independently of vertex colour/opacity and share the colour
// geometry buffers. IDs are one-based indices
// into RenderFrame::masks; zero means no mask. Current raster contract: five-bit
// stored coverage, bilinear sampling, floor-power-of-two output dimensions, and
// a two-output-pixel border for intersected source/content-group clipping.
// Commands sharing an ID share a content clip. A runtime referenced motion
// owns that clip; separate motions retain separate IDs even with equal sources.
struct MaskDefinition
{
    std::uint32_t first_command{0}, command_count{0};
    // Complement the filtered union over the entire content, including outside the source.
    bool inverted{false};
};
struct FrameProducer
{
};
// Non-owning views; caller keeps storage alive until prepare returns.
// A producer token plus nonzero revision identifies immutable content. A producer
// allocates one token per instance; renderers retain it to prevent address reuse.
// Increment revision for every content change. Missing token or zero revision
// disables reuse; externally assembled frames use these defaults.
struct RenderFrame
{
    std::span<const RenderVertex> vertices;
    std::span<const std::uint32_t> indices;
    std::span<const DrawCommand> commands;
    ColorComposition composition{ColorComposition::PremultipliedOver};
    std::span<const DrawCommand> mask_commands{};
    std::span<const MaskDefinition> masks{};
    std::uint64_t revision{0};
    std::shared_ptr<const FrameProducer> producer{};
    // With a producer and nonzero frame revision, this identifies immutable
    // index content independently of animated vertices/commands. Advance before
    // changing indices, even if building the resulting frame fails. Zero disables
    // index-only reuse; external frames need not supply cache metadata.
    std::uint64_t index_revision{0};
};
} // namespace nekomote
