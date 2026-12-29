#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <nekomote/application/session.hpp>
#include <nekomote/asset_io/import_emote.hpp>
#include <nekomote/asset_io/session_asset.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>

namespace
{
using namespace nekomote;
using namespace nekomote::application;
struct Reference
{
    model::ModelAsset model;
    model::SessionAsset session;
    std::unique_ptr<const SessionProgram> program;
    Reference()
    {
        const std::filesystem::path root{NEKOMOTE_FIXTURES_DIR};
        auto loaded =
            asset_io::import_emote({root / "minimal.json", root / "minimal.resx.json", root, {}});
        if (!loaded.ok)
            throw std::runtime_error(loaded.report.errors.front());
        model = std::move(loaded.asset);
        for (auto& part : model.parts)
            for (auto& layer : part.layers)
            {
                layer.inherit_mask = 0x20007fc;
                layer.transform_order.clear();
            }
        model.base_group = "body_parts";
        model.base_motion = "torso";
        for (const auto* name : {"face_eye_LR", "face_eye_UD", "head_slant", "head_LR", "head_UD",
                                 "body_slant", "body_LR", "body_UD", "face_talk"})
        {
            model.variables.push_back({name, {}});
            model::VariableControl control;
            control.variable = name;
            control.kind = model::VariableControlKind::Linear;
            model.variable_controls.push_back(control);
        }
        const auto field = [](float value) {
            return model::Field<float>{model::FieldState::Value, value};
        };
        model::Timeline idle;
        idle.label = "idle";
        idle.loop_begin = 0;
        idle.loop_end = 30;
        idle.tracks = {
            {"body_UD",
             {{0, 2, field(10), field(0)}, {15, 2, field(-10), field(0)}, {30, 0, {}, {}}}}};
        model.timelines.push_back(idle);
        auto motion = idle;
        motion.label = "pose";
        motion.loop_begin = motion.loop_end = -1;
        motion.tracks = {{"head_LR", {{0, 2, field(30), field(0)}, {30, 0, {}, {}}}}};
        model.timelines.push_back(motion);
        session.model = "test";
        session.idle_timeline = "idle";
        session.interaction.eye = -100;
        for (auto name : {"bust", "eye"})
            session.interaction.regions.push_back({name, model::TouchEllipse{{0, 0}, {20, 20}}});
        model::ReactionAsset reaction;
        reaction.label = "reaction";
        reaction.zones = {0};
        reaction.action.main_timeline = "pose";
        reaction.action.difference_slots[3] = "idle";
        reaction.audio_path = "audio/voice.flac";
        reaction.duration_ticks = 12;
        reaction.recovery_ticks = 4;
        reaction.beats = {{4, reaction.action}};
        reaction.beats[0].action.variables = {{"head_LR", -10, 0, 0}};
        reaction.recovery.difference_slots[3] = "idle";
        reaction.recovery.variables = {{"head_LR", 0, 2, 0}};
        session.reactions.push_back(reaction);
        reaction.label = "eye";
        reaction.zones = {1};
        reaction.audio_path = "";
        session.reactions.push_back(reaction);
        compile();
    }
    void compile()
    {
        auto result = compile_session(model, session);
        if (!result.program)
            throw std::runtime_error(result.errors.front());
        program = std::move(result.program);
    }
    float value(const SessionInstance& instance, const char* label) const
    {
        const auto id = program->playback().scene().find_variable(label);
        return instance.playback().values()[id.value - 1].value;
    }
};
} // namespace
TEST_CASE("Application schedules reaction beats and recovery on the shared author clock",
          "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Device});
    REQUIRE(session.start());
    REQUIRE(session.react(reference.program->find_reaction("reaction")));
    REQUIRE(session.reaction_phase() == ReactionPhase::Playing);
    auto command = session.pop_audio_command();
    REQUIRE(command);
    REQUIRE(command->kind == AudioCommandKind::Play);
    REQUIRE(command->clip.valid());
    REQUIRE(session.advance(3.0 / 60));
    REQUIRE(reference.value(session, "head_LR") > 0.0f);
    REQUIRE(session.advance(1.0 / 60));
    REQUIRE(reference.value(session, "head_LR") == -10.0f);
    REQUIRE(session.touch({0, 0}).error == SessionError::Busy);
    REQUIRE(session.advance(8.0 / 60));
    REQUIRE(session.playback().tick_count() == std::uint64_t{12});
    REQUIRE(session.reaction_phase() == ReactionPhase::Recovering);
    command = session.pop_audio_command();
    REQUIRE(command);
    REQUIRE(command->kind == AudioCommandKind::Stop);
    REQUIRE(session.advance(4.0 / 60));
    REQUIRE(session.reaction_phase() == ReactionPhase::Idle);
    REQUIRE(reference.value(session, "head_LR") == 0.0f);
    REQUIRE(session.prepare_frame());
    REQUIRE_FALSE(session.frame().commands.empty());
}
TEST_CASE("Application input regions, capabilities and placement are explicit", "[application]")
{
    Reference reference;
    REQUIRE(reference.program->gaze_available());
    REQUIRE(reference.program->touch_available());
    SessionInstance unavailable(*reference.program);
    REQUIRE(unavailable.pointer_move({0, 0}).error == SessionError::InputUnavailable);
    REQUIRE(unavailable.touch({0, 0}).error == SessionError::InputUnavailable);
    REQUIRE(unavailable.advance(1.0 / 60));
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.set_origin({50, 80}));
    REQUIRE(session.set_scale(2));
    REQUIRE(session.touch({50, 80}));
    REQUIRE(session.active_reaction() == reference.program->find_reaction("reaction"));
    REQUIRE(session.reset());
    REQUIRE(session.touch({500, 800}));
    REQUIRE_FALSE(session.active_reaction().valid());
    REQUIRE(session.pointer_move({180, -120}));
    REQUIRE(session.advance(1.0 / 60));
    REQUIRE(reference.value(session, "head_LR") > 0.0f);
    REQUIRE_FALSE(session.pointer_move({std::numeric_limits<float>::quiet_NaN(), 0}));
    REQUIRE_FALSE(session.set_scale(0));
    REQUIRE_FALSE(session.set_audio_level(-1));
    REQUIRE(session.pointer_leave());
    REQUIRE(session.pointer_enter({-100, -120}));
    REQUIRE(session.advance(1.0 / 60));
    REQUIRE(session.playback().tick_count() == std::uint64_t{2});
    REQUIRE(session.reset());
    REQUIRE(session.set_scale(1));
    REQUIRE(session.set_origin({0, 0}));
    REQUIRE(session.pointer_move({180, -100}));
    REQUIRE(session.advance(1.0 / 60));
    REQUIRE_THAT(reference.value(session, "face_eye_LR"),
                 Catch::Matchers::WithinAbs(60.0 * std::sqrt(1.0 / 30), 1e-5));
    REQUIRE_THAT(reference.value(session, "head_LR"),
                 Catch::Matchers::WithinAbs(30.0 * std::sqrt(1.0 / 60), 1e-5));
    REQUIRE_THAT(reference.value(session, "body_LR"),
                 Catch::Matchers::WithinAbs(20.0 * std::sqrt(1.0 / 120), 1e-5));
}
TEST_CASE("Presented touch coordinates follow mirrored placement and authored scale",
          "[application][input]")
{
    for (const bool mirror : {false, true})
    {
        CAPTURE(mirror);
        Reference reference;
        reference.model.mirror = mirror;
        reference.model.author_scale = {model::FieldState::Value, 2};
        reference.session.reactions[1].zones.clear();
        reference.session.interaction.regions[0].shape = model::TouchEllipse{{30, -40}, {10, 15}};
        reference.compile();
        SessionInstance session(*reference.program,
                                {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
        REQUIRE(session.set_origin({50, 80}));
        REQUIRE(session.set_scale(.75f));
        const float center_x = mirror ? 5.0f : 95.0f;
        const auto regions = session.touch_regions();
        REQUIRE(regions.size() == 1);
        REQUIRE(regions[0].ellipse.center.x == center_x);
        REQUIRE(regions[0].ellipse.center.y == 20.0f);
        REQUIRE(regions[0].ellipse.radius.x == 15.0f);
        REQUIRE(regions[0].ellipse.radius.y == 22.5f);
        for (const float offset : {-15.0f, 0.0f, 15.0f})
        {
            REQUIRE(session.reset());
            REQUIRE(session.touch({center_x + offset, 20}));
            REQUIRE(session.active_reaction() == reference.program->find_reaction("reaction"));
        }
        for (const float offset : {-15.1f, 15.1f})
        {
            REQUIRE(session.reset());
            REQUIRE(session.touch({center_x + offset, 20}));
            REQUIRE_FALSE(session.active_reaction().valid());
        }
        REQUIRE(session.reset());
        REQUIRE(session.touch({center_x, 42.6f}));
        REQUIRE_FALSE(session.active_reaction().valid());
        REQUIRE(session.set_origin({-50, -80}));
        REQUIRE(session.set_scale(1));
        REQUIRE(session.touch_regions()[0].ellipse.center.x == (mirror ? -110.0f : 10.0f));
        REQUIRE(session.touch_regions()[0].ellipse.center.y == -160.0f);
    }
}
TEST_CASE("Mirrored gaze keeps the presented input direction on enter and move",
          "[application][input]")
{
    Reference reference;
    reference.model.mirror = true;
    reference.model.mirrored_parameters = {"face_eye_LR", "head_LR", "body_LR", "head_slant",
                                           "body_slant"};
    reference.compile();
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.set_origin({50, 80}));
    REQUIRE(session.pointer_move({230, -20}));
    REQUIRE(session.advance(.25));
    REQUIRE(reference.value(session, "face_eye_LR") > 0.0f);
    REQUIRE(reference.value(session, "head_LR") > 0.0f);
    REQUIRE(session.pointer_leave());
    REQUIRE(session.pointer_enter({-130, -20}));
    for (int i = 0; i < 8; ++i)
        REQUIRE(session.advance(.25));
    REQUIRE(reference.value(session, "face_eye_LR") < 0.0f);
    REQUIRE(reference.value(session, "head_LR") < 0.0f);
}
TEST_CASE("Application pause, audio snapshots, partitions and resets preserve independent state",
          "[application]")
{
    Reference reference;
    SessionInstance at30(*reference.program,
                         {{1}, 1, PointerScope::LocalSurface, AudioMode::Device}),
        at60(*reference.program, {{1}, 1, PointerScope::LocalSurface, AudioMode::Device}),
        at144(*reference.program, {{1}, 1, PointerScope::LocalSurface, AudioMode::Device});
    for (auto* session : {&at30, &at60, &at144})
    {
        REQUIRE(session->react(reference.program->find_reaction("reaction")));
        REQUIRE(session->set_audio_level(.1f));
        REQUIRE(session->pointer_move({160, -130}));
    }
    for (int i = 0; i < 3; ++i)
        REQUIRE(at30.advance(1.0 / 30));
    for (int i = 0; i < 6; ++i)
        REQUIRE(at60.advance(1.0 / 60));
    for (int i = 0; i < 14; ++i)
        REQUIRE(at144.advance(1.0 / 144));
    REQUIRE(at144.advance(1.0 / 360)); // Total exactly six author ticks.
    REQUIRE(at30.playback().tick_count() == at60.playback().tick_count());
    REQUIRE(at144.playback().tick_count() == at60.playback().tick_count());
    for (std::size_t i = 0; i < at30.playback().values().size(); ++i)
    {
        REQUIRE(at30.playback().values()[i].value == at60.playback().values()[i].value);
        REQUIRE(at144.playback().values()[i].value == at60.playback().values()[i].value);
    }
    REQUIRE(reference.value(at60, "face_talk") > 0.0f);
    REQUIRE(at60.set_playback_state(runtime::PlaybackState::Paused));
    REQUIRE(at60.advance(20));
    REQUIRE(at60.playback().tick_count() == std::uint64_t{6});
    REQUIRE(at60.reaction_phase() == ReactionPhase::Playing);
    REQUIRE(at60.set_playback_state(runtime::PlaybackState::Running));
    REQUIRE(at60.advance(100));
    REQUIRE(at60.playback().tick_count() == std::uint64_t{21});
    REQUIRE(at60.reaction_phase() == ReactionPhase::Idle);
    REQUIRE(at30.reaction_phase() == ReactionPhase::Playing);
    REQUIRE(at60.reset());
    REQUIRE(at60.playback().tick_count() == std::uint64_t{0});
    REQUIRE(at60.reaction_phase() == ReactionPhase::Idle);
    REQUIRE(reference.value(at60, "face_talk") == 0.0f);
}
TEST_CASE("Application rejects invalid rule bindings and reports undrained audio events",
          "[application]")
{
    Reference reference;
    auto invalid = reference.session;
    invalid.reactions[0].action.main_timeline = "absent";
    REQUIRE_FALSE(compile_session(reference.model, invalid).program);
    invalid = reference.session;
    invalid.reactions[0].action.variables = {{"absent", 1, 0, 0}};
    REQUIRE_FALSE(compile_session(reference.model, invalid).program);
    invalid = reference.session;
    invalid.reactions[0].beats[0].author_tick = 12;
    REQUIRE_FALSE(compile_session(reference.model, invalid).program);
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::Unavailable, AudioMode::Device});
    REQUIRE_FALSE(session.react({}));
    for (int i = 0; i < 8; ++i)
        REQUIRE(session.set_playback_state(i % 2 == 0 ? runtime::PlaybackState::Paused
                                                      : runtime::PlaybackState::Running));
    REQUIRE(session.react(reference.program->find_reaction("reaction")).error ==
            SessionError::EventQueueFull);
    REQUIRE(session.reaction_phase() == ReactionPhase::Idle);
    REQUIRE(session.reset());
    REQUIRE(session.react(reference.program->find_reaction("reaction")));
}

