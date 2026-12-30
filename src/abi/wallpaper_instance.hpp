#pragma once

#include <nekomote/application/controller.hpp>
#include <nekomote/audio/device.hpp>
#include <nekomote/model/audio_clip.hpp>
#include <nekomote/render_gl/renderer.hpp>
#include <nekomote/render_gl/ui_renderer.hpp>
#include <nekomote/ui/fps_overlay.hpp>
#include <nekomote/ui/layout.hpp>

#include <nekomote/abi.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#if defined(NEKOMOTE_HAS_VULKAN)
#include <nekomote/render_vk/renderer.hpp>
#include <nekomote/render_vk/ui_renderer.hpp>
#endif

namespace nekomote::abi
{

enum class WallpaperBackend
{
    OpenGL,
    Vulkan
};

struct WallpaperPanelState
{
    ui::IconState icon{};
    ui::SidebarState sidebar{};
    int fps_limit{60};
    bool muted{false};
    float volume{0.5f};
    bool volume_dragging{false};
    std::uint32_t icon_texture{0};
    bool ui_ready{false};
    bool text_ready{false};
};

class WallpaperInstance
{
  public:
    explicit WallpaperInstance(render_gl::GlLoader loader);
#if defined(NEKOMOTE_HAS_VULKAN)
    explicit WallpaperInstance(const render_vk::DeviceContext& ctx);
    nekomote_error set_vk_target(render_vk::Target target, nekomote_vk_row_order rows,
                                 std::optional<std::uint32_t> image_age);
#endif
    ~WallpaperInstance();
    WallpaperInstance(const WallpaperInstance&) = delete;
    WallpaperInstance& operator=(const WallpaperInstance&) = delete;

    nekomote_error set_config_path(const std::filesystem::path& path);
    nekomote_error set_assets_dir(const std::filesystem::path& dir);
    nekomote_error set_no_save(bool value);
    nekomote_error set_muted(bool value);
    nekomote_error set_volume(float value);
    float volume() const noexcept;
    nekomote_error set_seed(std::uint32_t seed);
    nekomote_error set_output_size(int width, int height);
    nekomote_error set_paused(bool paused);
    nekomote_error set_output_available(bool available);
    nekomote_error set_ui_open(bool open);
    void set_ui_top_inset(int pixels)
    {
        ui_context_.set_top_inset(pixels);
        presentation_dirty_ = true;
    }
    void set_render_target_fbo(std::uint32_t fbo);
    nekomote_error set_gl_surface(std::uint32_t fbo, std::uint32_t age);
    nekomote_error surface_damage(nekomote_surface_damage& damage) const;
    void reset_gpu_resources();
    nekomote_error load_initial();
    nekomote_error load_model(const std::filesystem::path& model_path,
                              const std::filesystem::path& session_path);

    nekomote_error advance(double dt);
    nekomote_error render_frame();
    nekomote_error render_ui(float dt);
    [[nodiscard]] bool needs_render() const noexcept
    {
        return presentation_dirty_;
    }
    [[nodiscard]] double seconds_until_update() const noexcept
    {
        return presentation_dirty_ ? 0 : controller_.seconds_until_update();
    }

    nekomote_error pointer_move(double x, double y,
                                application::WallpaperController::PointerTime now);
    nekomote_error pointer_enter(double x, double y);
    nekomote_error pointer_leave();
    void set_gaze_target(double x, double y);
    void clear_gaze_target();
    nekomote_error touch(float x, float y);
    nekomote_error mouse_button(int button, int action,
                                application::WallpaperController::PointerTime now);
    nekomote_error mouse_scroll(double amount);
    nekomote_error key(int key, int action);

    nekomote_error switch_character(int index);
    nekomote_error switch_background(int index);
    nekomote_error clear_background();
    nekomote_error fit();
    nekomote_error reset();

    int character_count() const;
    const char* character_name(int index) const;
    int background_count() const;
    const char* background_name(int index) const;
    int current_character() const;
    int current_background() const;
    const char* current_character_name() const;
    bool has_background() const;
    bool paused() const;
    int fps_limit() const;
    float fade_alpha() const;

    int audio_state() const;
    float audio_rms() const;
    int audio_error() const;

    std::string last_error() const;

  private:
    void finish_candidate_gpu(const application::CandidateCpu& candidate);
    void create_audio_device(const application::CandidateCpu& candidate);
    void apply_background(const std::filesystem::path& path, double fade_duration, int bg_index);
    void draw_ui(ui::Painter& painter, float dt);
    bool ui_captures_mouse();
    void handle_switch_poll();
    void handle_background_poll();
    nekomote_error check_session();

    render_gl::GlLoader loader_;
    application::WallpaperController controller_;
    application::ControllerConfig controller_cfg_;

    WallpaperBackend backend_{WallpaperBackend::OpenGL};
    std::unique_ptr<render_gl::Renderer> renderer_;
    std::unique_ptr<render_gl::Renderer> previous_renderer_;
    std::unique_ptr<render_gl::Renderer> background_renderer_;
    std::unique_ptr<audio::Device> audio_device_;
    std::shared_ptr<const model::AudioBank> audio_clips_;
    render_gl::UiRenderer ui_renderer_;
#if defined(NEKOMOTE_HAS_VULKAN)
    render_vk::DeviceContext vk_ctx_{};
    render_vk::Target vk_target_{};
    bool vk_target_set_{false};
    std::unique_ptr<render_vk::Renderer> vk_renderer_;
    std::unique_ptr<render_vk::Renderer> vk_previous_renderer_;
    std::unique_ptr<render_vk::Renderer> vk_background_renderer_;
    render_vk::UiRenderer vk_ui_renderer_;
#endif
    ui::Context ui_context_;
    ui::FpsOverlay fps_overlay_;
    WallpaperPanelState panel_;

    TextureId current_background_id_{0};
    int current_background_width_{0}, current_background_height_{0};
    std::filesystem::path assets_dir_;
    std::filesystem::path config_path_override_;
    mutable std::string name_buffer_;

    int output_width_{0};
    int output_height_{0};
    std::uint32_t render_target_fbo_{0};
    std::optional<std::uint32_t> gl_image_age_;
    bool gl_tracking_{false};
    render::SurfaceHistory history_;
    bool paused_{false};
    bool minimized_{false};
    bool output_unavailable_{false};
    bool assets_scanned_{false};
    bool config_path_locked_{false};
    bool initialized_{false};
    bool mute_forced_{false};
    bool presentation_dirty_{true};
    std::string error_string_;
};

} // namespace nekomote::abi
