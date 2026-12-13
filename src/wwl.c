#include <stdio.h>
#include <time.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-cursor.h>
#include <wayland-client-protocol.h>
#include <wayland-client-core.h>
#include "xdg-shell-client-protocol.h"
#include "pointer-constraints-client-protocol.h"
#include "relative-pointer-client-protocol.h"
#include "wwl.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <wayland-egl.h>

// define evdev mouse button codes
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define BTN_SIDE 0x113
#define BTN_EXTRA 0x114

enum pointer_event_mask {
    POINTER_EVENT_ENTER = 1 << 0,
    POINTER_EVENT_LEAVE = 1 << 1,
    POINTER_EVENT_MOTION = 1 << 2,
    POINTER_EVENT_BUTTON = 1 << 3,
    POINTER_EVENT_AXIS = 1 << 4,
    POINTER_EVENT_AXIS_SOURCE = 1 << 5,
    POINTER_EVENT_AXIS_STOP = 1 << 6,
    POINTER_EVENT_AXIS_DISCRETE = 1 << 7,
    POINTER_EVENT_AXIS_VALUE120 = 1 << 8,
    POINTER_EVENT_AXIS_DIRECTION = 1 << 9,
};

struct pointer_event {
    uint32_t event_mask;
    wl_fixed_t surface_x;
    wl_fixed_t surface_y;
    uint32_t button;
    uint32_t button_state;
    uint32_t time;
    uint32_t serial;
    struct {
        bool valid;
        wl_fixed_t value;
        int32_t discrete;
        int32_t value120;
        uint32_t direction;
    } axis[2];
    uint32_t axis_source;
};

struct toplevel_configure_event {
    int32_t width, height;
    bool resizing;
};

struct wwl_state {
    // globals
    struct wl_display *wl_display;
    struct wl_registry *wl_registry;
    struct wl_compositor *wl_compositor;
    struct wl_shm *wl_shm;
    struct xdg_wm_base *xdg_wm_base;
    struct wl_seat *wl_seat;
    struct zwp_pointer_constraints_v1 *pointer_constraints;
    struct zwp_relative_pointer_manager_v1 *relative_pointer_manager;

    // wayland objects
    struct wl_shm_pool *wl_shm_pool;
    struct wl_buffer *wl_buffer;
    struct wl_surface *wl_surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *xdg_toplevel;
    struct toplevel_configure_event toplevel_configure_event;

    struct wl_pointer *wl_pointer;
    struct pointer_event pointer_event;
    struct zwp_confined_pointer_v1 *zwp_confined_pointer;
    struct zwp_relative_pointer_v1 *zwp_relative_pointer;

    struct wl_cursor_theme *wl_cursor_theme;
    struct wl_surface *cursor_surface;
    int cursor_hotspot_x;
    int cursor_hotspot_y;

    struct wl_keyboard *wl_keyboard;

    // library state
    bool initialized;
    bool running;
    enum wwl_render_mode render_mode;
    int32_t width, height;

    double target_frame_time;
    double frame_time;
    struct timespec frame_start, frame_end;

    wwl_resize_callback_t resize_callback_func;

    // opengl
    EGLDisplay egl_display;
    EGLConfig egl_config;
    EGLContext egl_context;
    EGLSurface egl_surface;
    struct wl_egl_window *wl_egl_window;

    // software rendering
    uint32_t *draw_buffer;
    int32_t stride;
    int shm_fd;
    int shm_size;
    uint32_t *shm_data;

    bool pointer_active;
    uint32_t pointer_serial;

    double mouse_x;
    double mouse_y;
    double mouse_motion_x;
    double mouse_motion_y;
    double mouse_scroll_x;
    double mouse_scroll_y;
    uint32_t mouse_button_state;
    uint32_t previous_mouse_button_state;

    bool key_states[MAX_KEY_COUNT];
    bool previous_key_states[MAX_KEY_COUNT];
};

struct wwl_state STATE = {0};

static int create_shm_file(size_t size) {
    char name[] = "/wwl_shm-XXXXXX";
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long r = ts.tv_nsec;
    for (unsigned i = sizeof(name) - 7; i < sizeof(name) - 1; i++) {
        name[i] = 'A' + (r & 15) + (r & 16) * 2;
        r >>= 5;
    }

    int fd = shm_open(name, O_RDWR | O_EXCL | O_CREAT, 0600);
    if (fd == -1) {
        fprintf(stderr, "failed to create shared memory object. fd: (%d)\n", fd);
        exit(errno);
    }

    assert(shm_unlink(name) != -1);

    if (ftruncate(fd, size) == -1) {
        fprintf(stderr, "failed to truncate shared memory object. fd: (%d)\n", fd);
        exit(errno);
    }

    return fd;
}

