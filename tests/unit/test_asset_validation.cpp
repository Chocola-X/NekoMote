#include <catch2/catch_test_macros.hpp>
#include <nekomote/asset_io/asset_file.hpp>
#include <nekomote/asset_io/asset_migration.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "asset_json.hpp"
#include "mesh_frame_input.hpp"
#include "model_container.hpp"

namespace
{
using Json = nlohmann::json;
namespace fs = std::filesystem;
struct Workspace
{
    fs::path path = fs::temp_directory_path() /
                    ("nekomote-test-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Workspace()
    {
        fs::create_directory(path);
    }
    ~Workspace()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;
};
Json read(const fs::path& path)
{
    if (path.extension() == ".nkm")
    {
        nekomote::asset_io::ModelInput buffer(path);
        std::istream stream(&buffer);
        return Json::from_msgpack(stream);
    }
    std::ifstream f(path);
    return Json::parse(f);
}
void write(const fs::path& path, const Json& j)
{
    if (path.extension() == ".nkm")
    {
        nekomote::asset_io::ModelOutput buffer(path);
        std::ostream stream(&buffer);
        stream.exceptions(std::ios::failbit | std::ios::badbit);
        Json::to_msgpack(j, stream);
        buffer.finish();
        return;
    }
    std::ofstream f(path);
    f << j;
}
nekomote::asset_io::ImportResult import_modified(Workspace& w, const Json& source)
{
    write(w.path / "model.json", source);
    return nekomote::asset_io::import_emote(
        {w.path / "model.json", fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.resx.json", {}, {}});
}
Json physics_source()
{
    auto source = read(fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.json");
    auto& md = source["metadata"];
    const auto vector = [](float x, float y, float z) {
        return Json{{"x", x}, {"y", y}, {"z", z}};
    };
    md["scale"] = 2;
    const Json binding{{"baseLayer", "anchor"}, {"label", "spring"}, {"parameter", "preset"},
                       {"var_lr", "sx"},        {"var_ud", "sy"},    {"enabled", 1}};
    auto spring = binding;
    spring.update(Json{{"friction", 0.125},
                       {"gravity", 0.3},
                       {"spring", 0.03125},
                       {"scale_x", 1},
                       {"scale_y", 2},
                       {"param",
                        {{"p", vector(0, 3, 4)},
                         {"pv", vector(1, 2, 3)},
                         {"op", vector(6, 7, 8)},
                         {"ofs", 2.5}}}});
    md["bustControl"] = Json::array({spring});
    auto chain = binding;
    chain.update(Json{{"label", "chain"},
                      {"var_lr", "cx"},
                      {"var_lrm", "middle"},
                      {"var_ud", "cy"},
                      {"b_rate", 0.01},
                      {"gravity", 0.2},
                      {"v_bound", 2},
                      {"friction_x", 0.03125},
                      {"friction_y", 0.125},
                      {"length", {8, 7}},
                      {"scale_x", {0.75, 0.25}},
                      {"scale_y", {2, 3}},
                      {"bend_spd", 0.2},
                      {"bend_vol", 3},
                      {"ud_eft", 0},
                      {"param",
                       {{"p", {vector(0, 9, 1), vector(3, 16, 2)}},
                        {"pv", {vector(0, 1, 2), vector(3, 4, 5)}},
                        {"bp", {vector(0, 8, 1), vector(3, 15, 2)}},
                        {"op", vector(6, 7, 8)},
                        {"ofs", -1},
                        {"bendR", 0.5},
                        {"bendS", 0.25}}}});
    md["hairControl"] = Json::array({chain});
    chain["enabled"] = 0;
    md["partsControl"] = Json::array({chain});
    return source;
}
} // namespace
TEST_CASE("Binary model containers reject corrupt, truncated and excessive inputs", "[asset]")
{
    Workspace workspace;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    const auto imported = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(imported.ok);
    const auto bundle = workspace.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, bundle).empty());
    const auto path = bundle / "model.nkm";
    std::ifstream input(path, std::ios::binary);
    auto bytes = std::vector<char>(std::istreambuf_iterator<char>(input), {});
    REQUIRE(nekomote::asset_io::load_asset(path).ok);
    SECTION("source JSON requires explicit offline conversion")
    {
        const std::string json = "{\"schema\":6,\"model\":{}}";
        bytes.assign(json.begin(), json.end());
    }
    SECTION("unknown container version")
    {
        bytes[7] = '9';
    }
    SECTION("truncated header")
    {
        bytes.resize(12);
    }
    SECTION("zero decoded length")
    {
        std::fill(bytes.begin() + 8, bytes.begin() + 16, 0);
    }
    SECTION("excessive decoded length")
    {
        bytes[15] = 1;
    }
    SECTION("decoded length mismatch")
    {
        bytes[8] ^= 1;
    }
    SECTION("truncated stream")
    {
        bytes.resize(bytes.size() - 1);
    }
    SECTION("checksum corruption")
    {
        bytes.back() ^= 1;
    }
    SECTION("trailing compressed bytes")
    {
        bytes.push_back(0);
    }
    SECTION("concatenated compressed streams")
    {
        const auto duplicate = bytes;
        bytes.insert(bytes.end(), duplicate.begin() + 16, duplicate.end());
    }
    SECTION("valid compression cannot hide trailing MessagePack records")
    {
        const auto document = read(path);
        const auto records = Json::to_msgpack(document);
        {
            nekomote::asset_io::ModelOutput buffer(path);
            std::ostream stream(&buffer);
            stream.exceptions(std::ios::failbit | std::ios::badbit);
            stream.write(reinterpret_cast<const char*>(records.data()),
                         static_cast<std::streamsize>(records.size()));
            stream.put(0);
            buffer.finish();
        }
        const auto result = nekomote::asset_io::load_asset(path);
        REQUIRE_FALSE(result.ok);
        REQUIRE_FALSE(result.errors.empty());
        return;
    }
    SECTION("excessive nesting")
    {
        {
            nekomote::asset_io::ModelOutput buffer(path);
            std::ostream stream(&buffer);
            stream.exceptions(std::ios::failbit | std::ios::badbit);
            for (int i = 0; i < 257; ++i)
                stream.put(static_cast<char>(0x91));
            stream.put(0);
            buffer.finish();
        }
        const auto result = nekomote::asset_io::load_asset(path);
        REQUIRE_FALSE(result.ok);
        REQUIRE(result.errors.front().find("nesting") != std::string::npos);
        return;
    }
    {
        std::ofstream output(path, std::ios::binary);
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    const auto result = nekomote::asset_io::load_asset(path);
    REQUIRE_FALSE(result.ok);
    REQUIRE_FALSE(result.errors.empty());
    REQUIRE(result.asset.parts.empty());
}

TEST_CASE("Dense mesh keys stream across buffers and retain a checked mixed suffix", "[asset]")
{
    using Ordered = nlohmann::ordered_json;
    Workspace w;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    const auto imported = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(imported.ok);
    const auto bundle = w.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, bundle).empty());
    const auto path = bundle / "model.nkm";
    Ordered document = read(path);
    auto& model = document["model"];
    auto& frames = model["parts"][0]["layers"][0]["frame_list"];
    auto content = frames[0]["content"];
    auto& values = content["value"];
    values["mask"] = {{"state", 0}};
    values["mesh"]["value"]["cc"] = {{"state", 0}};
    values["bm"] = {{"state", 2}, {"value", 19}};
    values["coord"]["value"] = {0, 1, 520};
    values["opa"]["value"] = 201;
    auto& controls = values["mesh"]["value"]["bp"]["value"];
    for (std::size_t i = 0; i < controls.size(); ++i)
        controls[i] = -0.25 * static_cast<double>(i);
    frames = Ordered::array();
    for (int i = 0; i < 100; ++i)
        frames.push_back(Ordered{{"time", i * 1000}, {"type", 3}, {"content", content}});
    frames.push_back(Ordered{{"time", 100000}, {"type", 0}, {"content", {{"state", 0}}}});
    model["total_frames"] = 101;
    model["bp_nonnull"] = 100;
    std::string expected_error;
    SECTION("all frames fit the streaming decoder")
    {
        const auto bytes = Ordered::to_msgpack(frames);
        std::stringbuf source(
            std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        nekomote::asset_io::MeshFrameInput input(source);
        std::vector<nekomote::model::LayerFrame> prefix;
        input.read_prefix(prefix);
        REQUIRE(prefix.size() == 101);
        std::istream suffix(&input);
        REQUIRE(Json::from_msgpack(suffix) == Json::array());
    }
    SECTION("sprite coverage keys without patch data stop at an explicit null")
    {
        for (std::size_t i = 0; i < 100; ++i)
            frames[i]["content"]["value"]["mesh"] = {{"state", i == 99 ? 1 : 0}};
        model["bp_nonnull"] = 0;
        const auto bytes = Ordered::to_msgpack(frames);
        std::stringbuf source(
            std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        nekomote::asset_io::MeshFrameInput input(source);
        std::vector<nekomote::model::LayerFrame> prefix;
        input.read_prefix(prefix);
        REQUIRE(prefix.size() == 99);
        REQUIRE(prefix.back().content.data.mesh.state == nekomote::model::FieldState::Missing);
        REQUIRE(prefix.back().content.data.opa.data == 201.0f);
    }
    SECTION("explicit null and an extra transform use the ordinary decoder")
    {
        frames[99]["content"]["value"]["angle"] = {{"state", 2}, {"value", -4.5}};
        frames[99]["content"]["value"]["mask"] = {{"state", 1}};
    }
    SECTION("invalid control count in the last key cannot hide behind a valid prefix")
    {
        frames[99]["content"]["value"]["mesh"]["value"]["bp"]["value"].erase(0);
        expected_error = "wrong length";
    }
    SECTION("resource validation still applies to the decoded prefix")
    {
        frames[80]["content"]["value"]["icon"]["value"] = "bad";
        expected_error = "/resource tex/bad";
    }
    const auto data = Ordered::to_msgpack(document);
    {
        nekomote::asset_io::ModelOutput buffer(path);
        std::ostream output(&buffer);
        output.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
        buffer.finish();
    }
    const auto result = nekomote::asset_io::load_asset(path);
    if (!expected_error.empty())
    {
        REQUIRE_FALSE(result.ok);
        REQUIRE_FALSE(result.errors.empty());
        REQUIRE(result.errors.front().find(expected_error) != std::string::npos);
        return;
    }
    INFO((result.errors.empty() ? "" : result.errors.front()));
    REQUIRE(result.ok);
    const auto& actual = result.asset.parts[0].layers[0].frame_list;
    REQUIRE(Json(actual) == Json::from_msgpack(Ordered::to_msgpack(frames)));
}

TEST_CASE("Offline JSON migration preserves every model field and refuses overwrite", "[asset]")
{
    Workspace workspace;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    const auto imported = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(imported.ok);
    const auto bundle = workspace.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, bundle).empty());
    const auto original = read(bundle / "model.nkm");
    const auto source = workspace.path / "model.nkm.json";
    write(source, original);
    const auto destination = workspace.path / "new/subdirectory/model.nkm";
    REQUIRE(nekomote::asset_io::convert_model_json(source, destination).empty());
    REQUIRE(read(destination) == original);
    REQUIRE_FALSE(nekomote::asset_io::convert_model_json(source, destination).empty());
    REQUIRE(read(destination) == original);
    auto invalid = original;
    invalid["schema"] = 5;
    write(source, invalid);
    REQUIRE_FALSE(
        nekomote::asset_io::convert_model_json(source, workspace.path / "bad.nkm").empty());
    REQUIRE_FALSE(fs::exists(workspace.path / "bad.nkm"));
}

TEST_CASE("The model reader rejects duplicate streamed arrays even after consuming their records",
          "[asset]")
{
    Workspace w;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    const auto imported = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(imported.ok);
    const auto bundle = w.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, bundle).empty());
    const auto document = read(bundle / "model.nkm");
    const auto source = w.path / "duplicate.json";
    const auto destination = w.path / "duplicate.nkm";
    const auto check = [&](const std::string& key, const Json& list)
    {
        INFO(key);
        auto text = document.dump();
        const auto field = Json(key).dump() + ":";
        const auto record = field + list.dump();
        const auto begin = text.find(record);
        REQUIRE(begin != std::string::npos);
        // Append an empty list after the real one. Consuming only the first
        // list would otherwise leave valid counts and a playable model.
        text.insert(begin + record.size(), "," + field + "[]");
        std::ofstream(source) << text;
        const auto error = nekomote::asset_io::convert_model_json(source, destination);
        REQUIRE(error.find(std::string("duplicate asset key: ") + key) != std::string::npos);
        REQUIRE_FALSE(fs::exists(destination));
    };
    const auto& parts = document.at("model").at("parts");
    const auto& layers = parts.at(0).at("layers");
    check("parts", parts);
    check("layers", layers);
    check("frame_list", layers.at(0).at("frame_list"));
}

