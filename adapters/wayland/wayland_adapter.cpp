#define EGL_EGLEXT_PROTOTYPES 1

#include "wayland_adapter.hpp"

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "mirage_display.h"
#include "mirage_display_egl.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <utility>
#include <vector>

/*
 * Generic Wayland layer-shell display adapter.
 *
 * One single-threaded event loop owns every wl_output surface and every
 * per-output mirage-display broker session.  Import, draw, swap, and release
 * happen synchronously inside the broker callbacks, so no borrowed pool pointer
 * or frame FD ever crosses a thread boundary.  Pool teardown runs GPU work first
 * and then lets md_display close the protocol-owned descriptors, preserving the
 * UNBIND ordering documented by the public consumer API.
 */

namespace {

constexpr int64_t kReconnectIntervalUs = INT64_C(1000000);
constexpr uint32_t kBitmapFormatCount = 4U;
constexpr const char* kLayerNamespace = "mirage-wayland-layer-shell";
constexpr const char* kClientName = "mirage-wayland-layer-shell";
constexpr const char* kClientVersion = "0.3.0";

constexpr uint32_t fourcc(const char a, const char b, const char c, const char d) {
    return static_cast<uint32_t>(static_cast<unsigned char>(a)) |
           (static_cast<uint32_t>(static_cast<unsigned char>(b)) << 8U) |
           (static_cast<uint32_t>(static_cast<unsigned char>(c)) << 16U) |
           (static_cast<uint32_t>(static_cast<unsigned char>(d)) << 24U);
}

constexpr uint32_t kDrmFormatXrgb8888 = fourcc('X', 'R', '2', '4');
constexpr uint32_t kDrmFormatArgb8888 = fourcc('A', 'R', '2', '4');
constexpr uint32_t kDrmFormatXbgr8888 = fourcc('X', 'B', '2', '4');
constexpr uint32_t kDrmFormatAbgr8888 = fourcc('A', 'B', '2', '4');

int64_t monotonic_us() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) {
        return 0;
    }
    return static_cast<int64_t>(value.tv_sec) * INT64_C(1000000) +
           static_cast<int64_t>(value.tv_nsec) / INT64_C(1000);
}

/* Small affine matrix in output pixels: x' = a*x + c*y + e, y' = b*x + d*y + f. */
struct Affine {
    float a;
    float b;
    float c;
    float d;
    float e;
    float f;
};

Affine affine_identity() {
    return Affine{1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F};
}

Affine affine_translate(const float x, const float y) {
    return Affine{1.0F, 0.0F, 0.0F, 1.0F, x, y};
}

Affine affine_rotate(const float degrees) {
    const float radians = degrees * 3.14159265358979323846F / 180.0F;
    const float cosine = std::cos(radians);
    const float sine = std::sin(radians);
    return Affine{cosine, sine, -sine, cosine, 0.0F, 0.0F};
}

Affine affine_scale(const float x, const float y) {
    return Affine{x, 0.0F, 0.0F, y, 0.0F, 0.0F};
}

Affine affine_multiply(const Affine& left, const Affine& right) {
    return Affine{
        left.a * right.a + left.c * right.b,
        left.b * right.a + left.d * right.b,
        left.a * right.c + left.c * right.d,
        left.b * right.c + left.d * right.d,
        left.a * right.e + left.c * right.f + left.e,
        left.b * right.e + left.d * right.f + left.f,
    };
}

struct OutputState;
class Adapter;

struct OutputState {
    Adapter* adapter = nullptr;
    uint32_t registry_name = 0U;
    wl_output* output = nullptr;

    int32_t geometry_x = 0;
    int32_t geometry_y = 0;
    int32_t transform_raw = 0;
    std::string make;
    std::string model;
    std::string name;
    std::string description;
    uint32_t mode_width = 0U;
    uint32_t mode_height = 0U;
    int32_t refresh_mhz = 0;
    uint32_t scale = 1U;

    bool geometry_received = false;
    bool mode_received = false;
    bool done_received = false;

    bool selected = false;
    bool activated = false;
    bool surface_closed = false;
    bool info_ready = false;

    std::string stable_id;
    std::string output_name;
    md_output_info_t info{};

    wl_surface* surface = nullptr;
    zwlr_layer_surface_v1* layer_surface = nullptr;
    wl_egl_window* egl_window = nullptr;
    EGLSurface egl_surface = EGL_NO_SURFACE;
    uint32_t buffer_width = 0U;
    uint32_t buffer_height = 0U;

    md_display_t* display = nullptr;
    bool handshake_need_read = true;
    bool handshake_need_write = false;
    bool reconnect_needed = false;
    int64_t next_reconnect_us = 0;

    md_egl_importer_t* importer = nullptr;
    std::vector<GLuint> textures;
    uint32_t imported_fourcc = 0U;
    uint64_t imported_generation = 0U;
    md_display_config_t config{};
    bool has_config = false;

    ext_image_capture_source_v1* pointer_source = nullptr;
    ext_image_copy_capture_cursor_session_v1* cursor_session = nullptr;
    bool pointer_inside = false;
    int32_t hotspot_x = 0;
    int32_t hotspot_y = 0;
};

class Adapter final {
public:
    Adapter(const WaylandAdapterOptions& options, const volatile sig_atomic_t& stop_requested)
        : options_(options), stop_requested_(stop_requested) {}

    ~Adapter();

    Adapter(const Adapter&) = delete;
    Adapter& operator=(const Adapter&) = delete;

    /* 0 = clean signal-driven shutdown, 1 = setup error, 2 = lost connection. */
    int run();

private:
    void fail(const std::string& message);
    void log_error(const char* message);
    bool check_stop() const;

    bool connect_wayland();
    bool initialize_wayland();
    bool initialize_egl();
    bool validate_required_globals();
    bool activate_ready_outputs();

    void on_registry_global(uint32_t name, const char* interface, uint32_t version);
    void on_registry_global_remove(uint32_t name);
    void on_output_done(OutputState* state);

    bool output_has_complete_fields(const OutputState& state) const;
    bool is_live_output(const OutputState* state) const;
    bool compute_output_identity(OutputState* state);
    void activate_output(OutputState* state);
    void create_layer_surface(OutputState* state);
    void destroy_layer_surface(OutputState* state);
    bool resize_egl_surface(OutputState* state, uint32_t width, uint32_t height);

    bool ensure_gl_program(OutputState* state);
    bool make_current(OutputState* state);
    bool import_pool(OutputState* state, const md_buffer_pool_t* pool);
    void release_pool(OutputState* state);
    void draw_clear(OutputState* state);
    bool draw_frame(OutputState* state, md_frame_t* frame);
    void drop_frame(const md_frame_t& frame);
    void destroy_output(OutputState* state);

    void start_display_session(OutputState* state);
    void destroy_display_session(OutputState* state);
    void drive_handshake(OutputState* state);
    void handle_display_readable(OutputState* state);
    void handle_display_writable(OutputState* state);
    void schedule_reconnect(OutputState* state);

    void create_pointer_objects(OutputState* state);
    void destroy_pointer_objects(OutputState* state);
    void send_pointer_motion(OutputState* state, int32_t x, int32_t y);

    void teardown();

    int poll_loop();

    static void registry_global(void* data, wl_registry* registry, uint32_t name,
                                const char* interface, uint32_t version);
    static void registry_global_remove(void* data, wl_registry* registry, uint32_t name);
    static void output_geometry(void* data, wl_output* output, int32_t x, int32_t y,
                                int32_t physical_width, int32_t physical_height,
                                int32_t subpixel, const char* make, const char* model,
                                int32_t transform);
    static void output_mode(void* data, wl_output* output, uint32_t flags, int32_t width,
                            int32_t height, int32_t refresh);
    static void output_done(void* data, wl_output* output);
    static void output_scale(void* data, wl_output* output, int32_t factor);
    static void output_name(void* data, wl_output* output, const char* name);
    static void output_description(void* data, wl_output* output, const char* description);
    static void seat_capabilities(void* data, wl_seat* seat, uint32_t capabilities);
    static void seat_name(void* data, wl_seat* seat, const char* name);
    static void pointer_enter(void* data, wl_pointer* pointer, uint32_t serial,
                              wl_surface* surface, wl_fixed_t sx, wl_fixed_t sy);
    static void pointer_leave(void* data, wl_pointer* pointer, uint32_t serial,
                              wl_surface* surface);
    static void pointer_motion(void* data, wl_pointer* pointer, uint32_t time,
                               wl_fixed_t sx, wl_fixed_t sy);
    static void pointer_button(void* data, wl_pointer* pointer, uint32_t serial,
                               uint32_t time, uint32_t button, uint32_t state);
    static void pointer_axis(void* data, wl_pointer* pointer, uint32_t time,
                             uint32_t axis, wl_fixed_t value);
    static void pointer_frame(void* data, wl_pointer* pointer);
    static void pointer_axis_source(void* data, wl_pointer* pointer, uint32_t source);
    static void pointer_axis_stop(void* data, wl_pointer* pointer, uint32_t time,
                                  uint32_t axis);
    static void pointer_axis_discrete(void* data, wl_pointer* pointer, uint32_t axis,
                                      int32_t discrete);
    static void pointer_axis_value120(void* data, wl_pointer* pointer, uint32_t axis,
                                      int32_t value120);
    static void pointer_axis_relative_direction(void* data, wl_pointer* pointer,
                                                uint32_t axis, uint32_t direction);
    static void pointer_warp(void* data, wl_pointer* pointer, wl_fixed_t sx, wl_fixed_t sy);
    static void layer_surface_configure(void* data, zwlr_layer_surface_v1* layer_surface,
                                        uint32_t serial, uint32_t width, uint32_t height);
    static void layer_surface_closed(void* data, zwlr_layer_surface_v1* layer_surface);
    static void cursor_enter(void* data, ext_image_copy_capture_cursor_session_v1* session);
    static void cursor_leave(void* data, ext_image_copy_capture_cursor_session_v1* session);
    static void cursor_position(void* data, ext_image_copy_capture_cursor_session_v1* session,
                                int32_t x, int32_t y);
    static void cursor_hotspot(void* data, ext_image_copy_capture_cursor_session_v1* session,
                               int32_t x, int32_t y);