static void commit_frame() {
    if (STATE.render_mode == WWL_MODE_SOFTWARE) {
        memcpy(STATE.shm_data, STATE.draw_buffer, STATE.shm_size);

        wl_surface_attach(STATE.wl_surface, STATE.wl_buffer, 0, 0);
        wl_surface_damage(STATE.wl_surface, 0, 0, INT32_MAX, INT32_MAX);
        wl_surface_commit(STATE.wl_surface);
    } else if (STATE.render_mode == WWL_MODE_OPENGL) {
        eglSwapBuffers(STATE.egl_display, STATE.egl_surface);
    }
}

static void xdg_wm_base_ping(void *data, struct xdg_wm_base *xdg_wm_base, uint32_t serial) {
    xdg_wm_base_pong(xdg_wm_base, serial);
}

const struct xdg_wm_base_listener xdg_wm_base_listener = {
    .ping = xdg_wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
    // fprintf(stderr, "xdg surface configure\n");
    xdg_surface_ack_configure(xdg_surface, serial);

    if (STATE.toplevel_configure_event.resizing) {
        STATE.width = STATE.toplevel_configure_event.width;
        STATE.height = STATE.toplevel_configure_event.height;

        if (STATE.render_mode == WWL_MODE_SOFTWARE) {
            STATE.stride = STATE.width * 4;

            munmap(STATE.shm_data, STATE.shm_size);
            STATE.shm_size = STATE.stride * STATE.height;

            close(STATE.shm_fd);
            STATE.shm_fd = create_shm_file(STATE.shm_size);
            STATE.shm_data = mmap(NULL, STATE.shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, STATE.shm_fd, 0);
            if (STATE.shm_data == MAP_FAILED) {
                fprintf(stderr, "[ERROR] failed to map shm data. fd: (%d)\n", STATE.shm_fd);
                exit(errno);
            }

            wl_buffer_destroy(STATE.wl_buffer);
            wl_shm_pool_destroy(STATE.wl_shm_pool);
            STATE.wl_shm_pool = wl_shm_create_pool(STATE.wl_shm, STATE.shm_fd, STATE.shm_size);
            STATE.wl_buffer = wl_shm_pool_create_buffer(STATE.wl_shm_pool, 0, STATE.width, STATE.height, STATE.stride, WL_SHM_FORMAT_ARGB8888);

            STATE.draw_buffer = realloc(STATE.draw_buffer, STATE.shm_size);
        } else if (STATE.render_mode == WWL_MODE_OPENGL) {
            wl_egl_window_resize(STATE.wl_egl_window, STATE.width, STATE.height, 0, 0);
        }

        xdg_surface_set_window_geometry(STATE.xdg_surface, 0, 0, STATE.width, STATE.height);

        if (STATE.resize_callback_func) {
            STATE.resize_callback_func(STATE.width, STATE.height);
        }
    }

    memset(&STATE.toplevel_configure_event, 0, sizeof(STATE.toplevel_configure_event));
}

const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void xdg_toplevel_close(void *data, struct xdg_toplevel *xdg_toplevel) {
    STATE.running = false;
}

static void xdg_toplevel_configure(void *data, struct xdg_toplevel *xdg_toplevel, int32_t width, int32_t height, struct wl_array *states) {
    enum xdg_toplevel_state *s;
    wl_array_for_each(s, states) {
        if (*s == XDG_TOPLEVEL_STATE_RESIZING) {
            STATE.toplevel_configure_event.resizing = true;
        }
    }

    if (width > 0 && height > 0) {
        if (width != STATE.width || height != STATE.height) {
            STATE.toplevel_configure_event.resizing = true;
        }
    }

    STATE.toplevel_configure_event.width = width;
    STATE.toplevel_configure_event.height = height;
}

static void xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *xdg_toplevel, int32_t width, int32_t height) {
}

static void xdg_toplevel_wm_capabilities(void *data, struct xdg_toplevel *xdg_toplevel, struct wl_array *capabilities) {
}

const struct xdg_toplevel_listener xdg_toplevel_listener = {
    .close = xdg_toplevel_close,
    .configure = xdg_toplevel_configure,
    .configure_bounds = xdg_toplevel_configure_bounds,
    .wm_capabilities = xdg_toplevel_wm_capabilities,
};

