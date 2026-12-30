#pragma once

#include <nekomote/model/session_asset.hpp>
#include <nekomote/runtime/playback.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nekomote::application
{
// Diagnostic output in centered pixels. Empty indices identify an ellipse.
// Names and topology borrow the immutable session program.
struct ProjectedRegion
{
    std::string_view name;
    model::TouchEllipse ellipse{};
    std::vector<Vec2> vertices;
    std::span<const std::uint32_t> indices;
};
enum class PointerScope
{
    Unavailable,
    LocalSurface
};
enum class AudioMode
{
    Disabled,
    Device
};
struct SessionConfig
{
    runtime::AnimationConfig animation;
    std::uint32_t reaction_seed{0};
    PointerScope pointer{PointerScope::Unavailable};
    AudioMode audio{AudioMode::Disabled};
};
enum class SessionError
{
    None,
    InvalidInput,
    InvalidReaction,
    Busy,
    InputUnavailable,
    EventQueueFull,
    Playback,
    Faulted
};
struct SessionStatus
{
    SessionError error{SessionError::None};
    runtime::PlaybackStatus playback;
    explicit operator bool() const noexcept
    {
        return error == SessionError::None;
    }
};
enum class AudioCommandKind
{
    Play,
    Stop,
    Pause,
    Resume
};
struct AudioCommand
{
    AudioCommandKind kind{AudioCommandKind::Stop};
    AudioClipId clip;
};
enum class ReactionPhase
{
    Idle,
    Playing,
    Recovering
};
class SessionInstance;
struct SessionCompileResult;
// Immutable compiled application bindings. Owns the runtime program and rules;
// source model/session assets may unload. Audio/GPU resources belong to hosts.
class SessionProgram
{
  public:
    ~SessionProgram();
    SessionProgram(const SessionProgram&) = delete;
    SessionProgram& operator=(const SessionProgram&) = delete;
    const runtime::PlaybackProgram& playback() const noexcept;
    std::span<const std::string> audio_paths() const noexcept;
    ReactionId find_reaction(std::string_view label) const noexcept;
    std::string_view reaction_label(ReactionId id) const noexcept;
    bool gaze_available() const noexcept;
    bool touch_available() const noexcept;
    bool mirror() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit SessionProgram(std::unique_ptr<Impl>);
    friend class SessionInstance;
    friend SessionCompileResult compile_session(const model::ModelAsset&,
                                                const model::SessionAsset&);
};
struct SessionCompileResult
{
    std::unique_ptr<const SessionProgram> program;
    std::vector<std::string> errors;
};
SessionCompileResult compile_session(const model::ModelAsset&, const model::SessionAsset&);
// Single evaluation thread, borrowed program must outlive instances. Input
// coordinates are centered output pixels (Y down), in presented direction for
// both gaze and touch. Hosts must not mirror input. The session owns conversion
// to authored touch coordinates; no hidden pointer or graphics/audio calls.
class SessionInstance
{
  public:
    explicit SessionInstance(const SessionProgram&, SessionConfig config = {},
                             std::span<const runtime::AtlasView> atlases = {});
    ~SessionInstance();
    SessionInstance(const SessionInstance&) = delete;
    SessionInstance& operator=(const SessionInstance&) = delete;
    SessionStatus start() noexcept;
    SessionStatus set_origin(Vec2 origin) noexcept;
    SessionStatus drag_origin(Vec2 origin) noexcept;
    SessionStatus set_scale(float scale) noexcept;
    SessionStatus pointer_move(Vec2 position) noexcept;
    SessionStatus pointer_leave() noexcept;
    SessionStatus pointer_enter(Vec2 position) noexcept;
    // First eligible region in asset order wins. Busy preserves state.
    SessionStatus touch(Vec2 position) noexcept;
    // Borrowed until the next projection, touch or instance destruction.
    std::span<const ProjectedRegion> touch_regions() const noexcept;
    SessionStatus react(ReactionId id) noexcept;
    // Latest RMS snapshot from actual PCM playback, in 0..1. No fake audio.
    SessionStatus set_audio_level(float rms) noexcept;
    SessionStatus set_playback_state(runtime::PlaybackState state) noexcept;
    // Model and background accept at most runtime::kMaximumAdvanceSeconds per
    // call; paused or failed advances leave the background fade unchanged.
    SessionStatus advance(double elapsed_seconds, runtime::PhysicsInputs inputs = {}) noexcept;
    SessionStatus prepare_frame() noexcept;
    // Restart model playback/reactions; preserve background selection and fade.
    SessionStatus reset() noexcept;
    std::optional<AudioCommand> pop_audio_command() noexcept;
    ReactionPhase reaction_phase() const noexcept;
    ReactionId active_reaction() const noexcept;
    const runtime::PlaybackInstance& playback() const noexcept;
    RenderFrame frame() const noexcept;
    // Background layer: rendered before frame() with Clear, then frame() with
    // Preserve. Hosts own texture upload; these calls only track geometry and
    // fade state. set_output_size is required before background_frame to size
    // the full-screen quad. fade_background cross-fades over duration_seconds.
    SessionStatus set_output_size(int width, int height) noexcept;
    SessionStatus set_background(TextureId id, int width, int height) noexcept;
    SessionStatus fade_background(TextureId id, int width, int height,
                                  double duration_seconds) noexcept;
    void clear_background() noexcept;
    bool background_fading() const noexcept;
    // The view is borrowed from this session. Unchanged drawable content keeps
    // the same producer and revision so a renderer can reuse its prepared data.
    RenderFrame background_frame() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace nekomote::application