TEST_CASE("Invalid mesh, numeric types and resource references fail with a field path", "[import]")
{
    Workspace w;
    auto source = read(fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.json");
    auto& layer = source["object"]["body_parts"]["motion"]["torso"]["layer"][0];
    SECTION("short bp")
    {
        layer["frameList"][0]["content"]["mesh"]["bp"] = {1, 2};
    }
    SECTION("negative mask")
    {
        layer["frameList"][0]["content"]["mask"] = -1;
    }
    SECTION("float mask")
    {
        layer["frameList"][0]["content"]["mask"] = 1.5;
    }
    SECTION("wrong coord")
    {
        layer["frameList"][0]["content"]["coord"] = {1, 2};
    }
    SECTION("unresolved icon")
    {
        layer["frameList"][0]["content"]["icon"] = "missing";
    }
    SECTION("invalid parameter index")
    {
        layer["parameterize"] = 1;
    }
    SECTION("nonmonotonic times")
    {
        layer["frameList"][1]["time"] = -1;
    }
    SECTION("unsupported spec")
    {
        source["spec"] = "unknown";
    }
    auto result = import_modified(w, source);
    REQUIRE_FALSE(result.ok);
    REQUIRE_FALSE(result.report.errors.empty());
    REQUIRE(result.report.errors[0].find('/') != std::string::npos);
}
TEST_CASE("Missing and explicit null are preserved separately from zero", "[import]")
{
    Workspace w;
    auto j = read(fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.json");
    auto& layer = j["object"]["body_parts"]["motion"]["torso"]["layer"][0];
    layer["parameterize"] = nullptr;
    layer["frameList"][0]["content"]["angle"] = 0;
    layer["frameList"][0]["content"]["bm"] = nullptr;
    layer["frameList"][1].erase("content");
    auto result = import_modified(w, j);
    REQUIRE(result.ok);
    const auto& l = result.asset.parts[0].layers[0];
    REQUIRE(l.parameterize.state == nekomote::model::FieldState::Null);
    REQUIRE(l.frame_list[0].content.data.bm.state == nekomote::model::FieldState::Null);
    REQUIRE(l.frame_list[0].content.data.angle.has_value());
    REQUIRE(l.frame_list[0].content.data.angle.data == 0.0f);
    REQUIRE(l.frame_list[1].content.state == nekomote::model::FieldState::Missing);
}
TEST_CASE("Motion parameter table and unknown fields survive import", "[import]")
{
    Workspace w;
    auto j = read(fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.json");
    auto& m = j["object"]["body_parts"]["motion"]["torso"];
    m["parameter"] = m["layer"][0]["parameter"];
    m["layer"][0].erase("parameter");
    m["layer"][0]["futureSemantics"] = 42;
    auto result = import_modified(w, j);
    REQUIRE(result.ok);
    REQUIRE(result.asset.parts[0].parameter.size() == 1);
    REQUIRE_FALSE(result.report.unsupported_fields.empty());
    REQUIRE(Json::parse(result.source_archive) == j);
}
TEST_CASE("Missing or invalid resx is an error", "[import]")
{
    Workspace w;
    write(w.path / "broken.resx.json", Json{{"Resources", Json::object()}});
    auto result = nekomote::asset_io::import_emote(
        {fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.json", w.path / "broken.resx.json", {}, {}});
    REQUIRE_FALSE(result.ok);
    REQUIRE_FALSE(result.report.errors.empty());
}
TEST_CASE("Mirror import normalizes observed patterns and rejects unknown rules", "[asset][import]")
{
    Workspace w;
    auto source = read(fs::path(NEKOMOTE_FIXTURES_DIR) / "minimal.json");
    source["metadata"]["mirror"] = 1;
    source["metadata"]["mirrorControl"] = {{"variableMatchList", {"_LR", "_slant"}}};
    source["metadata"]["variableList"][0]["label"] = "head_LR";
    source["object"]["body_parts"]["motion"]["torso"]["layer"][0]["parameter"][0]["id"] = "head_LR";
    SECTION("normalized and roundtripped")
    {
        auto imported = import_modified(w, source);
        REQUIRE(imported.ok);
        REQUIRE(imported.asset.mirror);
        REQUIRE(imported.asset.mirrored_parameters == std::vector<std::string>{"head_LR"});
        const auto bundle = w.path / "bundle";
        REQUIRE(nekomote::asset_io::write_bundle(imported, fs::path(NEKOMOTE_FIXTURES_DIR), bundle)
                    .empty());
        auto loaded = nekomote::asset_io::load_asset(bundle / "model.nkm");
        REQUIRE(loaded.ok);
        REQUIRE(loaded.asset.mirrored_parameters == imported.asset.mirrored_parameters);
    }
    SECTION("nonmirrored assets keep author values")
    {
        source["metadata"]["mirror"] = 0;
        auto imported = import_modified(w, source);
        REQUIRE(imported.ok);
        REQUIRE(imported.asset.mirrored_parameters.empty());
    }
    SECTION("unobserved pattern")
    {
        source["metadata"]["mirrorControl"]["variableMatchList"] = {".*"};
        REQUIRE_FALSE(import_modified(w, source).ok);
    }
    SECTION("invalid pattern type")
    {
        source["metadata"]["mirrorControl"]["variableMatchList"] = {3};
        REQUIRE_FALSE(import_modified(w, source).ok);
    }
}

TEST_CASE("Bundle is portable, refuses overwrite and rejects corrupted assets", "[asset]")
{
    Workspace w;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    auto r = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(r.ok);
    const auto bundle = w.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(r, root, bundle).empty());
    auto loaded = nekomote::asset_io::load_asset(bundle / "model.nkm");
    REQUIRE(loaded.ok);
    REQUIRE(loaded.asset.textures[0].path == "textures/0.png");
    REQUIRE(fs::exists(bundle / loaded.asset.textures[0].path));
    REQUIRE(loaded.asset.total_frames == 2);
    REQUIRE(loaded.asset.parts[0].layers[0].frame_list[1].content.data.mesh.data.bp.state ==
            nekomote::model::FieldState::Null);
    REQUIRE_FALSE(nekomote::asset_io::write_bundle(r, root, bundle).empty());
    auto j = read(bundle / "model.nkm");
    SECTION("schema")
    {
        j["schema"] = 999;
    }
    SECTION("previous schema requires reimport")
    {
        j["schema"] = 5;
    }
    SECTION("normalized directions required")
    {
        j["model"].erase("mirrored_parameters");
    }
    SECTION("directions require mirrored presentation")
    {
        j["model"]["mirrored_parameters"] = {"move_UD"};
    }
    SECTION("direction must refer to a declared parameter")
    {
        j["model"]["mirror"] = true;
        j["model"]["mirrored_parameters"] = {"typo_LR"};
    }
    SECTION("direction references unique")
    {
        j["model"]["mirror"] = true;
        j["model"]["mirrored_parameters"] = {"move_UD", "move_UD"};
    }
    SECTION("bounds")
    {
        j["model"]["icons"]["tex/0000"]["width"] = 999;
    }
    SECTION("reference")
    {
        j["model"]["parts"][0]["layers"][0]["frame_list"][0]["content"]["value"]["icon"]["value"] =
            "bad";
    }
    SECTION("streamed list rejects scalar records")
    {
        j["model"]["parts"][0]["layers"][0]["frame_list"].push_back(0);
    }
    SECTION("streamed list rejects array records")
    {
        j["model"]["parts"].push_back(Json::array());
    }
    SECTION("streamed layer still requires children array")
    {
        j["model"]["parts"][0]["layers"][0]["children"] = nullptr;
    }
    SECTION("streamed frame still checks numeric types")
    {
        j["model"]["parts"][0]["layers"][0]["frame_list"][0]["time"] = "0";
    }
    write(bundle / "model.nkm", j);
    loaded = nekomote::asset_io::load_asset(bundle / "model.nkm");
    REQUIRE_FALSE(loaded.ok);
    REQUIRE_FALSE(loaded.errors.empty());
}
TEST_CASE("Streamed model loading retains nested layer order and field states", "[asset]")
{
    Workspace workspace;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    auto imported = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(imported.ok);
    const auto bundle = workspace.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, bundle).empty());
    const auto path = bundle / "model.nkm";
    auto document = read(path);
    auto original = document["model"]["parts"][0]["layers"][0];
    auto child = original;
    child["label"] = "child";
    auto grandchild = original;
    grandchild["label"] = "grandchild";
    child["children"] = Json::array({grandchild});
    document["model"]["parts"][0]["layers"][0]["children"] = Json::array({child, original});
    for (const auto* count : {"total_layers", "total_frames", "bp_nonnull", "cc_nonnull"})
        document["model"][count] = document["model"][count].get<int>() * 4;
    write(path, document);
    const auto loaded = nekomote::asset_io::load_asset(path);
    INFO((loaded.errors.empty() ? "" : loaded.errors.front()));
    REQUIRE(loaded.ok);
    const auto& layer = loaded.asset.parts[0].layers[0];
    REQUIRE(layer.children.size() == 2);
    REQUIRE(layer.children[0].label == "child");
    REQUIRE(layer.children[0].children[0].label == "grandchild");
    REQUIRE(layer.children[1].label == "base");
    REQUIRE(layer.children[0].frame_list[0].content.data.mesh.data.bp.has_value());
    REQUIRE(layer.children[0].frame_list[1].content.data.mesh.data.bp.state ==
            nekomote::model::FieldState::Null);
    auto bytes = Json::to_msgpack(document);
    REQUIRE(bytes.front() == 0x82); // two envelope keys
    bytes.front() = 0x83;
    auto duplicate_key = Json::to_msgpack("schema");
    duplicate_key.push_back(6);
    bytes.insert(bytes.begin() + 1, duplicate_key.begin(), duplicate_key.end());
    {
        nekomote::asset_io::ModelOutput buffer(path);
        std::ostream stream(&buffer);
        stream.exceptions(std::ios::failbit | std::ios::badbit);
        stream.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
        buffer.finish();
    }
    const auto duplicate = nekomote::asset_io::load_asset(path);
    REQUIRE_FALSE(duplicate.ok);
    REQUIRE(duplicate.errors.front().find("duplicate asset key") != std::string::npos);
}
TEST_CASE("Paired clamp data survives compilation and rejects invalid ranges", "[asset][import]")
{
    Workspace w;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    auto j = read(root / "minimal.json");
    j["metadata"]["clampControl"] = Json::array({{{"label", "position"},
                                                  {"var_lr", "move_LR"},
                                                  {"var_ud", "move_UD"},
                                                  {"min", -30},
                                                  {"max", 30},
                                                  {"enabled", 1},
                                                  {"type", 0}}});
    SECTION("valid")
    {
        const auto result = import_modified(w, j);
        REQUIRE(result.ok);
        REQUIRE(result.asset.paired_clamps.size() == 1);
        const auto bundle = w.path / "bundle";
        REQUIRE(nekomote::asset_io::write_bundle(result, root, bundle).empty());
        const auto loaded = nekomote::asset_io::load_asset(bundle / "model.nkm");
        REQUIRE(loaded.ok);
        const auto& clamp = loaded.asset.paired_clamps[0];
        REQUIRE(clamp.variable_x == "move_LR");
        REQUIRE(clamp.variable_y == "move_UD");
        REQUIRE(clamp.range_begin == -30.0f);
        REQUIRE(clamp.range_end == 30.0f);
        REQUIRE(clamp.enabled);
        REQUIRE(clamp.type == 0);
    }
    SECTION("invalid range")
    {
        j["metadata"]["clampControl"][0]["max"] = -30;
        const auto result = import_modified(w, j);
        REQUIRE_FALSE(result.ok);
        REQUIRE(result.report.errors[0].find("/metadata/clampControl/0") != std::string::npos);
    }
    SECTION("invalid enabled flag")
    {
        j["metadata"]["clampControl"][0]["enabled"] = 2;
        REQUIRE_FALSE(import_modified(w, j).ok);
    }
}

TEST_CASE("Expression and selector rules survive offline compilation", "[asset][import]")
{
    Workspace w;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    auto source = read(root / "minimal.json");
    source["metadata"]["eyebrowControl"] = Json::array({{{"label", "expression"},
                                                         {"enabled", 1},
                                                         {"beginFrame", 0},
                                                         {"edge", {{0, 10}, {11, 20}}},
                                                         {"node", {{10, 11}}}}});
    source["metadata"]["selectorControl"] = Json::array(
        {{{"label", "arm"},
          {"enabled", 1},
          {"optionList", Json::array({{{"label", "fade"}, {"onValue", 0}, {"offValue", 1}}})}}});
    SECTION("portable roundtrip")
    {
        const auto imported = import_modified(w, source);
        REQUIRE(imported.ok);
        REQUIRE(nekomote::asset_io::write_bundle(imported, root, w.path / "bundle").empty());
        const auto loaded = nekomote::asset_io::load_asset(w.path / "bundle/model.nkm");
        REQUIRE(loaded.ok);
        REQUIRE(loaded.asset.variable_controls.size() == 2);
        const auto& expression = loaded.asset.variable_controls[0];
        REQUIRE(expression.kind == nekomote::model::VariableControlKind::Expression);
        REQUIRE(expression.edges.size() == 2);
        REQUIRE(expression.junctions[0][1] == 11.0f);
        REQUIRE(loaded.asset.variable_controls[1].options[0].off_value == 1.0f);
        auto compiled = read(w.path / "bundle/model.nkm");
        compiled["model"]["variable_controls"][0]["kind"] = 100;
        write(w.path / "bundle/model.nkm", compiled);
        REQUIRE_FALSE(nekomote::asset_io::load_asset(w.path / "bundle/model.nkm").ok);
    }
    SECTION("invalid edge")
    {
        source["metadata"]["eyebrowControl"][0]["edge"][0] = {10, 0};
        const auto imported = import_modified(w, source);
        REQUIRE_FALSE(imported.ok);
        REQUIRE(imported.report.errors[0].find("/metadata/eyebrowControl/0/edge") !=
                std::string::npos);
    }
    SECTION("invalid flag")
    {
        source["metadata"]["selectorControl"][0]["enabled"] = 2;
        REQUIRE_FALSE(import_modified(w, source).ok);
    }
}

TEST_CASE("Physical snapshots and categories survive portable offline compilation",
          "[asset][import]")
{
    Workspace w;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    auto source = physics_source();
    source["metadata"]["hairControl"][0]["futureConstraint"] = 9;
    const auto imported = import_modified(w, source);
    REQUIRE(imported.ok);
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, w.path / "bundle").empty());
    const auto file = w.path / "bundle/model.nkm";
    const auto loaded = nekomote::asset_io::load_asset(file);
    REQUIRE(loaded.ok);
    const auto& model = loaded.asset;
    REQUIRE(model.author_scale.has_value());
    REQUIRE(model.author_scale.data == 2.0f);
    REQUIRE(model.spring_controls.size() == 1);
    REQUIRE(model.chain_controls.size() == 2);
    const auto& spring = model.spring_controls[0];
    REQUIRE(spring.binding.source_path == "/metadata/bustControl/0");
    REQUIRE(spring.binding.anchor == "anchor");
    REQUIRE(spring.binding.preset == "preset");
    REQUIRE(spring.position[2] == 4.0f);
    REQUIRE(spring.velocity[1] == 2.0f);
    REQUIRE(spring.previous_anchor[0] == 6.0f);
    REQUIRE(spring.vertical_offset == 2.5f);
    REQUIRE(spring.stiffness == 0.03125f);
    const auto& chain = model.chain_controls[0];
    REQUIRE(chain.kind == nekomote::model::ChainKind::Hair);
    REQUIRE(chain.binding.enabled);
    REQUIRE(chain.binding.variable_x == "cx");
    REQUIRE(chain.variable_middle == "middle");
    REQUIRE(chain.normal_velocity_damping == 2.0f);
    REQUIRE(chain.friction[1] == 0.125f);
    REQUIRE(chain.length[1] == 7.0f);
    REQUIRE(chain.rest_position[1][2] == 2.0f);
    REQUIRE(chain.position[1][1] == 16.0f);
    REQUIRE(chain.velocity[1][2] == 5.0f);
    REQUIRE(chain.bend_gain == 0.25f);
    REQUIRE(chain.binding.unsupported_fields ==
            std::vector<std::string>{"/metadata/hairControl/0/futureConstraint"});
    REQUIRE(model.chain_controls[1].kind == nekomote::model::ChainKind::Parts);
    REQUIRE_FALSE(model.chain_controls[1].binding.enabled);

    auto compiled = read(file);
    SECTION("unsupported old schema")
    {
        compiled["schema"] = 4;
    }
    SECTION("invalid category")
    {
        compiled["model"]["chain_controls"][0]["kind"] = 2;
    }
    SECTION("invalid snapshot length")
    {
        compiled["model"]["chain_controls"][0]["position"] = {{0, 0, 0}};
    }
    SECTION("invalid coefficient")
    {
        compiled["model"]["spring_controls"][0]["friction"] = 1.5;
    }
    write(file, compiled);
    REQUIRE_FALSE(nekomote::asset_io::load_asset(file).ok);
}