static void wl_pointer_enter(void *data, struct wl_pointer *wl_pointer, uint32_t serial, struct wl_surface *surface, wl_fixed_t surface_x, wl_fixed_t surface_y) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_ENTER;
    STATE.pointer_event.serial = serial;
    STATE.pointer_event.surface_x = surface_x;
    STATE.pointer_event.surface_y = surface_y;
}

static void wl_pointer_leave(void *data, struct wl_pointer *wl_pointer, uint32_t serial, struct wl_surface *surface) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_LEAVE;
    STATE.pointer_event.serial = serial;
}

static void wl_pointer_motion(void *data, struct wl_pointer *wl_pointer, uint32_t time, wl_fixed_t surface_x, wl_fixed_t surface_y) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_MOTION;
    STATE.pointer_event.time = time;
    STATE.pointer_event.surface_x = surface_x;
    STATE.pointer_event.surface_y = surface_y;
}

static void wl_pointer_button(void *data, struct wl_pointer *wl_pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t button_state) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_BUTTON;
    STATE.pointer_event.time = time;
    STATE.pointer_event.button = button;
    STATE.pointer_event.button_state = button_state;
}

static void wl_pointer_axis(void *data, struct wl_pointer *wl_pointer, uint32_t time, uint32_t axis, wl_fixed_t value) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_AXIS;
    STATE.pointer_event.time = time;
    STATE.pointer_event.axis[axis].valid = true;
    STATE.pointer_event.axis[axis].value = value;
}

static void wl_pointer_axis_source(void *data, struct wl_pointer *wl_pointer, uint32_t axis_source) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_AXIS_SOURCE;
    STATE.pointer_event.axis_source = axis_source;
}

static void wl_pointer_axis_stop(void *data, struct wl_pointer *wl_pointer, uint32_t time, uint32_t axis) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_AXIS_STOP;
    STATE.pointer_event.time = time;
    STATE.pointer_event.axis[axis].valid = true;
}

static void wl_pointer_axis_discrete(void *data, struct wl_pointer *wl_pointer, uint32_t axis, int32_t discrete) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_AXIS_DISCRETE;
    STATE.pointer_event.axis[axis].valid = true;
    STATE.pointer_event.axis[axis].discrete = discrete;
}

static void wl_pointer_axis_value120(void *data, struct wl_pointer *wl_pointer, uint32_t axis, int32_t value120) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_AXIS_VALUE120;
    STATE.pointer_event.axis[axis].valid = true;
    STATE.pointer_event.axis[axis].value120 = value120;
}

static void wl_pointer_axis_relative_direction(void *data, struct wl_pointer *wl_pointer, uint32_t axis, uint32_t direction) {
    STATE.pointer_event.event_mask |= POINTER_EVENT_AXIS_DIRECTION;
    STATE.pointer_event.axis[axis].valid = true;
    STATE.pointer_event.axis[axis].direction = direction;
}

static void wl_pointer_frame(void *data, struct wl_pointer *wl_pointer) {
    struct pointer_event *event = &STATE.pointer_event;

    if (event->event_mask & POINTER_EVENT_ENTER) {
        STATE.pointer_active = true;
        STATE.pointer_serial = event->serial;
        wl_pointer_set_cursor(STATE.wl_pointer, STATE.pointer_serial, STATE.cursor_surface, STATE.cursor_hotspot_x, STATE.cursor_hotspot_y);
    }

    if (event->event_mask & POINTER_EVENT_LEAVE) {
        STATE.pointer_active = false;
    }

    if (event->event_mask & POINTER_EVENT_MOTION) {
        STATE.mouse_x = wl_fixed_to_double(event->surface_x);
        STATE.mouse_y = wl_fixed_to_double(event->surface_y);
    }

    if (event->event_mask & POINTER_EVENT_AXIS) {
        if (event->axis[1].valid) {
            STATE.mouse_scroll_x += wl_fixed_to_double(event->axis[1].value);
        }
        if (event->axis[0].valid) {
            STATE.mouse_scroll_y += wl_fixed_to_double(event->axis[0].value);
        }
    }

    if (event->event_mask & POINTER_EVENT_BUTTON) {
        if (event->button_state == WL_POINTER_BUTTON_STATE_PRESSED) {
            if (event->button == BTN_LEFT) {
                STATE.mouse_button_state |= MOUSE_BTN_LEFT;
            } else if (event->button == BTN_RIGHT) {
                STATE.mouse_button_state |= MOUSE_BTN_RIGHT;
            } else if (event->button == BTN_MIDDLE) {
                STATE.mouse_button_state |= MOUSE_BTN_MIDDLE;
            } else if (event->button == BTN_SIDE) {
                STATE.mouse_button_state |= MOUSE_BTN_SIDE;
            } else if (event->button == BTN_EXTRA) {
                STATE.mouse_button_state |= MOUSE_BTN_EXTRA;
            }
        } else if (event->button_state == WL_POINTER_BUTTON_STATE_RELEASED) {
            if (event->button == BTN_LEFT) {
                STATE.mouse_button_state &= ~MOUSE_BTN_LEFT;
            } else if (event->button == BTN_RIGHT) {
                STATE.mouse_button_state &= ~MOUSE_BTN_RIGHT;
            } else if (event->button == BTN_MIDDLE) {
                STATE.mouse_button_state &= ~MOUSE_BTN_MIDDLE;
            } else if (event->button == BTN_SIDE) {
                STATE.mouse_button_state &= ~MOUSE_BTN_SIDE;
            } else if (event->button == BTN_EXTRA) {
                STATE.mouse_button_state &= ~MOUSE_BTN_EXTRA;
            }
        }
        // printf("mouse button state: %08b\n", STATE.mouse_button_state);
    }

    memset(event, 0, sizeof(*event));
}