    static void on_connected(void* user_data, uint64_t output_id);
    static void on_buffers_ready(void* user_data, const md_buffer_pool_t* pool);
    static void on_buffers_releasing(void* user_data, const md_buffer_pool_t* pool);
    static void on_config(void* user_data, const md_display_config_t* config);
    static void on_frame(void* user_data, const md_frame_t* frame);
    static void on_disconnected(void* user_data, md_result_t reason, const char* message);

    WaylandAdapterOptions options_;
    const volatile sig_atomic_t& stop_requested_;
    bool failed_ = false;
    bool wayland_lost_ = false;
    bool bootstrapped_ = false;
    std::string error_message_;

    wl_display* display_ = nullptr;
    wl_registry* registry_ = nullptr;
    uint32_t compositor_name_ = 0U;
    uint32_t layer_shell_name_ = 0U;
    uint32_t source_manager_name_ = 0U;
    uint32_t capture_manager_name_ = 0U;
    uint32_t seat_name_ = 0U;
    wl_compositor* compositor_ = nullptr;
    zwlr_layer_shell_v1* layer_shell_ = nullptr;
    ext_output_image_capture_source_manager_v1* source_manager_ = nullptr;
    ext_image_copy_capture_manager_v1* capture_manager_ = nullptr;
    wl_seat* seat_ = nullptr;
    wl_pointer* pointer_ = nullptr;
    bool pointer_capable_ = false;

    std::vector<std::unique_ptr<OutputState>> outputs_;

    EGLDisplay egl_display_ = EGL_NO_DISPLAY;
    EGLConfig egl_config_ = nullptr;
    EGLContext egl_context_ = EGL_NO_CONTEXT;
    bool egl_initialized_ = false;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_ = nullptr;
    GLuint program_ = 0U;
    GLint viewport_location_ = -1;
    GLint transform_location_ = -1;
    GLint texture_location_ = -1;

    uint32_t drm_render_major_ = 0U;
    uint32_t drm_render_minor_ = 0U;
    std::vector<md_format_cap_t> formats_;
};

void Adapter::fail(const std::string& message) {
    if (!failed_) {
        failed_ = true;
        error_message_ = message;
        std::fprintf(stderr, "mirage-wayland-layer-shell: %s\n", message.c_str());
    }
}

void Adapter::log_error(const char* const message) {
    std::fprintf(stderr, "mirage-wayland-layer-shell: %s\n", message);
}

bool Adapter::check_stop() const {
    return stop_requested_ != 0;
}

void Adapter::registry_global(void* data, wl_registry* registry, const uint32_t name,
                              const char* const interface, const uint32_t version) {
    static_cast<Adapter*>(data)->on_registry_global(name, interface, version);
    (void)registry;
}

void Adapter::registry_global_remove(void* data, wl_registry* registry, const uint32_t name) {
    static_cast<Adapter*>(data)->on_registry_global_remove(name);
    (void)registry;
}

void Adapter::on_registry_global(const uint32_t name, const char* const interface,
                                 const uint32_t version) {
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        if (version < 3U) {
            fail("wl_compositor version 3 is required for scaled surfaces");
            return;
        }
        compositor_name_ = name;
        compositor_ = static_cast<wl_compositor*>(
            wl_registry_bind(registry_, name, &wl_compositor_interface, 3U));
        if (compositor_ == nullptr) {
            fail("cannot bind wl_compositor");
        }
        return;
    }
    if (std::strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        if (version < 3U) {
            fail("zwlr_layer_shell_v1 version 3 is required");
            return;
        }
        layer_shell_name_ = name;
        layer_shell_ = static_cast<zwlr_layer_shell_v1*>(
            wl_registry_bind(registry_, name, &zwlr_layer_shell_v1_interface, 3U));
        if (layer_shell_ == nullptr) {
            fail("cannot bind zwlr_layer_shell_v1");
        }
        return;
    }
    if (std::strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) == 0) {
        source_manager_name_ = name;
        source_manager_ = static_cast<ext_output_image_capture_source_manager_v1*>(
            wl_registry_bind(registry_, name,
                             &ext_output_image_capture_source_manager_v1_interface, 1U));
        if (source_manager_ == nullptr) {
            fail("cannot bind ext_output_image_capture_source_manager_v1");
        }
        return;
    }
    if (std::strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
        capture_manager_name_ = name;
        capture_manager_ = static_cast<ext_image_copy_capture_manager_v1*>(wl_registry_bind(
            registry_, name, &ext_image_copy_capture_manager_v1_interface, 1U));
        if (capture_manager_ == nullptr) {
            fail("cannot bind ext_image_copy_capture_manager_v1");
        }
        return;
    }
    if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        /* Seat events are only needed for the pointer-capture chain.  Version 5
         * is the first release-capable seat, so older bindings are rejected
         * explicitly instead of being destroyed through a private proxy. */
        if (!options_.pointer_position) {
            return;
        }
        if (version < 5U) {
            fail("wl_seat version 5 is required for --pointer-position");
            return;
        }
        seat_name_ = name;
        seat_ = static_cast<wl_seat*>(
            wl_registry_bind(registry_, name, &wl_seat_interface, 5U));
        if (seat_ == nullptr) {
            fail("cannot bind wl_seat");
            return;
        }
        static const wl_seat_listener listener{
            .capabilities = &Adapter::seat_capabilities,
            .name = &Adapter::seat_name,
        };
        if (wl_seat_add_listener(seat_, &listener, this) != 0) {
            fail("cannot install wl_seat listener");
        }
        return;
    }
    if (std::strcmp(interface, wl_output_interface.name) == 0) {
        if (version < 3U) {
            fail("wl_output version 3 is required to release the output object");
            return;
        }
        auto state = std::make_unique<OutputState>();
        state->adapter = this;
        state->registry_name = name;
        state->output = static_cast<wl_output*>(
            wl_registry_bind(registry_, name, &wl_output_interface, std::min(version, 4U)));
        if (state->output == nullptr) {
            fail("cannot bind wl_output");
            return;
        }
        static const wl_output_listener listener{
            .geometry = &Adapter::output_geometry,
            .mode = &Adapter::output_mode,
            .done = &Adapter::output_done,
            .scale = &Adapter::output_scale,
            .name = &Adapter::output_name,
            .description = &Adapter::output_description,
        };
        if (wl_output_add_listener(state->output, &listener, state.get()) != 0) {
            wl_output_release(state->output);
            fail("cannot install wl_output listener");
            return;
        }
        outputs_.push_back(std::move(state));
    }
}

void Adapter::on_registry_global_remove(const uint32_t name) {
    for (auto iterator = outputs_.begin(); iterator != outputs_.end(); ++iterator) {
        if ((*iterator)->registry_name == name) {
            destroy_output(iterator->get());
            outputs_.erase(iterator);
            return;
        }
    }
    if (name == compositor_name_ || name == layer_shell_name_ || name == seat_name_ ||
        name == source_manager_name_ || name == capture_manager_name_) {
        /* A required global disappearing invalidates every surface. Reconnect
         * after the fixed interval instead of guessing a replacement object. */
        log_error("a required Wayland global was removed; reconnecting");
        wayland_lost_ = true;
    }
}

void Adapter::output_geometry(void* data, wl_output* output, const int32_t x, const int32_t y,
                              const int32_t physical_width, const int32_t physical_height,
                              const int32_t subpixel, const char* make, const char* model,
                              const int32_t transform) {
    OutputState* const state = static_cast<OutputState*>(data);
    state->geometry_x = x;
    state->geometry_y = y;
    state->transform_raw = transform;
    state->make = make != nullptr ? make : "";
    state->model = model != nullptr ? model : "";
    state->geometry_received = true;
    (void)output;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
}