TEST_CASE("Undrained audio commands fault a partial scheduled reaction until reset",
          "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Device});
    REQUIRE(session.react(reference.program->find_reaction("reaction")));
    for (int i = 0; i < 7; ++i)
        REQUIRE(session.set_playback_state(i % 2 == 0 ? runtime::PlaybackState::Paused
                                                      : runtime::PlaybackState::Running));
    REQUIRE(session.pop_audio_command());
    REQUIRE(session.set_playback_state(runtime::PlaybackState::Running));
    REQUIRE(session.advance(12.0 / 60).error == SessionError::EventQueueFull);
    REQUIRE(session.frame().commands.empty());
    REQUIRE(session.advance(1.0 / 60).error == SessionError::Faulted);
    REQUIRE(session.reset());
    REQUIRE(session.pop_audio_command());
    REQUIRE(session.react(reference.program->find_reaction("reaction")));
    REQUIRE(session.advance(1.0 / 60));
}

TEST_CASE("touch_available is false when no regions are defined", "[application]")
{
    Reference reference;
    REQUIRE(reference.program->touch_available());
    reference.session.interaction.regions.clear();
    for (auto& r : reference.session.reactions)
        r.zones.clear();
    reference.compile();
    REQUIRE_FALSE(reference.program->touch_available());
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.start());
    REQUIRE(session.touch({0, 0}));
    REQUIRE_FALSE(session.active_reaction().valid());
}