static void zwp_relative_pointer_relative_motion(void *data, struct zwp_relative_pointer_v1 *zwp_relative_pointer, uint32_t utime_hi, uint32_t utime_lo, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel) {
    STATE.mouse_motion_x += wl_fixed_to_double(dx);
    STATE.mouse_motion_y += wl_fixed_to_double(dy);
}

const struct zwp_relative_pointer_v1_listener zwp_relative_pointer_listener = {
    .relative_motion = zwp_relative_pointer_relative_motion,
};

const struct wl_pointer_listener wl_pointer_listener = {
    .enter = wl_pointer_enter,
    .leave = wl_pointer_leave,
    .motion = wl_pointer_motion,
    .button = wl_pointer_button,
    .axis = wl_pointer_axis,
    .axis_source = wl_pointer_axis_source,
    .axis_stop = wl_pointer_axis_stop,
    .axis_discrete = wl_pointer_axis_discrete,
    .axis_value120 = wl_pointer_axis_value120,
    .axis_relative_direction = wl_pointer_axis_relative_direction,
    .frame = wl_pointer_frame,
};

void wl_keyboard_keymap(void *data, struct wl_keyboard *wl_keyboard, uint32_t format, int32_t fd, uint32_t size) {
}

void wl_keyboard_enter(void *data, struct wl_keyboard *wl_keyboard, uint32_t serial, struct wl_surface *surface, struct wl_array *keys) {
}

void wl_keyboard_leave(void *data, struct wl_keyboard *wl_keyboard, uint32_t serial, struct wl_surface *surface) {
}

void wl_keyboard_key(void *data, struct wl_keyboard *wl_keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t key_state) {
    assert(key < MAX_KEY_COUNT);
    if (key_state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        STATE.key_states[key] = true;
    } else if (key_state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        STATE.key_states[key] = false;
    }
}

void wl_keyboard_modifiers(void *data, struct wl_keyboard *wl_keyboard, uint32_t serial, uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t group) {
}

void wl_keyboard_repeat_info(void *data, struct wl_keyboard *wl_keyboard, int32_t rate, int32_t delay) {
}

const struct wl_keyboard_listener wl_keyboard_listener = {
    .keymap = wl_keyboard_keymap,
    .enter = wl_keyboard_enter,
    .leave = wl_keyboard_leave,
    .key = wl_keyboard_key,
    .modifiers = wl_keyboard_modifiers,
    .repeat_info = wl_keyboard_repeat_info,
};

static void wl_seat_capabilities(void *data, struct wl_seat *wl_seat, uint32_t capabilities) {
    bool has_pointer = capabilities & WL_SEAT_CAPABILITY_POINTER;
    if (has_pointer && STATE.wl_pointer == NULL) {
        STATE.wl_pointer = wl_seat_get_pointer(wl_seat);
        wl_pointer_add_listener(STATE.wl_pointer, &wl_pointer_listener, NULL);
        STATE.zwp_relative_pointer = zwp_relative_pointer_manager_v1_get_relative_pointer(STATE.relative_pointer_manager, STATE.wl_pointer);
        zwp_relative_pointer_v1_add_listener(STATE.zwp_relative_pointer, &zwp_relative_pointer_listener, NULL);
    } else if (!has_pointer && STATE.wl_pointer != NULL) {
        wl_pointer_destroy(STATE.wl_pointer);
        STATE.wl_pointer = NULL;
        zwp_relative_pointer_v1_destroy(STATE.zwp_relative_pointer);
        STATE.zwp_relative_pointer = NULL;
    }

    bool has_keyboard = capabilities & WL_SEAT_CAPABILITY_KEYBOARD;
    if (has_keyboard && STATE.wl_keyboard == NULL) {
        STATE.wl_keyboard = wl_seat_get_keyboard(wl_seat);
        wl_keyboard_add_listener(STATE.wl_keyboard, &wl_keyboard_listener, NULL);
    } else if (!has_keyboard && STATE.wl_keyboard != NULL) {
        wl_keyboard_destroy(STATE.wl_keyboard);
        STATE.wl_keyboard = NULL;
    }
}