void Adapter::output_mode(void* data, wl_output* output, const uint32_t flags,
                          const int32_t width, const int32_t height, const int32_t refresh) {
    OutputState* const state = static_cast<OutputState*>(data);
    if ((flags & WL_OUTPUT_MODE_CURRENT) != 0U) {
        if (width <= 0 || height <= 0) {
            state->adapter->fail("wl_output reported a non-positive current mode");
            return;
        }
        state->mode_width = static_cast<uint32_t>(width);
        state->mode_height = static_cast<uint32_t>(height);
        state->refresh_mhz = refresh;
        state->mode_received = true;
    }
    (void)output;
}

void Adapter::output_done(void* data, wl_output* output) {
    OutputState* const state = static_cast<OutputState*>(data);
    state->done_received = true;
    if (state->adapter->bootstrapped_) {
        state->adapter->on_output_done(state);
    }
    (void)output;
}

void Adapter::output_scale(void* data, wl_output* output, const int32_t factor) {
    OutputState* const state = static_cast<OutputState*>(data);
    if (factor <= 0) {
        state->adapter->fail("wl_output reported an invalid scale");
        return;
    }
    state->scale = static_cast<uint32_t>(factor);
    (void)output;
}

void Adapter::output_name(void* data, wl_output* output, const char* const name) {
    OutputState* const state = static_cast<OutputState*>(data);
    state->name = name != nullptr ? name : "";
    (void)output;
}

void Adapter::output_description(void* data, wl_output* output,
                                 const char* const description) {
    OutputState* const state = static_cast<OutputState*>(data);
    state->description = description != nullptr ? description : "";
    (void)output;
}

void Adapter::seat_capabilities(void* data, wl_seat* seat, const uint32_t capabilities) {
    Adapter* const adapter = static_cast<Adapter*>(data);
    const bool has_pointer = (capabilities & WL_SEAT_CAPABILITY_POINTER) != 0U;
    if (has_pointer && adapter->pointer_ == nullptr) {
        adapter->pointer_ = wl_seat_get_pointer(seat);
        if (adapter->pointer_ == nullptr) {
            adapter->fail("cannot create wl_pointer");
            return;
        }
        static const wl_pointer_listener listener{
            .enter = &Adapter::pointer_enter,
            .leave = &Adapter::pointer_leave,
            .motion = &Adapter::pointer_motion,
            .button = &Adapter::pointer_button,
            .axis = &Adapter::pointer_axis,
            .frame = &Adapter::pointer_frame,
            .axis_source = &Adapter::pointer_axis_source,
            .axis_stop = &Adapter::pointer_axis_stop,
            .axis_discrete = &Adapter::pointer_axis_discrete,
            .axis_value120 = &Adapter::pointer_axis_value120,
            .axis_relative_direction = &Adapter::pointer_axis_relative_direction,
            .warp = &Adapter::pointer_warp,
        };
        if (wl_pointer_add_listener(adapter->pointer_, &listener, adapter) != 0) {
            adapter->fail("cannot install wl_pointer listener");
            return;
        }
    }
    if (!has_pointer && adapter->pointer_ != nullptr) {
        for (const std::unique_ptr<OutputState>& output : adapter->outputs_) {
            adapter->destroy_pointer_objects(output.get());
        }
        wl_pointer_release(adapter->pointer_);
        adapter->pointer_ = nullptr;
    }
    adapter->pointer_capable_ = has_pointer;
    if (has_pointer && adapter->bootstrapped_) {
        for (const std::unique_ptr<OutputState>& output : adapter->outputs_) {
            if (output->activated) {
                adapter->create_pointer_objects(output.get());
            }
        }
    }
}

void Adapter::seat_name(void*, wl_seat*, const char*) {}