TEST_CASE("touch_available is false when zones have no reactions", "[application]")
{
    Reference reference;
    reference.session.reactions.clear();
    reference.compile();
    REQUIRE_FALSE(reference.program->touch_available());
}

TEST_CASE("Background fade pauses during playback pause", "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.start());
    REQUIRE(session.set_output_size(800, 600));
    REQUIRE(session.set_background(nekomote::TextureId{1}, 800, 600));
    REQUIRE(session.fade_background(nekomote::TextureId{2}, 800, 600, 1.0));
    REQUIRE(session.advance(0.25));
    auto frame = session.background_frame();
    REQUIRE(frame.commands.size() == 2);
    const auto revision = frame.revision;
    REQUIRE(frame.producer);
    REQUIRE(revision != 0);
    REQUIRE(session.set_playback_state(runtime::PlaybackState::Paused));
    REQUIRE(session.advance(0.5));
    frame = session.background_frame();
    REQUIRE(frame.commands.size() == 2);
    REQUIRE(frame.revision == revision);
    REQUIRE(session.set_playback_state(runtime::PlaybackState::Running));
    REQUIRE(session.advance(0.25));
    frame = session.background_frame();
    REQUIRE(frame.commands.size() == 2);
    REQUIRE(frame.revision != revision);
    REQUIRE(session.advance(0.25));
    REQUIRE(session.advance(0.25));
    frame = session.background_frame();
    REQUIRE(frame.commands.size() == 1);
    REQUIRE(frame.commands.front().texture == TextureId{2});
}

