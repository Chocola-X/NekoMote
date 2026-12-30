#include <nekomote/application/controller.hpp>
#include <nekomote/application/session.hpp>
#include <nekomote/application/startup_config.hpp>
#include <nekomote/asset_io/asset_file.hpp>
#include <nekomote/asset_io/audio.hpp>
#include <nekomote/asset_io/image.hpp>
#include <nekomote/asset_io/session_asset.hpp>
#include <nekomote/audio/device.hpp>
#include <nekomote/host_gpu/gpu.hpp>
#include <nekomote/render_gl/renderer.hpp>
#include <nekomote/render_gl/ui_renderer.hpp>
#include <nekomote/ui/fps_overlay.hpp>
#include <nekomote/ui/layout.hpp>
#include <nekomote/ui/menu.hpp>

// GLFW owns native windows; keep EGL headers from importing Xlib macros.
#define EGL_NO_X11
#include <nekomote/host_gpu/egl_buffer_age.hpp>

#include <cstdlib>
#include <cstring>

#include "backend.hpp"
#include "touch_overlay.hpp"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "glfw_context.hpp"

namespace
{
using namespace nekomote;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct Options
{
    fs::path model, session, background, capture, check_window, assets, capture_ui;
    fs::path state;
    std::optional<application::LaunchConfig> launch;
    bool save_launch{false};
    bool list_gpus{false};
    std::string gpu;
    std::string reaction, character, background_name;
    int width{1920}, height{1080}, steps{0}, measure{0}, fps{0}, ui_drawer{-1};
    bool mute{false}, transparent{false}, fit{false}, no_save{false}, ui_open{false};
    bool show_touch_regions{false};
    bool scale_set{false}, origin_x_set{false}, origin_y_set{false};
    GraphicsBackend backend{GraphicsBackend::OpenGL};
    bool vulkan() const noexcept
    {
        return backend == GraphicsBackend::Vulkan;
    }
    std::uint32_t seed{1};
    float scale{1};
    Vec2 origin{0, 400};
};
std::optional<Options> options(int argc, char** argv)
{
    Options o;
    fs::path launch_path;
    bool help = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view argument(argv[i]);
        if (argument == "--config")
        {
            if (++i >= argc || !*argv[i])
                throw std::runtime_error("missing value for --config");
            launch_path = argv[i];
        }
        else if (argument == "--list-gpus")
            o.list_gpus = true;
        else if (argument == "--help")
            help = true;
        else if (argument != "--save-config" && argument != "--no-save" && argument != "--mute" &&
                 argument != "--fit" && argument != "--transparent" &&
                 argument != "--show-touch-regions" && argument != "--ui-open")
            ++i; // Skip option values during the discovery/config pre-scan.
    }
    if (!help && !o.list_gpus)
    {
        o.launch = application::LaunchConfig::load(application::LaunchKind::Player, launch_path);
        const auto& saved = o.launch->values();
        o.assets = saved.assets_dir;
        o.model = saved.model_path;
        o.session = saved.session_path;
        o.state = saved.state_path;
        o.backend = graphics_backend(saved.backend).value();
        o.width = static_cast<int>(saved.width);
        o.height = static_cast<int>(saved.height);
    }
    // Source selection replaces the saved mode before parsing so --session and
    // --model remain independent of argument order.
    for (int i = 1; i < argc; ++i)
    {
        if (std::string_view(argv[i]) == "--assets" || std::string_view(argv[i]) == "--model")
        {
            o.assets.clear();
            o.model.clear();
            o.session.clear();
            break;
        }
    }
    for (int i = 1; i < argc; ++i)
    {
        const std::string key = argv[i];
        const auto value = [&]() -> std::string
        {
            if (++i >= argc)
                throw std::runtime_error("missing value for " + key);
            return argv[i];
        };
        if (key == "--gpu")
            o.gpu = host_gpu::normalize_selector(value());
        else if (key == "--list-gpus")
            o.list_gpus = true;
        else if (key == "--model")
        {
            o.model = value();
        }
        else if (key == "--session")
            o.session = value();
        else if (key == "--background")
            o.background = value();
        else if (key == "--assets")
        {
            o.assets = value();
        }
        else if (key == "--config")
            (void)value();
        else if (key == "--state")
            o.state = value();
        else if (key == "--save-config")
            o.save_launch = true;
        else if (key == "--character")
            o.character = value();
        else if (key == "--background-name")
            o.background_name = value();
        else if (key == "--no-save")
            o.no_save = true;
        else if (key == "--fit")
            o.fit = true;
        else if (key == "--mute")
            o.mute = true;
        else if (key == "--transparent")
            o.transparent = true;
        else if (key == "--show-touch-regions")
            o.show_touch_regions = true;
        else if (key == "--backend")
        {
            const auto backend = graphics_backend(value());
            if (!backend)
                throw std::runtime_error("invalid --backend");
            o.backend = *backend;
        }
        else if (key == "--scale")
        {
            o.scale = std::stof(value());
            o.scale_set = true;
        }
        else if (key == "--origin-x")
        {
            o.origin.x = std::stof(value());
            o.origin_x_set = true;
        }
        else if (key == "--origin-y")
        {
            o.origin.y = std::stof(value());
            o.origin_y_set = true;
        }
        else if (key == "--width")
            o.width = std::stoi(value());
        else if (key == "--height")
            o.height = std::stoi(value());
        else if (key == "--check-window")
            o.check_window = value();
        else if (key == "--capture")
            o.capture = value();
        else if (key == "--capture-ui")
            o.capture_ui = value();
        else if (key == "--ui-open")
            o.ui_open = true;
        else if (key == "--ui-drawer")
            o.ui_drawer = std::stoi(value());
        else if (key == "--steps")
            o.steps = std::stoi(value());
        else if (key == "--fps")
        {
            const auto text = value();
            std::size_t consumed = 0;
            o.fps = std::stoi(text, &consumed);
            if (consumed != text.size())
                throw std::runtime_error("--fps requires an integer in 5..240");
        }
        else if (key == "--measure-frames")
            o.measure = std::stoi(value());
        else if (key == "--reaction")
            o.reaction = value();
        else if (key == "--seed")
        {
            const auto text = value();
            std::size_t consumed = 0;
            const auto number = std::stoull(text, &consumed);
            if (consumed != text.size() || text.front() == '-' || number > 0xffffffffULL)
                throw std::runtime_error("seed requires unsigned 32-bit integer");
            o.seed = static_cast<std::uint32_t>(number);
        }
        else if (key == "--help")
        {
            std::puts(
                "nekomote_player --assets <dir> [--character name] [--background-name name]\n"
                "  [--gpu pci:dddd:bb:dd.f] [--list-gpus] (this process only)\n"
                "  [--config launch.json] [--state panel.json] [--save-config]\n"
                "  Saved launch settings load first; explicit arguments override them.\n"
                "  --save-config writes launch settings and exits without opening a window.\n"
                "  Panel changes save automatically; assets have no default location.\n"
                "  [--no-save] [--mute] [--fit] [--scale 1] [--origin-x 0 --origin-y 400]\n"
                "  [--width 800 --height 1080] [--fps 60] [--seed 1]\n"
                "  [--backend opengl|opengl33|gles3|opengl2|gles2|vulkan] (default opengl; Vulkan "
                "requires enabled build)\n"
                "Or: nekomote_player --model model.nkm --session session.nks.json\n"
                "  [--background image.png] [--mute] [--fit] [--scale 1] [--origin-x 0 --origin-y "
                "400]\n"
                "  [--width 800 --height 1080] [--fps 60] [--seed 1] [--reaction label]\n"
                "  [--capture output.png --steps N --mute --transparent] [--measure-frames N]\n"
                "  [--capture-ui output.png --steps N --mute --ui-open --ui-drawer N]\n"
                "  Diagnostic: --check-window output-directory --mute (no OS input injection)\n"
                "  Diagnostic: --show-touch-regions (colors cycle in authored priority order); "
                "also included in captures.\n"
                "Assets mode keys: Tab/1-9 switch character, B/N switch background, C clear "
                "background.\n"
                "Mouse: gaze; left short release: touch; left hold 300ms: drag; wheel: zoom.\n"
                "Space: pause/resume; F: fit whole model; R: reset; Escape: close. Pointer is "
                "local to this window.");
            return std::nullopt;
        }
        else
            throw std::runtime_error("unknown option " + key);
    }
    if (o.list_gpus)
        return o;
    if (o.save_launch && !o.gpu.empty())
        throw std::runtime_error("--gpu is process-only and cannot be combined with --save-config");
    if (!o.capture_ui.empty())
    {
        o.capture = o.capture_ui;
    }
    if (!o.assets.empty() && (!o.model.empty() || !o.session.empty()))
        throw std::runtime_error("--assets and --model/--session are mutually exclusive");
    if (fs::weakly_canonical(fs::absolute(o.state)) == fs::weakly_canonical(o.launch->path()))
        throw std::runtime_error("launch configuration and panel state must use different files");
#if !defined(NEKOMOTE_HAS_VULKAN)
    if (o.vulkan())
        throw std::runtime_error("Vulkan backend is not enabled in this build");
#endif
    if (o.assets.empty() && (o.model.empty() || (!o.save_launch && o.session.empty())))
        throw std::runtime_error("--assets or (--model and --session) required; see --help");
    if (o.width < 64 || o.width > 8192 || o.height < 64 || o.height > 8192 || o.steps < 0 ||
        o.steps > 100000 || (o.fps != 0 && (o.fps < 5 || o.fps > 240)) || o.measure < 0 ||
        o.measure > 1000000 || !std::isfinite(o.scale) || o.scale <= 0 ||
        !std::isfinite(o.origin.x) || !std::isfinite(o.origin.y))
        throw std::runtime_error(
            "invalid dimensions, FPS (5..240), step count, measurement count or placement");
    if (o.save_launch &&
        (o.no_save || !o.capture.empty() || !o.check_window.empty() || o.measure || o.steps ||
         o.ui_open || o.ui_drawer != -1 || o.show_touch_regions || o.mute || o.fit || o.scale_set ||
         o.origin_x_set || o.origin_y_set || o.fps || o.transparent || !o.background.empty() ||
         !o.character.empty() || !o.background_name.empty() || !o.reaction.empty()))
        throw std::runtime_error("--save-config accepts launch settings only");
    if (!o.capture.empty() && (!o.mute || o.measure != 0))
        throw std::runtime_error(
            "fixed-step screenshot requires --mute and excludes presentation measurement");
    if (!o.check_window.empty() && (!o.mute || o.measure || !o.capture.empty()))
        throw std::runtime_error("--check-window requires --mute and excludes capture/measurement");
    if (o.capture.empty() && o.steps != 0)
        throw std::runtime_error("--steps requires --capture");
    if (o.show_touch_regions && o.measure != 0)
        throw std::runtime_error("touch-region diagnostics exclude performance measurement");
    return o;
}
std::string_view geometry_error_name(runtime::GeometryError error) noexcept
{
    switch (error)
    {
        case runtime::GeometryError::None:
            return "None";
        case runtime::GeometryError::InvalidParameter:
            return "InvalidParameter";
        case runtime::GeometryError::NonfiniteParameter:
            return "NonfiniteParameter";
        case runtime::GeometryError::UnsupportedClamp:
            return "UnsupportedClamp";
        case runtime::GeometryError::UnsupportedDiscretization:
            return "UnsupportedDiscretization";
        case runtime::GeometryError::UnsupportedTransform:
            return "UnsupportedTransform";
        case runtime::GeometryError::UnsupportedCombination:
            return "UnsupportedCombination";
        case runtime::GeometryError::UnsupportedTessellation:
            return "UnsupportedTessellation";
        case runtime::GeometryError::UnsupportedMask:
            return "UnsupportedMask";
        case runtime::GeometryError::InvalidLocator:
            return "InvalidLocator";
        case runtime::GeometryError::InvalidScale:
            return "InvalidScale";
    }
    return "Unknown";
}
void check(application::SessionStatus status, const application::SessionProgram* program = nullptr,
           std::string_view character = {})
{
    if (status)
        return;
    std::string message = "session failure " + std::to_string(static_cast<int>(status.error)) +
                          "/" + std::to_string(static_cast<int>(status.playback.error));
    if (!character.empty())
        message += "; character='" + std::string(character) + "'";
    if (status.playback.error == runtime::PlaybackError::Geometry)
    {
        const auto& geometry = status.playback.geometry;
        message += "; geometry=" + std::string(geometry_error_name(geometry.error));
        if (program)
            message += "; node='" +
                       std::string(program->playback().scene().node_label(geometry.node)) + "'";
        if (geometry.error == runtime::GeometryError::UnsupportedTransform)
            message += "; selected model uses unimplemented or unverified rendering semantics "
                       "(e.g. inheritance, bm or attr); select another model with --character";
    }
    throw std::runtime_error(message);
}
struct Glfw
{
    Glfw()
    {
        glfwSetErrorCallback([](int code, const char* text)
                             { std::fprintf(stderr, "GLFW %d: %s\n", code, text); });
        if (!glfwInit())
            throw std::runtime_error("GLFW initialization failed");
        std::fprintf(stderr, "Window platform=%s\n",
                     glfwGetPlatform() == GLFW_PLATFORM_WAYLAND ? "wayland" : "x11");
    }
    ~Glfw()
    {
        glfwTerminate();
    }
};
struct DestroyWindow
{
    void operator()(GLFWwindow* w) const noexcept
    {
        glfwDestroyWindow(w);
    }
};