static void wl_seat_name(void *data, struct wl_seat *wl_seat, const char *name) {
    fprintf(stderr, "seat name: %s\n", name);
}

const struct wl_seat_listener wl_seat_listener = {
    .capabilities = wl_seat_capabilities,
    .name = wl_seat_name,
};

void wl_registry_global(void *data, struct wl_registry *wl_registry, uint32_t name, const char *interface, uint32_t version) {
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        STATE.wl_compositor = wl_registry_bind(wl_registry, name, &wl_compositor_interface, version);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        STATE.wl_shm = wl_registry_bind(wl_registry, name, &wl_shm_interface, version);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        STATE.xdg_wm_base = wl_registry_bind(wl_registry, name, &xdg_wm_base_interface, version);
        xdg_wm_base_add_listener(STATE.xdg_wm_base, &xdg_wm_base_listener, NULL);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        STATE.wl_seat = wl_registry_bind(wl_registry, name, &wl_seat_interface, version);
        wl_seat_add_listener(STATE.wl_seat, &wl_seat_listener, NULL);
    } else if (strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0) {
        STATE.pointer_constraints = wl_registry_bind(wl_registry, name, &zwp_pointer_constraints_v1_interface, version);
    } else if (strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
        STATE.relative_pointer_manager = wl_registry_bind(wl_registry, name, &zwp_relative_pointer_manager_v1_interface, version);
    }
}

void wl_registry_global_remove(void *data, struct wl_registry *wl_registry, uint32_t name) {
}

const struct wl_registry_listener wl_registry_listener = {
    .global = wl_registry_global,
    .global_remove = wl_registry_global_remove,
};

