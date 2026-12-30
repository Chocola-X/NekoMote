/**
 * @file abi.h
 * @brief C ABI for NekoMote session engine and render backend.
 * @version 0.8.0
 * @since P8
 *
 * Design rules (AGENTS.md §4):
 * - No STL, exceptions, or C++ object layout cross this boundary.
 * - Opaque handles own memory; destroy functions release it.
 * - All functions that can fail return nekomote_error; output is via
 *   out-parameters. Functions returning handles return NULL on failure.
 * - On failure, call nekomote_last_error() / nekomote_error_message()
 *   to retrieve the diagnostic. Error state is per-thread.
 * - RenderFrame pointers returned by nekomote_session_frame and
 *   nekomote_session_background_frame are non-owning views into storage
 *   owned by the session. They are valid until the next call that
 *   mutates the session (advance, prepare_frame, reset, set_origin,
 *   set_scale, set_output_size, set_background, fade_background,
 *   clear_background, react, touch, pointer_*, set_audio_level,
 *   set_playback_state, start). The renderer is not affected.
 * - Strings returned by nekomote_program_texture, audio_path,
 *   reaction_label are non-owning views into storage owned by the
 *   program. They are valid until nekomote_program_destroy.
 * - nekomote_image_pixels is valid until nekomote_image_destroy.
 * - Each CPU session is single-threaded: input, advance, frame preparation
 *   and view queries must not run concurrently. Immutable programs may be
 *   shared by independently owned sessions.
 * - The caller must not call renderer functions on a handle from a
 *   different graphics thread than the one that created it.
 * - The program handle must outlive all session instances created from
 *   it. Destroying a program while sessions reference it is undefined.
 * - Enum arguments outside their declared range are rejected with
 *   NEKOMOTE_ERROR_INVALID_INPUT; they are not silently clamped.
 */

#ifndef NEKOMOTE_ABI_H
#define NEKOMOTE_ABI_H