struct GpuHolder
{
    std::unique_ptr<player::BackendRenderer> renderer;
    std::unique_ptr<player::BackendRenderer> previous_renderer;
    std::unique_ptr<player::BackendRenderer> background_renderer;
    std::unique_ptr<audio::Device> device;
    std::shared_ptr<const model::AudioBank> audio_clips;
    TextureId current_background_id{0};
    fs::path current_background_path;
    int background_width{0}, background_height{0};
};

void finish_candidate_gpu(GpuHolder& gpu, const application::CandidateCpu& candidate,
                          const player::BackendRenderer* resource_source, GraphicsBackend backend
#if defined(NEKOMOTE_HAS_VULKAN)
                          ,
                          const nekomote::render_vk::DeviceContext* vk_ctx = nullptr
#endif
)
{
    if (resource_source)
        gpu.renderer = std::make_unique<player::BackendRenderer>(resource_source->create_peer());
    else
    {
        gpu.renderer = std::make_unique<player::BackendRenderer>(backend
#if defined(NEKOMOTE_HAS_VULKAN)
                                                                 ,
                                                                 vk_ctx
#endif
        );
    }
    std::printf("%s\n", gpu.renderer->diagnostics().c_str());
    const auto& scene = candidate.program->playback().scene();
    const auto capacity = scene.frame_capacity();
    gpu.renderer->reserve({capacity.vertices, capacity.indices, capacity.commands,
                           scene.textures().size(), capacity.mask_commands, capacity.masks});
    for (const auto& [id, image, region] : candidate.textures)
        gpu.renderer->upload_texture(id, image, region);
}

std::unique_ptr<audio::Device> create_audio_device(std::shared_ptr<const model::AudioBank> clips)
{
    return std::make_unique<audio::Device>(std::move(clips));
}

struct GpuCandidate
{
    GpuHolder gpu;
    enum class BackgroundOwnership
    {
        Prepared,
        RetainCurrent
    };
    BackgroundOwnership background{BackgroundOwnership::Prepared};
};

// Prepare every fallible device operation against a private candidate. The
// caller must finish any recorded/submitted frame before replacing current GPU
// owners, then commit the CPU candidate and these ready resources together.
GpuCandidate prepare_candidate_gpu(application::CandidateCpu& candidate, const GpuHolder& current,
                                   const fs::path& background, int width, int height,
                                   GraphicsBackend backend, application::AudioMode audio_mode
#if defined(NEKOMOTE_HAS_VULKAN)
                                   ,
                                   const nekomote::render_vk::DeviceContext* vk_ctx = nullptr
#endif
)
{
    GpuCandidate result;
    finish_candidate_gpu(result.gpu, candidate, current.renderer.get(), backend
#if defined(NEKOMOTE_HAS_VULKAN)
                         ,
                         vk_ctx
#endif
    );
    check(candidate.instance->set_output_size(std::max(width, 1), std::max(height, 1)),
          candidate.program.get(), candidate.name);
    if (!background.empty())
    {
        TextureId id = current.current_background_id;
        if (current.background_renderer && background == current.current_background_path)
        {
            result.background = GpuCandidate::BackgroundOwnership::RetainCurrent;
            result.gpu.background_width = current.background_width;
            result.gpu.background_height = current.background_height;
        }
        else
        {
            auto loaded = asset_io::load_png(background);
            if (!loaded.ok)
                throw std::runtime_error(loaded.error);
            result.gpu.background_renderer =
                std::make_unique<player::BackendRenderer>(result.gpu.renderer->create_peer());
            result.gpu.background_renderer->reserve({8, 12, 2, 2});
            id = TextureId{1};
            result.gpu.background_renderer->upload_texture(id, loaded.image);
            result.gpu.background_width = loaded.image.width;
            result.gpu.background_height = loaded.image.height;
        }
        check(candidate.instance->set_background(id, result.gpu.background_width,
                                                 result.gpu.background_height),
              candidate.program.get(), candidate.name);
        result.gpu.current_background_id = id;
        result.gpu.current_background_path = background;
    }
    check(candidate.instance->prepare_frame(), candidate.program.get(), candidate.name);
    result.gpu.renderer->prepare_centered(candidate.instance->frame(), width, height,
                                          current.renderer ? GroupAlpha::Variable
                                                           : GroupAlpha::Unit);
    if (result.gpu.background_renderer)
        result.gpu.background_renderer->prepare(candidate.instance->background_frame());
    result.gpu.audio_clips = candidate.audio_clips();
    if (audio_mode == application::AudioMode::Device && result.gpu.audio_clips)
        result.gpu.device = create_audio_device(result.gpu.audio_clips);
    return result;
}