bool wwl_init(enum wwl_render_mode render_mode, int width, int height, const char *title) {
    if (STATE.initialized) {
        fprintf(stderr, "[ERROR] wwl already initialized\n");
        return false;
    }

    memset(&STATE, 0, sizeof(struct wwl_state));
    STATE.initialized = true;
    STATE.running = true;
    STATE.render_mode = render_mode;
    STATE.width = width;
    STATE.height = height;
    STATE.target_frame_time = 0;

    STATE.wl_display = wl_display_connect(NULL);
    STATE.wl_registry = wl_display_get_registry(STATE.wl_display);
    wl_registry_add_listener(STATE.wl_registry, &wl_registry_listener, NULL);
    wl_display_roundtrip(STATE.wl_display);

    STATE.wl_surface = wl_compositor_create_surface(STATE.wl_compositor);
    STATE.xdg_surface = xdg_wm_base_get_xdg_surface(STATE.xdg_wm_base, STATE.wl_surface);
    xdg_surface_add_listener(STATE.xdg_surface, &xdg_surface_listener, NULL);
    STATE.xdg_toplevel = xdg_surface_get_toplevel(STATE.xdg_surface);
    xdg_toplevel_add_listener(STATE.xdg_toplevel, &xdg_toplevel_listener, NULL);
    xdg_toplevel_set_title(STATE.xdg_toplevel, title);
    xdg_toplevel_set_app_id(STATE.xdg_toplevel, title);
    wl_surface_commit(STATE.wl_surface);

    if (STATE.render_mode == WWL_MODE_SOFTWARE) {
        STATE.stride = width * 4;

        STATE.shm_size = STATE.stride * height;
        STATE.shm_fd = create_shm_file(STATE.shm_size);
        STATE.shm_data = mmap(NULL, STATE.shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, STATE.shm_fd, 0);
        if (STATE.shm_data == MAP_FAILED) {
            fprintf(stderr, "[ERROR] failed to map shm data. fd: (%d)\n", STATE.shm_fd);
            goto error;
        }

        STATE.draw_buffer = malloc(STATE.shm_size);

        STATE.wl_shm_pool = wl_shm_create_pool(STATE.wl_shm, STATE.shm_fd, STATE.shm_size);
        STATE.wl_buffer = wl_shm_pool_create_buffer(STATE.wl_shm_pool, 0, STATE.width, STATE.height, STATE.stride, WL_SHM_FORMAT_ARGB8888);
    } else if (STATE.render_mode == WWL_MODE_OPENGL) {
        // get egl function pointers
        PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (!eglGetPlatformDisplayEXT) {
            fprintf(stderr, "[ERROR] failed to get address of eglGetPlatformDisplay\n");
            goto error;
        }
        PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC eglCreatePlatformWindowSurfaceEXT = (PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC)eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
        if (!eglCreatePlatformWindowSurfaceEXT) {
            fprintf(stderr, "[ERROR] failed to get address of eglCreatePlatformWindowSurfaceEXT\n");
            goto error;
        }

        // get egl display connection
        STATE.egl_display = eglGetPlatformDisplayEXT(EGL_PLATFORM_WAYLAND_EXT, STATE.wl_display, NULL);
        if (STATE.egl_display == EGL_NO_DISPLAY) {
            fprintf(stderr, "[ERROR] eglGetPlatformDisplay error: 0x%x\n", eglGetError());
            goto error;
        }
        if (!eglInitialize(STATE.egl_display, NULL, NULL)) {
            fprintf(stderr, "[ERROR] eglInitialize error: 0x%x\n", eglGetError());
            goto error;
        }

        // get egl framebuffer config
        const EGLint config_attribs[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RED_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_STENCIL_SIZE, 8,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_NONE
        };
        EGLint num_config;
        if (!eglChooseConfig(STATE.egl_display, config_attribs, &STATE.egl_config, 1, &num_config) || num_config == 0) {
            fprintf(stderr, "[ERROR] eglChooseConfig error: 0x%x\n", eglGetError());
            goto error;
        }

        // create egl rendering context
        eglBindAPI(EGL_OPENGL_API);
        const EGLint context_attribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, 3,
            EGL_CONTEXT_MINOR_VERSION, 3,
            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
            EGL_NONE
        };
        STATE.egl_context = eglCreateContext(STATE.egl_display, STATE.egl_config, EGL_NO_CONTEXT, context_attribs);
        if (STATE.egl_context == EGL_NO_CONTEXT) {
            fprintf(stderr, "[ERROR] eglCreateContext error: 0x%x\n", eglGetError());
            goto error;
        }

        // create egl window surface
        STATE.wl_egl_window = wl_egl_window_create(STATE.wl_surface, width, height);
        if (!STATE.wl_egl_window) {
            fprintf(stderr, "[ERROR] eglCreatePlatformWindowSurface error: 0x%x\n", eglGetError());
            goto error;
        }
        STATE.egl_surface = eglCreatePlatformWindowSurfaceEXT(STATE.egl_display, STATE.egl_config, STATE.wl_egl_window, NULL);
        if (STATE.egl_surface == EGL_NO_SURFACE) {
            fprintf(stderr, "[ERROR] eglCreatePlatformWindowSurface error: 0x%x\n", eglGetError());
            goto error;
        }

        // connect the context to the surface
        if (!eglMakeCurrent(STATE.egl_display, STATE.egl_surface, STATE.egl_surface, STATE.egl_context)) {
            fprintf(stderr, "[ERROR] eglMakeCurrent error: 0x%x\n", eglGetError());
            goto error;
        }
    }

    // get xcursor theme and size
    const char *xcursor_theme = getenv("XCURSOR_THEME");
    int cursor_size = 24;
    errno = 0;
    char *end;
    int xcursor_size = (int)strtol(getenv("XCURSOR_SIZE"), &end, 10);
    if (errno == 0 && *end == '\0' && xcursor_size > 0) {
        cursor_size = xcursor_size;
    }

    STATE.wl_cursor_theme = wl_cursor_theme_load(xcursor_theme, cursor_size, STATE.wl_shm);
    STATE.cursor_surface = wl_compositor_create_surface(STATE.wl_compositor);
    wwl_set_cursor("default");

    wl_display_roundtrip(STATE.wl_display);

    return true;

error:
    wwl_close();
    return false;
}

int wwl_update() {
    if (!STATE.running) {
        return 0;
    }

    clock_gettime(CLOCK_MONOTONIC_RAW, &STATE.frame_start);

    while (wl_display_prepare_read(STATE.wl_display) != 0) {
        wl_display_dispatch_pending(STATE.wl_display);
    }
    wl_display_flush(STATE.wl_display);
    wl_display_read_events(STATE.wl_display);
    wl_display_dispatch_pending(STATE.wl_display);

    return 1;
}