TEST_CASE("Malformed physical source data fails with the original field path", "[import]")
{
    Workspace w;
    auto source = physics_source();
    std::string expected;
    SECTION("missing required coefficient")
    {
        source["metadata"]["bustControl"][0].erase("spring");
        expected = "/metadata/bustControl/0/spring";
    }
    SECTION("null saved snapshot")
    {
        source["metadata"]["hairControl"][0]["param"] = nullptr;
        expected = "/metadata/hairControl/0/param";
    }
    SECTION("missing author units")
    {
        source["metadata"].erase("scale");
        expected = "/metadata/scale";
    }
    SECTION("zero author scale")
    {
        source["metadata"]["scale"] = 0;
        expected = "/metadata/scale";
    }
    SECTION("wrong particle count")
    {
        source["metadata"]["hairControl"][0]["param"]["p"].erase(1);
        expected = "/metadata/hairControl/0/param/p";
    }
    SECTION("null vector component")
    {
        source["metadata"]["bustControl"][0]["param"]["op"]["z"] = nullptr;
        expected = "/metadata/bustControl/0/param/op/z";
    }
    SECTION("negative length")
    {
        source["metadata"]["hairControl"][0]["length"][1] = -1;
        expected = "/metadata/hairControl/0/length";
    }
    SECTION("invalid enabled flag")
    {
        source["metadata"]["partsControl"][0]["enabled"] = 2;
        expected = "/metadata/partsControl/0/enabled";
    }
    SECTION("bad binding")
    {
        source["metadata"]["hairControl"][0]["var_lrm"] = "cy";
        expected = "/metadata/hairControl/0/var_lrm";
    }
    const auto imported = import_modified(w, source);
    REQUIRE_FALSE(imported.ok);
    REQUIRE_FALSE(imported.report.errors.empty());
    REQUIRE(imported.report.errors[0].find(expected) != std::string::npos);
}