TEST_CASE("Static background can be reused until its output or source changes", "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program), other(*reference.program);
    for (auto* instance : {&session, &other})
    {
        REQUIRE(instance->set_output_size(800, 600));
        REQUIRE(instance->set_background(TextureId{1}, 1600, 600));
    }
    const auto initial = session.background_frame();
    REQUIRE(initial.producer != other.background_frame().producer);
    REQUIRE(session.advance(0.25));
    REQUIRE(session.background_frame().revision == initial.revision);

    REQUIRE(session.set_output_size(1200, 600));
    const auto resized = session.background_frame();
    REQUIRE(resized.revision != initial.revision);
    REQUIRE(resized.vertices[2].x == 1200.0f);
    REQUIRE(resized.vertices[0].u == 0.125f);

    REQUIRE(session.set_background(TextureId{1}, 1200, 600));
    const auto replaced = session.background_frame();
    REQUIRE(replaced.revision != resized.revision);
    REQUIRE(replaced.vertices[0].u == 0.0f);
    REQUIRE(replaced.producer == initial.producer);
}

TEST_CASE("Model reset preserves the configured background", "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.start());
    REQUIRE(session.set_output_size(800, 600));
    REQUIRE(session.set_background(TextureId{1}, 1600, 600));
    REQUIRE(session.advance(0.25));
    REQUIRE(session.playback().tick_count() > 0);
    REQUIRE(session.reset());
    REQUIRE(session.playback().tick_count() == 0);
    const auto frame = session.background_frame();
    REQUIRE(frame.commands.size() == 1);
    REQUIRE(frame.commands[0].texture == TextureId{1});
    REQUIRE(frame.vertices.size() == 4);
    REQUIRE(frame.vertices[0].color[3] == 1.0f);
    // Output size and source aspect ratio still produce the original cover quad.
    REQUIRE(frame.vertices[0].x == 0.0f);
    REQUIRE(frame.vertices[0].y == 0.0f);
    REQUIRE(frame.vertices[2].x == 800.0f);
    REQUIRE(frame.vertices[2].y == 600.0f);
    REQUIRE(frame.vertices[0].u == 0.25f);
    REQUIRE(frame.vertices[2].u == 0.75f);
}