/* wl_pointer events are not forwarded; position comes from ext-image-copy-capture. */
void Adapter::pointer_enter(void*, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {}
void Adapter::pointer_leave(void*, wl_pointer*, uint32_t, wl_surface*) {}
void Adapter::pointer_motion(void*, wl_pointer*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void Adapter::pointer_button(void*, wl_pointer*, uint32_t, uint32_t, uint32_t, uint32_t) {}
void Adapter::pointer_axis(void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {}
void Adapter::pointer_frame(void*, wl_pointer*) {}
void Adapter::pointer_axis_source(void*, wl_pointer*, uint32_t) {}
void Adapter::pointer_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
void Adapter::pointer_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}
void Adapter::pointer_axis_value120(void*, wl_pointer*, uint32_t, int32_t) {}
void Adapter::pointer_axis_relative_direction(void*, wl_pointer*, uint32_t, uint32_t) {}
void Adapter::pointer_warp(void*, wl_pointer*, wl_fixed_t, wl_fixed_t) {}

bool Adapter::connect_wayland() {
    const char* const name = options_.wayland_display.empty() ? nullptr
                                                              : options_.wayland_display.c_str();
    display_ = wl_display_connect(name);
    if (display_ == nullptr) {
        fail("cannot connect to the Wayland compositor");
        return false;
    }
    registry_ = wl_display_get_registry(display_);
    if (registry_ == nullptr) {
        fail("cannot create wl_registry");
        return false;
    }
    static const wl_registry_listener listener{
        .global = &Adapter::registry_global,
        .global_remove = &Adapter::registry_global_remove,
    };
    if (wl_registry_add_listener(registry_, &listener, this) != 0) {
        fail("cannot install wl_registry listener");
        return false;
    }
    return true;
}

bool Adapter::initialize_wayland() {
    if (wl_display_roundtrip(display_) < 0 || wl_display_roundtrip(display_) < 0) {
        fail("Wayland registry initialization failed");
        return false;
    }
    return !failed_;
}

bool Adapter::validate_required_globals() {
    if (compositor_ == nullptr) {
        fail("compositor does not provide wl_compositor");
        return false;
    }
    if (layer_shell_ == nullptr) {
        fail("compositor does not provide zwlr_layer_shell_v1");
        return false;
    }
    if (options_.pointer_position) {
        if (source_manager_ == nullptr) {
            fail("--pointer-position requires ext_output_image_capture_source_manager_v1");
            return false;
        }
        if (capture_manager_ == nullptr) {
            fail("--pointer-position requires ext_image_copy_capture_manager_v1");
            return false;
        }
        if (seat_ == nullptr || pointer_ == nullptr || !pointer_capable_) {
            fail("--pointer-position requires a wl_seat with pointer capability");
            return false;
        }
    }
    if (outputs_.empty()) {
        fail("compositor advertised no wl_output");
        return false;
    }
    return true;
}

bool Adapter::output_has_complete_fields(const OutputState& state) const {
    return state.done_received && state.geometry_received && state.mode_received &&
           state.scale > 0U && state.transform_raw >= 0 && state.transform_raw <= 7;
}

bool Adapter::is_live_output(const OutputState* const state) const {
    /* wl_display_dispatch_pending() can remove and erase an output while a
     * broker poll descriptor still names it.  Comparing raw pointers is safe;
     * the broker loop uses this check before dereferencing. */
    for (const std::unique_ptr<OutputState>& output : outputs_) {
        if (output.get() == state) {
            return true;
        }
    }
    return false;
}

bool Adapter::compute_output_identity(OutputState* const state) {
    if (!output_has_complete_fields(*state)) {
        return false;
    }
    /* wl_output.mode is in hardware pixels before the output transform is
     * applied.  The desktop-facing logical size therefore swaps axes for the
     * 90/270 transforms, matching how the compositor lays the output out. */
    const bool swaps_axes = state->transform_raw == 1 || state->transform_raw == 3 ||
                            state->transform_raw == 5 || state->transform_raw == 7;
    const uint32_t source_width = swaps_axes ? state->mode_height : state->mode_width;
    const uint32_t source_height = swaps_axes ? state->mode_width : state->mode_height;
    const uint32_t logical_width = (source_width + state->scale - 1U) / state->scale;
    const uint32_t logical_height = (source_height + state->scale - 1U) / state->scale;
    if (logical_width == 0U || logical_height == 0U) {
        fail("wl_output logical size is zero");
        return false;
    }

    std::string position_identity = "wayland:";
    position_identity += std::to_string(state->geometry_x);
    position_identity += ",";
    position_identity += std::to_string(state->geometry_y);
    position_identity += ":";
    position_identity += std::to_string(logical_width);
    position_identity += "x";
    position_identity += std::to_string(logical_height);

    if (!state->name.empty()) {
        state->stable_id = "wayland:" + state->name;
        state->output_name = !state->description.empty() ? state->description : state->name;
    } else {
        state->stable_id = position_identity;
        state->output_name = !state->description.empty() ? state->description
                                                          : position_identity;
    }

    state->info.stable_id = state->stable_id.c_str();
    state->info.name = state->output_name.c_str();
    state->info.physical_width = state->mode_width;
    state->info.physical_height = state->mode_height;
    state->info.logical_width = logical_width;
    state->info.logical_height = logical_height;
    state->info.logical_x = state->geometry_x;
    state->info.logical_y = state->geometry_y;
    state->info.scale_120 = state->scale * 120U;
    state->info.refresh_mhz =
        state->refresh_mhz > 0 ? static_cast<uint32_t>(state->refresh_mhz) : 0U;
    /* output_has_complete_fields() rejects transforms outside wl_output's
     * defined 0..7 range, which is also the public md_transform_t range. */
    state->info.transform = static_cast<md_transform_t>(state->transform_raw);
    state->info.drm_render_major = drm_render_major_;
    state->info.drm_render_minor = drm_render_minor_;
    state->info.input_caps = options_.pointer_position
                                 ? static_cast<uint64_t>(MD_INPUT_POINTER_MOTION)
                                 : UINT64_C(0);
    state->info_ready = true;
    return true;
}

void Adapter::on_output_done(OutputState* const state) {
    if (!compute_output_identity(state)) {
        return;
    }
    if (!options_.output_name.empty() && state->name != options_.output_name) {
        return;
    }
    state->selected = true;
    if (!state->activated) {
        activate_output(state);
        return;
    }
    if (state->surface != nullptr) {
        wl_surface_set_buffer_scale(state->surface, static_cast<int32_t>(state->scale));
        wl_surface_commit(state->surface);
    }
    /* The EGL window is in physical buffer pixels; wl_surface_set_buffer_scale
     * handles the logical-to-physical mapping, so only rebuild it when the
     * physical dimensions really change (scale, mode, or transform update). */
    if (state->egl_surface != EGL_NO_SURFACE) {
        const uint64_t desired_width =
            static_cast<uint64_t>(state->info.logical_width) * state->scale;
        const uint64_t desired_height =
            static_cast<uint64_t>(state->info.logical_height) * state->scale;
        if (desired_width != static_cast<uint64_t>(state->buffer_width) ||
            desired_height != static_cast<uint64_t>(state->buffer_height)) {
            (void)resize_egl_surface(state, state->info.logical_width,
                                     state->info.logical_height);
        }
    }
    if (state->display != nullptr &&
        md_display_connection_state(state->display) == MD_CONNECTION_READY) {
        const md_result_t update = md_display_update_output(state->display, &state->info);
        if (update != MD_OK && update != MD_ERR_WOULD_BLOCK) {
            schedule_reconnect(state);
        }
    }
}

void Adapter::activate_output(OutputState* const state) {
    if (!state->info_ready || state->activated) {
        return;
    }
    state->surface_closed = false;
    state->activated = true;
    create_layer_surface(state);
    create_pointer_objects(state);
}

void Adapter::create_layer_surface(OutputState* const state) {
    if (compositor_ == nullptr || layer_shell_ == nullptr || state->output == nullptr) {
        return;
    }
    state->surface = wl_compositor_create_surface(compositor_);
    if (state->surface == nullptr) {
        fail("cannot create wl_surface");
        return;
    }
    wl_region* const empty_region = wl_compositor_create_region(compositor_);
    if (empty_region == nullptr) {
        wl_surface_destroy(state->surface);
        state->surface = nullptr;
        fail("cannot create empty input region");
        return;
    }
    wl_surface_set_input_region(state->surface, empty_region);
    wl_region_destroy(empty_region);
    wl_surface_set_buffer_scale(state->surface, static_cast<int32_t>(state->scale));

    state->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell_, state->surface, state->output, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
        kLayerNamespace);
    if (state->layer_surface == nullptr) {
        wl_surface_destroy(state->surface);
        state->surface = nullptr;
        fail("cannot create layer-surface role");
        return;
    }
    static const zwlr_layer_surface_v1_listener listener{
        .configure = &Adapter::layer_surface_configure,
        .closed = &Adapter::layer_surface_closed,
    };
    if (zwlr_layer_surface_v1_add_listener(state->layer_surface, &listener, state) != 0) {
        zwlr_layer_surface_v1_destroy(state->layer_surface);
        state->layer_surface = nullptr;
        wl_surface_destroy(state->surface);
        state->surface = nullptr;
        fail("cannot install layer-surface listener");
        return;
    }
    zwlr_layer_surface_v1_set_size(state->layer_surface, 0U, 0U);
    zwlr_layer_surface_v1_set_anchor(
        state->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(state->layer_surface, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        state->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(state->surface);
}

void Adapter::destroy_layer_surface(OutputState* const state) {
    if (state->egl_surface != EGL_NO_SURFACE) {
        eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (eglDestroySurface(egl_display_, state->egl_surface) != EGL_TRUE) {
            log_error("cannot destroy EGL window surface");
        }
        state->egl_surface = EGL_NO_SURFACE;
    }
    if (state->egl_window != nullptr) {
        wl_egl_window_destroy(state->egl_window);
        state->egl_window = nullptr;
    }
    if (state->layer_surface != nullptr) {
        zwlr_layer_surface_v1_destroy(state->layer_surface);
        state->layer_surface = nullptr;
    }
    if (state->surface != nullptr) {
        wl_surface_destroy(state->surface);
        state->surface = nullptr;
    }
    state->buffer_width = 0U;
    state->buffer_height = 0U;
}

bool Adapter::resize_egl_surface(OutputState* const state, const uint32_t width,
                                 const uint32_t height) {
    if (width == 0U || height == 0U || state->surface == nullptr) {
        return false;
    }
    const int32_t pixel_width = static_cast<int32_t>(width * state->scale);
    const int32_t pixel_height = static_cast<int32_t>(height * state->scale);
    if (state->egl_window == nullptr) {
        state->egl_window = wl_egl_window_create(state->surface, pixel_width, pixel_height);
        if (state->egl_window == nullptr) {
            fail("cannot create wl_egl_window");
            return false;
        }
        state->egl_surface = eglCreateWindowSurface(
            egl_display_, egl_config_, state->egl_window, nullptr);
        if (state->egl_surface == EGL_NO_SURFACE) {
            fail("cannot create EGL window surface");
            return false;
        }
    } else {
        wl_egl_window_resize(state->egl_window, pixel_width, pixel_height, 0, 0);
    }
    EGLint queried_width = 0;
    EGLint queried_height = 0;
    if (eglQuerySurface(egl_display_, state->egl_surface, EGL_WIDTH, &queried_width) != EGL_TRUE ||
        eglQuerySurface(egl_display_, state->egl_surface, EGL_HEIGHT, &queried_height) != EGL_TRUE ||
        queried_width <= 0 || queried_height <= 0) {
        fail("cannot query EGL surface size");
        return false;
    }
    state->buffer_width = static_cast<uint32_t>(queried_width);
    state->buffer_height = static_cast<uint32_t>(queried_height);
    if (!make_current(state)) {
        return false;
    }
    draw_clear(state);
    return true;
}

void Adapter::layer_surface_configure(void* data,
                                      zwlr_layer_surface_v1* const layer_surface,
                                      const uint32_t serial, const uint32_t width,
                                      const uint32_t height) {
    OutputState* const state = static_cast<OutputState*>(data);
    zwlr_layer_surface_v1_ack_configure(layer_surface, serial);
    const uint32_t effective_width = width != 0U ? width : state->info.logical_width;
    const uint32_t effective_height = height != 0U ? height : state->info.logical_height;
    if (!state->adapter->resize_egl_surface(state, effective_width, effective_height)) {
        return;
    }
    /* The context is current after resize_egl_surface() succeeds.  Broker
     * dispatch paces presentation, so swaps must not throttle on vblank. */
    if (eglSwapInterval(state->adapter->egl_display_, 0) != EGL_TRUE) {
        state->adapter->fail("cannot disable EGL swap interval");
        return;
    }
    if (state->display == nullptr && !state->adapter->failed_) {
        state->adapter->start_display_session(state);
    }
}

void Adapter::layer_surface_closed(void* data,
                                   zwlr_layer_surface_v1* const layer_surface) {
    OutputState* const state = static_cast<OutputState*>(data);
    state->surface_closed = true;
    state->activated = false;
    state->selected = false;
    state->adapter->destroy_display_session(state);
    state->adapter->destroy_layer_surface(state);
    std::fprintf(stderr, "mirage-wayland-layer-shell: layer surface closed for %s\n",
                 state->stable_id.c_str());
    /* Do not immediately recreate the role: a closed event means this surface
     * is no longer shown.  A later wl_output done event will activate the
     * output again with the current geometry, while registry removal tears the
     * whole output down. */
    (void)layer_surface;
}

void Adapter::create_pointer_objects(OutputState* const state) {
    if (!options_.pointer_position || pointer_ == nullptr || source_manager_ == nullptr ||
        capture_manager_ == nullptr || state->cursor_session != nullptr) {
        return;
    }
    state->pointer_source = ext_output_image_capture_source_manager_v1_create_source(
        source_manager_, state->output);
    if (state->pointer_source == nullptr) {
        fail("cannot create output image capture source");
        return;
    }
    state->cursor_session =
        ext_image_copy_capture_manager_v1_create_pointer_cursor_session(
            capture_manager_, state->pointer_source, pointer_);
    if (state->cursor_session == nullptr) {
        fail("cannot create pointer cursor capture session");
        return;
    }
    static const ext_image_copy_capture_cursor_session_v1_listener listener{
        .enter = &Adapter::cursor_enter,
        .leave = &Adapter::cursor_leave,
        .position = &Adapter::cursor_position,
        .hotspot = &Adapter::cursor_hotspot,
    };
    if (ext_image_copy_capture_cursor_session_v1_add_listener(
            state->cursor_session, &listener, state) != 0) {
        fail("cannot install cursor-session listener");
    }
}

void Adapter::destroy_pointer_objects(OutputState* const state) {
    if (state->cursor_session != nullptr) {
        ext_image_copy_capture_cursor_session_v1_destroy(state->cursor_session);
        state->cursor_session = nullptr;
    }
    if (state->pointer_source != nullptr) {
        ext_image_capture_source_v1_destroy(state->pointer_source);
        state->pointer_source = nullptr;
    }
    state->pointer_inside = false;
}

void Adapter::cursor_enter(void* data,
                           ext_image_copy_capture_cursor_session_v1* const session) {
    static_cast<OutputState*>(data)->pointer_inside = true;
    (void)session;
}

void Adapter::cursor_leave(void* data,
                           ext_image_copy_capture_cursor_session_v1* const session) {
    static_cast<OutputState*>(data)->pointer_inside = false;
    (void)session;
}

void Adapter::cursor_position(void* data,
                              ext_image_copy_capture_cursor_session_v1* const session,
                              const int32_t x, const int32_t y) {
    OutputState* const state = static_cast<OutputState*>(data);
    if (state->pointer_inside) {
        state->adapter->send_pointer_motion(state, x, y);
    }
    (void)session;
}

void Adapter::cursor_hotspot(void* data,
                             ext_image_copy_capture_cursor_session_v1* const session,
                             const int32_t x, const int32_t y) {
    OutputState* const state = static_cast<OutputState*>(data);
    state->hotspot_x = x;
    state->hotspot_y = y;
    (void)session;
}

void Adapter::send_pointer_motion(OutputState* const state, const int32_t x,
                                  const int32_t y) {
    if (state->display == nullptr ||
        md_display_connection_state(state->display) != MD_CONNECTION_READY) {
        return;
    }
    const int64_t timestamp = monotonic_us();
    const md_result_t result = md_display_send_pointer_motion(
        state->display, static_cast<float>(x), static_cast<float>(y),
        static_cast<uint64_t>(timestamp), 0U);
    if (result != MD_OK && result != MD_ERR_WOULD_BLOCK) {
        std::fprintf(stderr,
                     "mirage-wayland-layer-shell: pointer motion send failed (%d)\n",
                     static_cast<int>(result));
        schedule_reconnect(state);
    }
}

bool Adapter::make_current(OutputState* const state) {
    if (state->egl_surface == EGL_NO_SURFACE || egl_context_ == EGL_NO_CONTEXT) {
        return false;
    }
    if (eglMakeCurrent(egl_display_, state->egl_surface, state->egl_surface, egl_context_) !=
        EGL_TRUE) {
        fail("cannot make the output EGL surface current");
        return false;
    }
    return true;
}

GLuint compile_shader(const GLenum type, const char* const source) {
    const GLuint shader = glCreateShader(type);
    if (shader == 0U) {
        return 0U;
    }
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        std::array<char, 1024U> log{};
        GLsizei length = 0;
        glGetShaderInfoLog(shader, static_cast<GLsizei>(log.size()), &length, log.data());
        std::fprintf(stderr, "mirage-wayland-layer-shell: shader compile failed: %.*s\n",
                     static_cast<int>(length), log.data());
        glDeleteShader(shader);
        return 0U;
    }
    return shader;
}

bool Adapter::ensure_gl_program(OutputState* const state) {
    if (program_ != 0U) {
        return true;
    }
    if (!make_current(state)) {
        return false;
    }
    const char* const vertex_source =
        "#version 100\n"
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "uniform vec2 u_viewport;\n"
        "uniform mat3 u_transform;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "  vec3 p = u_transform * vec3(a_pos, 1.0);\n"
        "  vec2 ndc = vec2(p.x / u_viewport.x * 2.0 - 1.0, 1.0 - p.y / u_viewport.y * 2.0);\n"
        "  gl_Position = vec4(ndc, 0.0, 1.0);\n"
        "  v_uv = a_uv;\n"
        "}\n";
    const char* const fragment_source =
        "#version 100\n"
        "precision mediump float;\n"
        "uniform sampler2D u_texture;\n"
        "varying vec2 v_uv;\n"
        "void main() { gl_FragColor = texture2D(u_texture, v_uv); }\n";
    const GLuint vertex_shader = compile_shader(GL_VERTEX_SHADER, vertex_source);
    const GLuint fragment_shader = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
    if (vertex_shader == 0U || fragment_shader == 0U) {
        if (vertex_shader != 0U) glDeleteShader(vertex_shader);
        if (fragment_shader != 0U) glDeleteShader(fragment_shader);
        fail("cannot compile GLES2 shaders");
        return false;
    }
    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex_shader);
    glAttachShader(program, fragment_shader);
    glBindAttribLocation(program, 0U, "a_pos");
    glBindAttribLocation(program, 1U, "a_uv");
    glLinkProgram(program);
    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        std::array<char, 1024U> log{};
        GLsizei length = 0;
        glGetProgramInfoLog(program, static_cast<GLsizei>(log.size()), &length, log.data());
        std::fprintf(stderr, "mirage-wayland-layer-shell: shader link failed: %.*s\n",
                     static_cast<int>(length), log.data());
        glDeleteProgram(program);
        fail("cannot link GLES2 program");
        return false;
    }
    program_ = program;
    viewport_location_ = glGetUniformLocation(program_, "u_viewport");
    transform_location_ = glGetUniformLocation(program_, "u_transform");
    texture_location_ = glGetUniformLocation(program_, "u_texture");
    if (viewport_location_ < 0 || transform_location_ < 0 || texture_location_ < 0) {
        fail("GLES2 program is missing required uniforms");
        return false;
    }
    return true;
}