#include <nekomote/render_vertex.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /* ------------------------------------------------------------------ */
    /* Error codes                                                        */
    /* ------------------------------------------------------------------ */

    /* ABI codes and modes have an explicit width. Constants below define the
     * accepted values; the int32_t boundary can safely reject any other value. */
    typedef int32_t nekomote_error;
    enum
    {
        NEKOMOTE_OK = 0,
        NEKOMOTE_ERROR_INVALID_INPUT,
        NEKOMOTE_ERROR_INVALID_REACTION,
        NEKOMOTE_ERROR_BUSY,
        NEKOMOTE_ERROR_INPUT_UNAVAILABLE,
        NEKOMOTE_ERROR_EVENT_QUEUE_FULL,
        NEKOMOTE_ERROR_PLAYBACK,
        NEKOMOTE_ERROR_FAULTED,
        NEKOMOTE_ERROR_OUT_OF_MEMORY,
        NEKOMOTE_ERROR_NOT_FOUND,
        NEKOMOTE_ERROR_UNSUPPORTED,
        NEKOMOTE_ERROR_IO,
        NEKOMOTE_ERROR_RENDERER,
    };

    /* Per-thread error diagnostic. nekomote_last_error returns the most
     * recent error code set by the calling thread; NEKOMOTE_OK if no error
     * was recorded since the last clear. nekomote_error_message returns a
     * pointer to a NUL-terminated UTF-8 string (may be NULL) describing
     * the last error, valid until the next ABI call on the same thread.
     * nekomote_clear_error resets the per-thread state. */
    nekomote_error nekomote_last_error(void);
    const char* nekomote_error_message(void);
    void nekomote_clear_error(void);

    /* Explicit launch configuration, independent of panel preferences. These
     * calls need no window, graphics context or assets. A missing file loads
     * defaults without writing; malformed/unsupported files return INVALID_INPUT.
     * A NULL path selects XDG_CONFIG_HOME/nekomote/{player,x11,layer-shell}.json.
     * Relative explicit config paths resolve against cwd. Relative paths inside
     * a loaded config resolve against its directory. Save resolves supplied
     * paths against cwd, validates, atomically replaces, and updates the handle.
     * Only save writes. An assets_dir or model_path is required for save.
     * Handles are serially owned. Getter strings are borrowed until the next
     * successful save or destroy. All strings in a valid values result are
     * non-NULL. Save accepts NULL string fields as empty. Destroy accepts NULL.
     * The state_path defaults to <launch-file-stem>.panel.json beside the launch
     * file, giving each explicit launch config independent panel preferences. */
    typedef int32_t nekomote_launch_kind;
    enum
    {
        NEKOMOTE_LAUNCH_PLAYER = 0,
        NEKOMOTE_LAUNCH_X11,
        NEKOMOTE_LAUNCH_LAYER_SHELL,
    };
    typedef struct nekomote_launch_config nekomote_launch_config;
    typedef struct
    {
        const char* assets_dir;
        const char* model_path;
        const char* session_path;
        const char* output;
        const char* backend;
        const char* input;
        const char* state_path;
        uint32_t width;
        uint32_t height;
        int32_t global_gaze; /* Wallpaper shells. 0 = off, 1 = on (default). */
    } nekomote_launch_options;
    nekomote_error nekomote_launch_config_load(nekomote_launch_kind kind, const char* path,
                                               nekomote_launch_config** out);
    const char* nekomote_launch_config_path(const nekomote_launch_config* config);
    nekomote_launch_options nekomote_launch_config_values(const nekomote_launch_config* config);
    nekomote_error nekomote_launch_config_save(nekomote_launch_config* config,
                                               nekomote_launch_options values);
    void nekomote_launch_config_destroy(nekomote_launch_config* config);

    /* ------------------------------------------------------------------ */
    /* Common types                                                       */
    /* ------------------------------------------------------------------ */

    typedef struct
    {
        float x, y;
    } nekomote_vec2;

    typedef int32_t nekomote_pointer_scope;
    enum
    {
        NEKOMOTE_POINTER_UNAVAILABLE = 0,
        NEKOMOTE_POINTER_LOCAL_SURFACE,
    };

    typedef int32_t nekomote_audio_mode;
    enum
    {
        NEKOMOTE_AUDIO_DISABLED = 0,
        NEKOMOTE_AUDIO_DEVICE,
    };

    typedef int32_t nekomote_playback_state;
    enum
    {
        NEKOMOTE_PLAYBACK_RUNNING = 0,
        NEKOMOTE_PLAYBACK_PAUSED,
    };

    typedef int32_t nekomote_reaction_phase;
    enum
    {
        NEKOMOTE_REACTION_IDLE = 0,
        NEKOMOTE_REACTION_PLAYING,
        NEKOMOTE_REACTION_RECOVERING,
    };

    typedef int32_t nekomote_audio_command_kind;
    enum
    {
        NEKOMOTE_AUDIO_PLAY = 0,
        NEKOMOTE_AUDIO_STOP,
        NEKOMOTE_AUDIO_PAUSE,
        NEKOMOTE_AUDIO_RESUME,
    };

    typedef struct
    {
        nekomote_audio_command_kind kind;
        uint32_t clip_id;
    } nekomote_audio_command;

    typedef struct
    {
        uint32_t random_seed;
        nekomote_pointer_scope pointer;
        nekomote_audio_mode audio;
    } nekomote_session_config;

    /* ------------------------------------------------------------------ */
    /* Render protocol (C view of RenderFrame)                             */
    /* ------------------------------------------------------------------ */

    typedef int32_t nekomote_blend_mode;
    enum
    {
        NEKOMOTE_BLEND_OVER = 0,
        NEKOMOTE_BLEND_ADD,
        NEKOMOTE_BLEND_MULTIPLY,
        NEKOMOTE_BLEND_SCREEN,
    };

    typedef int32_t nekomote_color_protection;
    enum
    {
        NEKOMOTE_PROTECTION_NONE = 0,
        NEKOMOTE_PROTECTION_PRESERVE_TRANSLUCENT,
    };

    typedef int32_t nekomote_color_composition;
    enum
    {
        NEKOMOTE_COMPOSITION_PREMULTIPLIED_OVER = 0,
        NEKOMOTE_COMPOSITION_PROTECTED_STRAIGHT,
        NEKOMOTE_COMPOSITION_PREMULTIPLIED_GROUP,
    };

    typedef struct
    {
        uint32_t texture;
        uint32_t first_index;
        uint32_t index_count;
        nekomote_blend_mode blend;
        nekomote_color_protection protection;
        uint32_t mask;
    } nekomote_draw_command;

    typedef struct
    {
        /* Bit 31 complements the union. Lower bits index mask_commands. */
        uint32_t first_command;
        uint32_t command_count;
    } nekomote_mask_definition;
