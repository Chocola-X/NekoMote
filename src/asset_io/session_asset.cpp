#include <nekomote/asset_io/session_asset.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace nekomote::asset_io
{
namespace
{
using Json = nlohmann::json;
void require(bool condition, const std::string& path)
{
    if (!condition)
        throw std::runtime_error(path);
}
float finite(const Json& j, const std::string& path)
{
    require(j.is_number(), path + ": expected number");
    const auto value = j.get<float>();
    require(std::isfinite(value), path + ": nonfinite number");
    return value;
}
std::uint32_t ticks(const Json& j, const std::string& path)
{
    require(j.is_number_unsigned() || j.is_number_integer(), path + ": expected author ticks");
    const auto value = j.get<std::int64_t>();
    require(value >= 0 && value <= 3600000, path + ": ticks outside 0..3600000");
    return static_cast<std::uint32_t>(value);
}
std::string label(const Json& j, const std::string& path)
{
    require(j.is_string(), path + ": expected label");
    auto value = j.get<std::string>();
    require(value.size() <= 1024 && value.find('\0') == std::string::npos,
            path + ": invalid label");
    return value;
}
model::SessionAction action(const Json& j, const std::string& path)
{
    model::SessionAction result;
    if (j.contains("transition"))
    {
        const auto& t = j.at("transition");
        const auto name = path + "/transition";
        require(t.is_object() && t.size() == 3 && t.contains("ticks") && t.contains("kind") &&
                    t.contains("curve"),
                name + ": expected kind, ticks and curve");
        const auto kind = label(t.at("kind"), name + "/kind");
        const auto curve = label(t.at("curve"), name + "/curve");
        require(kind == "parameters" || kind == "mesh", name + ": invalid kind");
        require(curve == "linear" || curve == "smooth", name + ": invalid curve");
        result.transition = {kind == "mesh" ? model::PoseKind::Mesh : model::PoseKind::Parameters,
                             ticks(t.at("ticks"), name + "/ticks"),
                             curve == "linear" ? model::PoseCurve::Linear
                                               : model::PoseCurve::Smooth};
        require(result.transition.ticks > 0, name + ": expected positive ticks");
    }
    result.main_timeline = label(j.at("main_timeline"), path + "/main_timeline");
    const auto& slots = j.at("difference_slots");
    require(slots.is_array() && slots.size() == result.difference_slots.size(),
            path + ": six slots required");
    for (std::size_t i = 0; i < slots.size(); ++i)
        result.difference_slots[i] = label(slots[i], path + "/difference_slots");
    const auto& variables = j.at("variables");
    require(variables.is_array() && variables.size() <= 256, path + ": invalid variable requests");
    for (const auto& v : variables)
    {
        model::SessionVariable variable;
        variable.label = label(v.at("label"), path + "/variable/label");
        require(!variable.label.empty(), path + ": empty variable label");
        variable.target = finite(v.at("target"), path + "/variable/target");
        variable.author_frames = finite(v.at("author_frames"), path + "/variable/author_frames");
        require(variable.author_frames >= 0, path + ": negative transition duration");
        variable.easing = finite(v.at("easing"), path + "/variable/easing");
        result.variables.push_back(std::move(variable));
    }
    return result;
}
Vec2 point(const Json& value, const std::string& path)
{
    require(value.is_array() && value.size() == 2, path + ": expected coordinate pair");
    return {finite(value[0], path), finite(value[1], path)};
}
std::vector<Vec2> vertices(const Json& values, const std::string& name)
{
    require(values.is_array() && values.size() >= 3, name + ": invalid vertices");
    std::vector<Vec2> result;
    result.reserve(values.size());
    for (const auto& v : values)
        result.push_back(point(v, name));
    return result;
}
// Each sample is a parameter followed by all XY pairs as IEEE binary32
// words. Read directly from the JSON string without per-coordinate DOM nodes.
float sample_value(std::string_view& data, const std::string& name)
{
    std::uint32_t word{};
    const auto* end = data.data() + 8;
    const auto result = std::from_chars(data.data(), end, word, 16);
    static_assert(sizeof(float) == sizeof(word) && std::numeric_limits<float>::is_iec559);
    float value;
    std::memcpy(&value, &word, sizeof(value));
    if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value))
        throw std::runtime_error(name + ": invalid sample value");
    data.remove_prefix(8);
    return value;
}