bool Adapter::import_pool(OutputState* const state, const md_buffer_pool_t* const pool) {
    if (state->egl_surface == EGL_NO_SURFACE || !make_current(state) ||
        !ensure_gl_program(state)) {
        return false;
    }
    release_pool(state);
    if (state->importer == nullptr) {
        const md_egl_context_t context{.display = egl_display_};
        state->importer = md_egl_importer_new(&context);
        if (state->importer == nullptr) {
            log_error("EGL DMA-BUF importer unavailable");
            return false;
        }
    }
    if (md_egl_importer_import_pool(state->importer, pool) != MD_OK) {
        log_error("DMA-BUF pool import failed");
        md_egl_importer_release_pool(state->importer);
        return false;
    }
    const md_egl_imported_pool_t* const imported = md_egl_importer_pool(state->importer);
    if (imported == nullptr) {
        md_egl_importer_release_pool(state->importer);
        return false;
    }
    state->textures.resize(imported->buffer_count);
    glGenTextures(static_cast<GLsizei>(state->textures.size()), state->textures.data());
    for (uint32_t index = 0U; index < imported->buffer_count; ++index) {
        glBindTexture(GL_TEXTURE_2D, state->textures[index]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        image_target_(GL_TEXTURE_2D, imported->images[index]);
    }
    glBindTexture(GL_TEXTURE_2D, 0U);
    state->imported_fourcc = imported->fourcc;
    state->imported_generation = pool->generation;
    return true;
}

void Adapter::release_pool(OutputState* const state) {
    if (!state->textures.empty()) {
        if (make_current(state)) {
            glDeleteTextures(static_cast<GLsizei>(state->textures.size()),
                             state->textures.data());
        }
        state->textures.clear();
    }
    if (state->importer != nullptr) {
        md_egl_importer_release_pool(state->importer);
    }
    state->imported_fourcc = 0U;
    state->imported_generation = 0U;
}

void Adapter::draw_clear(OutputState* const state) {
    if (state->egl_surface == EGL_NO_SURFACE || !make_current(state)) {
        return;
    }
    const std::array<float, 4U> default_clear{0.0F, 0.0F, 0.0F, 1.0F};
    const float* const clear = state->has_config ? state->config.clear_color
                                                 : default_clear.data();
    glViewport(0, 0, static_cast<GLsizei>(state->buffer_width),
               static_cast<GLsizei>(state->buffer_height));
    glClearColor(clear[0U], clear[1U], clear[2U], clear[3U]);
    glClear(GL_COLOR_BUFFER_BIT);
    if (eglSwapBuffers(egl_display_, state->egl_surface) != EGL_TRUE) {
        log_error("eglSwapBuffers failed while clearing");
    }
}

bool Adapter::draw_frame(OutputState* const state, md_frame_t* const frame) {
    if (state->egl_surface == EGL_NO_SURFACE || state->importer == nullptr ||
        frame->buffer_generation != state->imported_generation ||
        frame->buffer_index >= state->textures.size() || !ensure_gl_program(state) ||
        !make_current(state)) {
        return false;
    }
    const int32_t acquire_fd = frame->acquire_sync_fd;
    frame->acquire_sync_fd = -1;
    /* md_egl_wait_acquire_sync consumes the acquire descriptor on every path. */
    if (md_egl_wait_acquire_sync(state->importer, acquire_fd) != MD_OK) {
        return false;
    }
    const md_egl_imported_pool_t* const imported = md_egl_importer_pool(state->importer);
    if (imported == nullptr) {
        return false;
    }

    const float viewport_width = static_cast<float>(state->buffer_width);
    const float viewport_height = static_cast<float>(state->buffer_height);
    const bool has_destination =
        state->has_config && state->config.destination.width > 0.0F &&
        state->config.destination.height > 0.0F;
    const float destination_x = has_destination ? state->config.destination.x : 0.0F;
    const float destination_y = has_destination ? state->config.destination.y : 0.0F;
    const float destination_width =
        has_destination ? state->config.destination.width : viewport_width;
    const float destination_height =
        has_destination ? state->config.destination.height : viewport_height;
    const bool has_source = state->has_config && state->config.source.width > 0.0F &&
                            state->config.source.height > 0.0F;
    const float source_x = has_source ? state->config.source.x : 0.0F;
    const float source_y = has_source ? state->config.source.y : 0.0F;
    const float source_width =
        has_source ? state->config.source.width : static_cast<float>(imported->width);
    const float source_height =
        has_source ? state->config.source.height : static_cast<float>(imported->height);
    const float u0 = source_x / static_cast<float>(imported->width);
    const float v0 = source_y / static_cast<float>(imported->height);
    const float u1 = (source_x + source_width) / static_cast<float>(imported->width);
    const float v1 = (source_y + source_height) / static_cast<float>(imported->height);

    Affine transform = affine_identity();
    const md_transform_t transform_value =
        state->has_config ? state->config.transform : state->info.transform;
    if (transform_value != MD_TRANSFORM_NORMAL) {
        const bool swaps = transform_value == MD_TRANSFORM_90 ||
                           transform_value == MD_TRANSFORM_270 ||
                           transform_value == MD_TRANSFORM_FLIPPED_90 ||
                           transform_value == MD_TRANSFORM_FLIPPED_270;
        const float pre_width = swaps ? viewport_height : viewport_width;
        const float pre_height = swaps ? viewport_width : viewport_height;
        Affine rotate = affine_identity();
        switch (transform_value) {
        case MD_TRANSFORM_NORMAL: break;
        case MD_TRANSFORM_90: rotate = affine_rotate(90.0F); break;
        case MD_TRANSFORM_180: rotate = affine_rotate(180.0F); break;
        case MD_TRANSFORM_270: rotate = affine_rotate(270.0F); break;
        case MD_TRANSFORM_FLIPPED: break;
        case MD_TRANSFORM_FLIPPED_90: rotate = affine_rotate(90.0F); break;
        case MD_TRANSFORM_FLIPPED_180: rotate = affine_rotate(180.0F); break;
        case MD_TRANSFORM_FLIPPED_270: rotate = affine_rotate(270.0F); break;
        }
        const bool flipped = transform_value == MD_TRANSFORM_FLIPPED ||
                             transform_value == MD_TRANSFORM_FLIPPED_90 ||
                             transform_value == MD_TRANSFORM_FLIPPED_180 ||
                             transform_value == MD_TRANSFORM_FLIPPED_270;
        const Affine flip = flipped ? affine_scale(-1.0F, 1.0F) : affine_identity();
        transform = affine_multiply(
            affine_translate(viewport_width / 2.0F, viewport_height / 2.0F),
            affine_multiply(
                rotate,
                affine_multiply(flip, affine_translate(-pre_width / 2.0F, -pre_height / 2.0F))));
    }

    const float x0 = destination_x;
    const float y0 = destination_y;
    const float x1 = destination_x + destination_width;
    const float y1 = destination_y + destination_height;
    const std::array<float, 12U> positions{
        x0, y0, x1, y0, x0, y1,
        x0, y1, x1, y0, x1, y1,
    };
    const std::array<float, 12U> uvs{
        u0, v0, u1, v0, u0, v1,
        u0, v1, u1, v0, u1, v1,
    };
    const std::array<float, 9U> matrix{
        transform.a, transform.b, 0.0F,
        transform.c, transform.d, 0.0F,
        transform.e, transform.f, 1.0F,
    };

    glViewport(0, 0, static_cast<GLsizei>(state->buffer_width),
               static_cast<GLsizei>(state->buffer_height));
    const std::array<float, 4U> default_clear{0.0F, 0.0F, 0.0F, 1.0F};
    const float* const clear = state->has_config ? state->config.clear_color
                                                 : default_clear.data();
    glClearColor(clear[0U], clear[1U], clear[2U], clear[3U]);
    glClear(GL_COLOR_BUFFER_BIT);
    /* The producer's ARGB scanout is premultiplied alpha.  RGBX formats carry
     * no meaningful transparency, so only enable the premultiplied path for
     * ARGB/ABGR pools; otherwise an opaque wallpaper would be dimmed. */
    const bool premultiplied = state->imported_fourcc == kDrmFormatArgb8888 ||
                               state->imported_fourcc == kDrmFormatAbgr8888;
    if (premultiplied) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
    glUseProgram(program_);
    glUniform2f(viewport_location_, viewport_width, viewport_height);
    glUniformMatrix3fv(transform_location_, 1, GL_FALSE, matrix.data());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, state->textures[frame->buffer_index]);
    glUniform1i(texture_location_, 0);
    glEnableVertexAttribArray(0U);
    glVertexAttribPointer(0U, 2, GL_FLOAT, GL_FALSE, 0, positions.data());
    glEnableVertexAttribArray(1U);
    glVertexAttribPointer(1U, 2, GL_FLOAT, GL_FALSE, 0, uvs.data());
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0U);
    glDisableVertexAttribArray(1U);
    glBindTexture(GL_TEXTURE_2D, 0U);
    glUseProgram(0U);
    if (premultiplied) {
        glDisable(GL_BLEND);
    }
    if (eglSwapBuffers(egl_display_, state->egl_surface) != EGL_TRUE) {
        log_error("eglSwapBuffers failed while presenting a frame");
        return false;
    }

    const int32_t release_fd = frame->release_syncobj_fd;
    frame->release_syncobj_fd = -1;
    /* The release helper consumes the syncobj FD on every path.  A failure is
     * reported but cannot be retried with the same descriptor. */
    if (md_egl_release_after_current_context(state->importer, release_fd) != MD_OK) {
        log_error("EGL release fence failed");
    }
    return true;
}

