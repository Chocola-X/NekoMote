#include <nekomote/runtime/deformation.hpp>
#include <nekomote/runtime/geometry_scene.hpp>

#include <fast_float/fast_float.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "patch_evaluation.hpp"

namespace nekomote::runtime
{
namespace
{
constexpr int kMaximumMeshDivision = 256;
constexpr int kMaximumExpandedNodes = 100000;
constexpr std::size_t kMaximumMaskMembers = 1000000;

// GCC/LTO can fold the polynomial into the vertex loop after locator evaluation
// is introduced, increasing build_frame cost. Keep the measured kernel boundary;
// arithmetic and accumulation order remain in the shared implementation.
[[gnu::noinline]] std::array<double, 2> evaluate_prepared_patch(const detail::PreparedPatch& patch,
                                                                double u, double v) noexcept
{
    return detail::evaluate_precise(patch, u, v);
}

// Only the double-precision patch walk is vectorized. Moving the domain
// projection into this function can remove its intermediate Float32 rounding.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
[[gnu::target("avx"), gnu::noinline]] std::array<std::array<double, 2>, 4>
evaluate_four(const detail::PreparedPatch& patch,
              const std::array<detail::PatchControl, 4>& uv) noexcept
{
    using Four [[gnu::vector_size(4 * sizeof(double))]] = double;
    const auto bx = detail::bernstein(Four{uv[0].x, uv[1].x, uv[2].x, uv[3].x});
    const auto by = detail::bernstein(Four{uv[0].y, uv[1].y, uv[2].y, uv[3].y});
    Four xs{}, ys{};
    for (std::size_t y = 0; y < 4; ++y)
        for (std::size_t x = 0; x < 4; ++x)
        {
            const auto& point = patch[4 * y + x];
            const auto weight = bx[x] * by[y];
            xs += point.x * weight;
            ys += point.y * weight;
        }
    return {{{xs[0], ys[0]}, {xs[1], ys[1]}, {xs[2], ys[2]}, {xs[3], ys[3]}}};
}
#endif

template <std::size_t Count>
auto evaluate_grid(const detail::PreparedPatch& patch,
                   const std::array<detail::PatchControl, Count>& uv) noexcept
{
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if constexpr (Count == 4)
        if (__builtin_cpu_supports("avx"))
            return evaluate_four(patch, uv);
#endif
    return detail::evaluate_batch(patch, uv);
}

struct ResourceTag
{
};
using ResourceId = Id<ResourceTag>;
enum class ResourceKind
{
    None,
    Sprite,
    Blank,
    Motion
};
struct Resource
{
    std::string name;
    ResourceKind kind{ResourceKind::None};
    TextureId texture;
    model::IconRect rect;
    const model::Part* motion{nullptr}; // compile-only; cleared before returning the scene
    bool parameter_driven{false};

    bool supported_attribute() const noexcept
    {
        return kind != ResourceKind::Sprite || rect.attr == 0 || rect.attr == 1 || rect.attr == 2;
    }
};
struct Pose
{
    Vec2 translation;
    float angle_degrees{0}, depth{0}, opacity{1}; // source degrees; depth; straight opacity
    // Null denotes a rigid pose. Controls belong to the immutable scene or
    // to the instance's fixed interpolation/combination storage.
    const Patch* mesh{nullptr};
    ResourceId resource;
    BlendMode blend{BlendMode::Over};
    bool active{false}, unsupported{false};

    bool has_rigid_motion() const noexcept
    {
        return translation != Vec2{} || angle_degrees != 0;
    }
};
struct Key
{
    float time{0};
    int type{0};
    Pose pose;
};
struct Binding
{
    ParamId variable;
    float begin{0}, end{0};
    int division{0}, discretization{0};
    bool enabled{false};

    bool supported_discretization() const noexcept
    {
        return discretization == 0 || discretization == 1;
    }
};
enum class LocatorUse : std::uint8_t
{
    None,
    Validate,
    Transform
};
struct Node
{
    std::string_view label;
    NodeId parent;
    std::uint32_t subtree_end{0};
    std::uint32_t patch_slot{0};
    MaskId mask;
    int stencil_type{0};
    ResourceId guard;
    Binding binding;
    LocatorUse locator{LocatorUse::None};
    std::span<const Key> keys;
    std::shared_ptr<const model::MorphMesh> morph;
    int type{0}, division{0}, priority{0}, maximum_division{0}, child_sync{0};
    bool combine{false}, unsupported{false}, has_sprites{false}, mask_source{false};
    bool exported_locator{false}, partial_locator_origin{false}, neutral_locator_origin{false};
    bool inherit_shape{true};
};
struct Clamp
{
    ParamId x, y;
    float begin{0}, end{0};
    int type{0};
    bool enabled{true};
};
struct CompiledMask
{
    NodeId node;
    std::uint32_t first{}, count{};
    bool resolved{true};
};
struct DrawCapacity
{
    // Meshes are capped at 1M vertices / 6M indices. Each addition to
    // the expanded scene is checked before descending further. Any one
    // branch is bounded by that sum (and the 100k-node expansion limit).
    std::uint32_t vertices{}, indices{}, commands{};

    static DrawCapacity triangle(const model::MorphMesh& mesh) noexcept
    {
        return {static_cast<std::uint32_t>(mesh.positions.size() / 2),
                static_cast<std::uint32_t>(mesh.indices.size()), 1};
    }

    void add(DrawCapacity other) noexcept
    {
        vertices += other.vertices;
        indices += other.indices;
        commands += other.commands;
    }
    void include_alternative(DrawCapacity other) noexcept
    {
        vertices = std::max(vertices, other.vertices);
        indices = std::max(indices, other.indices);
        commands = std::max(commands, other.commands);
    }
};
// A block owns consecutive keys or patches. Recursive motion expansion
// can exceed the asset count, so never grow already published storage.
template <class T>
struct FrameBlocks
{
    std::vector<std::vector<T>> blocks;
    std::vector<T>& available(std::size_t count, std::size_t& remaining)
    {
        if (blocks.empty() || count > blocks.back().capacity() - blocks.back().size())
        {
            constexpr std::size_t kBlockLimit = 4096;
            // Repeated references can exhaust the source count early.
            constexpr std::size_t kExtraBlock = 16;
            const auto request = remaining ? std::min(remaining, kBlockLimit) : kExtraBlock;
            auto& block = blocks.emplace_back();
            block.reserve(std::max(count, request));
        }
        remaining -= std::min(remaining, count);
        return blocks.back();
    }
};
struct CompiledData
{
    ColorComposition composition{ColorComposition::ProtectedStraight};
    bool presentation_mirror{false};
    std::vector<VariableSymbol> variables;
    std::vector<ParamId> mirrored_parameters;
    std::vector<TextureBinding> textures;
    std::vector<Resource> resources{1};
    // Published labels are views. Appending blocks cannot relocate
    // their characters. A block never grows past its original capacity.
    std::deque<std::vector<char>> paths;
    std::string_view add_path(std::string_view parent, std::string_view label)
    {
        if (parent.size() >= std::numeric_limits<std::size_t>::max() - label.size())
            throw std::runtime_error("layer path too long");
        const auto length = parent.size() + 1 + label.size();
        constexpr std::size_t kPathBlockBytes = 4096;
        if (paths.empty() || length > paths.back().capacity() - paths.back().size())
            paths.emplace_back().reserve(std::max(kPathBlockBytes, length));
        auto& block = paths.back();
        // Preorder visits a child immediately after its parent. When
        // adjacent they can share the prefix without changing either view.
        const auto end = block.size();
        const bool adjacent = end != 0 && end >= parent.size() &&
                              parent.data() == block.data() + (end - parent.size());
        const auto start = adjacent ? end - parent.size() : end;
        block.resize(start + length);
        auto* bytes = block.data() + start;
        if (!adjacent)
            std::copy(parent.begin(), parent.end(), bytes);
        bytes[parent.size()] = '/';
        std::copy(label.begin(), label.end(), bytes + parent.size() + 1);
        return {bytes, length};
    }
    std::vector<Node> nodes{1};
    FrameBlocks<Key> keys;
    // Poses retain patch pointers across recursive expansion.
    FrameBlocks<Patch> patches;
    Patch neutral{identity_patch()};
    std::uint32_t patch_slots{0};
    std::vector<Clamp> clamps;
    std::vector<CompiledMask> masks;
    // Independent content groups may refer to the same ordered union.
    std::vector<NodeId> mask_members;
    std::span<const NodeId> members(const CompiledMask& mask) const noexcept
    {
        return std::span<const NodeId>{mask_members}.subspan(mask.first, mask.count);
    }
    std::vector<GeometryLocator> locators;
    std::size_t mask_command_capacity{0};
    std::vector<std::string> diagnostics;
    DrawCapacity draws;
    std::uint32_t coverage_cells{};
    std::vector<std::size_t> pose_offsets;
    std::size_t pose_vertices{0};
};
template <typename T>
T field_or(const model::Field<T>& field, T fallback)
{
    return field.has_value() ? field.data : fallback;
}
void require(bool condition, std::string_view path, const char* message)
{
    if (!condition)
        throw std::runtime_error(std::string(path) + ": " + message);
}
model::IconRect blank_rect(std::string_view text)
{
    std::array<float, 4> values{};
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        const auto end = text.find(':');
        const auto token = text.substr(0, end);
        const auto parsed =
            fast_float::from_chars(token.data(), token.data() + token.size(), values[i]);
        require(parsed.ec == std::errc{} && parsed.ptr == token.data() + token.size() &&
                    std::isfinite(values[i]),
                text, "invalid blank domain");
        require((i == 3) == (end == std::string_view::npos), text,
                "blank domain requires four components");
        if (end != std::string_view::npos)
            text.remove_prefix(end + 1);
    }
    require(values[0] > 0 && values[1] > 0, text, "nonpositive blank domain");
    model::IconRect r;
    r.width = values[0];
    r.height = values[1];
    r.origin_x = values[2];
    r.origin_y = values[3];
    return r;
}
bool same_domain(const Resource& a, const Resource& b) noexcept
{
    return a.rect.width > 0 && b.rect.width > 0 && a.rect.width == b.rect.width &&
           a.rect.height == b.rect.height && a.rect.origin_x == b.rect.origin_x &&
           a.rect.origin_y == b.rect.origin_y;
}
std::pair<int, int> grid(int division, const model::IconRect& r) noexcept
{
    const auto x = static_cast<int>(static_cast<float>(division) * r.width / (r.width + r.height));
    return {std::max(2, x + 1), std::max(2, division - x + 1)};
}
struct Compiler
{
    CompiledData& data;
    std::unordered_map<std::string, ResourceId> resources;
    // The asset outlives the compiler. All variable keys come from its
    // immutable layers, parts, parameters or control bindings.
    std::unordered_map<std::string_view, ParamId> variables;
    std::vector<const model::Part*> stack;
    std::uint32_t next_scope{0};
    std::string lookup{};
    // Only compilation needs source names, stencil membership, motion
    // scopes and inherited maximum tessellation densities.
    struct ExpandedLayer
    {
        const model::Layer* source{};
        std::uint32_t scope{};
        float maximum_density{};
    };
    std::vector<ExpandedLayer> layers{1};
    std::size_t patch_count{};
    std::size_t key_count{};

    // Build chains only if an expanded stencil actually asks for a label.
    // Distinct expansions of a referenced motion have different scopes.
    // Keep all equal names: ambiguity matters only for a requested root.
    std::vector<NodeId> label_heads{}, next_label{};
    NodeId stencil_root(std::uint32_t scope, std::string_view name, std::string_view path)
    {
        const auto bucket = [&](std::uint32_t owner, std::string_view label) -> NodeId& {
            return label_heads[(std::hash<std::string_view>{}(label) + owner) % label_heads.size()];
        };
        if (label_heads.empty())
        {
            constexpr std::size_t kNodesPerBucket = 2;
            label_heads.resize(1 + layers.size() / kNodesPerBucket);
            next_label.resize(layers.size());
            for (std::uint32_t i = 1; i < layers.size(); ++i)
            {
                const auto& layer = layers[i];
                auto& first = bucket(layer.scope, layer.source->label);
                next_label[i] = first;
                first = NodeId{i};
            }
        }
        NodeId root;
        for (auto id = bucket(scope, name); id.valid(); id = next_label[id.value])
        {
            const auto& layer = layers[id.value];
            if (layer.scope == scope && layer.source->label == name)
            {
                require(!root.valid(), path, "ambiguous stencil source label");
                root = id;
            }
        }
        return root;
    }