void commit_candidate_gpu(GpuHolder& current, GpuCandidate ready) noexcept
{
    if (ready.background == GpuCandidate::BackgroundOwnership::RetainCurrent)
        ready.gpu.background_renderer = std::move(current.background_renderer);
    ready.gpu.previous_renderer = std::move(current.renderer);
    current = std::move(ready.gpu);
}

void apply_background_gpu(GpuHolder& gpu, const fs::path& bg_path, double fade_duration,
                          int bg_index, application::WallpaperController& controller)
{
    auto new_image = asset_io::load_png(bg_path);
    if (!new_image.ok)
        throw std::runtime_error(new_image.error);
    const bool fade = controller.has_background() && fade_duration > 0;
    auto ready_path = bg_path;
    auto renderer = std::make_unique<player::BackendRenderer>(gpu.renderer->create_peer());
    renderer->reserve({8, 12, 2, 2});
    const TextureId old_id{1}, new_id{fade ? 2U : 1U};
    if (fade)
        renderer->retain_texture(*gpu.background_renderer, gpu.current_background_id, old_id);
    renderer->upload_texture(new_id, new_image.image);
    // CPU confirmation cannot discover an unsupported texture after this point.
    controller.confirm_background(bg_index, old_id, new_id, new_image.image.width,
                                  new_image.image.height, fade ? fade_duration : 0);
    gpu.background_renderer = std::move(renderer);
    gpu.current_background_id = new_id;
    gpu.current_background_path = std::move(ready_path);
    gpu.background_width = new_image.image.width;
    gpu.background_height = new_image.image.height;
}

struct Surface
{
    application::WallpaperController* controller;
    int logical_width{}, logical_height{}, framebuffer_width{}, framebuffer_height{};
    bool paused{false}, minimized{false}, output_unavailable{false};
    bool presentation_dirty{true};
    bool surface_invalidated{true};
    ui::Context* ui_context{nullptr};
    const ui::IconState* ui_icon{nullptr};
    const ui::SidebarState* ui_sidebar{nullptr};
    bool volume_dragging{false};
    bool captures_mouse() const noexcept
    {
        return ui_context && ui_icon && ui_sidebar &&
               (ui_context->eval_captures_mouse(*ui_icon, *ui_sidebar) ||
                (volume_dragging && ui_context->mouse_down()));
    }
    void cancel_volume_drag() noexcept
    {
        volume_dragging = false;
        if (ui_context)
            ui_context->cancel_pointer_input();
    }
    void set_paused(bool value) noexcept
    {
        paused = value;
        if (value)
            cancel_volume_drag();
        presentation_dirty = true;
        controller->set_paused(value);
    }
    void set_minimized(bool value) noexcept
    {
        minimized = value;
        if (value)
            cancel_volume_drag();
        surface_invalidated = true;
        presentation_dirty = true;
        controller->set_minimized(value);
    }
    void set_output_unavailable(bool value) noexcept
    {
        output_unavailable = value;
        if (value)
            cancel_volume_drag();
        surface_invalidated = true;
        presentation_dirty = true;
        controller->set_output_unavailable(value);
    }
    Vec2 point(double x, double y) const noexcept
    {
        return {static_cast<float>(logical_width > 0 ? x * framebuffer_width / logical_width -
                                                           framebuffer_width * .5
                                                     : 0),
                static_cast<float>(logical_height > 0 ? y * framebuffer_height / logical_height -
                                                            framebuffer_height * .5
                                                      : 0)};
    }
    static Surface& get(GLFWwindow* w) noexcept
    {
        return *static_cast<Surface*>(glfwGetWindowUserPointer(w));
    }
    static void window_size(GLFWwindow* w, int width, int height) noexcept
    {
        auto& s = get(w);
        s.logical_width = width;
        s.logical_height = height;
    }
    static void framebuffer_size(GLFWwindow* w, int width, int height) noexcept
    {
        auto& s = get(w);
        s.framebuffer_width = width;
        s.framebuffer_height = height;
        s.surface_invalidated = true;
        s.presentation_dirty = true;
    }
    static void refresh(GLFWwindow* w) noexcept
    {
        get(w).presentation_dirty = true;
        get(w).surface_invalidated = true;
    }
    static void move(GLFWwindow* w, double x, double y) noexcept
    {
        auto& s = get(w);
        s.presentation_dirty = true;
        const auto p = s.point(x, y);
        if (s.ui_context)
            s.ui_context->mouse_move(x, y);
        if (s.captures_mouse())
        {
            s.controller->pointer_leave();
            return;
        }
        s.controller->pointer_move(p);
    }
    static void enter(GLFWwindow* w, int entered) noexcept
    {
        auto& s = get(w);
        s.presentation_dirty = true;
        double x = 0, y = 0;
        glfwGetCursorPos(w, &x, &y);
        if (entered)
        {
            auto p = s.point(x, y);
            s.controller->pointer_enter(p);
        }
        else
        {
            s.controller->pointer_leave();
        }
    }
    static void button(GLFWwindow* w, int button, int action, int) noexcept
    {
        auto& s = get(w);
        s.presentation_dirty = true;
        double x = 0, y = 0;
        glfwGetCursorPos(w, &x, &y);
        if (s.ui_context)
        {
            s.ui_context->mouse_move(x, y);
            s.ui_context->mouse_button(button, action);
        }
        if (s.captures_mouse() || s.paused || s.minimized)
        {
            s.controller->cancel_pointer_gesture();
            return;
        }
        if (button == GLFW_MOUSE_BUTTON_LEFT)
        {
            if (action == GLFW_PRESS)
                s.controller->pointer_press(s.point(x, y));
            else if (action == GLFW_RELEASE)
                s.controller->pointer_release(s.point(x, y));
        }
    }
    static void scroll(GLFWwindow* w, double, double amount) noexcept
    {
        auto& s = get(w);
        s.presentation_dirty = true;
        if (s.ui_context)
        {
            s.ui_context->mouse_scroll(amount);
            if (s.captures_mouse())
                return;
        }
        double x = 0, y = 0;
        glfwGetCursorPos(w, &x, &y);
        const auto p = s.point(x, y);
        s.controller->zoom_at(p, amount);
    }
    static void iconify(GLFWwindow* w, int minimized) noexcept
    {
        auto& s = get(w);
        s.set_minimized(minimized != 0);
    }
    void fit() noexcept
    {
        presentation_dirty = true;
        controller->fit_to_output(framebuffer_width, framebuffer_height);
    }
    static void key(GLFWwindow* w, int key, int, int action, int) noexcept
    {
        if (action != GLFW_PRESS)
            return;
        auto& s = get(w);
        s.presentation_dirty = true;
        if (key == GLFW_KEY_ESCAPE)
            glfwSetWindowShouldClose(w, GLFW_TRUE);
        else if (key == GLFW_KEY_SPACE)
        {
            s.set_paused(!s.paused);
        }
        else if (key == GLFW_KEY_F)
            s.fit();
        else if (key == GLFW_KEY_R)
        {
            s.controller->reset();
        }
    }
};