void Adapter::drop_frame(const md_frame_t& frame) {
    if (frame.acquire_sync_fd >= 0 && close(frame.acquire_sync_fd) != 0) {
        log_error("cannot close dropped frame acquire FD");
    }
    if (frame.release_syncobj_fd >= 0 &&
        md_display_signal_release_syncobj(frame.release_syncobj_fd) != MD_OK) {
        log_error("cannot signal dropped frame release syncobj");
    }
}

void Adapter::on_buffers_ready(void* user_data, const md_buffer_pool_t* const pool) {
    OutputState* const state = static_cast<OutputState*>(user_data);
    /* A failed GPU import does not transfer the pool to this adapter: the
     * consumer library still owns and closes those FDs on UNBIND. */
    if (!state->adapter->import_pool(state, pool)) {
        state->adapter->release_pool(state);
    }
}

void Adapter::on_buffers_releasing(void* user_data, const md_buffer_pool_t* const pool) {
    OutputState* const state = static_cast<OutputState*>(user_data);
    /* GPU references must be gone before this callback returns; md_display then
     * closes the pool FDs and sends UNBIND_DONE synchronously. */
    state->adapter->release_pool(state);
    (void)pool;
}

void Adapter::on_config(void* user_data, const md_display_config_t* const config) {
    OutputState* const state = static_cast<OutputState*>(user_data);
    state->config = *config;
    state->has_config = true;
}