TEST_CASE("Model reset preserves and continues an in-progress background fade", "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.start());
    REQUIRE(session.set_output_size(800, 600));
    REQUIRE(session.set_background(TextureId{1}, 800, 600));
    REQUIRE(session.fade_background(TextureId{2}, 800, 600, 1.0));
    REQUIRE(session.advance(0.25));
    REQUIRE(session.reset());
    auto frame = session.background_frame();
    REQUIRE(frame.commands.size() == 2);
    REQUIRE(frame.commands[0].texture == TextureId{1});
    REQUIRE(frame.commands[1].texture == TextureId{2});
    REQUIRE_THAT(frame.vertices[4].color[3], Catch::Matchers::WithinAbs(0.25, 1e-6));
    REQUIRE(session.advance(0.25));
    frame = session.background_frame();
    REQUIRE(frame.commands.size() == 2);
    REQUIRE_THAT(frame.vertices[4].color[3], Catch::Matchers::WithinAbs(0.5, 1e-6));
    REQUIRE(session.advance(0.25));
    REQUIRE(session.advance(0.25));
    frame = session.background_frame();
    REQUIRE(frame.commands.size() == 1);
    REQUIRE(frame.commands[0].texture == TextureId{2});
}

TEST_CASE("Explicit background clear remains empty after model reset", "[application]")
{
    Reference reference;
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.start());
    REQUIRE(session.set_output_size(800, 600));
    REQUIRE(session.set_background(nekomote::TextureId{1}, 800, 600));
    REQUIRE(session.fade_background(nekomote::TextureId{2}, 800, 600, 1.0));
    REQUIRE(session.advance(0.25));
    REQUIRE(session.background_frame().commands.size() == 2);
    session.clear_background();
    REQUIRE(session.background_frame().commands.size() == 0);
    REQUIRE(session.reset());
    REQUIRE(session.background_frame().commands.size() == 0);
}