bool try_switch_sync(application::WallpaperController& controller, GpuHolder& gpu,
                     const application::CharacterEntry& entry,
                     const application::ControllerConfig& cfg, const fs::path& background,
                     GLFWwindow* window, GraphicsBackend backend
#if defined(NEKOMOTE_HAS_VULKAN)
                     ,
                     const nekomote::render_vk::DeviceContext* vk_ctx = nullptr
#endif
)
{
    auto candidate = controller.load_candidate(entry, cfg);
    if (!candidate.ok)
    {
        std::fprintf(stderr, "Cannot switch to %s: %s; current session retained\n",
                     entry.name.c_str(), candidate.error.c_str());
        return false;
    }
    int width = 0, height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    std::optional<GpuCandidate> ready;
    try
    {
        ready.emplace(prepare_candidate_gpu(candidate, gpu, background, width, height, backend,
                                            cfg.audio
#if defined(NEKOMOTE_HAS_VULKAN)
                                            ,
                                            vk_ctx
#endif
                                            ));
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Cannot switch to %s: %s; current session retained\n",
                     entry.name.c_str(), error.what());
        return false;
    }
    // This diagnostic reloads the current background. Its active phase can
    // differ from the first image listed in the catalog.
    const int background_index = controller.current_background_index();
    controller.install_candidate_sync(std::move(candidate));
    commit_candidate_gpu(gpu, std::move(*ready));
    controller.set_output_size(std::max(width, 1), std::max(height, 1));
    if (!background.empty())
        controller.confirm_background(background_index, gpu.current_background_id,
                                      gpu.current_background_id, gpu.background_width,
                                      gpu.background_height, 0);
    return true;
}

int run(int argc, char** argv)
{
    auto parsed = options(argc, argv);
    if (!parsed)
        return 0;
    auto o = std::move(*parsed);
    if (o.list_gpus)
    {
        host_gpu::list_gpus();
        return 0;
    }
    if (o.save_launch)
    {
        auto saved = o.launch->values();
        saved.assets_dir = o.assets.string();
        saved.model_path = o.model.string();
        saved.session_path = o.session.string();
        saved.state_path = o.state.string();
        saved.backend = backend_name(o.backend);
        saved.width = static_cast<std::uint32_t>(o.width);
        saved.height = static_cast<std::uint32_t>(o.height);
        o.launch->save(std::move(saved));
        std::printf("Saved launch configuration: %s\n", o.launch->path().c_str());
        return 0;
    }
    const bool assets_mode = !o.assets.empty();
    application::WallpaperController controller;
    application::ControllerConfig controller_cfg;
    controller_cfg.seed = o.seed;
    controller_cfg.mute = o.mute;
    controller_cfg.origin = o.origin;
    controller_cfg.scale = o.scale;
    controller_cfg.pointer = application::PointerScope::LocalSurface;
    controller_cfg.audio =
        o.mute ? application::AudioMode::Disabled : application::AudioMode::Device;
    controller.set_no_save(o.no_save);
    if (assets_mode)
    {
        if (!controller.scan_assets(o.assets))
            throw std::runtime_error("no characters found in " + o.assets.string());
        const auto& catalog = controller.catalog();
        std::printf("Found %zu characters, %zu backgrounds\n", catalog.characters.size(),
                    catalog.backgrounds.size());
        for (const auto& c : catalog.characters)
            std::printf("  character: %s\n", c.name.c_str());
        for (const auto& b : catalog.backgrounds)
            std::printf("  background: %s\n", b.name.c_str());
        controller.load_config(o.state);
        auto& config = controller.config();
        if (!o.mute)
        {
            o.mute = config.mute;
            controller_cfg.mute = o.mute;
            controller_cfg.audio =
                o.mute ? application::AudioMode::Disabled : application::AudioMode::Device;
        }
        if (!o.character.empty())
        {
            if (config.character != o.character)
                config.transform_saved = false;
            config.character = o.character;
        }
        if (!o.background_name.empty())
            config.background = o.background_name;
        if (config.character.empty())
            config.character = catalog.characters.front().name;
        config.fit = true;
        if (o.fit)
            config.transform_saved = false;
        if (o.origin_x_set)
            controller_cfg.origin.x = o.origin.x;
        if (o.origin_y_set)
            controller_cfg.origin.y = o.origin.y;
        if (o.scale_set)
            controller_cfg.scale = o.scale;
        if (!o.no_save)
        {
            if (!config.transform_saved || o.scale_set || o.fit)
                config.scale = controller_cfg.scale;
            if (!config.transform_saved || o.origin_x_set || o.fit)
                config.origin_x = controller_cfg.origin.x;
            if (!config.transform_saved || o.origin_y_set || o.fit)
                config.origin_y = controller_cfg.origin.y;
            config.fit = o.fit || config.fit;
        }
    }
    if (!o.vulkan())
        host_gpu::prepare_opengl(o.gpu, host_gpu::GlPlatform::Egl);
    Glfw glfw;
    std::unique_ptr<GLFWwindow, DestroyWindow> window;
#if defined(NEKOMOTE_HAS_VULKAN)
    std::unique_ptr<player::VkHost> vk_host;
    nekomote::render_vk::DeviceContext vk_ctx;
    const nekomote::render_vk::DeviceContext* vk_ctx_ptr = nullptr;
#endif
    if (o.vulkan())
    {
#if defined(NEKOMOTE_HAS_VULKAN)
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, o.capture.empty() ? GLFW_TRUE : GLFW_FALSE);
        glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
        glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
        window.reset(glfwCreateWindow(o.width, o.height, "NekoMote", nullptr, nullptr));
        if (!window)
            throw std::runtime_error("Vulkan window creation failed");
        auto presentation = player::PresentationPolicy::Synchronized;
        if (o.measure != 0)
            presentation = player::PresentationPolicy::ApplicationPacedMeasurement;
        else if (!o.check_window.empty())
            presentation = player::PresentationPolicy::SynchronizedCapture;
        vk_host = std::make_unique<player::VkHost>(presentation);
        std::uint32_t glfw_ext_count = 0;
        const char** glfw_exts = glfwGetRequiredInstanceExtensions(&glfw_ext_count);
        if (!glfw_exts || glfw_ext_count == 0)
            throw std::runtime_error("GLFW returned no Vulkan instance extensions");
        std::vector<const char*> required_exts(glfw_exts, glfw_exts + glfw_ext_count);
        const auto* validation = std::getenv("NEKOMOTE_VK_VALIDATION");
        vk_host->create_instance(required_exts, validation && std::strcmp(validation, "1") == 0
                                                    ? player::ValidationPolicy::Required
                                                    : player::kDefaultValidationPolicy);
        VkSurfaceKHR surface;
        if (glfwCreateWindowSurface(vk_host->instance(), window.get(), nullptr, &surface) !=
            VK_SUCCESS)
            throw std::runtime_error("failed to create Vulkan surface");
        vk_host->select_physical_device(surface, o.gpu.empty() ? nullptr : o.gpu.c_str());
        vk_host->create_device();
        vk_ctx = vk_host->context();
        vk_ctx_ptr = &vk_ctx;
#else
        throw std::runtime_error(
            "Vulkan backend not built; reconfigure with NEKOMOTE_BUILD_VULKAN=ON");
#endif
    }
    else
    {
        glfwWindowHint(GLFW_VISIBLE, o.capture.empty() ? GLFW_TRUE : GLFW_FALSE);
        glfwWindowHint(GLFW_ALPHA_BITS, 8);
        if (!o.check_window.empty() || o.measure != 0)
        {
            glfwWindowHint(GLFW_FOCUSED, GLFW_FALSE);
            glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
        }
        window.reset(host_gpu::create_gl_window(o.backend, o.width, o.height, "NekoMote"));
        glfwMakeContextCurrent(window.get());
        host_gpu::verify_opengl(o.gpu, glfwGetProcAddress, eglGetCurrentDisplay());
        // Measurement uses the explicit application FPS budget. On some EGL
        // hosts an unfocused window's vblank wait stalls independently of work.
        glfwSwapInterval(o.capture.empty() && o.check_window.empty() && o.measure == 0 ? 1 : 0);
    }

    GpuHolder gpu;
    application::CandidateCpu candidate;
    // The owned-window check reloads its initial character before it tests
    // catalog switches. A directly supplied model has no catalog index.
    application::CharacterEntry check_entry;
    if (assets_mode)
    {
        const auto& catalog = controller.catalog();
        const auto* initial = catalog.find_character(controller.config().character);
        if (!initial)
            initial = &catalog.characters.front();
        int initial_index = static_cast<int>(initial - catalog.characters.data());
        candidate = controller.load_initial(initial_index, controller_cfg);
        if (!o.check_window.empty())
            check_entry = *initial;
    }
    else
    {
        application::CharacterEntry temp_entry{o.model.stem().string(), o.model, o.session,
                                               o.model.parent_path()};
        candidate = controller.load_initial(temp_entry, controller_cfg);
        if (!o.check_window.empty())
            check_entry = std::move(temp_entry);
    }
    if (!candidate.ok)
        throw std::runtime_error(candidate.error);
    finish_candidate_gpu(gpu, candidate, nullptr, o.backend
#if defined(NEKOMOTE_HAS_VULKAN)
                         ,
                         vk_ctx_ptr
#endif
    );
    gpu.audio_clips = candidate.audio_clips();
    if (controller_cfg.audio == application::AudioMode::Device && gpu.audio_clips)
        gpu.device = create_audio_device(gpu.audio_clips);
    controller.install_initial(std::move(candidate));
    std::unique_ptr<player::TouchOverlay> touch_overlay;
    if (o.show_touch_regions)
        touch_overlay = std::make_unique<player::TouchOverlay>(o.backend
#if defined(NEKOMOTE_HAS_VULKAN)
                                                               ,
                                                               vk_ctx_ptr
#endif
        );
    if (!o.reaction.empty())
        check(controller.current_instance()->react(
            controller.current_program()->find_reaction(o.reaction)));
    if (!o.background.empty())
    {
        auto new_image = asset_io::load_png(o.background);
        if (!new_image.ok)
            throw std::runtime_error(new_image.error);
        gpu.background_renderer =
            std::make_unique<player::BackendRenderer>(gpu.renderer->create_peer());
        gpu.background_renderer->reserve({8, 12, 2, 2});
        const TextureId id{1};
        gpu.background_renderer->upload_texture(id, new_image.image);
        controller.confirm_background(-1, id, id, new_image.image.width, new_image.image.height, 0);
        gpu.current_background_id = id;
        gpu.current_background_path = o.background;
        gpu.background_width = new_image.image.width;
        gpu.background_height = new_image.image.height;
    }
    else if (assets_mode && !controller.config().background.empty())
    {
        const auto& catalog = controller.catalog();
        const auto* bg = catalog.find_background(controller.config().background);
        if (bg)
        {
            int bg_index = static_cast<int>(bg - catalog.backgrounds.data());
            apply_background_gpu(gpu, controller.background_path(bg_index), 0, bg_index,
                                 controller);
        }
    }
    Surface surface{&controller};
    const EGLDisplay display = o.vulkan() ? EGL_NO_DISPLAY : eglGetCurrentDisplay();
    const bool retained_gl =
        !touch_overlay && o.capture.empty() && host_gpu::supports_buffer_age(display);
    render::SurfaceHistory gl_history;
    // On X11 these two synchronous queries each require a round trip. Track
    // logical and pixel dimensions separately, including scale-only changes.
    glfwSetWindowUserPointer(window.get(), &surface);
    glfwSetWindowSizeCallback(window.get(), Surface::window_size);
    glfwSetFramebufferSizeCallback(window.get(), Surface::framebuffer_size);
    glfwGetWindowSize(window.get(), &surface.logical_width, &surface.logical_height);
    glfwGetFramebufferSize(window.get(), &surface.framebuffer_width, &surface.framebuffer_height);
    player::BackendUiRenderer ui_renderer;
    ui::Context ui_context;
    ui::FpsOverlay fps_overlay;
    ui::IconState ui_icon{};
    ui::SidebarState ui_sidebar{};
    if (o.ui_open)
    {
        ui_sidebar.open = true;
        ui_sidebar.animation = 1.0f;
        ui_sidebar.expanded_drawer = o.ui_drawer;
    }
    std::uint32_t ui_icon_texture = 0;
    bool ui_ready = false;
    if (assets_mode)
    {
        if (!ui_renderer.init(o.backend, surface.framebuffer_width, surface.framebuffer_height
#if defined(NEKOMOTE_HAS_VULKAN)
                              ,
                              vk_ctx_ptr
#endif
                              ))
            throw std::runtime_error("wallpaper UI initialization failed");
        if (!ui_renderer.init_font("", 36))
        {
            const auto* font = ui_renderer.font();
            const auto detail = font && !font->last_error().empty()
                                    ? font->last_error()
                                    : "GPU font atlas creation failed";
            throw std::runtime_error("wallpaper UI font initialization failed: " + detail);
        }
        if (!ui::prepare_menu_text(*ui_renderer.font(), controller.catalog()))
            throw std::runtime_error("wallpaper UI text preparation failed: " +
                                     ui_renderer.font()->last_error());
        ui_context.init(ui_renderer.painter());
        const auto icon_path = o.assets / "icons" / "toggle.png";
        if (std::filesystem::exists(icon_path))
        {
            auto image = asset_io::load_png(icon_path);
            if (!image.ok)
                throw std::runtime_error(image.error);
            ui_icon_texture = ui_renderer.upload_icon(image.image);
            if (!ui_icon_texture)
                throw std::runtime_error("wallpaper UI icon upload failed: " + icon_path.string());
        }
        if (controller.config().icon_position_saved)
        {
            ui_icon.x = controller.config().icon_x;
            ui_icon.y = controller.config().icon_y;
            ui_icon.initialized = true;
        }
        else
        {
            ui_icon.x = static_cast<float>(surface.framebuffer_width) - 60;
            ui_icon.y = 16;
        }
        if (controller.config().sidebar_position_saved && controller.config().sidebar_free)
        {
            ui_sidebar.x = controller.config().sidebar_x;
            ui_sidebar.y = controller.config().sidebar_y;
            ui_sidebar.is_free = true;
        }
        ui_ready = true;
        surface.ui_context = &ui_context;
        surface.ui_icon = &ui_icon;
        surface.ui_sidebar = &ui_sidebar;
    }
    controller.set_output_size(surface.framebuffer_width, surface.framebuffer_height);
    if (o.fit && !assets_mode)
    {
        controller.prepare_frame();
        surface.fit();
        check(controller.last_error());
    }
    std::printf("NekoMote: local pointer=%s, touch=%s, audio=%s\n",
                controller.current_program()->gaze_available() ? "available" : "unavailable",
                controller.current_program()->touch_available() ? "available" : "unavailable",
                o.mute ? "disabled" : "device");
    if (assets_mode)
        std::printf("Character: %s | Background: %s | Tab/1-9: switch char | B/N: switch bg | C: "
                    "clear bg\n",
                    controller.current_character_name().c_str(),
                    controller.has_background() ? controller.config().background.c_str() : "none");

    std::vector<double> times(static_cast<std::size_t>(o.measure));
    std::vector<double> cadence(static_cast<std::size_t>(o.measure));
    Clock::time_point measure_begin{}, previous_completion{};
    float maximum_audio_rms = 0;
    std::size_t measured = 0;
    int warmup = 120, last_width = 0, last_height = 0;