void Adapter::on_frame(void* user_data, const md_frame_t* const frame) {
    OutputState* const state = static_cast<OutputState*>(user_data);
    md_frame_t owned = *frame;
    if (!state->adapter->draw_frame(state, &owned)) {
        state->adapter->drop_frame(owned);
    }
}

void Adapter::on_connected(void* user_data, const uint64_t output_id) {
    OutputState* const state = static_cast<OutputState*>(user_data);
    state->reconnect_needed = false;
    std::fprintf(stderr, "mirage-wayland-layer-shell: connected %s (id=%llu)\n",
                 state->stable_id.c_str(), static_cast<unsigned long long>(output_id));
}

void Adapter::on_disconnected(void* user_data, const md_result_t reason,
                              const char* const message) {
    OutputState* const state = static_cast<OutputState*>(user_data);
    std::fprintf(stderr, "mirage-wayland-layer-shell: broker disconnected for %s (%d: %s)\n",
                 state->stable_id.c_str(), static_cast<int>(reason),
                 message != nullptr ? message : "");
    state->adapter->schedule_reconnect(state);
}

void Adapter::start_display_session(OutputState* const state) {
    if (state->display != nullptr || !state->info_ready || state->surface_closed ||
        egl_display_ == EGL_NO_DISPLAY || state->egl_surface == EGL_NO_SURFACE) {
        return;
    }
    const md_display_callbacks_t callbacks{
        .on_connected = &Adapter::on_connected,
        .on_buffers_ready = &Adapter::on_buffers_ready,
        .on_buffers_releasing = &Adapter::on_buffers_releasing,
        .on_config = &Adapter::on_config,
        .on_frame = &Adapter::on_frame,
        .on_disconnected = &Adapter::on_disconnected,
        .user_data = state,
    };
    md_display_t* const display = md_display_new(&callbacks);
    if (display == nullptr) {
        log_error("cannot allocate display session");
        schedule_reconnect(state);
        return;
    }
    const md_consumer_caps_t caps{
        .features = MD_FEATURE_EXPLICIT_SYNC | MD_FEATURE_DRM_MODIFIERS |
                    MD_FEATURE_TARGET_GPU_BINDING,
        .sync_caps = 1U,
        .color_caps = 0U,
        .max_width = 16384U,
        .max_height = 16384U,
        .device_uuid = {},
        .driver_uuid = {},
        .formats = formats_.data(),
        .format_count = static_cast<uint32_t>(formats_.size()),
    };
    const md_result_t result = md_display_begin_connect(
        display, options_.socket_path.c_str(), kClientName, kClientVersion, &state->info, &caps);
    if (result != MD_OK) {
        std::fprintf(stderr,
                     "mirage-wayland-layer-shell: broker %s is unavailable (%d); retrying\n",
                     options_.socket_path.c_str(), static_cast<int>(result));
        md_display_free(display);
        schedule_reconnect(state);
        return;
    }
    state->display = display;
    state->handshake_need_read = true;
    state->handshake_need_write = false;
    state->reconnect_needed = false;
    drive_handshake(state);
}

void Adapter::destroy_display_session(OutputState* const state) {
    if (state->display == nullptr) {
        return;
    }
    release_pool(state);
    md_display_close(state->display);
    md_display_free(state->display);
    state->display = nullptr;
    state->handshake_need_read = true;
    state->handshake_need_write = false;
    state->reconnect_needed = false;
}

void Adapter::schedule_reconnect(OutputState* const state) {
    state->reconnect_needed = true;
    state->next_reconnect_us = monotonic_us() + kReconnectIntervalUs;
}

void Adapter::drive_handshake(OutputState* const state) {
    if (state->display == nullptr) {
        return;
    }
    for (int iteration = 0; iteration < 16; ++iteration) {
        const int32_t result = md_display_advance_handshake(state->display);
        if (result == MD_HANDSHAKE_PROGRESS) {
            continue;
        }
        if (result == MD_HANDSHAKE_DONE) {
            state->handshake_need_read = true;
            state->handshake_need_write = false;
            return;
        }
        if (result == MD_HANDSHAKE_NEED_READ || result == MD_HANDSHAKE_NEED_WRITE) {
            state->handshake_need_read = result == MD_HANDSHAKE_NEED_READ;
            state->handshake_need_write = result == MD_HANDSHAKE_NEED_WRITE;
            return;
        }
        destroy_display_session(state);
        schedule_reconnect(state);
        return;
    }
    destroy_display_session(state);
    schedule_reconnect(state);
}

void Adapter::handle_display_readable(OutputState* const state) {
    if (state->display == nullptr) {
        return;
    }
    if (md_display_connection_state(state->display) != MD_CONNECTION_READY) {
        drive_handshake(state);
        return;
    }
    if (md_display_dispatch(state->display) < 0) {
        destroy_display_session(state);
        schedule_reconnect(state);
    }
}

void Adapter::handle_display_writable(OutputState* const state) {
    if (state->display == nullptr) {
        return;
    }
    if (md_display_connection_state(state->display) != MD_CONNECTION_READY) {
        drive_handshake(state);
        return;
    }
    if (md_display_handle_writable(state->display) != MD_OK) {
        destroy_display_session(state);
        schedule_reconnect(state);
    }
}

void Adapter::destroy_output(OutputState* const state) {
    destroy_pointer_objects(state);
    destroy_display_session(state);
    if (program_ != 0U && state->egl_surface != EGL_NO_SURFACE) {
        uint32_t live_surfaces = 0U;
        for (const std::unique_ptr<OutputState>& output : outputs_) {
            if (output->egl_surface != EGL_NO_SURFACE) {
                ++live_surfaces;
            }
        }
        if (live_surfaces == 1U && make_current(state)) {
            glDeleteProgram(program_);
            program_ = 0U;
        }
    }
    destroy_layer_surface(state);
    if (state->importer != nullptr) {
        md_egl_importer_free(state->importer);
        state->importer = nullptr;
    }
    if (state->output != nullptr) {
        wl_output_release(state->output);
        state->output = nullptr;
    }
}

bool Adapter::initialize_egl() {
    /* EGL 1.5 core platform-display selection targets the Wayland display
     * directly; no extension proc lookup is needed for this mandatory step. */
    egl_display_ = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display_, nullptr);
    if (egl_display_ == EGL_NO_DISPLAY) {
        fail("cannot create EGL Wayland platform display");
        return false;
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(egl_display_, &major, &minor) != EGL_TRUE) {
        fail("cannot initialize EGL display");
        return false;
    }
    egl_initialized_ = true;
    if (eglBindAPI(EGL_OPENGL_ES_API) != EGL_TRUE) {
        fail("cannot bind EGL OpenGL ES API");
        return false;
    }
    const EGLint config_attributes[]{
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint config_count = 0;
    if (eglChooseConfig(egl_display_, config_attributes, &egl_config_, 1, &config_count) !=
            EGL_TRUE ||
        config_count < 1) {
        fail("cannot choose an EGL GLES2 config");
        return false;
    }
    const EGLint context_attributes[]{EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    egl_context_ =
        eglCreateContext(egl_display_, egl_config_, EGL_NO_CONTEXT, context_attributes);
    if (egl_context_ == EGL_NO_CONTEXT) {
        fail("cannot create EGL GLES2 context");
        return false;
    }
    image_target_ = std::bit_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (image_target_ == nullptr) {
        fail("glEGLImageTargetTexture2DOES is unavailable");
        return false;
    }

    const auto query_display_attrib = std::bit_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(
        eglGetProcAddress("eglQueryDisplayAttribEXT"));
    const auto query_device_string = std::bit_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
        eglGetProcAddress("eglQueryDeviceStringEXT"));
    const auto query_modifiers = std::bit_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    if (query_display_attrib == nullptr || query_device_string == nullptr ||
        query_modifiers == nullptr) {
        fail("EGL cannot report the consumer device or DMA-BUF modifiers");
        return false;
    }
    EGLAttrib device_value = 0;
    if (query_display_attrib(egl_display_, EGL_DEVICE_EXT, &device_value) != EGL_TRUE ||
        device_value == 0) {
        fail("EGL display has no associated device");
        return false;
    }
    const EGLDeviceEXT device = std::bit_cast<EGLDeviceEXT>(device_value);
    const char* const render_node = query_device_string(device, EGL_DRM_RENDER_NODE_FILE_EXT);
    if (render_node == nullptr) {
        fail("EGL device exposes no DRM render node");
        return false;
    }
    struct stat node_stat {};
    if (::stat(render_node, &node_stat) != 0 || !S_ISCHR(node_stat.st_mode) ||
        minor(node_stat.st_rdev) < 128U || minor(node_stat.st_rdev) > 255U) {
        fail("EGL render node is not a DRM render node");
        return false;
    }
    drm_render_major_ = static_cast<uint32_t>(major(node_stat.st_rdev));
    drm_render_minor_ = static_cast<uint32_t>(minor(node_stat.st_rdev));

    const std::array<uint32_t, kBitmapFormatCount> fourccs{
        kDrmFormatXrgb8888, kDrmFormatArgb8888, kDrmFormatXbgr8888, kDrmFormatAbgr8888,
    };
    for (const uint32_t value : fourccs) {
        EGLint modifier_count = 0;
        if (query_modifiers(egl_display_, static_cast<EGLint>(value), 0, nullptr, nullptr,
                            &modifier_count) != EGL_TRUE ||
            modifier_count < 0) {
            fail("cannot enumerate DMA-BUF modifiers");
            return false;
        }
        if (modifier_count == 0) {
            continue;
        }
        std::vector<EGLuint64KHR> modifiers(static_cast<size_t>(modifier_count));
        std::vector<EGLBoolean> external_only(static_cast<size_t>(modifier_count));
        EGLint written = 0;
        if (query_modifiers(egl_display_, static_cast<EGLint>(value), modifier_count,
                            modifiers.data(), external_only.data(), &written) != EGL_TRUE ||
            written < 0 || written > modifier_count) {
            fail("cannot read DMA-BUF modifiers");
            return false;
        }
        for (EGLint index = 0; index < written; ++index) {
            if (external_only[static_cast<size_t>(index)] == EGL_FALSE) {
                formats_.push_back(md_format_cap_t{
                    .fourcc = value,
                    .plane_count = 1U,
                    .modifier = modifiers[static_cast<size_t>(index)],
                });
            }
        }
    }
    if (formats_.empty()) {
        fail("EGL exposes no RGB DMA-BUF modifiers");
        return false;
    }
    return true;
}