    ParamId variable(const std::string& name)
    {
        require(!name.empty(), "parameter", "empty variable name");
        const auto found = variables.find(name);
        if (found != variables.end())
            return found->second;
        const ParamId id{static_cast<std::uint32_t>(data.variables.size() + 1)};
        variables.emplace(name, id);
        data.variables.push_back({id, name});
        return id;
    }
    ResourceId resource(const model::FrameContent& content, std::string_view path)
    {
        if (!content.src.has_value() || !content.icon.has_value())
            return {};
        lookup = content.src.data;
        lookup += '/';
        lookup += content.icon.data;
        const auto& name = lookup;
        const auto found = resources.find(name);
        if (found != resources.end())
            return found->second;
        require(content.src.data == "blank", path, "unresolved resource");
        Resource r;
        r.name = name;
        r.kind = ResourceKind::Blank;
        r.rect = blank_rect(content.icon.data);
        const ResourceId id{static_cast<std::uint32_t>(data.resources.size())};
        data.resources.push_back(std::move(r));
        resources.emplace(name, id);
        return id;
    }
    Pose pose(const model::LayerFrame& frame, std::string_view path)
    {
        Pose p;
        if (!frame.content.has_value() || frame.type == 0)
            return p;
        p.active = true;
        const auto& c = frame.content.data;
        const auto coord = field_or(c.coord, std::array<float, 3>{});
        p.translation = {coord[0], coord[1]};
        p.depth = coord[2];
        p.angle_degrees = field_or(c.angle, 0.0f);
        p.opacity = field_or(c.opa, 255.0f) / 255;
        p.resource = resource(c, path);
        // V6 observes bm19 with premultiplied RGB and unchanged destination alpha.
        // Blank helpers carry the tag without drawing; sprites use their own tag.
        const int source_blend = field_or(c.bm, 0);
        p.blend = source_blend == 19 ? BlendMode::Multiply : BlendMode::Over;
        if (c.mesh.has_value())
        {
            require(!c.mesh.data.cc.has_value(), path, "cc deformation is unverified");
            if (c.mesh.data.bp.has_value())
            {
                auto& patch = data.patches.available(1, patch_count).emplace_back();
                p.mesh = &patch;
                const auto& raw = c.mesh.data.bp.data;
                for (std::size_t i = 0; i < patch.size(); ++i)
                {
                    patch[i] = {raw[i * 2], raw[i * 2 + 1]};
                    require(std::isfinite(patch[i].x) && std::isfinite(patch[i].y), path,
                            "nonfinite patch");
                }
            }
        }
        p.unsupported = frame.type == 1 || c.zx.has_value() || c.zy.has_value() ||
                        c.ox.has_value() || c.oy.has_value() ||
                        (source_blend != 0 && source_blend != 19) || field_or(c.flip, 0) != 0 ||
                        field_or(c.color, std::uint32_t{0x808080ff}) != 0x808080ff ||
                        (c.motion.has_value() && field_or(c.motion.data.time_offset, 0.0f) != 0 &&
                         !data.resources[p.resource.value].parameter_driven);
        require(std::isfinite(p.translation.x) && std::isfinite(p.translation.y) &&
                    std::isfinite(p.depth) && std::isfinite(p.angle_degrees) &&
                    std::isfinite(p.opacity),
                path, "nonfinite pose");
        return p;
    }
    DrawCapacity sprite_capacity(Node& n, ExpandedLayer& expanded) const
    {
        auto& maximum_density = expanded.maximum_density;
        maximum_density = layers[n.parent.value].maximum_density;
        for (const auto& key : n.keys)
        {
            const auto& r = data.resources[key.pose.resource.value];
            if (key.pose.mesh && r.rect.width > 0 && n.division > 0)
                maximum_density = std::max(maximum_density, static_cast<float>(n.division) /
                                                                (r.rect.width + r.rect.height));
        }
        if (!n.has_sprites)
            return {};
        if (n.morph)
            return DrawCapacity::triangle(*n.morph);
        if (n.division == 0 && n.priority == 2)
            for (const auto& key : n.keys)
            {
                const auto& r = data.resources[key.pose.resource.value];
                if (r.kind == ResourceKind::Sprite)
                    n.maximum_division =
                        std::max(n.maximum_division,
                                 std::max(2, static_cast<int>((r.rect.width + r.rect.height) *
                                                              maximum_density)));
            }
        require(n.maximum_division <= kMaximumMeshDivision, n.label,
                "automatic division capacity exceeded");
        // One sprite is selected per node. Bound every possible resource's
        // aspect-ratio grid, rather than a square of the total division.
        // Both axes are monotonic in division; +1 includes grid endpoints.
        // The minimum 2x2 curved grid also covers rigid 1x1 quads.
        std::uint32_t vertices = 0, indices = 0;
        for (const auto& key : n.keys)
        {
            const auto& resource = data.resources[key.pose.resource.value];
            if (resource.kind != ResourceKind::Sprite)
                continue;
            const auto [nx, ny] = grid(n.maximum_division, resource.rect);
            vertices = std::max(vertices, static_cast<std::uint32_t>(nx + 1) *
                                              static_cast<std::uint32_t>(ny + 1));
            indices = std::max(indices,
                               static_cast<std::uint32_t>(nx) * static_cast<std::uint32_t>(ny) * 6);
        }
        return {vertices, indices, 1};
    }
    DrawCapacity motion(const model::Part& part, NodeId parent, ResourceId guard,
                        std::string_view path, std::size_t depth = 0)
    {
        require(depth < 256, path, "expanded layer nesting too deep");
        require(stack.size() < 128 && std::find(stack.begin(), stack.end(), &part) == stack.end(),
                path, "cyclic or too deep motion references");
        stack.push_back(&part);
        DrawCapacity limit;
        const auto scope = ++next_scope;
        for (const auto& layer : part.layers)
            limit.add(node(layer, part, parent, guard, path, depth + 1, scope));
        stack.pop_back();
        return limit;
    }
    DrawCapacity node(const model::Layer& layer, const model::Part& part, NodeId parent,
                      ResourceId guard, std::string_view parent_path, std::size_t depth,
                      std::uint32_t scope)
    {
        require(depth < 256, parent_path, "expanded layer nesting too deep");
        require(data.nodes.size() < kMaximumExpandedNodes, parent_path, "expanded scene too large");
        Node n;
        n.label = data.add_path(parent_path, layer.label);
        n.stencil_type = layer.stencil_type;
        require(layer.type != 12 || layer.stencil_type == 5 ||
                    layer.stencil_type == model::kInverseStencil,
                n.label, "unverified stencil type");
        n.parent = parent;
        n.guard = guard;
        if (const auto* error = model::morph_error(layer))
            throw std::runtime_error(std::string(n.label) + ": " + error);
        n.morph = layer.morph;
        n.type = n.morph ? 0 : layer.type;
        n.exported_locator = layer.type == 1 && layer.export_self == 1;
        n.neutral_locator_origin =
            n.exported_locator && layer.children.empty() &&
            std::all_of(layer.frame_list.begin(), layer.frame_list.end(),
                        [](const auto& frame)
                        {
                            if (!frame.content.has_value())
                                return true;
                            const auto& c = frame.content.data;
                            return field_or(c.coord, std::array<float, 3>{}) ==
                                       std::array<float, 3>{} &&
                                   field_or(c.angle, 0.0f) == 0 && !c.mesh.has_value() &&
                                   !c.src.has_value() && !c.icon.has_value() && !c.zx.has_value() &&
                                   !c.zy.has_value() && !c.ox.has_value() && !c.oy.has_value();
                        });
        require(n.type == 0 || n.type == 1 || n.type == 2 || n.type == 3 || n.type == 12, n.label,
                "unsupported layer type");
        n.division = layer.mesh_division;
        n.priority = layer.obj_tri_priority;
        n.maximum_division = n.division;
        require(n.division >= 0 && n.division <= kMaximumMeshDivision, n.label,
                "unsupported division capacity");
        n.combine = layer.mesh_combine == 1;
        n.child_sync = layer.mesh_sync_child_mask;
        n.inherit_shape = (layer.inherit_mask & 0x2000000) != 0;
        const bool unsupported_common =
            layer.coordinate != 0 || (layer.mesh_transform != 0 && layer.mesh_transform != 1) ||
            (layer.mesh_combine != 0 && layer.mesh_combine != 1) ||
            (layer.mesh_sync_child_mask != 0 && layer.mesh_sync_child_mask != 1 &&
             layer.mesh_sync_child_mask != 8) ||
            (!layer.transform_order.empty() &&
             layer.transform_order != std::vector<int>{0, 3, 2, 1});
        n.partial_locator_origin =
            !unsupported_common && n.exported_locator && layer.inherit_mask == 0x200020c;
        // Shape exclusions follow the resolved child origin, preserving its own
        // curves; nested boundaries are verified by procedural source fixtures.
        // See docs/synthetic-semantics-2026-10-14.md.
        n.unsupported =
            unsupported_common || (layer.inherit_mask != 0x20007fc && layer.inherit_mask != 0x7fc &&
                                   !(layer.type == 12 && layer.inherit_mask == 0x24007fc));
        const auto binding =
            layer.parameterize.has_value() ? layer.parameterize : part.parameterize;
        const auto& parameters = layer.parameter.empty() ? part.parameter : layer.parameter;
        if (binding.has_value())
        {
            require(binding.data >= 0 && static_cast<std::size_t>(binding.data) < parameters.size(),
                    n.label, "invalid parameter binding");
            const auto& b = parameters[static_cast<std::size_t>(binding.data)];
            n.binding = {variable(b.id), b.range_begin,    b.range_end,
                         b.division,     b.discretization, b.enabled};
            require(std::isfinite(b.range_begin) && std::isfinite(b.range_end) &&
                        b.range_begin <= b.range_end && b.division >= 0,
                    n.label, "invalid parameter range");
        }
        auto& keys = data.keys.available(layer.frame_list.size(), key_count);
        std::set<ResourceId> motions;
        float previous = -std::numeric_limits<float>::infinity();
        for (const auto& f : layer.frame_list)
        {
            require(std::isfinite(f.time) && f.time >= previous && f.type >= 0 && f.type <= 3,
                    n.label, "unsupported frame type/time");
            previous = f.time;
            auto p = pose(f, n.label);
            const auto& r = data.resources[p.resource.value];
            require(!n.morph || !p.active || r.kind == ResourceKind::Sprite, n.label,
                    "triangle layers require a sprite");
            if (r.kind == ResourceKind::Sprite && n.type == 0)
            {
                n.has_sprites = true;
            }
            if (r.kind == ResourceKind::Motion)
                motions.insert(p.resource);
            keys.push_back({f.time, f.type, std::move(p)});
        }
        n.keys = std::span<const Key>{keys}.last(layer.frame_list.size());
        // A rigid helper may inherit a combined surface even without mesh keys.
        if (n.combine || std::any_of(n.keys.begin(), n.keys.end(),
                                     [](const Key& key) { return key.pose.mesh != nullptr; }))
            n.patch_slot = data.patch_slots++;
        // Record the local sprite count before propagating has_sprites
        // through ancestors. Capacity only counts actual draw sites.
        ExpandedLayer expanded{&layer, scope};
        auto limit = sprite_capacity(n, expanded);
        data.draws.add(limit);
        require(data.draws.vertices <= 1000000 && data.draws.indices <= 6000000, n.label,
                n.morph ? "triangle capacity exceeded" : "geometry capacity exceeded");
        const NodeId id{static_cast<std::uint32_t>(data.nodes.size())};
        data.nodes.push_back(std::move(n));
        layers.push_back(expanded);
        if (!motions.empty() || !layer.children.empty())
        {
            const auto path = data.nodes[id.value].label;
            // Recursive expansion can reallocate nodes/resources. Borrow no element.
            // A node selects either a sprite or one referenced motion. Its
            // direct children can draw in addition to any of those choices.
            for (const auto resource_id : motions)
            {
                const auto* nested = data.resources[resource_id.value].motion;
                limit.include_alternative(motion(
                    *nested, id, resource_id,
                    std::string(path) + "/" + nested->group + "/" + nested->name, depth + 1));
            }
            for (const auto& child : layer.children)
                limit.add(node(child, part, id, {}, path, depth + 1, scope));
        }
        // Both referenced motions and direct children occupy this contiguous preorder range.
        data.nodes[id.value].subtree_end = static_cast<std::uint32_t>(data.nodes.size());
        return limit;
    }
};
bool needs_pose_validation(const Node& node, const CompiledData& data) noexcept
{
    const auto& binding = node.binding;
    if ((binding.variable.valid() && binding.enabled && !binding.supported_discretization()) ||
        (node.has_sprites && node.unsupported))
        return true;
    // Interpolation can select either endpoint's unsupported flags.
    // Zero translation and rotation at both endpoints remain zero.
    for (const auto& key : node.keys)
    {
        const auto& pose = key.pose;
        if ((node.has_sprites && pose.unsupported) ||
            !data.resources[pose.resource.value].supported_attribute() ||
            (node.combine && pose.has_rigid_motion()))
            return true;
    }
    return false;
}
// Mesh identity is the atlas resource, independent of draw order, wrapping
// transforms, node expansion and the compression basis chosen for each bank.
void compile_mesh_layout(CompiledData& data)
{
    data.pose_offsets.resize(data.resources.size());
    std::vector<const model::MorphMesh*> prototypes(data.resources.size());
    std::set<std::pair<ResourceId, ResourceId>> sprites;
    NodeId selector;
    for (const auto& node : data.nodes)
    {
        if (!node.morph)
            continue;
        const auto& mesh = *node.morph;
        require(!node.keys.empty(), node.label, "mesh transition needs a sprite key");
        const auto resource = node.keys.front().pose.resource;
        for (const auto& key : node.keys)
            require(key.pose.active && key.pose.resource == resource, node.label,
                    "mesh transition needs a fixed sprite (hide with zero opacity)");
        const Node* root = &node;
        while (!root->guard.valid() && root->parent.valid())
            root = &data.nodes[root->parent.value];
        if (sprites.empty())
            selector = root->parent;
        require(root->parent == selector && sprites.emplace(root->guard, resource).second,
                node.label, "mesh transition needs a unique sprite per selector branch");
        auto& prototype = prototypes[resource.value];
        if (prototype)
        {
            require(prototype->uv == mesh.uv && prototype->indices == mesh.indices, node.label,
                    "incompatible mesh transition topology or UV");
            // The selector admits one branch at a time. Even during a fade,
            // an outgoing sprite is appended only if the target lacks it.
            // Keep the expanded-scene safety limit, but reserve one copy per
            // resource in the instance and both GPU buffers.
            const auto duplicate = DrawCapacity::triangle(mesh);
            data.draws.vertices -= duplicate.vertices;
            data.draws.indices -= duplicate.indices;
            --data.draws.commands;
        }
        else
        {
            prototype = &mesh;
            data.pose_offsets[resource.value] = data.pose_vertices;
            data.pose_vertices += mesh.positions.size() / 2;
        }
    }
    require(!sprites.empty(), "scene", "mesh transition without triangle meshes");
}
struct RigidTransform
{
    float a{1}, b{0}, c{0}, d{1};
    Vec2 translation{};
    Vec2 apply(double x, double y) const noexcept
    {
        return {static_cast<float>(static_cast<double>(a) * x + static_cast<double>(c) * y +
                                   static_cast<double>(translation.x)),
                static_cast<float>(static_cast<double>(b) * x + static_cast<double>(d) * y +
                                   static_cast<double>(translation.y))};
    }
};
RigidTransform compose(const RigidTransform& parent, const RigidTransform& local) noexcept
{
    const auto product = [](float a, float b, float c, float d) noexcept
    {
        return static_cast<float>(static_cast<double>(a) * static_cast<double>(b) +
                                  static_cast<double>(c) * static_cast<double>(d));
    };
    return {product(parent.a, local.a, parent.c, local.b),
            product(parent.b, local.a, parent.d, local.b),
            product(parent.a, local.c, parent.c, local.d),
            product(parent.b, local.c, parent.d, local.d),
            parent.apply(local.translation.x, local.translation.y)};
}
// One lookup per visible sprite. Blend coefficients before applying the shape
// basis so neither a dense pose nor per-vertex searches are needed.
struct MorphPose
{
    const model::MorphMesh& mesh;
    std::array<float, model::kMaxMorphRank> weights;
    std::uint32_t active_rank{0};