#if defined(NEKOMOTE_HAS_VULKAN)
    player::VkCompletionGuard completion_guard{vk_host.get()};
#endif
    const auto capture_frame = [&](int width, int height)
    {
#if defined(NEKOMOTE_HAS_VULKAN)
        if (vk_host)
            return vk_host->capture(width, height);
#endif
        return gpu.renderer->capture(width, height);
    };
    auto previous = Clock::now();
    bool captured = false;
    int check_frame = 0;
    std::vector<std::uint8_t> paused_pixels;
    auto restore_at = Clock::time_point::max();
    bool window_check_passed = false;
    auto resize_deadline = Clock::time_point::min();
    std::optional<Clock::time_point> async_check;
    int checked_character = -1, checked_background = -1;
    if (!o.check_window.empty())
        fs::create_directories(o.check_window);
    if (!o.capture.empty())
        for (int i = 0; i < o.steps; ++i)
            check(controller.current_instance()->advance(1.0 / 60));
    int current_fps_limit = o.fps > 0 ? o.fps : controller.config().fps;
    if (o.capture.empty())
    {
        glfwSetWindowRefreshCallback(window.get(), Surface::refresh);
        glfwSetCursorPosCallback(window.get(), Surface::move);
        glfwSetCursorEnterCallback(window.get(), Surface::enter);
        glfwSetMouseButtonCallback(window.get(), Surface::button);
        glfwSetScrollCallback(window.get(), Surface::scroll);
        glfwSetWindowIconifyCallback(window.get(), Surface::iconify);
    }
    if (assets_mode && o.capture.empty())
    {
        glfwSetKeyCallback(
            window.get(),
            [](GLFWwindow* w, int key, int, int action, int)
            {
                if (action != GLFW_PRESS)
                    return;
                auto& s = Surface::get(w);
                if (key == GLFW_KEY_ESCAPE)
                    glfwSetWindowShouldClose(w, GLFW_TRUE);
                else if (key == GLFW_KEY_SPACE)
                    s.set_paused(!s.paused);
                else if (key == GLFW_KEY_F)
                    s.fit();
                else if (key == GLFW_KEY_R)
                    s.controller->reset();
                else if (key == GLFW_KEY_TAB)
                {
                    const int count = static_cast<int>(s.controller->catalog().characters.size());
                    if (count > 0)
                    {
                        int next = (s.controller->current_character_index() + 1) % count;
                        s.controller->request_switch_character(next);
                    }
                }
                else if (key == GLFW_KEY_B || key == GLFW_KEY_N)
                {
                    const int count = static_cast<int>(s.controller->catalog().backgrounds.size());
                    if (count > 0)
                    {
                        int cur = s.controller->current_background_index();
                        int next = (cur < 0 ? 0 : (cur + 1) % count);
                        s.controller->request_switch_background(next);
                    }
                }
                else if (key == GLFW_KEY_C)
                    s.controller->request_clear_background();
                else if (key >= GLFW_KEY_1 && key <= GLFW_KEY_9)
                {
                    const int index = key - GLFW_KEY_1;
                    const int count = static_cast<int>(s.controller->catalog().characters.size());
                    if (index < count)
                        s.controller->request_switch_character(index);
                }
            });
    }
    else if (o.capture.empty())
    {
        glfwSetKeyCallback(window.get(), Surface::key);
    }
    const auto limit_frame = [&](Clock::time_point now)
    {
        if (current_fps_limit > 0)
        {
            const auto deadline = now + std::chrono::duration_cast<Clock::duration>(
                                            std::chrono::duration<double>(1.0 / current_fps_limit));
            while (!glfwWindowShouldClose(window.get()))
            {
                const auto remaining =
                    std::chrono::duration<double>(deadline - Clock::now()).count();
                if (remaining <= 0)
                    break;
                glfwWaitEventsTimeout(remaining);
            }
        }
    };
    while (!glfwWindowShouldClose(window.get()))
    {
#if defined(NEKOMOTE_HAS_VULKAN)
        if (vk_host)
            vk_host->wait_ready();
#endif

        glfwPollEvents();
        if (restore_at != Clock::time_point::max() && Clock::now() >= restore_at)
        {
            if (!surface.minimized)
                throw std::runtime_error("owned-window iconify callback was not delivered");
            glfwRestoreWindow(window.get());
            restore_at = Clock::time_point::max();
        }
        check(controller.last_error());
        if (controller.switch_state() == application::SwitchState::Pending)
        {
            auto candidate_opt = controller.poll_candidate();
            if (candidate_opt)
            {
                surface.presentation_dirty = true;
                if (candidate_opt->ok)
                {
                    fs::path bg_path;
                    const int bg_index = controller.current_background_index();
                    if (bg_index >= 0 &&
                        bg_index < static_cast<int>(controller.catalog().backgrounds.size()))
                        bg_path = controller.background_path(bg_index);
                    const int width = surface.framebuffer_width;
                    const int height = surface.framebuffer_height;
                    std::optional<GpuCandidate> ready;
                    try
                    {
                        ready.emplace(prepare_candidate_gpu(*candidate_opt, gpu, bg_path, width,
                                                            height, o.backend, controller_cfg.audio
#if defined(NEKOMOTE_HAS_VULKAN)
                                                            ,
                                                            vk_ctx_ptr
#endif
                                                            ));
                    }
                    catch (const std::exception& error)
                    {
                        controller.reject_candidate(error.what());
                    }
                    if (ready)
                    {
                        controller.confirm_candidate(std::move(*candidate_opt));
                        commit_candidate_gpu(gpu, std::move(*ready));
                        controller.set_output_size(std::max(width, 1), std::max(height, 1));
                        if (!bg_path.empty())
                            controller.confirm_background(
                                bg_index, gpu.current_background_id, gpu.current_background_id,
                                gpu.background_width, gpu.background_height, 0);
                        if (controller.config().fit)
                        {
                            controller.prepare_frame();
                            controller.fit_to_output(width, height);
                        }
                        controller.set_paused(surface.paused);
                        controller.set_minimized(surface.minimized);
                        controller.set_output_unavailable(surface.output_unavailable);
                        last_width = 0;
                        previous = Clock::now();
                        std::printf("Character: %s | Background: %s\n",
                                    controller.current_character_name().c_str(),
                                    controller.has_background()
                                        ? controller.config().background.c_str()
                                        : "none");
                    }
                }
                else
                {
                    controller.reject_candidate(candidate_opt->error);
                }
            }
        }
        auto bg_req = controller.poll_background();
        if (bg_req)
        {
            surface.presentation_dirty = true;
            if (bg_req->action == application::BackgroundAction::Switch)
            {
                std::printf(
                    "Switching to background: %s\n",
                    controller.catalog().backgrounds[bg_req->background_index].name.c_str());
                apply_background_gpu(gpu, bg_req->path, bg_req->fade_duration,
                                     bg_req->background_index, controller);
                std::printf("Character: %s | Background: %s\n",
                            controller.current_character_name().c_str(),
                            controller.config().background.c_str());
            }
            else if (bg_req->action == application::BackgroundAction::Clear)
            {
                controller.confirm_background_clear();
                gpu.background_renderer.reset();
                gpu.current_background_id = {};
                gpu.background_width = gpu.background_height = 0;
                gpu.current_background_path.clear();
                std::printf("Background cleared\n");
            }
        }
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration<double>(now - previous).count();
        previous = now;
        glfwGetFramebufferSize(window.get(), &surface.framebuffer_width,
                               &surface.framebuffer_height);
        const int w = surface.framebuffer_width, h = surface.framebuffer_height;
        const bool unavailable = w <= 0 || h <= 0;
        if (unavailable != surface.output_unavailable)
        {
            surface.set_output_unavailable(unavailable);
            check(controller.last_error());
        }
        if (w != last_width || h != last_height)
        {
            surface.presentation_dirty = true;
            surface.surface_invalidated = true;
        }
        while (const auto audio_command = controller.pop_audio_command())
            if (gpu.device)
                (void)gpu.device->submit(*audio_command);
        if (gpu.device)
        {
            gpu.device->set_volume(o.mute ? 0.0f : controller.config().volume);
            const auto snapshot = gpu.device->snapshot();
            maximum_audio_rms = std::max(maximum_audio_rms, snapshot.rms);
            controller.set_audio_level(snapshot.rms);
        }
        else
            controller.set_audio_level(0);
        const auto begin = Clock::now();
        const bool redraw = o.capture.empty() && controller.advance(elapsed);
        // A fade can end during advance. Retire its GPU resources before the
        // next recording, while all previous submissions are complete.
        if (gpu.previous_renderer && !controller.previous_instance())
            gpu.previous_renderer.reset();
        // Diagnostic capture/check-window paths intentionally keep their exact
        // frame cadence. An interactive paused surface polls async work at 20 Hz
        // but does not prepare or submit another GPU frame until something changes.
        if (surface.paused && o.capture.empty() && o.check_window.empty() &&
            !surface.presentation_dirty)
        {
            glfwWaitEventsTimeout(.05);
            previous = Clock::now();
            continue;
        }
        if (w <= 0 || h <= 0 || surface.minimized)
        {
            glfwWaitEventsTimeout(.1);
            continue;
        }
        check(controller.last_error());
        controller.clear_error();
        // The compositor retains the displayed window. Still poll, advance
        // and pace every tick. Measurements always count actual submissions.
        if (!redraw && !surface.presentation_dirty && !surface.paused && current_fps_limit > 0 &&
            o.measure == 0 && o.capture.empty() && o.check_window.empty() &&
            (!ui_ready || !controller.config().show_fps))
        {
            limit_frame(now);
            continue;
        }
        controller.prepare_frame();
        check(controller.last_error(), controller.current_program(),
              controller.current_character_name());
        const bool in_crossfade =
            controller.switch_state() == application::SwitchState::CrossFade &&
            controller.previous_instance();
        const float fade_alpha = controller.switch_state() == application::SwitchState::Idle
                                     ? 1.f
                                     : controller.fade_alpha();
        gpu.renderer->prepare_centered(controller.current_instance()->frame(), w, h,
                                       fade_alpha == 1.f ? GroupAlpha::Unit : GroupAlpha::Variable);
        if (in_crossfade)
            gpu.previous_renderer->prepare_centered(controller.previous_instance()->frame(), w, h);
        if (w != last_width || h != last_height)
        {
            controller.set_output_size(w, h);
            std::printf("Output %dx%d, model scale %.6f origin (%.3f, %.3f)\n", w, h,
                        static_cast<double>(controller.scale()),
                        static_cast<double>(controller.origin().x),
                        static_cast<double>(controller.origin().y));
            if (ui_ready)
                ui_renderer.resize(w, h);
            last_width = w;
            last_height = h;
        }
        const std::array<float, 4> clear{0, 0, 0, o.transparent ? 0.f : 1.f};
#if defined(NEKOMOTE_HAS_VULKAN)
        if (o.vulkan() && vk_host)
        {
            const auto target = vk_host->begin_frame(w, h, o.capture.empty());
            gpu.renderer->set_target(target, *vk_host);
            if (gpu.background_renderer)
                gpu.background_renderer->set_target(target, *vk_host);
            if (gpu.previous_renderer)
                gpu.previous_renderer->set_target(target, *vk_host);
            if (ui_ready)
                ui_renderer.set_target(target);
            if (touch_overlay)
                touch_overlay->set_target(target, *vk_host);
        }
#endif
        RenderFrame bg_frame{};
        if (controller.has_background())
            bg_frame = controller.current_instance()->background_frame();
        if (retained_gl)
        {
            // Exposures can invalidate pixels on every window buffer. A
            // frame without a base also breaks the chain of known images.
            render_gl::Target target{0, w, h};
            if (!bg_frame.commands.empty())
            {
                const auto age =
                    surface.surface_invalidated
                        ? 0U
                        : host_gpu::buffer_age(display, eglGetCurrentSurface(EGL_DRAW));
                if (!age)
                    gl_history = {};
                gl_history.attach(target, age);
                surface.surface_invalidated = false;
            }
            else
                surface.surface_invalidated = true;
            gpu.renderer->set_gl_history(target.history);
            if (gpu.background_renderer)
                gpu.background_renderer->set_gl_history(target.history);
            if (gpu.previous_renderer)
                gpu.previous_renderer->set_gl_history(target.history);
            if (ui_ready)
                ui_renderer.set_target(target);
        }
        if (!bg_frame.commands.empty())
        {
            gpu.background_renderer->prepare(bg_frame);
            gpu.background_renderer->release_unused_textures();
            gpu.background_renderer->render({0, 0, 1, clear}, render::TargetContents::Clear, w, h);
        }
        const auto target_contents = !bg_frame.commands.empty() ? render::TargetContents::Preserve
                                                                : render::TargetContents::Clear;
        if (in_crossfade)
        {
            gpu.previous_renderer->render({static_cast<float>(w) * .5f, static_cast<float>(h) * .5f,
                                           1, clear, 1.0f - fade_alpha,
                                           controller.previous_program()->mirror()},
                                          target_contents, w, h);
            gpu.renderer->render({static_cast<float>(w) * .5f, static_cast<float>(h) * .5f, 1,
                                  clear, fade_alpha, controller.mirror()},
                                 render::TargetContents::Preserve, w, h);
        }
        else
        {
            gpu.renderer->render({static_cast<float>(w) * .5f, static_cast<float>(h) * .5f, 1,
                                  clear, fade_alpha, controller.mirror()},
                                 target_contents, w, h);
        }
        if (touch_overlay)
            touch_overlay->render(*controller.current_instance(), w, h);
        const float icon_scale = ui_icon.press_scale;
        bool menu_pressed = false;
        if (ui_ready && (o.capture.empty() || !o.capture_ui.empty()) && o.check_window.empty())
        {
            ui_context.begin_frame();
            if (auto* p = ui_renderer.painter())
                fps_overlay.render(*p, controller.config());

            if (ui_context.toggle_icon(ui_icon, ui_icon_texture))
                ui_sidebar.open = !ui_sidebar.open;

            ui_context.sidebar(ui_sidebar, static_cast<float>(elapsed));

            const bool mouse_over_icon =
                ui_context.mouse_in_rect(ui_icon.x, ui_icon.y, ui_icon.size, ui_icon.size);
            const bool mouse_over_sidebar =
                ui_sidebar.animation > 0.05f &&
                ui_context.mouse_in_rect(ui_sidebar.x, ui_sidebar.y, ui_sidebar.width,
                                         ui_sidebar.height);
            if (!ui_sidebar.open)
                surface.volume_dragging = false;
            ui_context.set_captures_mouse(mouse_over_icon || mouse_over_sidebar ||
                                          ui_icon.dragging || ui_sidebar.dragging ||
                                          surface.volume_dragging);

            if (ui_sidebar.animation > 0.001f)
            {
                ui::MenuState menu;
                menu.sidebar = ui_sidebar;
                menu.fps_limit = current_fps_limit;
                menu.muted = o.mute;
                const float previous_volume = controller.config().volume;
                menu.volume = previous_volume;
                menu.volume_dragging = surface.volume_dragging;
                if (auto* p = ui_renderer.painter())
                    ui::build_sidebar(ui_context, *p, controller.catalog(), controller, menu, h);
                ui_sidebar = menu.sidebar;
                current_fps_limit = menu.fps_limit;
                surface.volume_dragging = menu.volume_dragging;
                const bool muted_changed = o.mute != menu.muted;
                const bool volume_changed = std::abs(previous_volume - menu.volume) > 0.0001f;
                o.mute = menu.muted;
                if (muted_changed)
                {
                    controller_cfg.audio =
                        o.mute ? application::AudioMode::Disabled : application::AudioMode::Device;
                    if (o.mute)
                        gpu.device.reset();
                    else if (gpu.audio_clips && !gpu.audio_clips->empty())
                    {
                        try
                        {
                            gpu.device = create_audio_device(gpu.audio_clips);
                            gpu.device->set_volume(o.mute ? 0.0f : controller.config().volume);
                        }
                        catch (const std::exception& error)
                        {
                            std::fprintf(stderr, "Cannot restore audio: %s\n", error.what());
                        }
                    }
                }
                else if (volume_changed && gpu.device)
                {
                    gpu.device->set_volume(o.mute ? 0.0f : controller.config().volume);
                }
            }
            if ((ui_icon.moved || ui_sidebar.moved) && !ui_icon.dragging && !ui_sidebar.dragging)
            {
                controller.save_ui_layout({ui_icon.x, ui_icon.y}, {ui_sidebar.x, ui_sidebar.y},
                                          ui_sidebar.is_free);
                ui_icon.moved = false;
                ui_sidebar.moved = false;
            }
            ui_icon.position_reset = ui_sidebar.position_reset = false;
            menu_pressed = ui_context.end_frame() && ui_sidebar.open;
            ui_renderer.end_frame();
        }
        if (!o.capture.empty())
        {
            const auto error = asset_io::write_png(o.capture, capture_frame(w, h));
            if (!error.empty())
                throw std::runtime_error(error);
            captured = true;
            break;
        }
        if (!o.check_window.empty())
        {
            ++check_frame;
            const auto save = [&](const char* name)
            {
                const auto image = capture_frame(w, h);
                const auto error = asset_io::write_png(o.check_window / name, image);
                if (!error.empty())
                    throw std::runtime_error(error);
                return image;
            };
            if (check_frame == 7)
                Surface::key(window.get(), GLFW_KEY_SPACE, 0, GLFW_PRESS, 0);
            else if (check_frame == 8)
                paused_pixels = save("paused-a.png").pixels;
            else if (check_frame == 9)
            {
                const auto* current_session = controller.current_instance();
                const auto* current_program = controller.current_program();
                const auto origin = controller.origin();
                const auto scale = controller.scale();
                auto missing = check_entry;
                missing.model_path = missing.model_path / "missing-model.nkm";
                if (try_switch_sync(controller, gpu, missing, controller_cfg, {}, window.get(),
                                    o.backend
#if defined(NEKOMOTE_HAS_VULKAN)
                                    ,
                                    vk_ctx_ptr
#endif
                                    ))
                    throw std::runtime_error("missing candidate unexpectedly succeeded");
                if (try_switch_sync(controller, gpu, check_entry, controller_cfg,
                                    missing.model_path / "missing-background.png", window.get(),
                                    o.backend
#if defined(NEKOMOTE_HAS_VULKAN)
                                    ,
                                    vk_ctx_ptr
#endif
                                    ))
                    throw std::runtime_error("missing candidate background unexpectedly succeeded");
                if (controller.current_instance() != current_session ||
                    controller.current_program() != current_program ||
                    controller.previous_instance() || !surface.paused ||
                    controller.origin() != origin || controller.scale() != scale)
                    throw std::runtime_error(
                        "candidate failure changed current ownership or surface");
            }
            else if (check_frame == 10)
            {
                if (save("switch-failed-retained.png").pixels != paused_pixels)
                    throw std::runtime_error("candidate failure changed paused rendering");
            }
            else if (check_frame == 11)
            {
                (void)capture_frame(w, h);
                const auto* previous_session = controller.current_instance();
                const auto background = gpu.current_background_path;
                if (!try_switch_sync(controller, gpu, check_entry, controller_cfg, background,
                                     window.get(), o.backend
#if defined(NEKOMOTE_HAS_VULKAN)
                                     ,
                                     vk_ctx_ptr
#endif
                                     ) ||
                    controller.current_instance() == previous_session ||
                    controller.previous_instance() != previous_session || !surface.paused)
                    throw std::runtime_error("successful switch broke ownership or pause");
                controller.set_paused(surface.paused);
                controller.set_minimized(surface.minimized);
                controller.set_output_unavailable(surface.output_unavailable);
                controller.clear_previous();
                gpu.previous_renderer.reset();
            }
            else if (check_frame == 12)
                paused_pixels = save("switch-success-paused-a.png").pixels;
            else if (check_frame == 14)
            {
                if (save("switch-success-paused-b.png").pixels != paused_pixels)
                    throw std::runtime_error("paused image changed");
                glfwSetWindowSize(window.get(), 640, 800);
                resize_deadline = Clock::now() + std::chrono::seconds(2);
            }
            else if (check_frame == 15)
            {
                int logical_width = 0, logical_height = 0;
                glfwGetWindowSize(window.get(), &logical_width, &logical_height);
                if (logical_width == 640 && logical_height == 800 &&
                    surface.logical_width == logical_width &&
                    surface.logical_height == logical_height)
                {
                    // Check both units at a non-central point after the real
                    // resize, including fractional display scale factors.
                    const auto point = surface.point(160, 600);
                    if (point.x != -static_cast<float>(w) * .25f ||
                        point.y != static_cast<float>(h) * .25f)
                        throw std::runtime_error("stale pointer scale after window resize");
                    Surface::key(window.get(), GLFW_KEY_F, 0, GLFW_PRESS, 0);
                }
                else if (Clock::now() < resize_deadline)
                    --check_frame;
                else
                    throw std::runtime_error(
                        "owned window resize failed: " + std::to_string(logical_width) + "x" +
                        std::to_string(logical_height));
            }
            else if (check_frame == 16)
            {
                save("resized-fit.png");
                glfwIconifyWindow(window.get());
                restore_at = Clock::now() + std::chrono::milliseconds(300);
            }
            else if (check_frame == 17)
            {
                if (surface.minimized)
                    throw std::runtime_error("owned window restore failed");
                Surface::key(window.get(), GLFW_KEY_R, 0, GLFW_PRESS, 0);
                Surface::key(window.get(), GLFW_KEY_SPACE, 0, GLFW_PRESS, 0);
            }
            else if (check_frame == 18 && controller.catalog().characters.size() > 1)
            {
                checked_character = (controller.current_character_index() + 1) %
                                    static_cast<int>(controller.catalog().characters.size());
                controller.request_switch_character(checked_character);
                async_check = Clock::now();
            }
            else if (check_frame == 20 && checked_character >= 0)
            {
                if (controller.current_character_index() == checked_character)
                    save("async-switch.png");
                else if (controller.switch_state() == application::SwitchState::Pending &&
                         async_check && Clock::now() - *async_check < std::chrono::seconds(6))
                    --check_frame;
                else
                    throw std::runtime_error("owned-window asynchronous candidate failed");
            }
            else if (check_frame == 22 && checked_character >= 0)
            {
                if (controller.switch_state() == application::SwitchState::Idle)
                {
                    if (controller.previous_instance() || gpu.previous_renderer)
                        throw std::runtime_error("completed transition retained old owners");
                    save("async-switch-complete.png");
                }
                else if (async_check && Clock::now() - *async_check < std::chrono::seconds(8))
                    --check_frame;
                else
                    throw std::runtime_error("owned-window transition did not complete");
            }
            else if (check_frame == 23 && controller.catalog().backgrounds.size() > 1)
            {
                checked_background = (controller.current_background_index() + 1) %
                                     static_cast<int>(controller.catalog().backgrounds.size());
                controller.request_switch_background(checked_background);
            }
            else if (check_frame == 24 && checked_background >= 0)
            {
                if (controller.current_background_index() != checked_background)
                    throw std::runtime_error("owned-window background candidate failed");
                save("background-switch.png");
            }
            else if (check_frame == 26)
            {
                save("restored.png");
                window_check_passed = true;
                Surface::key(window.get(), GLFW_KEY_ESCAPE, 0, GLFW_PRESS, 0);
            }
            check(controller.last_error());
        }
        surface.presentation_dirty =
            (ui_ready && (menu_pressed || ui::has_pending_animation(ui_icon, ui_sidebar) ||
                          (!surface.paused && icon_scale != ui_icon.press_scale))) ||
            controller.current_instance()->frame().revision == 0;
        const auto cpu_ms = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        if (o.vulkan())
        {
#if defined(NEKOMOTE_HAS_VULKAN)
            if (vk_host && !vk_host->present())
            {
                // OUT_OF_DATE did not present a frame. Retry even while paused.
                surface.presentation_dirty = true;
                continue;
            }
#endif
        }
        else
        {
            glfwSwapBuffers(window.get());
            if (retained_gl && glfwGetError(nullptr) != GLFW_NO_ERROR)
            {
                surface.presentation_dirty = true;
                surface.surface_invalidated = true;
            }
        }
        limit_frame(now);
        if (o.measure != 0 && !surface.minimized)
        {
            // Sample consecutive successful frame completions. The animation
            // clock starts after event handling and device waits, so using it
            // here would omit stalls already included in the reported FPS.
            const auto completed = Clock::now();
            if (warmup > 0)
            {
                --warmup;
                measure_begin = previous_completion = completed;
            }
            else
            {
                times[measured] = cpu_ms;
                cadence[measured] =
                    std::chrono::duration<double, std::milli>(completed - previous_completion)
                        .count();
                previous_completion = completed;
                ++measured;
                if (measured == times.size())
                    break;
            }
        }
    }
    if (o.measure != 0 && measured != 0)
    {
        const auto measure_seconds =
            std::chrono::duration<double>(previous_completion - measure_begin).count();
        times.resize(measured);
        cadence.resize(measured);
        std::sort(cadence.begin(), cadence.end());
        std::sort(times.begin(), times.end());
        const auto percentile = [&](double p)
        { return times[static_cast<std::size_t>(p * static_cast<double>(measured - 1))]; };
        std::printf("CPU advance+prepare+%s %s after 120 warmup frames: n=%zu "
                    "P50=%.6f P95=%.6f P99=%.6f ms\n",
                    o.vulkan() ? "Vulkan" : "OpenGL",
                    o.vulkan() ? "command recording" : "submission", measured, percentile(.5),
                    percentile(.95), percentile(.99));
        const auto pacing = [&](double p)
        { return cadence[static_cast<std::size_t>(p * static_cast<double>(measured - 1))]; };
        std::printf(
            "Frame loop cadence (events+render+swap+wait), target %d: %.3f fps P50=%.6f P95=%.6f "
            "P99=%.6f ms; audio RMS max %.6f\n",
            o.fps, static_cast<double>(measured) / measure_seconds, pacing(.5), pacing(.95),
            pacing(.99), static_cast<double>(maximum_audio_rms));
    }
    if (!o.check_window.empty())
    {
        if (!window_check_passed)
            throw std::runtime_error("owned-window check interrupted");
        std::puts("Owned-window callbacks: pause pixel equality, resize/fit, minimize/restore, "
                  "candidate failure retention, reset/resume and close PASS; no OS keyboard/mouse "
                  "injection.");
        std::printf("Owned-window async character transition: %s; background switch: %s\n",
                    checked_character >= 0 ? "PASS" : "Skipped (requires two characters)",
                    checked_background >= 0 ? "PASS" : "Skipped (requires two backgrounds)");
    }
    if (!o.capture.empty() && !captured)
        throw std::runtime_error("capture interrupted");