TEST_CASE("Background and model share the bounded clock across stalls", "[application]")
{
    Reference reference;
    SessionInstance stalled(*reference.program), partitioned(*reference.program);
    for (auto* session : {&stalled, &partitioned})
    {
        REQUIRE(session->start());
        REQUIRE(session->set_output_size(800, 600));
        REQUIRE(session->set_background(TextureId{1}, 800, 600));
        REQUIRE(session->fade_background(TextureId{2}, 800, 600, 1.0));
    }
    REQUIRE(stalled.advance(100.0));
    for (int i = 0; i < 15; ++i)
        REQUIRE(partitioned.advance(1.0 / 60.0));
    REQUIRE(stalled.playback().tick_count() == 15);
    REQUIRE(stalled.playback().tick_count() == partitioned.playback().tick_count());
    REQUIRE(stalled.background_frame().commands.size() == 2);
    REQUIRE_THAT(stalled.background_frame().vertices[4].color[3],
                 Catch::Matchers::WithinAbs(0.25, 1e-6));
    REQUIRE_THAT(
        stalled.background_frame().vertices[4].color[3],
        Catch::Matchers::WithinAbs(partitioned.background_frame().vertices[4].color[3], 1e-6));
    REQUIRE(stalled.set_playback_state(runtime::PlaybackState::Paused));
    REQUIRE(stalled.advance(100.0));
    REQUIRE(stalled.set_playback_state(runtime::PlaybackState::Running));
    REQUIRE(stalled.advance(100.0));
    REQUIRE_THAT(stalled.background_frame().vertices[4].color[3],
                 Catch::Matchers::WithinAbs(0.5, 1e-6));
    const auto ticks = stalled.playback().tick_count();
    REQUIRE_FALSE(stalled.advance(std::numeric_limits<double>::quiet_NaN()));
    REQUIRE(stalled.playback().tick_count() == ticks);
    REQUIRE_THAT(stalled.background_frame().vertices[4].color[3],
                 Catch::Matchers::WithinAbs(0.5, 1e-6));
}

TEST_CASE("Touch meshes share events, follow parameters and honor authored priority",
          "[application]")
{
    Reference reference;
    auto& regions = reference.session.interaction.regions;
    reference.model.mirror = true;
    for (int i = 0; i < 4; ++i)
        regions.push_back({"ear" + std::to_string(i), model::TouchEllipse{{100, 100}, {5, 5}}});
    model::TouchMesh mesh{
        {{30, 0}, {40, 0}, {30, 10}}, {0, 1, 2}, "body_UD", {{20, {{50, 0}, {60, 0}, {50, 10}}}}};
    regions.push_back({"tail", mesh});
    reference.session.reactions[0].zones = {0, 5, 6};
    reference.session.reactions[1].zones = {1, 2, 3, 4};
    reference.compile();
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.set_origin({0, 0}));
    REQUIRE(session.start());
    REQUIRE(session.advance(1.0 / 60));
    const float t = reference.value(session, "body_UD");
    REQUIRE(t > 0.0f);
    const auto projected = session.touch_regions();
    REQUIRE(projected.size() == 7);
    REQUIRE(projected.back().name == "tail");
    REQUIRE(std::abs(projected.back().vertices[0].x + 30 + t) < .001f);
    REQUIRE(session.touch({-39 - t, 9}));
    REQUIRE_FALSE(session.active_reaction().valid());
    REQUIRE(session.touch({-32 - t, 2}));
    REQUIRE(session.active_reaction() == reference.program->find_reaction("reaction"));
    REQUIRE(session.reset());
    REQUIRE(session.touch({0, 0}));
    REQUIRE(session.active_reaction() == reference.program->find_reaction("reaction"));
    mesh.variable = "missing";
    regions.back().shape = mesh;
    REQUIRE_FALSE(compile_session(reference.model, reference.session).program);
}