TEST_CASE("Streamed morph bytes consume exactly the declared field", "[asset][stream]")
{
    using nekomote::asset_io::MeshFrameInput;
    // Put a bin32 header across the lookahead boundary, followed immediately
    // by a scalar. Also end a field at or one byte past a buffer boundary.
    std::vector<std::uint8_t> expected(65539);
    for (std::size_t i = 0; i < expected.size(); ++i)
        expected[i] = static_cast<std::uint8_t>(i * 17);
    const auto field = Json::to_msgpack(Json::binary(expected));
    for (std::size_t offset : {0u, 16376u, 16377u, 16381u, 16383u, 16384u})
    {
        CAPTURE(offset);
        std::string input(offset, 'x');
        input.append(reinterpret_cast<const char*>(field.data()), field.size());
        input.push_back(42);
        std::stringbuf bytes(input);
        MeshFrameInput stream(bytes);
        std::istream reader(&stream);
        reader.ignore(static_cast<std::streamsize>(offset));
        std::vector<std::uint8_t> payload;
        stream.read_binary(payload);
        REQUIRE(payload == expected);
        const auto suffix = Json::from_msgpack(reader, false);
        REQUIRE(suffix.is_binary());
        REQUIRE(suffix.get_binary().empty());
        REQUIRE(reader.get() == 42);
        REQUIRE(reader.get() == std::char_traits<char>::eof());
    }

    // The compressed container may itself be well-formed. Do not allocate
    // a forged 4 GiB length or accept the available prefix as a complete value.
    std::stringbuf truncated(std::string("\xc6\xff\xff\xff\xff\x01", 6));
    MeshFrameInput stream(truncated);
    std::vector<std::uint8_t> payload;
    REQUIRE_THROWS_AS(stream.read_binary(payload), std::runtime_error);

    // Unrecognized encodings and incomplete headers stay with the SAX
    // parser. Even failed lookahead must leave the first byte intact.
    for (const auto& input : {std::string("\xc7\x01\x03\x00", 4), std::string("\xc6\x00", 2),
                              std::string("\xc4\x00", 2), std::string("4")})
    {
        std::stringbuf source(input);
        MeshFrameInput peek(source);
        std::vector<std::uint8_t> empty;
        peek.read_binary(empty);
        REQUIRE(empty.empty());
        std::string actual(input.size(), '\0');
        REQUIRE(peek.sgetn(actual.data(), static_cast<std::streamsize>(actual.size())) ==
                static_cast<std::streamsize>(actual.size()));
        REQUIRE(actual == input);
    }
}