#define NEKOMOTE_MASK_INVERTED UINT32_C(0x80000000)
#define NEKOMOTE_MASK_FIRST_INDEX UINT32_C(0x7fffffff)

    typedef struct
    {
        const nekomote_vertex* vertices;
        size_t vertex_count;
        const uint32_t* indices;
        size_t index_count;
        const nekomote_draw_command* commands;
        size_t command_count;
        nekomote_color_composition composition;
        const nekomote_draw_command* mask_commands;
        size_t mask_command_count;
        const nekomote_mask_definition* masks;
        size_t mask_count;
    } nekomote_render_frame;

    /* ------------------------------------------------------------------ */
    /* Texture info (from compiled program scene)                         */
    /* ------------------------------------------------------------------ */

    typedef struct
    {
        uint32_t id;
        const char* name;
        const char* path;
        int width;
        int height;
    } nekomote_texture_info;

    /* ------------------------------------------------------------------ */
    /* Asset loading                                                      */
    /* ------------------------------------------------------------------ */

    typedef struct nekomote_model nekomote_model;
    typedef struct nekomote_session_asset nekomote_session_asset;

    nekomote_model* nekomote_model_load(const char* path);
    void nekomote_model_destroy(nekomote_model* model);

    nekomote_session_asset* nekomote_session_asset_load(const char* path);
    void nekomote_session_asset_destroy(nekomote_session_asset* asset);

    /* ------------------------------------------------------------------ */
    /* Session program (immutable, compiled)                              */
    /* ------------------------------------------------------------------ */

    typedef struct nekomote_program nekomote_program;

    nekomote_program* nekomote_program_compile(const nekomote_model* model,
                                               const nekomote_session_asset* session);
    void nekomote_program_destroy(nekomote_program* program);

    size_t nekomote_program_texture_count(const nekomote_program* program);
    nekomote_texture_info nekomote_program_texture(const nekomote_program* program, size_t index);

    size_t nekomote_program_audio_count(const nekomote_program* program);
    const char* nekomote_program_audio_path(const nekomote_program* program, size_t index);

    uint32_t nekomote_program_find_reaction(const nekomote_program* program, const char* label);
    const char* nekomote_program_reaction_label(const nekomote_program* program,
                                                uint32_t reaction_id);

    int nekomote_program_gaze_available(const nekomote_program* program);
    int nekomote_program_touch_available(const nekomote_program* program);
    int nekomote_program_mirror(const nekomote_program* program);

    /* ------------------------------------------------------------------ */
    /* Session instance (mutable, per-screen)                             */
    /* ------------------------------------------------------------------ */

    typedef struct nekomote_session nekomote_session;

    nekomote_session* nekomote_session_create(const nekomote_program* program,
                                              nekomote_session_config config);
    void nekomote_session_destroy(nekomote_session* session);

    nekomote_error nekomote_session_start(nekomote_session* session);
    nekomote_error nekomote_session_set_origin(nekomote_session* session, float x, float y);
    nekomote_error nekomote_session_set_scale(nekomote_session* session, float scale);
    /* Input XY is centered output pixels, Y down, in presented direction.
     * Hosts convert logical/window pixels to framebuffer pixels, but must not
     * mirror pointer or touch coordinates. Session owns authored-region mapping. */
    nekomote_error nekomote_session_pointer_move(nekomote_session* session, float x, float y);
    nekomote_error nekomote_session_pointer_leave(nekomote_session* session);
    nekomote_error nekomote_session_pointer_enter(nekomote_session* session, float x, float y);
    nekomote_error nekomote_session_touch(nekomote_session* session, float x, float y);
    nekomote_error nekomote_session_react(nekomote_session* session, uint32_t reaction_id);
    nekomote_error nekomote_session_set_audio_level(nekomote_session* session, float rms);
    int nekomote_session_pop_audio_command(nekomote_session* session, nekomote_audio_command* out);
    nekomote_error nekomote_session_set_playback_state(nekomote_session* session,
                                                       nekomote_playback_state state);
    nekomote_error nekomote_session_advance(nekomote_session* session, double elapsed_seconds);
    nekomote_error nekomote_session_prepare_frame(nekomote_session* session);
    nekomote_error nekomote_session_reset(nekomote_session* session);

    /* Returns only a frame published by session_prepare_frame. Internal
     * geometry updates for hit testing do not publish a new C frame. */
    nekomote_render_frame nekomote_session_frame(const nekomote_session* session);
    nekomote_reaction_phase nekomote_session_reaction_phase(const nekomote_session* session);
    uint32_t nekomote_session_active_reaction(const nekomote_session* session);

    /* Background layer */
    nekomote_error nekomote_session_set_output_size(nekomote_session* session, int width,
                                                    int height);
    nekomote_error nekomote_session_set_background(nekomote_session* session, uint32_t texture_id,
                                                   int width, int height);
    nekomote_error nekomote_session_fade_background(nekomote_session* session, uint32_t texture_id,
                                                    int width, int height, double duration_seconds);
    void nekomote_session_clear_background(nekomote_session* session);
    nekomote_render_frame nekomote_session_background_frame(const nekomote_session* session);

    /* ------------------------------------------------------------------ */
    /* Renderer (OpenGL backend, C wrapper)                               */
    /* The current context selects desktop GL 3.3, GL 2.x with ARB/EXT
     * framebuffer_object, ES 3.x or ES 2.0. ES 2 needs fragment highp and
     * indices <= 65535. Group compositions need RGBA8 and RGB5_A1. */
    /* ------------------------------------------------------------------ */

    typedef struct nekomote_renderer nekomote_renderer;

    typedef void (*nekomote_gl_proc)(void);
    typedef nekomote_gl_proc (*nekomote_gl_loader)(const char*);

    typedef struct
    {
        uint32_t framebuffer;
        int width;
        int height;
    } nekomote_render_target;

    typedef struct
    {
        float origin_x, origin_y;
        float scale;
        float clear[4];
        float alpha;
        int flip_x;
    } nekomote_render_view;

    typedef int32_t nekomote_target_contents;
    enum
    {
        NEKOMOTE_TARGET_CLEAR = 0,
        NEKOMOTE_TARGET_PRESERVE,
    };

    typedef struct
    {
        size_t vertices, indices, commands, textures;
        size_t mask_commands, masks;
    } nekomote_renderer_capacity;

    /* Read-only renderer capacity derived from the compiled scene and texture
     * count. Returns all-zero and sets NEKOMOTE_ERROR_INVALID_INPUT if program
     * is NULL. The caller may pass this to nekomote_renderer_reserve instead of
     * hard-coding capacities. */
    nekomote_renderer_capacity nekomote_program_renderer_capacity(const nekomote_program* program);

    nekomote_renderer* nekomote_renderer_create(nekomote_gl_loader loader);
    void nekomote_renderer_destroy(nekomote_renderer* renderer);

    nekomote_error nekomote_renderer_reserve(nekomote_renderer* renderer,
                                             nekomote_renderer_capacity capacity);
    /* Packed RGBA8: pixel_bytes must equal width * height * 4. */
    nekomote_error nekomote_renderer_upload_texture(nekomote_renderer* renderer, uint32_t id,
                                                    int width, int height, const uint8_t* pixels,
                                                    size_t pixel_bytes);
    /* prepare borrows the frame arrays only for the duration of the call.
     * A failure invalidates the previous frame until another prepare succeeds.
     * For grouped composition, call resize_output after preparing the first
     * such frame, and again when the target dimensions change. */
    nekomote_error nekomote_renderer_prepare(nekomote_renderer* renderer,
                                             nekomote_render_frame frame);
    nekomote_error nekomote_renderer_resize_output(nekomote_renderer* renderer, int width,
                                                   int height);
    nekomote_error nekomote_renderer_render(nekomote_renderer* renderer,
                                            nekomote_render_target target,
                                            nekomote_render_view view,
                                            nekomote_target_contents contents);

    /* ------------------------------------------------------------------ */
    /* Image loading (PNG)                                                */
    /* ------------------------------------------------------------------ */

    typedef struct nekomote_image nekomote_image;

    nekomote_image* nekomote_image_load_png(const char* path);
    void nekomote_image_destroy(nekomote_image* image);

    /* Access image data (valid until nekomote_image_destroy) */
    int nekomote_image_width(const nekomote_image* image);
    int nekomote_image_height(const nekomote_image* image);
    size_t nekomote_image_byte_count(const nekomote_image* image);
    const uint8_t* nekomote_image_pixels(const nekomote_image* image);

    /* ------------------------------------------------------------------ */
    /* Version                                                            */
    /* ------------------------------------------------------------------ */

    const char* nekomote_version(void);

    /* ------------------------------------------------------------------ */
    /* Wallpaper instance (high-level: Controller + UI + GPU renderers)     */
    /* ------------------------------------------------------------------ */

    typedef struct nekomote_wallpaper nekomote_wallpaper;

    typedef int32_t nekomote_key;
    enum
    {
        NEKOMOTE_KEY_ESCAPE = 1,
        NEKOMOTE_KEY_SPACE,
        NEKOMOTE_KEY_TAB,
        NEKOMOTE_KEY_F,
        NEKOMOTE_KEY_R,
        NEKOMOTE_KEY_B,
        NEKOMOTE_KEY_N,
        NEKOMOTE_KEY_C,
        NEKOMOTE_KEY_DIGIT_1,
        NEKOMOTE_KEY_DIGIT_2,
        NEKOMOTE_KEY_DIGIT_3,
        NEKOMOTE_KEY_DIGIT_4,
        NEKOMOTE_KEY_DIGIT_5,
        NEKOMOTE_KEY_DIGIT_6,
        NEKOMOTE_KEY_DIGIT_7,
        NEKOMOTE_KEY_DIGIT_8,
        NEKOMOTE_KEY_DIGIT_9,
    };

    typedef int32_t nekomote_mouse_action;
    enum
    {
        NEKOMOTE_MOUSE_RELEASE = 0,
        NEKOMOTE_MOUSE_PRESS,
    };

    /* Create/destroy. loader is the GL function pointer loader (e.g.
     * glfwGetProcAddress). The instance owns GPU renderers; all methods
     * and destruction require a current GL context on the graphics thread. */
    nekomote_wallpaper* nekomote_wallpaper_create(nekomote_gl_loader loader);
    void nekomote_wallpaper_destroy(nekomote_wallpaper* wp);

    /* Vulkan backend (C wrapper). The host creates and owns the Vulkan
     * instance/device/swapchain; the wallpaper instance only borrows the
     * device for GPU resource management and command recording. Pass one
     * nekomote_vk_target per frame, shared by render_frame and render_ui. All
     * renderer resources must be destroyed (via wallpaper_destroy) before
     * the host destroys the Vulkan device. */
    typedef struct
    {
        void* instance;        /* VkInstance */
        void* physical_device; /* VkPhysicalDevice */
        void* device;          /* VkDevice */
        void* graphics_queue;  /* VkQueue */
        uint32_t graphics_queue_family;
        int32_t color_format; /* VkFormat: 37 (RGBA8 UNORM) or 44 (BGRA8 UNORM) */
    } nekomote_vk_device_context;

    typedef struct
    {
        void* commands;    /* Recording primary VkCommandBuffer, outside a render pass */
        void* framebuffer; /* VkFramebuffer (single color attachment matching the context) */
        int width;
        int height;
    } nekomote_vk_target;

    nekomote_wallpaper* nekomote_wallpaper_create_vk(nekomote_vk_device_context ctx);
    /* Borrowed until advance, output-size change, reset or destruction. Set once
     * after advance for the current frame; render_frame and render_ui share it.
     * Host waits for ALL prior GPU work before any instance mutation, resource
     * reset or destruction. Color attachment must match the device context, sample count 1,
     * COLOR_ATTACHMENT_OPTIMAL. This API cannot validate native handle identity.
     * set_vk_target uses GL-compatible rows (bottom row stored first). */
    nekomote_error nekomote_wallpaper_set_vk_target(nekomote_wallpaper* wp,
                                                    nekomote_vk_target target);
    typedef int32_t nekomote_vk_row_order;
    enum
    {
        NEKOMOTE_VK_BOTTOM_FIRST = 0,
        NEKOMOTE_VK_TOP_FIRST
    };
    /* Retained surface, same lifetime and format. Use age 0 for a full redraw.
     * Age N>0 guarantees the entire image still contains exactly the output of
     * this wallpaper N surface frames ago (1 = preceding frame). Bind once and
     * render_frame once per surface frame. After external writes, lost contents
     * or a new swapchain pass 0 for each image on first use. */
    nekomote_error nekomote_wallpaper_set_vk_surface_target(nekomote_wallpaper* wp,
                                                            nekomote_vk_target target,
                                                            nekomote_vk_row_order rows,
                                                            uint32_t image_age);

    /* Setup */
    /* Optional per-instance panel configuration file. Copies an explicit path
     * resolved against cwd. No I/O until asset setup, which only reads; absent
     * files are defaults. Without this call, uses XDG_CONFIG_HOME/nekomote/panel.json
     * (HOME/.config fallback). Asset directories are never configuration storage.
     * Set before the first set_assets_dir call; later changes return BUSY.
     * Missing parents are created only upon a user action that saves preferences.
     * NULL, empty and directory-only paths are invalid. No automatic fallback. */
    nekomote_error nekomote_wallpaper_set_config_path(nekomote_wallpaper* wp, const char* path);
    nekomote_error nekomote_wallpaper_set_assets_dir(nekomote_wallpaper* wp, const char* dir);
    nekomote_error nekomote_wallpaper_set_no_save(nekomote_wallpaper* wp, int no_save);
    nekomote_error nekomote_wallpaper_set_muted(nekomote_wallpaper* wp, int muted);
    nekomote_error nekomote_wallpaper_set_volume(nekomote_wallpaper* wp, float volume);
    float nekomote_wallpaper_volume(const nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_set_seed(nekomote_wallpaper* wp, uint32_t seed);
    nekomote_error nekomote_wallpaper_set_output_size(nekomote_wallpaper* wp, int width,
                                                      int height);
    nekomote_error nekomote_wallpaper_set_paused(nekomote_wallpaper* wp, int paused);
    /* Nonzero if the model, background or UI needs presentation. Query on
     * the instance's serial owner thread after advance and input. A host
     * retaining the complete last successful render_frame + render_ui pair
     * may reuse it while zero, even between animation ticks. New, resized or
     * invalidated targets always need a redraw. Continue the normal unpaused
     * advance schedule. Paused hosts must still poll asynchronous loads and
     * service input/output and WSI retries. NULL returns zero. */
    int nekomote_wallpaper_needs_render(const nekomote_wallpaper* wp);
    /* Optional hint after a successful frame on the serial owner thread.
     * Seconds from the last advance to the next automatic update. Zero for
     * NULL, dirty, paused or uncertain state. A retained output can omit
     * early timer requests. Account for the full elapsed time on the next
     * advance. Input, invalidation and presentation retries take priority. */
    double nekomote_wallpaper_seconds_until_update(const nekomote_wallpaper* wp);
    /* Host output availability (0/1), separate from user pause. When unavailable,
     * the shared controller pauses playback/audio without replacing user policy.
     * Advance once with dt=0 to flush audio commands before suspending dispatch;
     * on resume notify availability before advancing with a bounded delta. */
    nekomote_error nekomote_wallpaper_set_output_available(nekomote_wallpaper* wp, int available);
    /* Open/close the shared control panel; works before lazy GPU UI initialization. */
    nekomote_error nekomote_wallpaper_set_ui_open(nekomote_wallpaper* wp, int open);
    /* Reserve physical pixels at the top of the output for the host's panel. */
    nekomote_error nekomote_wallpaper_set_ui_top_inset(nekomote_wallpaper* wp, int pixels);
    /* Set the OpenGL target after advance, before one render_frame + render_ui pair.
     * Age N identifies the image from N completed surface frames ago. Use 0
     * for new, resized, exposed, discarded or externally modified images and
     * after failed presentation. The host must preserve all colour pixels.
     * Skipped callbacks without either draw do not count as frames. */
    nekomote_error nekomote_wallpaper_set_gl_surface_target(nekomote_wallpaper* wp, uint32_t fbo,
                                                            uint32_t image_age);
    typedef struct
    {
        int x, y, width, height;
    } nekomote_surface_region;
    enum
    {
        NEKOMOTE_SURFACE_DAMAGE_REGIONS = 3
    };
    typedef struct
    {
        nekomote_surface_region regions[NEKOMOTE_SURFACE_DAMAGE_REGIONS];
    } nekomote_surface_damage;
    /* Query after a successful surface render (including any UI). The
     * conservative bounds cover changes relative to both the acquired
     * image and the preceding frame on this surface. Use for incremental
     * presentation only when rendering and presenting one-to-one, with
     * age zero on first use and after lost contents or failed presentation.
     * The query expires at the next advance or target change. Ignore
     * empty regions. Storage rows start at the bottom for OpenGL and at
     * the specified row origin for Vulkan. Units are physical pixels. */
    nekomote_error nekomote_wallpaper_get_surface_damage(const nekomote_wallpaper* wp,
                                                         nekomote_surface_damage* damage);

    /* Ordinary OpenGL targets require no retention or age tracking. */
    void nekomote_wallpaper_set_render_target(nekomote_wallpaper* wp, uint32_t fbo);
    void nekomote_wallpaper_reset_gl(nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_load_initial(nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_load_model(nekomote_wallpaper* wp, const char* model_path,
                                                 const char* session_path);

    /* Per-frame: advance handles candidate/background polling and fade.
     * render_frame draws background + character (with crossfade) to the
     * target set by set_render_target (default 0). render_ui lazily initializes
     * asset-catalog controls once output_size is positive, and draws to the
     * same target. Explicit model/session diagnostic mode omits controls.
     * Host swaps buffers after render_frame + render_ui. */
    nekomote_error nekomote_wallpaper_advance(nekomote_wallpaper* wp, double dt);
    nekomote_error nekomote_wallpaper_render_frame(nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_render_ui(nekomote_wallpaper* wp, float dt);

    /* Input. Coordinates are physical output pixels from its top-left, Y down.
     * Hosts convert logical pointer positions using their logical/output sizes.
     * UI consumes hits first; remaining model input is centered by the instance.
     * Button convention: 0=left, 1=right. Forward both press and release.
     * An unconsumed left click touches on release. Held movement past 4 pixels
     * consumes the click and drags when position and size are unlocked. The
     * same setting gates wheel zoom around the pointer.
     * Hosts must not also call touch for the same mouse press. Right button
     * is reserved for the desktop and is not required for model control.
     * timestamp_ms is captured when the event is collected, from one monotonic
     * millisecond clock per instance. It preserves holds in delayed batches.
     * All callers must rebuild for this current ABI (0.8.0). */
    nekomote_error nekomote_wallpaper_pointer_move(nekomote_wallpaper* wp, double x, double y,
                                                   uint64_t timestamp_ms);
    nekomote_error nekomote_wallpaper_pointer_enter(nekomote_wallpaper* wp, double x, double y);
    nekomote_error nekomote_wallpaper_pointer_leave(nekomote_wallpaper* wp);
    /* Optional host gaze sample in the same physical output coordinates. Points
     * outside the output are valid. The latest sample takes precedence over
     * local hover on advance, unless the panel handles the local pointer.
     * These calls never update UI or gestures. Clear on loss of the source;
     * the last local hover is then used, if present. Pause or loss of output
     * discards the sample; submit a fresh one on resume. */
    nekomote_error nekomote_wallpaper_set_gaze_target(nekomote_wallpaper* wp, double x, double y);
    nekomote_error nekomote_wallpaper_clear_gaze_target(nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_touch(nekomote_wallpaper* wp, float x, float y);
    nekomote_error nekomote_wallpaper_mouse_button(nekomote_wallpaper* wp, int button,
                                                   nekomote_mouse_action action,
                                                   uint64_t timestamp_ms);
    nekomote_error nekomote_wallpaper_mouse_scroll(nekomote_wallpaper* wp, double amount);
    nekomote_error nekomote_wallpaper_key(nekomote_wallpaper* wp, nekomote_key key,
                                          nekomote_mouse_action action);

    /* Actions */
    nekomote_error nekomote_wallpaper_switch_character(nekomote_wallpaper* wp, int index);
    nekomote_error nekomote_wallpaper_switch_background(nekomote_wallpaper* wp, int index);
    nekomote_error nekomote_wallpaper_clear_background(nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_fit(nekomote_wallpaper* wp);
    nekomote_error nekomote_wallpaper_reset(nekomote_wallpaper* wp);

    /* Catalog queries. Strings are valid until the next call on the same
     * wallpaper instance. */
    int nekomote_wallpaper_character_count(const nekomote_wallpaper* wp);
    const char* nekomote_wallpaper_character_name(const nekomote_wallpaper* wp, int index);
    int nekomote_wallpaper_background_count(const nekomote_wallpaper* wp);
    const char* nekomote_wallpaper_background_name(const nekomote_wallpaper* wp, int index);
    int nekomote_wallpaper_current_character(const nekomote_wallpaper* wp);
    int nekomote_wallpaper_current_background(const nekomote_wallpaper* wp);
    const char* nekomote_wallpaper_current_character_name(const nekomote_wallpaper* wp);
    int nekomote_wallpaper_has_background(const nekomote_wallpaper* wp);
    int nekomote_wallpaper_paused(const nekomote_wallpaper* wp);
    /* Returns the configured frame limit (0 means unlimited), or -1 for an
     * invalid wallpaper handle. Query on the wallpaper evaluation thread. */
    int nekomote_wallpaper_fps_limit(const nekomote_wallpaper* wp);

    /* Audio state. Returns one of NEKOMOTE_AUDIO_STATE_* below.
     * audio_rms returns 0..1 (0 when disabled). audio_error returns the
     * PulseAudio error code (0 = no error). */
    typedef int32_t nekomote_audio_state;
    enum
    {
        NEKOMOTE_AUDIO_STATE_DISABLED = 0,
        NEKOMOTE_AUDIO_STATE_CONNECTING,
        NEKOMOTE_AUDIO_STATE_READY,
        NEKOMOTE_AUDIO_STATE_PLAYING,
        NEKOMOTE_AUDIO_STATE_PAUSED,
        NEKOMOTE_AUDIO_STATE_FAILED,
    };
    nekomote_audio_state nekomote_wallpaper_audio_state(const nekomote_wallpaper* wp);
    float nekomote_wallpaper_audio_rms(const nekomote_wallpaper* wp);
    int nekomote_wallpaper_audio_error(const nekomote_wallpaper* wp);

#ifdef __cplusplus
}
#endif

#endif /* NEKOMOTE_ABI_H */