void wwl_update_end() {
    STATE.mouse_motion_x = 0;
    STATE.mouse_motion_y = 0;
    STATE.mouse_scroll_x = 0;
    STATE.mouse_scroll_y = 0;

    STATE.previous_mouse_button_state = STATE.mouse_button_state;
    for (int i = 0; i < MAX_KEY_COUNT; i++) {
        STATE.previous_key_states[i] = STATE.key_states[i];
    }

    commit_frame();
    wl_display_roundtrip(STATE.wl_display);

    clock_gettime(CLOCK_MONOTONIC_RAW, &STATE.frame_end);
    STATE.frame_time = (STATE.frame_end.tv_sec - STATE.frame_start.tv_sec) + (STATE.frame_end.tv_nsec - STATE.frame_start.tv_nsec) / 1000000000.0;
    if (STATE.frame_time < STATE.target_frame_time) {
        double sleep_seconds = STATE.target_frame_time - STATE.frame_time;
        time_t sec = sleep_seconds;
        long nsec = (sleep_seconds - sec) * 1000000000L;
        struct timespec req;
        req.tv_sec = sec;
        req.tv_nsec = nsec;
        while (nanosleep(&req, &req) == -1) continue;
    }

    clock_gettime(CLOCK_MONOTONIC_RAW, &STATE.frame_end);
    STATE.frame_time = (STATE.frame_end.tv_sec - STATE.frame_start.tv_sec) + (STATE.frame_end.tv_nsec - STATE.frame_start.tv_nsec) / 1000000000.0;
    // fprintf(stderr, "fps: %f\n", 1.0 / STATE.frame_time);
}

void wwl_close() {
    if (STATE.render_mode == WWL_MODE_SOFTWARE) {
        munmap(STATE.shm_data, STATE.shm_size);
        close(STATE.shm_fd);
        wl_shm_pool_destroy(STATE.wl_shm_pool);
        wl_buffer_destroy(STATE.wl_buffer);
        free(STATE.draw_buffer);
    } else if (STATE.render_mode == WWL_MODE_OPENGL) {
        eglTerminate(STATE.egl_display);
        wl_egl_window_destroy(STATE.wl_egl_window);
    }

    zwp_relative_pointer_v1_destroy(STATE.zwp_relative_pointer);
    zwp_relative_pointer_manager_v1_destroy(STATE.relative_pointer_manager);
    if (STATE.zwp_confined_pointer != NULL) {
        zwp_confined_pointer_v1_destroy(STATE.zwp_confined_pointer);
    }
    zwp_pointer_constraints_v1_destroy(STATE.pointer_constraints);
    wl_pointer_destroy(STATE.wl_pointer);
    wl_cursor_theme_destroy(STATE.wl_cursor_theme);

    wl_keyboard_destroy(STATE.wl_keyboard);

    xdg_toplevel_destroy(STATE.xdg_toplevel);
    xdg_surface_destroy(STATE.xdg_surface);
    wl_surface_destroy(STATE.wl_surface);

    xdg_wm_base_destroy(STATE.xdg_wm_base);
    wl_seat_destroy(STATE.wl_seat);
    wl_compositor_destroy(STATE.wl_compositor);
    wl_shm_destroy(STATE.wl_shm);
    wl_registry_destroy(STATE.wl_registry);
    wl_display_disconnect(STATE.wl_display);

    STATE.running = false;
    STATE.initialized = false;
}

void wwl_set_resize_callback(wwl_resize_callback_t callback) {
    STATE.resize_callback_func = callback;
}

void wwl_gl_get_proc_address(const char *name) {
    eglGetProcAddress(name);
}

void wwl_set_fps(int fps) {
    if (fps <= 0) {
        STATE.target_frame_time = 0;
        return;
    }

    STATE.target_frame_time = (1.0 / fps);
    fprintf(stderr, "target frame time: %f\n", STATE.target_frame_time);
}

double wwl_get_deltatime() {
    return STATE.frame_time;
}

void wwl_set_min_size(int32_t width, int32_t height) {
    xdg_toplevel_set_min_size(STATE.xdg_toplevel, width, height);
    wl_surface_commit(STATE.wl_surface);
}

void wwl_set_max_size(int32_t width, int32_t height) {
    xdg_toplevel_set_max_size(STATE.xdg_toplevel, width, height);
    wl_surface_commit(STATE.wl_surface);
}

void wwl_set_title(const char *title) {
    xdg_toplevel_set_title(STATE.xdg_toplevel, title);
}

void wwl_clear_background(uint32_t color) {
    if (STATE.render_mode != WWL_MODE_SOFTWARE) {
        fprintf(stderr, "[ERROR] drawing functions are not supported in non-software render modes\n");
        return;
    }

    for (int y = 0; y < STATE.height; y++) {
        for (int x = 0; x < STATE.width; x++) {
            STATE.draw_buffer[y * STATE.width + x] = color;
        }
    }
}