bool Adapter::activate_ready_outputs() {
    bool selected_any = false;
    for (const std::unique_ptr<OutputState>& output : outputs_) {
        if (!compute_output_identity(output.get())) {
            continue;
        }
        if (!options_.output_name.empty() && output->name != options_.output_name) {
            continue;
        }
        output->selected = true;
        selected_any = true;
        activate_output(output.get());
    }
    if (!selected_any) {
        fail(options_.output_name.empty() ? "no usable wl_output was found"
                                          : "requested --output was not found");
        return false;
    }
    return !failed_;
}

void Adapter::teardown() {
    for (const std::unique_ptr<OutputState>& output : outputs_) {
        destroy_output(output.get());
    }
    outputs_.clear();
    if (pointer_ != nullptr) {
        wl_pointer_release(pointer_);
        pointer_ = nullptr;
    }
    if (seat_ != nullptr) {
        wl_seat_release(seat_);
        seat_ = nullptr;
    }
    if (source_manager_ != nullptr) {
        ext_output_image_capture_source_manager_v1_destroy(source_manager_);
        source_manager_ = nullptr;
    }
    if (capture_manager_ != nullptr) {
        ext_image_copy_capture_manager_v1_destroy(capture_manager_);
        capture_manager_ = nullptr;
    }
    if (layer_shell_ != nullptr) {
        zwlr_layer_shell_v1_destroy(layer_shell_);
        layer_shell_ = nullptr;
    }
    if (compositor_ != nullptr) {
        wl_compositor_destroy(compositor_);
        compositor_ = nullptr;
    }
    if (program_ != 0U) {
        glDeleteProgram(program_);
        program_ = 0U;
    }
    if (egl_display_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (egl_context_ != EGL_NO_CONTEXT) {
            eglDestroyContext(egl_display_, egl_context_);
            egl_context_ = EGL_NO_CONTEXT;
        }
        if (egl_initialized_) {
            eglTerminate(egl_display_);
            egl_initialized_ = false;
        }
        egl_display_ = EGL_NO_DISPLAY;
    }
    if (registry_ != nullptr) {
        wl_registry_destroy(registry_);
        registry_ = nullptr;
    }
    if (display_ != nullptr) {
        wl_display_disconnect(display_);
        display_ = nullptr;
    }
}

int Adapter::poll_loop() {
    std::vector<pollfd> descriptors;
    std::vector<OutputState*> descriptor_outputs;
    while (!check_stop() && !failed_ && !wayland_lost_) {
        if (wl_display_dispatch_pending(display_) < 0) {
            return 2;
        }
        if (wl_display_flush(display_) < 0 && errno != EAGAIN) {
            return 2;
        }
        if (wl_display_prepare_read(display_) != 0) {
            continue;
        }

        descriptors.clear();
        descriptor_outputs.clear();
        descriptors.push_back(pollfd{.fd = wl_display_get_fd(display_),
                                     .events = POLLIN,
                                     .revents = 0});
        descriptor_outputs.push_back(nullptr);

        int64_t next_deadline = monotonic_us() + INT64_C(500000);
        for (const std::unique_ptr<OutputState>& output : outputs_) {
            if (output->display == nullptr) {
                if (output->activated && !output->surface_closed &&
                    output->egl_surface != EGL_NO_SURFACE &&
                    (output->next_reconnect_us == 0 ||
                     output->next_reconnect_us <= monotonic_us())) {
                    start_display_session(output.get());
                }
                if (output->display == nullptr && output->next_reconnect_us > 0) {
                    next_deadline = std::min(next_deadline, output->next_reconnect_us);
                }
                continue;
            }
            short events = 0;
            if (md_display_connection_state(output->display) == MD_CONNECTION_READY) {
                events = POLLIN;
                if (md_display_wants_writable(output->display) != 0U) {
                    events |= POLLOUT;
                }
            } else {
                events = output->handshake_need_write ? POLLOUT : POLLIN;
            }
            descriptors.push_back(pollfd{.fd = md_display_get_fd(output->display),
                                         .events = events,
                                         .revents = 0});
            descriptor_outputs.push_back(output.get());
        }

        const int64_t wait_us = std::max<int64_t>(next_deadline - monotonic_us(), 0);
        const int timeout_ms = static_cast<int>(std::min<int64_t>(
            (wait_us + 999) / 1000, static_cast<int64_t>(std::numeric_limits<int>::max())));
        int poll_result = 0;
        do {
            poll_result = ::poll(descriptors.data(),
                                 static_cast<nfds_t>(descriptors.size()), timeout_ms);
        } while (poll_result < 0 && errno == EINTR);
        if (poll_result < 0) {
            wl_display_cancel_read(display_);
            return 2;
        }

        /* Resolve the Wayland read lock before any broker callback runs.
         * EGL buffer swaps may touch the Wayland display, and doing that while
         * wl_display_prepare_read() is active would deadlock the connection. */
        const short wayland_revents = descriptors[0U].revents;
        if ((wayland_revents & POLLIN) != 0) {
            if (wl_display_read_events(display_) < 0 ||
                wl_display_dispatch_pending(display_) < 0) {
                return 2;
            }
        } else {
            wl_display_cancel_read(display_);
            if ((wayland_revents & (POLLERR | POLLHUP)) != 0) {
                return 2;
            }
        }

        for (size_t index = 1U; index < descriptors.size(); ++index) {
            OutputState* const output = descriptor_outputs[index];
            if (output == nullptr || !is_live_output(output) || output->display == nullptr) {
                continue;
            }
            const short revents = descriptors[index].revents;
            if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                destroy_display_session(output);
                schedule_reconnect(output);
                continue;
            }
            if ((revents & POLLOUT) != 0) {
                handle_display_writable(output);
            }
            if (output->display != nullptr && (revents & POLLIN) != 0) {
                handle_display_readable(output);
            }
            if (output->reconnect_needed && output->display != nullptr) {
                destroy_display_session(output);
            }
        }
    }
    if (failed_) {
        return 1;
    }
    if (wayland_lost_) {
        return 2;
    }
    return check_stop() ? 0 : 1;
}

int Adapter::run() {
    if (!connect_wayland() || !initialize_wayland() || !validate_required_globals() ||
        !initialize_egl() || !activate_ready_outputs()) {
        return 1;
    }
    bootstrapped_ = true;
    return poll_loop();
}

Adapter::~Adapter() {
    teardown();
}

}  // namespace

int run_wayland_adapter(const WaylandAdapterOptions& options,
                        const volatile sig_atomic_t& stop_requested) {
    for (;;) {
        if (stop_requested != 0) {
            return 0;
        }
        Adapter adapter(options, stop_requested);
        const int result = adapter.run();
        if (result == 0) {
            return 0;
        }
        if (result == 1) {
            return 1;
        }
        const int64_t next_attempt_us = monotonic_us() + kReconnectIntervalUs;
        while (stop_requested == 0 && monotonic_us() < next_attempt_us) {
            const int64_t remaining = next_attempt_us - monotonic_us();
            const int64_t sleep_us = std::min<int64_t>(remaining, INT64_C(100000));
            timespec duration{
                .tv_sec = 0,
                .tv_nsec = static_cast<long>(sleep_us * INT64_C(1000)),
            };
            while (nanosleep(&duration, &duration) != 0 && errno == EINTR &&
                   stop_requested == 0) {
            }
        }
    }
}