model::TouchRegion region(const Json& j)
{
    auto name = label(j.at("name"), "region/name");
    require(!name.empty(), "empty region name");
    if (j.contains("center") || j.contains("radius"))
    {
        require(!j.contains("vertices") && !j.contains("indices") && !j.contains("keys") &&
                    !j.contains("variable"),
                name + ": mixed region shapes");
        model::TouchEllipse circle{point(j.at("center"), name), point(j.at("radius"), name)};
        require(circle.radius.x > 0 && circle.radius.y > 0, name + ": radius must be positive");
        if (j.contains("follow"))
        {
            const auto& labels = j.at("follow");
            require(labels.is_array() && !labels.empty(), name + ": expected follow labels");
            for (const auto& item : labels)
            {
                auto candidate = label(item, name + "/follow");
                require(!candidate.empty(), name + ": empty follow label");
                circle.follow.push_back(std::move(candidate));
            }
        }
        return {name, std::move(circle)};
    }
    require(!j.contains("follow"), name + ": follow requires an ellipse");
    model::TouchMesh mesh;
    mesh.vertices = vertices(j.at("vertices"), name);
    const auto& indices = j.at("indices");
    require(indices.is_array() && !indices.empty() && indices.size() % 3 == 0,
            name + ": expected triangle indices");
    for (const auto& i : indices)
    {
        require(i.is_number_unsigned() && i.get<std::uint64_t>() < mesh.vertices.size(),
                name + ": invalid triangle index");
        mesh.indices.push_back(i.get<std::uint32_t>());
    }
    if (j.contains("variable") || j.contains("keys"))
    {
        mesh.variable = label(j.at("variable"), name);
        const auto& keys = j.at("keys");
        require(!mesh.variable.empty() && keys.is_string(),
                name + ": expected packed keys; rebuild the session");
        std::string_view data = keys.get_ref<const std::string&>();
        const auto stride = 8 * (1 + 2 * mesh.vertices.size());
        require(!data.empty() && data.size() % stride == 0, name + ": invalid key length");
        mesh.keys.reserve(data.size() / stride);
        while (!data.empty())
        {
            const auto time = sample_value(data, name);
            require(time > (mesh.keys.empty() ? 0 : mesh.keys.back().time),
                    name + ": invalid deformation key time");
            auto& key = mesh.keys.emplace_back();
            key.time = time;
            key.vertices.resize(mesh.vertices.size());
            for (auto& v : key.vertices)
                v = {sample_value(data, name), sample_value(data, name)};
        }
    }
    return {name, std::move(mesh)};
}
} // namespace
SessionLoadResult load_session_asset(const std::filesystem::path& path)
{
    SessionLoadResult result;
    try
    {
        std::ifstream input(path, std::ios::binary);
        require(static_cast<bool>(input), path.string() + ": cannot open session asset");
        input.seekg(0, std::ios::end);
        const auto size = input.tellg();
        require(size >= 0 && size <= 4 * 1024 * 1024, "session asset exceeds 4 MiB");
        input.seekg(0);
        const auto document = Json::parse(input);
        require(
            document.at("schema") == "nekomote.session" &&
                document.at("version") == model::kSessionAssetVersion,
            "expected nekomote.session v2; migrate with tools/migrate_session_v2.py or rebuild");
        const auto& j = document.at("session");
        auto& asset = result.asset;
        asset.model = label(j.at("model"), "session/model");
        asset.idle_timeline = label(j.at("idle_timeline"), "session/idle_timeline");
        asset.talk_max = finite(j.at("talk_max"), "session/talk_max");
        require(asset.talk_max > 0 && asset.talk_max <= 100, "session/talk_max outside 0..100");
        const auto& interaction = j.at("interaction");
        if (!interaction.at("eye").is_null())
            asset.interaction.eye = finite(interaction.at("eye"), "session/interaction/eye");
        const auto& regions = interaction.at("regions");
        require(regions.is_array(), "session/interaction/regions: expected ordered array");
        auto& entries = asset.interaction.regions;
        for (const auto& item : regions)
        {
            auto next = region(item);
            require(std::none_of(entries.begin(), entries.end(),
                                 [&](const auto& r) { return r.name == next.name; }),
                    next.name + ": duplicate region");
            entries.push_back(std::move(next));
        }
        const auto& reactions = j.at("reactions");
        require(reactions.is_array() && reactions.size() <= 4096, "invalid reaction count");
        for (const auto& r : reactions)
        {
            model::ReactionAsset reaction;
            reaction.label = label(r.at("label"), "reaction/label");
            require(!reaction.label.empty(), "empty reaction label");
            require(std::none_of(asset.reactions.begin(), asset.reactions.end(),
                                 [&](const auto& previous)
                                 { return previous.label == reaction.label; }),
                    reaction.label + ": duplicate reaction label");
            const auto& zones = r.at("zones");
            require(zones.is_array() && zones.size() <= entries.size(),
                    reaction.label + ": invalid zones");
            for (const auto& zone : zones)
            {
                const auto z = label(zone, reaction.label + "/zone");
                const auto found = std::find_if(entries.begin(), entries.end(),
                                                [&](const auto& entry) { return entry.name == z; });
                require(found != entries.end(), reaction.label + ": unknown zone");
                const auto id = static_cast<std::size_t>(found - entries.begin());
                require(std::find(reaction.zones.begin(), reaction.zones.end(), id) ==
                            reaction.zones.end(),
                        reaction.label + ": duplicate zone");
                reaction.zones.push_back(id);
            }
            reaction.action = action(r.at("action"), reaction.label + "/action");
            reaction.recovery = action(r.at("recovery"), reaction.label + "/recovery");
            reaction.audio_path = label(r.at("audio_path"), reaction.label + "/audio_path");
            const std::filesystem::path audio(reaction.audio_path);
            require(audio.empty() || audio.extension() == ".flac",
                    reaction.label + ": audio must use .flac; rebuild sessions from FreeMote "
                                     "sources or run migrate_audio_assets.py");
            require(!audio.is_absolute(), reaction.label + ": absolute audio reference");
            for (const auto& component : audio)
                require(component != "..",
                        reaction.label + ": audio reference escapes session directory");
            reaction.duration_ticks =
                ticks(r.at("duration_ticks"), reaction.label + "/duration_ticks");
            require(reaction.duration_ticks > 0, reaction.label + ": empty duration");
            reaction.recovery_ticks =
                ticks(r.at("recovery_ticks"), reaction.label + "/recovery_ticks");
            const auto& beats = r.at("beats");
            require(beats.is_array() && beats.size() <= 256, reaction.label + ": invalid beats");
            for (const auto& b : beats)
            {
                model::ReactionBeat beat;
                beat.author_tick = ticks(b.at("author_tick"), reaction.label + "/beat/tick");
                require(beat.author_tick < reaction.duration_ticks &&
                            (reaction.beats.empty() ||
                             beat.author_tick > reaction.beats.back().author_tick),
                        reaction.label + ": unordered/unreachable beat");
                beat.action = action(b.at("action"), reaction.label + "/beat/action");
                reaction.beats.push_back(std::move(beat));
            }
            asset.reactions.push_back(std::move(reaction));
        }
        result.ok = true;
    }
    catch (const std::exception& error)
    {
        result.asset = {};
        result.errors.push_back(path.string() + ": " + error.what());
    }
    return result;
}
} // namespace nekomote::asset_io