void wwl_draw_pixel(int x, int y, uint32_t pixel) {
    if (STATE.render_mode != WWL_MODE_SOFTWARE) {
        fprintf(stderr, "[ERROR] drawing functions are not supported in non-software render modes\n");
        return;
    }

    if (x >= STATE.width || x < 0 || y >= STATE.height || y < 0) {
        return;
    }

    STATE.draw_buffer[y * STATE.width + x] = pixel;
}

void wwl_draw_rect(int x, int y, int width, int height, uint32_t color) {
    if (STATE.render_mode != WWL_MODE_SOFTWARE) {
        fprintf(stderr, "[ERROR] drawing functions are not supported in non-software render modes\n");
        return;
    }

    for (int loop_y = y; loop_y < y + height; loop_y++) {
        if (loop_y < 0) {
            continue;
        }
        if (loop_y >= STATE.height) {
            return;
        }
        for (int loop_x = x; loop_x < x + width; loop_x++) {
            if (loop_x < 0) {
                continue;
            }
            if (loop_x >= STATE.width) {
                break;
            }

            STATE.draw_buffer[loop_y * STATE.width + loop_x] = color;
        }
    }
}

void wwl_set_cursor(const char *cursor) {
    if (cursor == NULL) {
        wl_surface_attach(STATE.cursor_surface, NULL, 0, 0);

        STATE.cursor_hotspot_x = 0;
        STATE.cursor_hotspot_y = 0;
    } else {
        struct wl_cursor *cur = wl_cursor_theme_get_cursor(STATE.wl_cursor_theme, cursor);
        if (cur == NULL) {
            fprintf(stderr, "failed to get cursor '%s'\n", cursor);
            return;
        }
        struct wl_buffer *buf = wl_cursor_image_get_buffer(cur->images[0]);

        wl_surface_attach(STATE.cursor_surface, buf, 0, 0);

        STATE.cursor_hotspot_x = cur->images[0]->hotspot_x;
        STATE.cursor_hotspot_y = cur->images[0]->hotspot_y;
    }

    wl_surface_damage(STATE.cursor_surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(STATE.cursor_surface);

    if (STATE.pointer_active) {
        wl_pointer_set_cursor(STATE.wl_pointer, STATE.pointer_serial, STATE.cursor_surface, STATE.cursor_hotspot_x, STATE.cursor_hotspot_y);
    }
}

void wwl_lock_cursor() {
    if (STATE.zwp_confined_pointer == NULL) {
        STATE.zwp_confined_pointer = zwp_pointer_constraints_v1_confine_pointer(STATE.pointer_constraints, STATE.wl_surface, STATE.wl_pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    }
}

void wwl_unlock_cursor() {
    if (STATE.zwp_confined_pointer != NULL) {
        zwp_confined_pointer_v1_destroy(STATE.zwp_confined_pointer);
        STATE.zwp_confined_pointer = NULL;
    }
}

double wwl_get_mouse_x() {
    return STATE.mouse_x;
}

double wwl_get_mouse_y() {
    return STATE.mouse_y;
}

double wwl_get_mouse_motion_x() {
    return STATE.mouse_motion_x;
}
double wwl_get_mouse_motion_y() {
    return STATE.mouse_motion_y;
}

double wwl_get_mouse_scroll_x() {
    return STATE.mouse_scroll_x;
}

double wwl_get_mouse_scroll_y() {
    return STATE.mouse_scroll_y;
}

bool wwl_is_button_pressed(uint32_t button) {
    return (STATE.previous_mouse_button_state & button) == 0 && (STATE.mouse_button_state & button);
}

bool wwl_is_button_down(uint32_t button) {
    return STATE.mouse_button_state & button;
}

bool wwl_is_button_released(uint32_t button) {
    return (STATE.previous_mouse_button_state & button) && (STATE.mouse_button_state & button) == 0;
}

bool wwl_is_key_pressed(uint32_t key) {
    if (key >= MAX_KEY_COUNT) {
        return false;
    }

    return STATE.key_states[key] && !STATE.previous_key_states[key];
}

bool wwl_is_key_down(uint32_t key) {
    if (key >= MAX_KEY_COUNT) {
        return false;
    }

    return STATE.key_states[key];
}

bool wwl_is_key_released(uint32_t key) {
    if (key >= MAX_KEY_COUNT) {
        return false;
    }

    return !STATE.key_states[key] && STATE.previous_key_states[key];
}