TEST_CASE("Attached touch ellipses track the rendered pose and use it for hits", "[application]")
{
    Reference reference;
    reference.session.reactions[1].zones.clear();
    auto& shape = reference.session.interaction.regions[0].shape;
    shape = model::TouchEllipse{{10, 25}, {0.3f, 0.3f}, {"missing"}};
    REQUIRE_FALSE(compile_session(reference.model, reference.session).program);
    std::get<model::TouchEllipse>(shape).follow.push_back("base");
    for (auto& timeline : reference.model.timelines)
        if (timeline.label == "idle")
            timeline.tracks.front().label = "move_UD";
    reference.model.mirror = true;
    reference.compile();
    SessionInstance session(*reference.program,
                            {{1}, 1, PointerScope::LocalSurface, AudioMode::Disabled});
    REQUIRE(session.set_origin({80, 40}));
    REQUIRE(session.set_scale(2));
    REQUIRE(session.start());
    REQUIRE(session.prepare_frame());
    const auto initial = session.touch_regions()[0].ellipse.center;
    REQUIRE(initial.x == 60.0f);
    for (int i = 0; i < 15; ++i)
        REQUIRE(session.advance(1.0 / 60));
    REQUIRE(session.prepare_frame());
    CAPTURE(initial.y, reference.value(session, "move_UD"),
            session.touch_regions()[0].ellipse.center.y);
    REQUIRE(session.touch(initial));
    REQUIRE_FALSE(session.active_reaction().valid());
    const auto moved = session.touch_regions()[0].ellipse.center;
    REQUIRE(moved.y < initial.y - 1);
    REQUIRE(session.touch(moved));
    REQUIRE(session.active_reaction() == reference.program->find_reaction("reaction"));
}

TEST_CASE("Reaction beats can retarget a moving main pose on the author clock",
          "[application][pose]")
{
    Reference reference;
    auto& rule = reference.session.reactions.front();
    const model::PoseTransition fade{model::PoseKind::Parameters, 6, model::PoseCurve::Linear};
    rule.action.transition = rule.beats[0].action.transition = rule.recovery.transition = fade;
    rule.recovery.variables[0].author_frames = 0;
    rule.recovery_ticks = fade.ticks;
    reference.compile();
    SessionInstance session(*reference.program), partitioned(*reference.program);
    const auto reaction = reference.program->find_reaction("reaction");
    REQUIRE(session.start());
    REQUIRE(partitioned.start());
    REQUIRE(session.react(reaction));
    REQUIRE(partitioned.react(reaction));
    REQUIRE(session.advance(3.0 / 60));
    const auto before = reference.value(session, "head_LR");
    REQUIRE(before > 0.0f);
    REQUIRE(session.advance(1.0 / 60));
    const auto after = reference.value(session, "head_LR");
    REQUIRE(std::abs(after - (before + (-10.0f - before) / 6)) < .00001f);
    REQUIRE(session.advance(8.0 / 60));
    REQUIRE(session.reaction_phase() == ReactionPhase::Recovering);
    REQUIRE(reference.value(session, "head_LR") < -8.0f);
    REQUIRE(partitioned.advance(12.0 / 60));
    REQUIRE(reference.value(session, "head_LR") == reference.value(partitioned, "head_LR"));
    REQUIRE(session.advance(6.0 / 60));
    REQUIRE(session.reaction_phase() == ReactionPhase::Idle);
    REQUIRE(reference.value(session, "head_LR") == 0.0f);
}