    // The node owns one immutable mesh. A cursor can survive a branch
    // switch, but both time bounds must still agree on re-entry.
    std::uint32_t upper{0};

    MorphPose(const model::MorphMesh& m, float time, std::uint32_t hint) noexcept : mesh(m)
    {
        if (!m.rank)
            return;
        upper = hint;
        const auto& keys = m.times;
        assert(upper <= keys.size());
        if (upper && static_cast<float>(keys[upper - 1]) > time)
        {
            --upper;
            if (upper && static_cast<float>(keys[upper - 1]) > time)
                upper = static_cast<std::uint32_t>(
                    std::upper_bound(keys.begin(), keys.begin() + upper, time) - keys.begin());
        }
        else if (upper < keys.size() && static_cast<float>(keys[upper]) <= time)
        {
            ++upper;
            if (upper < keys.size() && static_cast<float>(keys[upper]) <= time)
                upper = static_cast<std::uint32_t>(
                    std::upper_bound(keys.begin() + upper, keys.end(), time) - keys.begin());
        }
        const std::size_t next = upper;
        const auto a = next == 0 ? 0 : next - 1;
        const auto b = next == m.times.size() ? a : next;
        const float t = a == b ? 0.f
                               : (time - static_cast<float>(m.times[a])) /
                                     static_cast<float>(m.times[b] - m.times[a]);
        const auto stride = (m.weights.size() - 2) / m.times.size();
        const auto* first = m.weights.data() + a * stride;
        const auto* last = m.weights.data() + b * stride;
        unsigned bit = 0;
        for (std::size_t k = 0; k < m.rank; ++k)
        {
            const auto width = m.weight_bits[k];
            // A signed column spans at most three bytes, including the
            // validated tail padding. Decode only the two adjacent rows.
            const auto column = [bit, width](const std::uint8_t* row)
            {
                const auto* p = row + bit / 8;
                const int word = p[0] | (p[1] << 8) | (p[2] << 16);
                const int sign = 1 << (width - 1);
                const int value = (word >> (bit % 8)) & (2 * sign - 1);
                return static_cast<float>((value ^ sign) - sign);
            };
            const float left = column(first);
            weights[k] = left + (column(last) - left) * t;
            bit += width;
        }
        // The original rank remains the stride between vertices. Trim only
        // the zero suffix of this pose after interpolation.
        active_rank = m.rank;
        while (active_rank && weights[active_rank - 1] == 0)
            --active_rank;
    }
    // Interleave independent vertices to hide the dependency chain of a
    // long basis sum. Each coordinate retains its original accumulation order.
    template <std::size_t Count>
    std::array<Vec2, Count> points(std::size_t first) const noexcept
    {
        // Process both coordinates of a vertex together. Explicit component
        // loads keep the asset alignment and the order of each sum unchanged.
        using Coordinates [[gnu::vector_size(2 * sizeof(float))]] = float;
        std::array<Coordinates, Count> sums;
        for (std::size_t j = 0; j < Count; ++j)
        {
            const auto index = 2 * (first + j);
            sums[j] = Coordinates{mesh.positions[index], mesh.positions[index + 1]};
        }
        for (std::size_t k = 0; k < active_rank; ++k)
            for (std::size_t j = 0; j < Count; ++j)
            {
                const auto index = 2 * ((first + j) * mesh.rank + k);
                const Coordinates delta{mesh.deltas[index], mesh.deltas[index + 1]};
                sums[j] += delta * weights[k];
            }
        std::array<Vec2, Count> result;
        for (std::size_t j = 0; j < Count; ++j)
            result[j] = {sums[j][0], sums[j][1]};
        return result;
    }
};
struct PatchState
{
    Patch interpolated, combined;
    detail::PreparedPatch world;
    Vec2 corner{};
    std::array<float, 4> inverse{};
};
struct State
{
    Pose pose;
    // A combined helper inherits just the parent domain and rigid transform.
    // Its surface replaces the parent's. Depth, alpha and blend stay with pose.
    struct
    {
        Vec2 translation{};
        float angle_degrees{};
        ResourceId resource;
        const Patch* mesh{};
    } transform;
    NodeId transform_parent, curve_parent, excluded_curve;
    NodeId next_curve;
    int child_sync{0};
    RigidTransform world;
    // The patch and its domain are valid only when transform.mesh is present.
    // attachment_offset is valid only for an excluded curve.
    const PatchState* domain{};
    Vec2 attachment_offset{};
    float depth{0}, opacity{0};
    bool mesh_path{false}, inherited_mesh_path{false};
    float density{0}, morph_time{0};
    std::uint32_t morph_upper{0};
};
Pose interpolate(const Key& a, const Key& b, double time, const Patch& neutral,
                 std::vector<PatchState>& patches, std::uint32_t slot) noexcept
{
    Pose p = a.pose;
    if (a.type != 3 || !b.pose.active || b.time <= a.time)
        return p;
    // SDK store observations preserve double left/right weighted sums until
    // one Float32 save; subtracting the keys first loses verified corner bits.
    // Evidence: tests/fixtures/scene_blend_reference.json and full jump frames.
    const double t = (static_cast<double>(time) - static_cast<double>(a.time)) /
                     (static_cast<double>(b.time) - static_cast<double>(a.time));
    const auto blend = [t](float left, float right) noexcept
    {
        return static_cast<float>(static_cast<double>(left) * (1.0 - t) +
                                  static_cast<double>(right) * t);
    };
    p.translation = {blend(a.pose.translation.x, b.pose.translation.x),
                     blend(a.pose.translation.y, b.pose.translation.y)};
    p.angle_degrees = blend(a.pose.angle_degrees, b.pose.angle_degrees);
    p.depth = blend(a.pose.depth, b.pose.depth);
    p.opacity = blend(a.pose.opacity, b.pose.opacity);
    if (a.pose.mesh || (t > 0 && b.pose.mesh))
    {
        const auto& from = a.pose.mesh ? *a.pose.mesh : neutral;
        const auto& to = b.pose.mesh ? *b.pose.mesh : neutral;
        auto& patch = patches[slot].interpolated;
        for (std::size_t i = 0; i < patch.size(); ++i)
            patch[i] = {blend(from[i].x, to[i].x), blend(from[i].y, to[i].y)};
        p.mesh = &patch;
    }
    p.unsupported = p.unsupported || (t > 0 && b.pose.unsupported);
    return p;
}
} // namespace
struct GeometryScene::Impl : CompiledData
{
};
GeometryScene::GeometryScene(std::unique_ptr<Impl> impl) : impl_(std::move(impl))
{
}
GeometryScene::~GeometryScene() = default;
std::span<const VariableSymbol> GeometryScene::variables() const noexcept
{
    return impl_->variables;
}
std::span<const GeometryLocator> GeometryScene::locators() const noexcept
{
    return impl_->locators;
}
std::span<const TextureBinding> GeometryScene::textures() const noexcept
{
    return impl_->textures;
}
std::span<const std::string> GeometryScene::diagnostics() const noexcept
{
    return impl_->diagnostics;
}
ParamId GeometryScene::find_variable(std::string_view name) const noexcept
{
    for (const auto& v : impl_->variables)
        if (v.name == name)
            return v.id;
    return {};
}
std::size_t GeometryScene::node_count() const noexcept
{
    return impl_->nodes.size() - 1;
}
std::string_view GeometryScene::node_label(NodeId id) const noexcept
{
    return id.valid() && id.value < impl_->nodes.size() ? impl_->nodes[id.value].label
                                                        : std::string_view{};
}
GeometryCapacity GeometryScene::frame_capacity() const noexcept
{
    return {impl_->draws.vertices, impl_->draws.indices, impl_->draws.commands,
            impl_->mask_command_capacity, impl_->masks.size()};
}
GeometryCompileResult compile_geometry_scene(const model::ModelAsset& asset,
                                             MeshTransitions transitions)
{
    GeometryCompileResult result;
    try
    {
        auto data = std::make_unique<GeometryScene::Impl>();
        data->presentation_mirror = asset.mirror;
        Compiler compiler{*data, {}, {}, {}};
        compiler.patch_count = static_cast<std::size_t>(std::max(asset.bp_nonnull, 0));
        compiler.key_count = static_cast<std::size_t>(std::max(asset.total_frames, 0));
        std::unordered_set<std::string_view> declared_labels, declared_parameters;
        std::unordered_map<std::string_view, TextureId> textures;
        const auto resources = asset.icons.size() + asset.parts.size();
        data->resources.reserve(resources + 1);
        compiler.resources.reserve(resources);
        data->textures.reserve(asset.textures.size());
        // One extra slot for the sentinel. A motion can have zero or many
        // references, so this is only a hint and the expansion limit still applies.
        if (asset.total_layers > 0 && asset.total_layers < kMaximumExpandedNodes)
        {
            const auto count = static_cast<std::size_t>(asset.total_layers) + 1;
            data->nodes.reserve(count);
            compiler.layers.reserve(count);
        }
        for (const auto& t : asset.textures)
        {
            const TextureId id{static_cast<std::uint32_t>(data->textures.size() + 1)};
            data->textures.push_back({id, t.name, t.path, t.width, t.height});
            require(t.width > 0 && t.height > 0, t.name, "invalid texture dimensions");
            require(textures.emplace(t.name, id).second, t.name, "duplicate texture");
        }
        using Icon = decltype(asset.icons)::value_type;
        std::vector<const Icon*> icons;
        icons.reserve(asset.icons.size());
        for (const auto& entry : asset.icons)
            icons.push_back(&entry);
        std::sort(icons.begin(), icons.end(),
                  [](const Icon* a, const Icon* b) { return a->first < b->first; });
        for (const auto* entry : icons)
        {
            const auto& [name, r] = *entry;
            require(r.width > 0 && r.height > 0 && std::isfinite(r.width) &&
                        std::isfinite(r.height) && textures.contains(r.texture),
                    name, "invalid sprite rectangle");
            const ResourceId id{static_cast<std::uint32_t>(data->resources.size())};
            data->resources.push_back(
                {name, ResourceKind::Sprite, textures.at(r.texture), r, nullptr});
            compiler.resources.emplace(name, id);
        }
        for (const auto& m : asset.parts)
        {
            const auto name = m.group + "/" + m.name;
            const ResourceId id{static_cast<std::uint32_t>(data->resources.size())};
            require(compiler.resources.emplace(name, id).second, name, "duplicate resource");
            const bool parameter_driven =
                !m.layers.empty() &&
                std::all_of(m.layers.begin(), m.layers.end(),
                            [&](const auto& layer)
                            {
                                const auto binding = layer.parameterize.has_value()
                                                         ? layer.parameterize
                                                         : m.parameterize;
                                const auto& parameters =
                                    layer.parameter.empty() ? m.parameter : layer.parameter;
                                return binding.has_value() && binding.data >= 0 &&
                                       static_cast<std::size_t>(binding.data) < parameters.size() &&
                                       parameters[static_cast<std::size_t>(binding.data)].enabled;
                            });
            // A parameterized motion root owns its sample time; the reference's
            // authored offset must not overwrite it. Fraise pupil offsets 20/40
            // are inert in controlled source captures. Free clocks stay rejected.
            data->resources.push_back({name, ResourceKind::Motion, {}, {}, &m, parameter_driven});
        }
        for (const auto& v : asset.variables)
            compiler.variable(v.label);
        for (const auto& control : asset.variable_controls)
        {
            compiler.variable(control.variable);
            if (!control.talk_variable.empty())
                compiler.variable(control.talk_variable);
            for (const auto& option : control.options)
                compiler.variable(option.variable);
        }
        for (const auto& timeline : asset.timelines)
            for (const auto& track : timeline.tracks)
                compiler.variable(track.label);
        for (const auto& c : asset.paired_clamps)
            data->clamps.push_back({compiler.variable(c.variable_x),
                                    compiler.variable(c.variable_y), c.range_begin, c.range_end,
                                    c.type, c.enabled});
        for (const auto& control : asset.spring_controls)
        {
            compiler.variable(control.binding.variable_x);
            compiler.variable(control.binding.variable_y);
        }
        for (const auto& control : asset.chain_controls)
        {
            compiler.variable(control.binding.variable_x);
            compiler.variable(control.binding.variable_y);
            compiler.variable(control.variable_middle);
        }
        const auto base = compiler.resources.find(asset.base_group + "/" + asset.base_motion);
        require(base != compiler.resources.end(), "base", "missing base motion");
        require(data->resources[base->second.value].kind == ResourceKind::Motion, "base",
                "not a motion");
        const auto active = compiler.motion(*data->resources[base->second.value].motion, {}, {},
                                            asset.base_group + "/" + asset.base_motion);
        // Decide once across every branch. A hidden grid sprite must not
        // change the blend contract when an animation reveals it.
        bool triangles = false;
        for (const auto& node : data->nodes)
        {
            if (!node.has_sprites)
                continue;
            triangles = node.morph != nullptr;
            if (!triangles)
                break;
        }
        if (triangles)
            data->composition = ColorComposition::PremultipliedGroup;
        for (const auto& name : asset.mirrored_parameters)
        {
            require(asset.mirror && !name.empty(), "mirrored_parameters", "invalid direction");
            if (!compiler.variables.contains(name) && declared_parameters.empty())
            {
                model::visit_parameter_names(asset, [&](const auto& parameter)
                                             { declared_parameters.insert(parameter); });
            }
            require(compiler.variables.contains(name) || declared_parameters.contains(name), name,
                    "undeclared mirrored parameter");
            const auto id = compiler.variable(name);
            require(std::find(data->mirrored_parameters.begin(), data->mirrored_parameters.end(),
                              id) == data->mirrored_parameters.end(),
                    name, "duplicate mirrored parameter");
            data->mirrored_parameters.push_back(id);
        }
        std::vector<NodeId> roots;
        // Resolve labels within each expanded motion scope, not across instances.
        // Charge all expanded nodes against the input limit, including
        // non-drawing helpers omitted from the runtime coverage list.
        struct Stencil
        {
            CompiledMask mask;
            std::size_t expanded;
        };
        std::vector<Stencil> stencils;
        std::size_t expanded = 0;
        for (std::size_t i = 1; i < data->nodes.size(); ++i)
        {
            auto& node = data->nodes[i];
            node.mask = data->nodes[node.parent.value].mask;
            if (node.type != 12)
                continue;
            node.mask = MaskId{static_cast<std::uint32_t>(stencils.size() + 1)};
            CompiledMask mask{NodeId{static_cast<std::uint32_t>(i)},
                              static_cast<std::uint32_t>(data->mask_members.size())};
            roots.clear();
            const auto& sources = compiler.layers[i].source->stencil_composite_mask_layers;
            for (const auto& name : sources)
            {
                const auto root = compiler.stencil_root(compiler.layers[i].scope, name, node.label);
                if (!root.valid())
                {
                    // Missing optional template labels contribute no coverage.
                    // A label existing in another expanded scope remains unverified.
                    if (declared_labels.empty())
                    {
                        const auto collect_layer = [&](const auto& self,
                                                       const model::Layer& layer) -> void
                        {
                            declared_labels.insert(layer.label);
                            for (const auto& child : layer.children)
                                self(self, child);
                        };
                        for (const auto& part : asset.parts)
                        {
                            for (const auto& layer : part.layers)
                                collect_layer(collect_layer, layer);
                        }
                    }
                    const bool exists_elsewhere = declared_labels.contains(name);
                    if (exists_elsewhere)
                    {
                        mask.resolved = false;
                        data->diagnostics.push_back(
                            std::string(node.label) + "/" + name +
                            ": mask source outside scope; reject if selected");
                    }
                }
                else
                    roots.push_back(root);
            }
            require(!sources.empty(), node.label, "empty stencil source list");
            // Empty unions have not been verified against the source player.
            mask.resolved = mask.resolved && !roots.empty();
            if (roots.empty())
                data->diagnostics.push_back(std::string(node.label) +
                                            ": empty mask union; reject if selected");
            // Both direct children and referenced motions are contiguous
            // in preorder. Sorting roots restores draw membership order,
            // and a root inside the previous subtree is already covered.
            std::sort(roots.begin(), roots.end(),
                      [](NodeId a, NodeId b) { return a.value < b.value; });
            const auto start = expanded;
            std::uint32_t end = 0;
            for (auto root : roots)
            {
                if (root.value < end)
                    continue;
                end = data->nodes[root.value].subtree_end;
                expanded += end - root.value;
                require(expanded <= kMaximumMaskMembers, node.label, "mask capacity exceeded");
                for (auto j = root.value; j < end; ++j)
                {
                    // Ancestor propagation runs later. Only a node owning
                    // a sprite can emit a coverage command.
                    if (!data->nodes[j].has_sprites)
                        continue;
                    data->mask_members.push_back(NodeId{j});
                    data->nodes[j].mask_source = true;
                }
            }
            mask.count = static_cast<std::uint32_t>(data->mask_members.size()) - mask.first;
            stencils.push_back({mask, expanded - start});
        }
        // A referenced motion is clipped as a group, even when its sprites
        // sort around another motion's draws. Distinct motions using the same
        // stencil keep separate clips (Chocola pupil/highlight); sprites within
        // one motion share it (Fraise pupil/small highlight). Keep that boundary
        // in mask IDs without exporting author motion fields to the renderer.
        std::map<std::pair<std::uint32_t, std::uint32_t>, MaskId> mask_groups;
        data->masks.reserve(stencils.size());
        expanded = 0;
        for (std::size_t i = 1; i < data->nodes.size(); ++i)
        {
            auto& node = data->nodes[i];
            if (!node.mask.valid())
                continue;
            const auto key = std::pair{node.mask.value, compiler.layers[i].scope};
            const auto [group, inserted] = mask_groups.try_emplace(
                key, MaskId{static_cast<std::uint32_t>(data->masks.size() + 1)});
            if (inserted)
            {
                const auto& source = stencils[node.mask.value - 1];
                data->mask_command_capacity += source.mask.count;
                expanded += source.expanded;
                require(expanded <= kMaximumMaskMembers, node.label, "mask capacity exceeded");
                data->masks.push_back(source.mask);
            }
            node.mask = group->second;
        }
        // The physics pass only needs world transforms for exported anchors.
        // Retain the full path to any other node that could fail pose selection
        // or combination, so even errors on an unrelated branch keep their order.
        for (std::size_t i = data->nodes.size() - 1; i > 0; --i)
        {
            auto& node = data->nodes[i];
            auto& parent = data->nodes[node.parent.value];
            if (node.has_sprites)
                parent.has_sprites = true;
            if (node.exported_locator)
                node.locator = LocatorUse::Transform;
            else if (node.locator == LocatorUse::None && needs_pose_validation(node, *data))
                node.locator = LocatorUse::Validate;
            parent.locator = std::max(parent.locator, node.locator);
        }
        // Check all expanded branches before reducing frame storage. Atlas
        // coverage can still prepare plans for sprites on all branches.
        if (transitions == MeshTransitions::Enabled)
            compile_mesh_layout(*data);
        data->coverage_cells = data->draws.indices / 6;
        // A frozen outgoing mesh may be visible alongside a different
        // branch. Only the layout's per-resource bound is safe in that case.
        if (!data->pose_vertices)
            data->draws = active;
        for (auto& r : data->resources)
            r.motion = nullptr;
        for (std::size_t i = 1; i < data->nodes.size(); ++i)
            if (data->nodes[i].exported_locator)
            {
                // Nodes no longer grow. The suffix of the owned path is
                // the original label, even when that label includes '/'.
                const std::string_view full = data->nodes[i].label;
                const auto name =
                    full.substr(full.size() - compiler.layers[i].source->label.size());
                data->locators.push_back({NodeId{static_cast<std::uint32_t>(i)}, name});
            }
        result.scene = std::unique_ptr<const GeometryScene>(new GeometryScene(std::move(data)));
    }
    catch (const std::runtime_error& e)
    {
        result.errors.push_back(e.what());
    }
    return result;
}
namespace
{
struct GridCoverage
{
    std::pair<int, int> dimensions{};
    // grid() bounds (nx + 1) + ny by kMaximumMeshDivision + 4. Every
    // top-left offset in row-major order is smaller than (nx + 1) * ny.
    static constexpr int kMaxSum = kMaximumMeshDivision + 4;
    static_assert(kMaxSum * kMaxSum / 4 <= std::numeric_limits<std::uint16_t>::max());
    std::vector<std::uint16_t> cells;
};

GridCoverage sprite_coverage(const model::IconRect& rect, std::pair<int, int> dimensions,
                             const AtlasView& atlas, std::vector<std::uint16_t>& occupied_cells)
{
    const auto& image = atlas.image;
    const auto [nx, ny] = dimensions;
    GridCoverage result{dimensions, {}};
    occupied_cells.clear();
    // Expand on both sides for bilinear filtering and Float32 UV rounding.
    // Reject out-of-atlas rectangles before converting any coordinate to int.
    const auto transform = atlas.region.texel_transform(image.width, image.height);
    if (!(rect.left >= 0 && rect.top >= 0 && rect.left + rect.width <= transform[0] &&
          rect.top + rect.height <= transform[1]))
        return result;
    const auto occupied = [&](int x, int y)
    {
        const auto edge = [](double origin, double size, int i, int count)
        { return origin + size * i / count; };
        constexpr int border = 2;
        const int left =
            std::max(0, static_cast<int>(std::floor(edge(rect.left, rect.width, x, nx))) -
                            atlas.region.left - border);
        const int top =
            std::max(0, static_cast<int>(std::floor(edge(rect.top, rect.height, y, ny))) -
                            atlas.region.top - border);
        const int right = std::min(
            image.width, static_cast<int>(std::ceil(edge(rect.left, rect.width, x + 1, nx))) -
                             atlas.region.left + border);
        const int bottom = std::min(
            image.height, static_cast<int>(std::ceil(edge(rect.top, rect.height, y + 1, ny))) -
                              atlas.region.top + border);
        const auto stride = static_cast<std::size_t>(image.width) * 4;
        if (left >= right || top >= bottom)
            return false;
        const int middle_y = top + (bottom - top) / 2;
        const int middle_x = left + (right - left) / 2;
        // A hit proves coverage. A miss still requires the entire rectangle,
        // including the two-texel filter margin.
        const auto alpha_at = [&](int column, int row)
        {
            return image.pixels[static_cast<std::size_t>(row) * stride +
                                static_cast<std::size_t>(column) * 4 + 3];
        };
        if (alpha_at(middle_x, middle_y) || alpha_at(left, top) || alpha_at(right - 1, top) ||
            alpha_at(left, bottom - 1) || alpha_at(right - 1, bottom - 1))
            return true;
        for (int row = top; row < bottom; ++row)
        {
            const auto offset = static_cast<std::size_t>(row) * stride;
            // Reduce full RGBA words without alignment or aliasing assumptions.
            // Read the fourth byte in memory order on either endian.
            std::uint32_t combined = 0;
            for (int column = left; column < right; ++column)
            {
                std::uint32_t rgba;
                std::memcpy(&rgba,
                            image.pixels.data() + offset + static_cast<std::size_t>(column) * 4,
                            sizeof(rgba));
                combined |= rgba;
            }
            std::array<std::uint8_t, 4> channels;
            std::memcpy(channels.data(), &combined, sizeof(combined));
            if (channels[3] != 0)
                return true;
        }
        return false;
    };
    for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x)
            if (occupied(x, y))
                occupied_cells.push_back(static_cast<std::uint16_t>(y * (nx + 1) + x));
    if (occupied_cells.size() != static_cast<std::size_t>(nx * ny))
        result.cells = occupied_cells;
    return result;
}
} // namespace
struct GeometryInstance::Impl
{
    const GeometryScene& owner;
    const CompiledData& scene;
    std::vector<float> input;
    std::vector<double> parameters;
    std::vector<State> states;
    // Skipped subtrees retain private scratch data. Only selected nodes have a current
    // state, including neutral locators with an empty display key.
    std::vector<std::uint8_t> selected;
    // Upper-bound indices into immutable node keys. Reuse only while both
    // boundaries contain the current authored time; reverse/jump uses binary search.
    std::vector<std::size_t> key_cursors;
    // Only mesh nodes read/write these controls. Keep the larger prepared data
    // out of the state traversed for every node on every evaluation.
    // Sized once; pointers in State stay valid for this instance's lifetime.
    std::vector<PatchState> patches;
    std::vector<GeometryPrimitive> primitives;
    std::vector<RenderVertex> vertices;
    std::vector<std::uint32_t> indices;
    struct FrameGrid
    {
        std::pair<int, int> dimensions;
        const model::IconRect* rect;
        TextureId texture;
        const model::MorphMesh* morph;
        const GridCoverage* coverage;
    };
    // Index topology and atlas UVs survive pose-only changes. Rects belong to scene.
    std::vector<FrameGrid> frame_grids;
    struct MeshSource
    {
        float opacity{0}, depth{0};
        NodeId node, target;
        BlendMode blend{BlendMode::Over};
    };
    std::vector<MeshSource> mesh_sources;
    std::vector<Vec2> mesh_positions;
    float mesh_weight{1};
    Vec2 frame_origin{};
    float frame_scale{1};
    // A fading mesh may still reference a stencil from the outgoing bank.
    // Route it to the one blended drawable for this atlas resource.
    NodeId mask_member(NodeId id) const noexcept
    {
        const auto& node = scene.nodes[id.value];
        if (mesh_weight < 1 && node.morph)
        {
            const auto& source = mesh_sources[node.keys.front().pose.resource.value];
            if (source.target.valid())
                return source.target;
            if (source.node.valid())
                return source.node;
        }
        return id;
    }
    Vec2 blend_point(std::size_t resource, std::size_t index, Vec2 target) const noexcept
    {
        const auto from = mesh_positions[scene.pose_offsets[resource] + index] * scale + origin;
        return mesh_sources[resource].target.valid()
                   ? from * (1 - mesh_weight) + target * mesh_weight
                   : from;
    }
    std::vector<GridCoverage> coverage;
    const GridCoverage* grid_coverage(NodeId id, std::pair<int, int> dimensions) const noexcept
    {
        if (coverage.empty() || dimensions.first == 1 || scene.nodes[id.value].mask.valid() ||
            mask_slots[id.value] || scene.nodes[id.value].morph)
            return nullptr;
        const auto& plan = coverage[states[id.value].pose.resource.value];
        return plan.dimensions == dimensions && !plan.cells.empty() ? &plan : nullptr;
    }
    void prepare_coverage(std::span<const AtlasView> atlases)
    {
        if (atlases.empty())
            return;
        if (atlases.size() != scene.textures.size())
            throw std::invalid_argument("incomplete atlas coverage");
        for (const auto& texture : scene.textures)
        {
            const auto& [image, region] = atlases[texture.id.value - 1];
            if (image.width <= 0 || image.height <= 0 || image.width > 32768 ||
                image.height > 32768 || !region.valid_for(image.width, image.height) ||
                (region.source_width ? region.source_width : image.width) != texture.width ||
                (region.source_height ? region.source_height : image.height) != texture.height ||
                image.pixels.size() != static_cast<std::size_t>(image.width) *
                                           static_cast<std::size_t>(image.height) * 4)
                throw std::invalid_argument("invalid atlas coverage");
        }
        // Bound work and storage even for many keys aliasing large rectangles.
        // Other resolutions and unplanned sprites retain their original grid.
        std::size_t remaining_cells = scene.coverage_cells;
        // Reuse the scratch list across sprites. Fully occupied grids
        // need no stored offsets and the others keep only their exact size.
        std::vector<std::uint16_t> occupied_cells;
        std::size_t remaining_pixels = 0;
        for (const auto& atlas : atlases)
            remaining_pixels += atlas.image.pixels.size() / 4;
        for (const auto& node : scene.nodes)
        {
            if (node.morph || node.mask.valid() || !node.has_sprites || node.type != 0)
                continue;
            for (const auto& key : node.keys)
            {
                const auto id = key.pose.resource.value;
                const auto& r = scene.resources[id];
                if (r.kind != ResourceKind::Sprite)
                    continue;
                if (coverage.empty())
                    coverage.resize(scene.resources.size());
                if (coverage[id].dimensions.first != 0)
                    continue;
                const auto dimensions = grid(node.maximum_division, r.rect);
                const auto cells = static_cast<std::size_t>(dimensions.first * dimensions.second);
                const auto area =
                    static_cast<double>(r.rect.width) * static_cast<double>(r.rect.height);
                constexpr std::size_t minimum_cells = 9;
                if (cells < minimum_cells || cells > remaining_cells ||
                    area > static_cast<double>(remaining_pixels))
                    continue;
                remaining_cells -= cells;
                remaining_pixels -= static_cast<std::size_t>(area);
                coverage[id] = sprite_coverage(r.rect, dimensions, atlases[r.texture.value - 1],
                                               occupied_cells);
            }
        }
    }
    std::vector<DrawCommand> commands, mask_commands;
    std::vector<MaskDefinition> masks;
    // Primitives own their draws through mask assembly. A nonzero slot
    // marks a required source, either pending or its one-based draw index.
    static constexpr std::uint32_t kPendingMask = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> mask_slots;
    std::vector<bool> used_masks;
    bool evaluated{false}, frame_ready{false};
    GeometryEvaluation evaluation{GeometryEvaluation::Frame};
    std::uint64_t frame_revision{0}, index_revision{0};
    std::shared_ptr<const FrameProducer> frame_producer{std::make_shared<FrameProducer>()};
    Vec2 origin{};
    float scale{1};
    Impl(const GeometryScene& scene_owner, const CompiledData& data)
        : owner(scene_owner), scene(data), input(data.variables.size() + 1),
          parameters(input.size()), states(data.nodes.size()), selected(data.nodes.size()),
          key_cursors(data.nodes.size()), patches(data.patch_slots), mask_slots(data.nodes.size()),
          used_masks(data.masks.size())
    {
        mesh_sources.resize(data.pose_offsets.size());
        mesh_positions.resize(data.pose_vertices);
        primitives.reserve(data.draws.commands);
        vertices.reserve(data.draws.vertices);
        indices.reserve(data.draws.indices);
        frame_grids.reserve(data.draws.commands);
        commands.reserve(data.draws.commands);
        mask_commands.reserve(data.mask_command_capacity);
        masks.resize(data.masks.size());
    }
    Vec2 transform(NodeId id, double x, double y) const noexcept
    {
        return deform(id, states[id.value].world.apply(x, y));
    }
    Vec2 deform_curves(NodeId id, Vec2 p) const noexcept
    {
        if (!states[id.value].transform.mesh)
            id = states[id.value].next_curve;
        while (id.valid())
        {
            const auto& s = states[id.value];
            p = warp(s, p);
            id = s.next_curve;
        }
        return p;
    }
    Vec2 deform(NodeId start, Vec2 p) const noexcept
    {
        p = deform_curves(start, p);
        if (start.valid() && states[start.value].excluded_curve.valid())
            p = p + states[start.value].attachment_offset;
        return p;
    }
    Vec2 deform_attachment(NodeId start, Vec2 p) const noexcept
    {
        // Each exclusion ends one vertex-curve chain. For an attachment,
        // evaluate the remaining chains at this resolved origin, rather than
        // borrowing an ancestor's displacement cached at its own origin.
        while (start.valid())
        {
            p = deform_curves(start, p);
            start = states[start.value].excluded_curve;
        }
        return p;
    }
    static Vec2 local_uv(const State& s, Vec2 p) noexcept
    {
        const double x = static_cast<double>(p.x) - static_cast<double>(s.domain->corner.x);
        const double y = static_cast<double>(p.y) - static_cast<double>(s.domain->corner.y);
        const Vec2 uv{static_cast<float>(x * static_cast<double>(s.domain->inverse[0]) +
                                         y * static_cast<double>(s.domain->inverse[2])),
                      static_cast<float>(x * static_cast<double>(s.domain->inverse[1]) +
                                         y * static_cast<double>(s.domain->inverse[3]))};
        return uv;
    }
    // Share the patch walk for adjacent grid vertices. Each still has its own
    // domain projection and Float32 rounding at every curve in the chain.
    template <std::size_t Count>
    [[gnu::noinline]] static void warp_batch(const State& s,
                                             std::array<Vec2, Count>& points) noexcept
    {
        std::array<detail::PatchControl, Count> uv;
        for (std::size_t i = 0; i < Count; ++i)
        {
            const auto local = local_uv(s, points[i]);
            uv[i] = {local.x, local.y};
        }
        const auto mapped = evaluate_grid(s.domain->world, uv);
        for (std::size_t i = 0; i < Count; ++i)
            points[i] = {static_cast<float>(mapped[i][0]), static_cast<float>(mapped[i][1])};
    }
    template <std::size_t Count>
    void deform_batch(NodeId id, std::array<Vec2, Count>& points) const noexcept
    {
        const auto& start = states[id.value];
        if (!start.transform.mesh)
            id = start.next_curve;
        while (id.valid())
        {
            const auto& s = states[id.value];
            warp_batch(s, points);
            id = s.next_curve;
        }
        if (start.excluded_curve.valid())
            for (auto& point : points)
                point = point + start.attachment_offset;
    }
    static Vec2 warp(const State& s, Vec2 p) noexcept
    {
        const auto uv = local_uv(s, p);
        const auto result = evaluate_prepared_patch(s.domain->world, uv.x, uv.y);
        return {static_cast<float>(result[0]), static_cast<float>(result[1])};
    }
};
GeometryInstance::GeometryInstance(const GeometryScene& scene, std::span<const AtlasView> atlases)
    : impl_(std::make_unique<Impl>(scene, *scene.impl_))
{
    impl_->prepare_coverage(atlases);
}
GeometryInstance::~GeometryInstance() = default;
const GeometryScene& GeometryInstance::scene() const noexcept
{
    return impl_->owner;
}
GeometryStatus GeometryInstance::set_parameter(ParamId id, float value) noexcept
{
    if (!id.valid() || id.value >= impl_->input.size())
        return {GeometryError::InvalidParameter, {}, id};
    if (!std::isfinite(value))
        return {GeometryError::NonfiniteParameter, {}, id};
    impl_->input[id.value] = value;
    impl_->evaluated = false;
    impl_->frame_ready = false;
    return {};
}
GeometryStatus GeometryInstance::set_origin(Vec2 origin) noexcept
{
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y))
        return {GeometryError::NonfiniteParameter, {}, {}};
    impl_->origin = origin;
    // Placement keeps its presented direction; the frame itself is mirrored by
    // the GPU later. Pre-invert X so that presentation does not reverse placement.
    if (impl_->scene.presentation_mirror)
        impl_->origin.x = -impl_->origin.x;
    impl_->evaluated = false;
    impl_->frame_ready = false;
    return {};
}
GeometryStatus GeometryInstance::set_scale(float scale) noexcept
{
    const float inverse = 1.0f / scale;
    if (!std::isfinite(scale) || scale <= 0 || !std::isfinite(inverse) || inverse <= 0)
        return {GeometryError::InvalidScale, {}, {}};
    impl_->scale = scale;
    impl_->evaluated = false;
    impl_->frame_ready = false;
    return {};
}
float GeometryInstance::scale() const noexcept
{
    return impl_->scale;
}
GeometryStatus GeometryInstance::evaluate(GeometryEvaluation scope) noexcept
{
    auto& instance = *impl_;
    instance.primitives.clear();
    instance.commands.clear();
    instance.mask_commands.clear();
    std::fill(instance.selected.begin(), instance.selected.end(), 0);
    std::fill(instance.used_masks.begin(), instance.used_masks.end(), false);
    instance.evaluated = false;
    instance.frame_ready = false;
    if (scope != GeometryEvaluation::Frame && scope != GeometryEvaluation::Locators)
        return {GeometryError::UnsupportedTransform, {}, {}};
    instance.evaluation = scope;
    if (scope == GeometryEvaluation::Frame && instance.mesh_weight < 1)
        for (auto& source : instance.mesh_sources)
            source.target = {};
    std::copy(instance.input.begin(), instance.input.end(), instance.parameters.begin());
    const auto& scene = instance.scene;
    for (const auto id : scene.mirrored_parameters)
        instance.parameters[id.value] = -instance.parameters[id.value];
    instance.states[0] = {};
    instance.states[0].world.translation = instance.origin;
    instance.states[0].world.a = instance.scale;
    instance.states[0].world.d = instance.scale;
    for (const auto& c : scene.clamps)
    {
        if (!c.enabled)
            continue;
        const ParameterPair input{instance.parameters[c.x.value], instance.parameters[c.y.value]};
        if (input.x == 0 && input.y == 0)
            continue;
        if ((c.type != 0 && c.type != 1) || c.begin != -c.end || c.end <= 0)
            return {GeometryError::UnsupportedClamp, {}, c.x};
        const auto output = c.type == 0 ? clamp_pair(input, c.end) : clamp_circle(input, c.end);
        instance.parameters[c.x.value] = output.x;
        instance.parameters[c.y.value] = output.y;
    }
    for (std::size_t i = 1; i < scene.nodes.size(); ++i)
    {
        const NodeId id{static_cast<std::uint32_t>(i)};
        const auto& n = scene.nodes[i];
        const auto& parent = instance.states[n.parent.value];
        if ((scope == GeometryEvaluation::Locators && n.locator == LocatorUse::None) ||
            (n.guard.valid() && n.guard != parent.pose.resource))
        {
            i = n.subtree_end - 1;
            continue;
        }
        instance.selected[i] = 1;
        // Overwrite the pose first. Inactive nodes have no derived state, and
        // active nodes write each field before its first use in this pass.
        auto& state = instance.states[i];
        float time = 0;
        if (n.binding.variable.valid() && n.binding.enabled)
        {
            double value = instance.parameters[n.binding.variable.value];
            if (!n.binding.supported_discretization())
                return {GeometryError::UnsupportedDiscretization, id, n.binding.variable};
            // Mode one truncates the authored variable before range clipping,
            // including negative values and fractional range endpoints.
            // See docs/synthetic-semantics-2026-10-14.md.
            if (n.binding.discretization == 1)
                value = std::trunc(value);
            if (n.binding.end > n.binding.begin)
                time = static_cast<float>(
                    (static_cast<double>(std::clamp(value, static_cast<double>(n.binding.begin),
                                                    static_cast<double>(n.binding.end))) -
                     static_cast<double>(n.binding.begin)) *
                    static_cast<double>(n.binding.division) /
                    (static_cast<double>(n.binding.end) - static_cast<double>(n.binding.begin)));
        }
        state.morph_time = time;
        auto& cursor = instance.key_cursors[i];
        if ((cursor != 0 && time < n.keys[cursor - 1].time) ||
            (cursor != n.keys.size() && time >= n.keys[cursor].time))
            cursor = static_cast<std::size_t>(
                std::upper_bound(n.keys.begin(), n.keys.end(), time,
                                 [](double t, const Key& k)
                                 { return t < static_cast<double>(k.time); }) -
                n.keys.begin());
        const auto key = n.keys.begin() + static_cast<std::ptrdiff_t>(cursor);
        if (key != n.keys.begin())
        {
            const auto& left = *(key - 1);
            state.pose = key == n.keys.end() ? left.pose
                                             : interpolate(left, *key, time, scene.neutral,
                                                           instance.patches, n.patch_slot);
        }
        else
            state.pose = {};
        if (!state.pose.active)
        {
            i = n.subtree_end - 1;
            continue;
        }
        // Compilation propagates has_sprites to every ancestor. An active
        // child's active ancestors were therefore checked earlier in this pass;
        // an inactive parent already excludes its descendants above. Retain the
        // first unsupported node/error source without retracing each ancestor.
        if (n.has_sprites && (n.unsupported || state.pose.unsupported))
            return {GeometryError::UnsupportedTransform, id, {}};
        state.transform = {state.pose.translation, state.pose.angle_degrees, state.pose.resource,
                           state.pose.mesh};
        state.child_sync = n.child_sync;
        state.transform_parent = n.parent;
        state.depth = state.pose.depth + parent.depth;
        state.opacity = state.pose.opacity * (n.parent.valid() ? parent.opacity : 1);
        const auto& r = scene.resources[state.pose.resource.value];
        if (!r.supported_attribute())
            return {GeometryError::UnsupportedTransform, id, {}};
        state.density = parent.density;
        if (state.pose.mesh && r.rect.width > 0 && n.division > 0)
            state.density = std::max(state.density, static_cast<float>(n.division) /
                                                        (r.rect.width + r.rect.height));
        const auto& parent_domain = scene.resources[parent.transform.resource.value];
        bool combined = false;
        if (n.combine && n.parent.valid() && same_domain(r, parent_domain))
        {
            if (state.pose.has_rigid_motion())
                return {GeometryError::UnsupportedCombination, id, {}};
            // A position-synchronized parent has already changed the helper's
            // rigid origin. Its patch must not also be added to the helper.
            // Source captures: docs/validation/p6-child-synchronization.json.
            if (parent.transform.mesh && parent.child_sync != 1)
            {
                state.transform = parent.transform;
                state.child_sync = parent.child_sync;
                // The source saves each sum from the current helper toward
                // its nearest parent, rather than reusing the parent aggregate.
                // Different Float32 addition order changes physical anchors.
                // See docs/validation/p6-transform-precision.json.
                auto& patch = instance.patches[n.patch_slot].combined;
                patch = state.pose.mesh ? *state.pose.mesh : scene.neutral;
                for (NodeId ancestor = n.parent; ancestor != parent.transform_parent;
                     ancestor = scene.nodes[ancestor.value].parent)
                {
                    const auto* helper = instance.states[ancestor.value].pose.mesh;
                    add_patch_displacement(patch, helper ? *helper : scene.neutral);
                }
                state.transform.mesh = &patch;
                state.transform_parent = parent.transform_parent;
                combined = true;
            }
        }
        // Validation-only paths need poses and combination state but no world matrices.
        if (scope == GeometryEvaluation::Locators && n.locator != LocatorUse::Transform)
            continue;
        // Rigid parents accumulate before any curve. Curves are evaluated in
        // placed world coordinates, with saved control points and saved UVs.
        // Local deformation followed by Float32 translations changes physics
        // anchors. See docs/validation/p6-world-deformation.json.
        // Interpolate degrees first; the source saves negative-angle wrapping
        // before double trigonometry and the final Float32 matrix coefficients.
        RigidTransform local;
        if (state.transform.angle_degrees == 0.0f)
        {
            const float sine = state.transform.angle_degrees; // Preserve signed zero.
            local = {1.0f, sine, -sine, 1.0f, state.transform.translation};
        }
        else
        {
            float degrees = std::fmod(state.transform.angle_degrees, 360.0f);
            if (degrees < 0)
                degrees += 360.0f;
            const double radians = static_cast<double>(degrees) * (std::numbers::pi / 180.0);
            const float cosine = static_cast<float>(std::cos(radians));
            const float sine = static_cast<float>(std::sin(radians));
            local = {cosine, sine, -sine, cosine, state.transform.translation};
        }
        const auto& transform_parent = instance.states[state.transform_parent.value];
        // Position synchronization consumes this parent's own curve at the
        // child origin; it does not introduce a vertex curve or subdivision.
        // Curves already inherited from earlier ancestors still propagate.
        state.inherited_mesh_path =
            transform_parent.inherited_mesh_path ||
            (transform_parent.child_sync == 8 && transform_parent.transform.mesh);
        state.mesh_path = state.transform.mesh || state.inherited_mesh_path;
        state.world = compose(transform_parent.world, local);
        // A combined helper replaces its parent's surface and resolves its
        // own inheritance against the parent's transform ancestor. A rigid
        // parent without a surface cannot be combined away.
        state.excluded_curve = combined ? transform_parent.excluded_curve : parent.excluded_curve;
        const auto inherited_curve = transform_parent.child_sync == 8
                                         ? state.transform_parent
                                         : transform_parent.curve_parent;
        if (!n.inherit_shape)
        {
            // If no new vertex chain reaches this boundary, the earlier
            // excluded attachment chain still applies (adjacent sync 0/1).
            if (inherited_curve.valid())
                state.excluded_curve = inherited_curve;
            state.curve_parent = NodeId{};
        }
        else
        {
            state.curve_parent = inherited_curve;
        }
        // Resolve only the warp-bearing ancestors, in the original order. Rebuild
        // after pose/combination/inheritance selection on every evaluation; retain
        // curve_parent for observation and the separate excluded attachment chains.
        const auto& curve_parent = instance.states[state.curve_parent.value];
        state.next_curve =
            curve_parent.transform.mesh ? state.curve_parent : curve_parent.next_curve;
        // Mask one bends the direct child origin, leaving its geometry rigid.
        // Mask eight retains the curve in the descendant vertex chain.
        if (transform_parent.child_sync == 1 && transform_parent.transform.mesh)
            state.world.translation = Impl::warp(transform_parent, state.world.translation);
        if (state.transform.mesh)
        {
            const auto& domain = scene.resources[state.transform.resource.value].rect;
            const double a = static_cast<double>(state.world.a) * static_cast<double>(domain.width);
            const double b = static_cast<double>(state.world.b) * static_cast<double>(domain.width);
            const double c =
                static_cast<double>(state.world.c) * static_cast<double>(domain.height);
            const double d =
                static_cast<double>(state.world.d) * static_cast<double>(domain.height);
            const double determinant = a * d - b * c;
            auto& patch = instance.patches[n.patch_slot];
            state.domain = &patch;
            patch.inverse = {
                static_cast<float>(d / determinant), static_cast<float>(-b / determinant),
                static_cast<float>(-c / determinant), static_cast<float>(a / determinant)};
            const auto world_point = [&](double x, double y) noexcept
            {
                return Vec2{static_cast<float>(static_cast<double>(state.world.a) * x +
                                               static_cast<double>(state.world.c) * y +
                                               static_cast<double>(state.world.translation.x)),
                            static_cast<float>(static_cast<double>(state.world.b) * x +
                                               static_cast<double>(state.world.d) * y +
                                               static_cast<double>(state.world.translation.y))};
            };
            patch.corner = world_point(-static_cast<double>(domain.origin_x),
                                       -static_cast<double>(domain.origin_y));
            const double offset_x =
                -static_cast<double>(state.world.a) * static_cast<double>(domain.origin_x) -
                static_cast<double>(state.world.c) * static_cast<double>(domain.origin_y) +
                static_cast<double>(state.world.translation.x);
            const double offset_y =
                -static_cast<double>(state.world.b) * static_cast<double>(domain.origin_x) -
                static_cast<double>(state.world.d) * static_cast<double>(domain.origin_y) +
                static_cast<double>(state.world.translation.y);
            // The domain matrix is saved before transforming controls, while
            // its corner translation retains the transient double value.
            const double saved_a = static_cast<float>(a), saved_b = static_cast<float>(b);
            const double saved_c = static_cast<float>(c), saved_d = static_cast<float>(d);
            auto& world_patch = patch.world;
            // Preserve the Float32 control save before exact promotion to double;
            // every vertex then reuses it without float-to-double conversion.
            for (std::size_t j = 0; j < world_patch.size(); ++j)
                world_patch[j] = {
                    static_cast<float>(saved_a * static_cast<double>((*state.transform.mesh)[j].x) +
                                       saved_c * static_cast<double>((*state.transform.mesh)[j].y) +
                                       offset_x),
                    static_cast<float>(saved_b * static_cast<double>((*state.transform.mesh)[j].x) +
                                       saved_d * static_cast<double>((*state.transform.mesh)[j].y) +
                                       offset_y)};
        }
        if (state.excluded_curve.valid())
        {
            // Retain the child's own curves, then move its resolved origin along
            // the excluded parent surface. All its vertices share this displacement;
            // warping the group origin before resolving the child loses local offsets.
            // Cache per evaluation, after controls are ready, to avoid extra per-vertex
            // traversals. Parameter/output changes rebuild this state each evaluation.
            const auto anchor = instance.deform_curves(id, state.world.translation);
            state.attachment_offset =
                instance.deform_attachment(state.excluded_curve, anchor) - anchor;
        }
        if (scope == GeometryEvaluation::Locators)
            continue;
        int division = n.division;
        if (division == 0 && n.priority == 2 && r.kind == ResourceKind::Sprite)
            // Priority-two automatic density is the maximum active ancestor
            // division/domain-perimeter, scaled to the sprite perimeter. Each grid axis
            // has at least two cells, even when the requested division truncates to zero.
            // Verified with original PSB size boundaries and different parent domains.
            division = state.density > 0
                           ? static_cast<int>((r.rect.width + r.rect.height) * state.density)
                           : 0;
        // Blend before culling and mask discovery, including an outgoing
        // sprite whose target is already transparent. Order stays discrete.
        float opacity = state.opacity;
        float depth = state.depth;
        if (instance.mesh_weight < 1 && n.morph)
        {
            auto& from = instance.mesh_sources[state.pose.resource.value];
            from.target = id;
            opacity = std::lerp(from.opacity, opacity, instance.mesh_weight);
            if (from.node.valid() && instance.mesh_weight < .5f)
                depth = from.depth;
        }
        if (n.type == 0 && r.kind == ResourceKind::Sprite &&
            (opacity > 0 || n.mask_source || (instance.mesh_weight < 1 && n.morph)))
            instance.primitives.push_back(
                {id, r.texture, n.label, r.name, &r.rect, opacity, depth, division, {}});
    }
    if (scope == GeometryEvaluation::Locators)
    {
        instance.evaluated = true;
        return {};
    }
    // Sparse banks omit invisible meshes. Reuse their frozen coordinates
    // and original mask bindings only until the outgoing pose has faded.
    if (instance.mesh_weight < 1)
        for (const auto& source : instance.mesh_sources)
        {
            if (!source.node.valid() || source.target.valid())
                continue;
            const auto& node = scene.nodes[source.node.value];
            auto& state = instance.states[source.node.value];
            state = {};
            state.pose.active = true;
            state.pose.resource = node.keys.front().pose.resource;
            state.pose.blend = source.blend;
            const auto& r = scene.resources[state.pose.resource.value];
            instance.primitives.push_back({source.node,
                                           r.texture,
                                           node.label,
                                           r.name,
                                           &r.rect,
                                           source.opacity * (1 - instance.mesh_weight),
                                           source.depth,
                                           0,
                                           {}});
        }
    // Transparent helpers can supply visible stencil alpha; retain only those
    // needed by a currently visible masked draw. No colour command is emitted.
    std::fill(instance.mask_slots.begin(), instance.mask_slots.end(), 0);
    for (const auto& primitive : instance.primitives)
    {
        const auto mask = scene.nodes[primitive.node.value].mask;
        if (primitive.opacity > 0 && mask.valid())
            instance.used_masks[mask.value - 1] = true;
    }
    for (std::size_t i = 0; i < scene.masks.size(); ++i)
        if (instance.used_masks[i])
            for (const auto source : scene.members(scene.masks[i]))
                instance.mask_slots[instance.mask_member(source).value] = Impl::kPendingMask;
    std::erase_if(instance.primitives, [&](const auto& primitive)
                  { return primitive.opacity <= 0 && !instance.mask_slots[primitive.node.value]; });
    std::sort(instance.primitives.begin(), instance.primitives.end(),
              [](const auto& a, const auto& b)
              { return a.depth == b.depth ? a.node < b.node : a.depth < b.depth; });
    instance.evaluated = true;
    return {};
}
std::span<const GeometryPrimitive> GeometryInstance::primitives() const noexcept
{
    if (!impl_->evaluated)
        return {};
    return impl_->primitives;
}
Vec2 GeometryInstance::sample_atlas_point(NodeId node, Vec2 atlas_pixel) const noexcept
{
    assert(impl_->evaluated && impl_->evaluation == GeometryEvaluation::Frame && node.valid() &&
           node.value < impl_->states.size());
    const auto& state = impl_->states[node.value];
    const auto& r = impl_->scene.resources[state.pose.resource.value];
    assert(state.pose.active && r.kind == ResourceKind::Sprite);
    if (const auto& mesh = impl_->scene.nodes[node.value].morph)
    {
        const MorphPose pose(*mesh, state.morph_time, state.morph_upper);
        const auto uv = [&](std::size_t i) { return Vec2{mesh->uv[2 * i], mesh->uv[2 * i + 1]}; };
        const auto point = [&](std::size_t i)
        {
            const auto xy = pose.points<1>(i)[0];
            const auto target = impl_->transform(node, xy.x, xy.y);
            const auto resource = state.pose.resource.value;
            if (impl_->mesh_weight < 1 && impl_->mesh_sources[resource].node.valid())
                return impl_->blend_point(resource, i, target);
            return target;
        };
        const Vec2 sample{(atlas_pixel.x - r.rect.left) / r.rect.width,
                          (atlas_pixel.y - r.rect.top) / r.rect.height};
        const auto cross = [](Vec2 a, Vec2 b) { return a.x * b.y - a.y * b.x; };
        for (std::size_t i = 0; i < mesh->indices.size(); i += 3)
        {
            const auto a = mesh->indices[i], b = mesh->indices[i + 1], c = mesh->indices[i + 2];
            const auto u = uv(b) - uv(a), v = uv(c) - uv(a), d = sample - uv(a);
            const auto det = cross(u, v);
            if (det == 0)
                continue;
            const auto x = cross(d, v) / det, y = cross(u, d) / det;
            if (x >= 0 && y >= 0 && x + y <= 1)
            {
                const auto pa = point(a), pb = point(b), pc = point(c);
                return {pa.x + (pb.x - pa.x) * x + (pc.x - pa.x) * y,
                        pa.y + (pb.y - pa.y) * x + (pc.y - pa.y) * y};
            }
        }
        constexpr float missing = std::numeric_limits<float>::quiet_NaN();
        return {missing, missing};
    }
    return impl_->transform(node,
                            static_cast<double>(atlas_pixel.x) - static_cast<double>(r.rect.left) -
                                static_cast<double>(r.rect.origin_x),
                            static_cast<double>(atlas_pixel.y) - static_cast<double>(r.rect.top) -
                                static_cast<double>(r.rect.origin_y));
}
LocatorSample GeometryInstance::sample_locator(NodeId node) const noexcept
{
    const auto& instance = *impl_;
    if (!node.valid() || node.value >= instance.scene.nodes.size() ||
        !instance.scene.nodes[node.value].exported_locator)
        return {{GeometryError::InvalidLocator, node, {}}};
    if (!instance.evaluated)
        return {{GeometryError::UnsupportedTransform, node, {}}};
    const auto& state = instance.states[node.value];
    if (!instance.selected[node.value])
        return {};
    // A zero-origin exported marker remains a locator when its own display
    // frame is empty. Resource-branch selection is a separate condition.
    const bool empty_origin =
        !state.pose.active && instance.scene.nodes[node.value].neutral_locator_origin;
    if (!state.pose.active && !empty_origin)
        return {{GeometryError::UnsupportedTransform, node, {}}};
    for (NodeId ancestor = node; ancestor.valid();
         ancestor = instance.scene.nodes[ancestor.value].parent)
    {
        const auto& n = instance.scene.nodes[ancestor.value];
        const auto& pose = instance.states[ancestor.value].pose;
        const bool known_partial_origin = ancestor == node && n.partial_locator_origin &&
                                          pose.translation == Vec2{} && pose.angle_degrees == 0 &&
                                          !pose.mesh;
        if ((n.unsupported && !known_partial_origin) || pose.unsupported)
            return {{GeometryError::UnsupportedTransform, ancestor, {}}};
    }
    return {
        {},
        LocatorState::Active,
        instance.transform(empty_origin ? instance.scene.nodes[node.value].parent : node, 0, 0)};
}
std::optional<GeometryNodeObservation> GeometryInstance::observe_node(NodeId id) const noexcept
{
    const auto& instance = *impl_;
    if (!instance.evaluated || !id.valid() || id.value >= instance.states.size())
        return std::nullopt;
    if (instance.evaluation == GeometryEvaluation::Locators &&
        instance.scene.nodes[id.value].locator != LocatorUse::Transform)
        return std::nullopt;
    const State empty{};
    const auto& state = instance.states[id.value];
    const auto& s = instance.selected[id.value] && state.pose.active ? state : empty;
    GeometryNodeObservation result;
    result.parent = instance.scene.nodes[id.value].parent;
    result.transform_parent = s.transform_parent;
    result.curve_parent = s.curve_parent;
    result.active = s.pose.active;
    result.mesh = s.transform.mesh != nullptr;
    result.world = {
        s.world.a, s.world.b, s.world.c, s.world.d, s.world.translation.x, s.world.translation.y};
    result.unit_patch = result.mesh ? *s.transform.mesh : instance.scene.neutral;
    if (result.mesh)
    {
        result.domain_corner = s.domain->corner;
        result.domain_inverse = s.domain->inverse;
        for (std::size_t i = 0; i < s.domain->world.size(); ++i)
            result.world_patch[i] = {static_cast<float>(s.domain->world[i].x),
                                     static_cast<float>(s.domain->world[i].y)};
    }
    if (s.transform.resource.valid())
    {
        const auto& r = instance.scene.resources[s.transform.resource.value].rect;
        result.domain_size = {r.width, r.height};
        result.domain_origin = {r.origin_x, r.origin_y};
    }
    return result;
}
GeometryStatus GeometryInstance::capture_mesh_pose() noexcept
{
    auto& data = *impl_;
    // Playback guarantees a built pose. Placement may already have changed
    // since build_frame, so remove the transform that produced these vertices.
    if (data.mesh_sources.empty())
        return {GeometryError::UnsupportedCombination, {}, {}};
    std::fill(data.mesh_sources.begin(), data.mesh_sources.end(), Impl::MeshSource{});
    std::size_t base = 0;
    const float inverse = 1 / data.frame_scale;
    for (const auto& p : data.primitives)
    {
        const auto& mesh = data.scene.nodes[p.node.value].morph;
        if (!mesh)
        {
            base += p.grid_vertices.size();
            continue;
        }
        const auto id = data.states[p.node.value].pose.resource.value;
        data.mesh_sources[id] = {p.opacity, p.depth, p.node, {}, p.draw.blend};
        const auto offset = data.scene.pose_offsets[id];
        for (std::size_t i = 0; i < mesh->positions.size() / 2; ++i)
        {
            const auto& vertex = data.vertices[base++];
            data.mesh_positions[offset + i] = {(vertex.x - data.frame_origin.x) * inverse,
                                               (vertex.y - data.frame_origin.y) * inverse};
        }
    }
    data.mesh_weight = 0;
    return {};
}
void GeometryInstance::set_mesh_weight(float weight) noexcept
{
    impl_->mesh_weight = weight;
}
GeometryStatus GeometryInstance::build_frame() noexcept
{
    auto& instance = *impl_;
    instance.frame_ready = false;
    instance.commands.clear();
    instance.mask_commands.clear();
    std::fill(instance.masks.begin(), instance.masks.end(), MaskDefinition{});
    // evaluate() already recorded exactly the visible mask users for these primitives.
    if (!instance.evaluated || instance.evaluation != GeometryEvaluation::Frame)
        return {GeometryError::UnsupportedTransform, {}, {}};
    for (const auto& p : instance.primitives)
        if (instance.states[p.node.value].mesh_path &&
            (p.mesh_division > kMaximumMeshDivision ||
             (p.mesh_division == 0 && instance.scene.nodes[p.node.value].priority != 2)))
            return {GeometryError::UnsupportedTessellation, p.node, {}};
    bool rebuild_indices = instance.frame_grids.size() != instance.primitives.size();
    std::size_t vertex_count = 0;
    for (std::size_t i = 0; i < instance.primitives.size(); ++i)
    {
        const auto& p = instance.primitives[i];
        const auto dimensions = instance.states[p.node.value].mesh_path
                                    ? grid(p.mesh_division, *p.rect)
                                    : std::pair<int, int>{1, 1};
        const auto* mesh = instance.scene.nodes[p.node.value].morph.get();
        vertex_count += mesh ? mesh->positions.size() / 2
                             : static_cast<std::size_t>(dimensions.first + 1) *
                                   static_cast<std::size_t>(dimensions.second + 1);
        if (!rebuild_indices)
            rebuild_indices =
                instance.frame_grids[i].dimensions != dimensions ||
                instance.frame_grids[i].morph != mesh ||
                instance.frame_grids[i].coverage != instance.grid_coverage(p.node, dimensions);
    }
    if (rebuild_indices)
    {
        // Invalidate before touching storage: a later mask failure must not let
        // a subsequent successful frame reuse an older renderer index buffer.
        if (++instance.index_revision == 0)
            ++instance.index_revision;
        instance.indices.clear();
        instance.frame_grids.clear();
    }
    // Model vertices carry opacity only. Initialize their constant white
    // tint on growth, including slots recreated after the topology shrinks.
    constexpr RenderVertex white{0, 0, 0, 0, {1, 1, 1, 1}};
    instance.vertices.resize(vertex_count, white);
    std::uint32_t first_index = 0, base = 0;
    std::size_t primitive_index = 0;
    for (auto& p : instance.primitives)
    {
        const auto& r = *p.rect;
        const auto [nx, ny] = instance.states[p.node.value].mesh_path ? grid(p.mesh_division, r)
                                                                      : std::pair<int, int>{1, 1};
        const bool reuse_uv = !rebuild_indices &&
                              instance.frame_grids[primitive_index].rect == p.rect &&
                              instance.frame_grids[primitive_index].texture == p.texture;
        const auto* mesh = instance.scene.nodes[p.node.value].morph.get();
        const auto* coverage = instance.grid_coverage(p.node, {nx, ny});
        const Impl::FrameGrid frame_grid{{nx, ny}, p.rect, p.texture, mesh, coverage};
        if (rebuild_indices)
            instance.frame_grids.push_back(frame_grid);
        else
            instance.frame_grids[primitive_index] = frame_grid;
        ++primitive_index;
        const auto first = first_index;
        const auto index_count = mesh       ? static_cast<std::uint32_t>(mesh->indices.size())
                                 : coverage ? static_cast<std::uint32_t>(coverage->cells.size() * 6)
                                            : static_cast<std::uint32_t>(nx * ny * 6);
        first_index += index_count;
        const auto& texture = instance.scene.textures[p.texture.value - 1];
        const float inv_tex_w = 1.0f / static_cast<float>(texture.width);
        const float inv_tex_h = 1.0f / static_cast<float>(texture.height);
        const auto& world = instance.states[p.node.value].world;
        const auto mask = instance.scene.nodes[p.node.value].mask;
        const DrawCommand command{
            p.texture,
            first,
            index_count,
            instance.states[p.node.value].pose.blend,
            instance.scene.composition == ColorComposition::ProtectedStraight && r.attr == 1 &&
                    instance.states[p.node.value].pose.blend == BlendMode::Over
                ? ColorProtection::PreserveTranslucent
                : ColorProtection::None,
            mask};
        p.draw = command;
        if (auto& slot = instance.mask_slots[p.node.value]; slot)
            slot = static_cast<std::uint32_t>(primitive_index);
        if (p.opacity > 0)
            instance.commands.push_back(command);
        if (mesh)
        {
            auto& state = instance.states[p.node.value];
            const MorphPose pose(*mesh, state.morph_time, state.morph_upper);
            state.morph_upper = pose.upper;
            const auto count = mesh->positions.size() / 2;
            const auto emit = [&]<bool Rigid>()
            {
                const auto store = [&](std::size_t i, Vec2 local)
                {
                    auto& vertex = instance.vertices[base + i];
                    const auto position = world.apply(local.x, local.y);
                    const auto point = Rigid ? position : instance.deform(p.node, position);
                    vertex.x = point.x;
                    vertex.y = point.y;
                    vertex.color[3] = p.opacity;
                    if (!reuse_uv)
                    {
                        vertex.u = (r.left + mesh->uv[2 * i] * r.width) * inv_tex_w;
                        vertex.v = (r.top + mesh->uv[2 * i + 1] * r.height) * inv_tex_h;
                    }
                };
                constexpr std::size_t block = 4;
                std::size_t first_vertex = 0;
                for (; first_vertex + block <= count; first_vertex += block)
                {
                    const auto points = pose.points<block>(first_vertex);
                    for (std::size_t j = 0; j < block; ++j)
                        store(first_vertex + j, points[j]);
                }
                for (; first_vertex < count; ++first_vertex)
                    store(first_vertex, pose.points<1>(first_vertex)[0]);
            };
            // A triangle sprite can still inherit a curve or an attachment.
            // Select once per sprite, keeping the same world rounding in both paths.
            if (!state.transform.mesh && !state.next_curve.valid() && !state.excluded_curve.valid())
                emit.template operator()<true>();
            else
                emit.template operator()<false>();
            if (instance.mesh_weight < 1)
            {
                const auto id = instance.states[p.node.value].pose.resource.value;
                if (instance.mesh_sources[id].node.valid())
                    for (std::size_t i = 0; i < count; ++i)
                    {
                        auto& v = instance.vertices[base + i];
                        const auto point = instance.blend_point(id, i, {v.x, v.y});
                        v.x = point.x;
                        v.y = point.y;
                    }
            }
            if (rebuild_indices)
                for (auto index : mesh->indices)
                    instance.indices.push_back(base + index);
            base += static_cast<std::uint32_t>(count);
            continue;
        }
        const double left = -static_cast<double>(r.origin_x);
        const double top = -static_cast<double>(r.origin_y);
        // Author tessellation saves the four rigid world corners first, then
        // interpolates their rows in double and saves each point before curves.
        // Directly transforming local grid points loses this Float32 boundary.
        const auto corner = [&](double x, double y) noexcept
        {
            const auto saved = world.apply(x, y);
            return std::array<double, 2>{saved.x, saved.y};
        };
        const auto top_left = corner(left, top);
        const auto top_right = corner(left + static_cast<double>(r.width), top);
        const auto bottom_left = corner(left, top + static_cast<double>(r.height));
        const auto bottom_right =
            corner(left + static_cast<double>(r.width), top + static_cast<double>(r.height));
        // Each row uses the same column ratios. Keep direct double division
        // and the existing rounding of both position and atlas coordinates.
        // grid() adds one cell; include both endpoints of that grid.
        std::array<double, kMaximumMeshDivision + 2> columns;
        for (int x = 0; x <= nx; ++x)
            columns[static_cast<std::size_t>(x)] = static_cast<double>(x) / nx;
        for (int y = 0; y <= ny; ++y)
        {
            const double row = static_cast<double>(y) / ny;
            const double row_left_x = (1 - row) * top_left[0] + row * bottom_left[0];
            const double row_left_y = (1 - row) * top_left[1] + row * bottom_left[1];
            const double row_right_x = (1 - row) * top_right[0] + row * bottom_right[0];
            const double row_right_y = (1 - row) * top_right[1] + row * bottom_right[1];
            const auto project = [&](int x)
            {
                // Atlas packing affects UV only. Adding a large atlas offset and
                // subtracting it before deformation loses local subpixel precision.
                const double column = columns[static_cast<std::size_t>(x)];
                const Vec2 rigid_point{
                    static_cast<float>((1 - column) * row_left_x + column * row_right_x),
                    static_cast<float>((1 - column) * row_left_y + column * row_right_y)};
                return rigid_point;
            };
            const auto store = [&](int x, Vec2 point)
            {
                const double column = columns[static_cast<std::size_t>(x)];
                auto& vertex =
                    instance.vertices[base + static_cast<std::uint32_t>(y * (nx + 1) + x)];
                vertex.x = point.x;
                vertex.y = point.y;
                vertex.color[3] = p.opacity;
                if (!reuse_uv)
                {
                    // Atlas coordinates use the original local grid ratios in
                    // double, independently of the saved rigid corner interpolation.
                    // UV packing has its own Float32 boundary.
                    const double local_x = column * static_cast<double>(r.width);
                    const double local_y = row * static_cast<double>(r.height);
                    const float u = static_cast<float>(static_cast<double>(r.left) + local_x);
                    // Source atlas V is saved from the lower edge before converting
                    // to our top-origin UV. Reversing the save order changes the
                    // texture sample along translucent edges.
                    const float bottom_v = static_cast<float>(static_cast<double>(texture.height) -
                                                              static_cast<double>(r.top) - local_y);
                    const float v = static_cast<float>(texture.height) - bottom_v;
                    vertex.u = u * inv_tex_w;
                    vertex.v = v * inv_tex_h;
                }
            };
            int x = 0;
            const auto emit_batch = [&]<int Count>()
            {
                for (; x + Count <= nx + 1; x += Count)
                {
                    std::array<Vec2, static_cast<std::size_t>(Count)> points;
                    for (int i = 0; i < Count; ++i)
                        points[static_cast<std::size_t>(i)] = project(x + i);
                    instance.deform_batch(p.node, points);
                    for (int i = 0; i < Count; ++i)
                        store(x + i, points[static_cast<std::size_t>(i)]);
                }
            };
            emit_batch.template operator()<4>();
            emit_batch.template operator()<2>();
            if (x == nx)
            {
                store(x, instance.deform(p.node, project(x)));
            }
        }
        if (rebuild_indices)
        {
            const auto append_cell = [&](std::uint32_t offset)
            {
                const auto a = base + offset;
                const auto b = a + 1, c = a + static_cast<std::uint32_t>(nx + 1), d = c + 1;
                for (const auto index : {a, b, c, b, d, c})
                    instance.indices.push_back(index);
            };
            if (coverage)
                for (const auto offset : coverage->cells)
                    append_cell(offset);
            else
                for (int y = 0; y < ny; ++y)
                    for (int x = 0; x < nx; ++x)
                        append_cell(static_cast<std::uint32_t>(y * (nx + 1) + x));
        }
        const auto count = static_cast<std::uint32_t>((nx + 1) * (ny + 1));
        p.grid_vertices = std::span<const RenderVertex>(instance.vertices).subspan(base, count);
        base += count;
    }
    for (std::size_t i = 0; i < instance.scene.masks.size(); ++i)
    {
        if (!instance.used_masks[i])
            continue;
        const auto& source = instance.scene.masks[i];
        if (!source.resolved)
        {
            instance.commands.clear();
            return {GeometryError::UnsupportedMask, source.node, {}};
        }
        auto& definition = instance.masks[i];
        definition.inverted =
            instance.scene.nodes[source.node.value].stencil_type == model::kInverseStencil;
        definition.first_command = static_cast<std::uint32_t>(instance.mask_commands.size());
        for (const auto node : instance.scene.members(source))
        {
            const auto member = instance.mask_member(node);
            const auto slot = instance.mask_slots[member.value];
            if (!slot || slot == Impl::kPendingMask)
                continue;
            auto command = instance.primitives[slot - 1].draw;
            // Blank helpers contribute no sampled alpha. A resolved source
            // with no sprite commands remains an empty, cleared mask, as in
            // Fraise's special Eye poses; it is not an unresolved source.
            if (command.index_count == 0)
                continue;
            if (command.mask.valid())
            {
                // Morph stencils sample the source texture directly. Its own
                // clip affects only its colour draw, even for mutual masks.
                if (!instance.scene.nodes[member.value].morph)
                {
                    instance.commands.clear();
                    return {GeometryError::UnsupportedMask, node, {}};
                }
                command.mask = {};
            }
            command.protection = ColorProtection::None;
            command.blend =
                BlendMode::Over; // Masks sample coverage, independent of color blending.
            instance.mask_commands.push_back(command);
        }
        definition.command_count =
            static_cast<std::uint32_t>(instance.mask_commands.size()) - definition.first_command;
    }
    instance.frame_origin = instance.origin;
    instance.frame_scale = instance.scale;
    instance.frame_ready = true;
    if (++instance.frame_revision == 0)
        ++instance.frame_revision;
    return {};
}
RenderFrame GeometryInstance::frame() const noexcept
{
    if (!impl_->frame_ready)
        return {};
    return {impl_->vertices,          impl_->indices,        impl_->commands,
            impl_->scene.composition, impl_->mask_commands,  impl_->masks,
            impl_->frame_revision,    impl_->frame_producer, impl_->index_revision};
}
} // namespace nekomote::runtime