#if defined(NEKOMOTE_HAS_VULKAN)
    if (vk_host)
    {
        vk_host->wait_ready();
        std::printf("Vulkan 1.0 validation: %s, errors=%u\n",
                    vk_host->validation_enabled() ? "enabled" : "disabled or unavailable",
                    vk_host->validation_errors());
        if (vk_host->validation_errors())
            throw std::runtime_error("Vulkan validation errors detected");
    }
#endif
    glfwSetCursorPosCallback(window.get(), nullptr);
    if (ui_icon_texture)
        ui_renderer.destroy_icon(ui_icon_texture);
    glfwSetCursorEnterCallback(window.get(), nullptr);
    glfwSetMouseButtonCallback(window.get(), nullptr);
    glfwSetScrollCallback(window.get(), nullptr);
    glfwSetKeyCallback(window.get(), nullptr);
    glfwSetWindowRefreshCallback(window.get(), nullptr);
    glfwSetWindowIconifyCallback(window.get(), nullptr);
    glfwSetWindowSizeCallback(window.get(), nullptr);
    glfwSetFramebufferSizeCallback(window.get(), nullptr);
    glfwSetWindowUserPointer(window.get(), nullptr);
    return 0;
}
} // namespace
int main(int argc, char** argv)
{
    try
    {
        return run(argc, argv);
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "NekoMote: %s\n", error.what());
        return 1;
    }
}