TEST_CASE("Triangle assets validate topology and binary shape tracks", "[asset]")
{
    Workspace workspace;
    const fs::path root{NEKOMOTE_FIXTURES_DIR};
    auto imported = nekomote::asset_io::import_emote(
        {root / "minimal.json", root / "minimal.resx.json", root, {}});
    REQUIRE(imported.ok);
    auto& layer = imported.asset.parts[0].layers[0];
    layer.type = nekomote::model::kMorphLayer;
    layer.mesh_transform = layer.mesh_division = layer.mesh_combine = 0;
    for (auto& frame : layer.frame_list)
        frame.content.data.mesh = {};
    imported.asset.bp_nonnull = imported.asset.cc_nonnull = 0;
    auto mesh = std::make_shared<nekomote::model::MorphMesh>();
    mesh->rank = 1;
    mesh->positions = {0, 0, 4, 0, 4, 2};
    mesh->uv = {0, 0, 1, 0, 1, 1};
    mesh->indices = {0, 1, 2};
    mesh->deltas = {1, 0, 1, 0, 1, 0};
    mesh->times = {0, 2};
    mesh->weight_bits = {16};
    mesh->weights = {255, 255, 2, 0, 0, 0};
    layer.morph = mesh;
    const auto bundle = workspace.path / "bundle";
    REQUIRE(nekomote::asset_io::write_bundle(imported, root, bundle).empty());
    const auto path = bundle / "model.nkm";
    auto result = nekomote::asset_io::load_asset(path);
    INFO((result.errors.empty() ? "" : result.errors[0]));
    REQUIRE(result.ok);
    const auto& loaded = result.asset.parts[0].layers[0].morph;
    REQUIRE(loaded);
    REQUIRE(loaded->weights == mesh->weights);
    REQUIRE(loaded->deltas == mesh->deltas);
    auto document = read(path);
    auto& record = document["model"]["parts"][0]["layers"][0]["morph"];
    REQUIRE(record["weights"].get_binary()[0] == 255);
    REQUIRE(record["weights"].get_binary()[2] == 2);
    std::string expected_error;
    SECTION("bin16 and bin32 columns preserve bytes and alignment across buffer boundaries")
    {
        // Times are bin32, weights are bin16 and all other columns remain bin8.
        mesh->times.resize(17017);
        mesh->weights.resize(mesh->times.size() * 2 + 2);
        for (std::size_t i = 0; i < mesh->times.size(); ++i)
        {
            mesh->times[i] = static_cast<std::uint32_t>(i * 3);
            mesh->weights[2 * i] = static_cast<std::uint8_t>(i);
            mesh->weights[2 * i + 1] = static_cast<std::uint8_t>(i >> 8);
        }
        record["times"] = nekomote::model::morph_bytes(mesh->times);
        record["weights"] = nekomote::model::morph_bytes(mesh->weights);
        write(path, document);
        const auto decoded = nekomote::asset_io::load_asset(path);
        REQUIRE(decoded.ok);
        const auto& shape = decoded.asset.parts[0].layers[0].morph;
        REQUIRE(shape);
        REQUIRE(shape->times == mesh->times);
        REQUIRE(shape->weights == mesh->weights);
        REQUIRE(shape->deltas == mesh->deltas);
        REQUIRE(shape->uv == mesh->uv);
        REQUIRE(shape->indices == mesh->indices);
        return;
    }
    SECTION("an empty binary column remains distinct from null")
    {
        record["rank"] = 0;
        record["deltas"] = record["weights"] = record["times"] =
            Json::binary(std::vector<std::uint8_t>{});
        record["weight_bits"] = Json::array();
        write(path, document);
        REQUIRE(nekomote::asset_io::load_asset(path).ok);
        record["weights"] = nullptr;
        expected_error = "invalid morph stream: weights";
    }
    SECTION("MessagePack extension records cannot substitute for a binary column")
    {
        record["weights"] = Json::binary(mesh->weights, 1);
        expected_error = "unexpected binary asset record";
    }
    SECTION("bad index")
    {
        record["indices"].get_binary()[8] = 3;
    }
    SECTION("non-finite delta")
    {
        record["deltas"].get_binary()[3] = 0x7f;
        record["deltas"].get_binary()[2] = 0xc0;
    }
    SECTION("invalid column width")
    {
        record["weight_bits"][0] = 17;
    }
    SECTION("missing width")
    {
        record.erase("weight_bits");
    }
    SECTION("nonzero weight padding")
    {
        record["weights"].get_binary().back() = 1;
    }
    SECTION("partial weight")
    {
        record["weights"].get_binary().pop_back();
    }
    SECTION("duplicate times")
    {
        record["times"].get_binary()[4] = 0;
    }
    SECTION("excessive rank")
    {
        record["rank"] = 65;
    }
    write(path, document);
    result = nekomote::asset_io::load_asset(path);
    REQUIRE_FALSE(result.ok);
    REQUIRE_FALSE(result.errors.empty());
    if (!expected_error.empty())
        REQUIRE(result.errors.front().find(expected_error) != std::string::npos);
}
