#define _POSIX_C_SOURCE 200112L
#include <GLES3/gl3.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include <assert.h>
#include <EGL/egl.h>
#include <GL/gl.h>
#include <wayland-egl.h>
#include <math.h>
#include <stdio.h>

const char *vertex_src =
    "#version 300 es\n"
    "\n"
    "layout(location = 0) in vec2 position;\n"
    "\n"
    "void main() {\n"
    "    gl_Position = vec4(position, 0.0, 1.0);\n"
    "}\n";

const char *fragment_src =
    "#version 300 es\n"
    "\n"
    "precision mediump float;\n"
    "\n"
    "out vec4 fragColor;\n"
    "uniform float green;\n"
    "\n"
    "void main() {\n"
    "    fragColor = vec4(0.5, green, 0.0, 1.0);\n"
    "}\n";

/* Shared memory support code */
static void
randname(char *buf)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long r = ts.tv_nsec;
    for (int i = 0; i < 6; ++i)
    {
        buf[i] = 'A' + (r & 15) + (r & 16) * 2;
        r >>= 5;
    }
}

static int
create_shm_file(void)
{
    int retries = 100;
    do
    {
        char name[] = "/wl_shm-XXXXXX";
        randname(name + sizeof(name) - 7);
        --retries;
        int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0)
        {
            shm_unlink(name);
            return fd;
        }
    } while (retries > 0 && errno == EEXIST);
    return -1;
}

static int
allocate_shm_file(size_t size)
{
    int fd = create_shm_file();
    if (fd < 0)
        return -1;
    int ret;
    do
    {
        ret = ftruncate(fd, size);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}
const int width = 640, height = 480;
/* Wayland code */
struct client_state
{
    struct wl_display *wl_display;
    struct wl_registry *wl_registry;
    struct wl_shm *wl_shm;
    struct wl_compositor *wl_compositor;
    struct wl_surface *wl_surface;
    struct wl_surface *layer_wl_surface;
    struct wl_output *wl_output;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwlr_layer_surface_v1 *layer_surface;

    // OpenGL stuff
    GLuint shader_program;
    GLuint VAO;
    GLuint VBO;
    // EGL STUFF
    EGLDisplay egl_display;
    EGLContext egl_context;
    EGLSurface egl_surface;
    EGLConfig config;
    struct wl_egl_window *egl_window;
    struct timespec start_time;
};

static void
wl_buffer_release(void *data, struct wl_buffer *wl_buffer)
{
    /* Sent by the compositor when it's no longer using this buffer */
    wl_buffer_destroy(wl_buffer);
}

static const struct wl_buffer_listener wl_buffer_listener = {
    .release = wl_buffer_release,
};

static void frame_done(void *data, struct wl_callback *cb, uint32_t time);

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

static void draw_frame(struct client_state *state)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double elapsed = (now.tv_sec - state->start_time.tv_sec) +
                     (now.tv_nsec - state->start_time.tv_nsec) / 1e9;
    float green = (sinf((float)elapsed) + 1.0f) / 2.0f;

    glClearColor(1.0f, 0.1f, 0.2f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(state->shader_program);
    glBindVertexArray(state->VAO);

    int location = glGetUniformLocation(state->shader_program, "green");
    glUniform1f(location, green);

    glDrawArrays(GL_TRIANGLES, 0, 3);

    struct wl_callback *cb = wl_surface_frame(state->layer_wl_surface);
    wl_callback_add_listener(cb, &frame_listener, state);
    wl_surface_commit(state->layer_wl_surface);

    eglSwapBuffers(state->egl_display, state->egl_surface);
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    wl_callback_destroy(cb);
    draw_frame((struct client_state *)data);
}

static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *surface,
                                    uint32_t serial, uint32_t width, uint32_t height)
{
    struct client_state *state = (struct client_state *)data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);

    if (!state->egl_window)
    {
        clock_gettime(CLOCK_MONOTONIC, &state->start_time);
        state->egl_window = wl_egl_window_create(state->layer_wl_surface, width, height);
        state->egl_surface = eglCreateWindowSurface(state->egl_display, state->config,
                                                    (EGLNativeWindowType)state->egl_window, NULL);
        eglMakeCurrent(state->egl_display, state->egl_surface,
                       state->egl_surface, state->egl_context);

        GLuint vert = glCreateShader(GL_VERTEX_SHADER);
        glShaderSource(vert, 1, &vertex_src, NULL);
        glCompileShader(vert);
        GLint ok;
        glGetShaderiv(vert, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[512];
            glGetShaderInfoLog(vert, sizeof(log), NULL, log);
            fprintf(stderr, "vertex shader error: %s\n", log);
        }

        GLuint frag = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(frag, 1, &fragment_src, NULL);
        glCompileShader(frag);

        GLint ok2;
        glGetShaderiv(vert, GL_COMPILE_STATUS, &ok);
        if (!ok2)
        {
            char log[512];
            glGetShaderInfoLog(vert, sizeof(log), NULL, log);
            fprintf(stderr, "vertex shader error: %s\n", log);
        }

        GLuint program = glCreateProgram();
        state->shader_program = program;

        glAttachShader(program, vert);
        glAttachShader(program, frag);
        glLinkProgram(program);
        //      GLint ok3;
        //        glGetProgramiv(program, GL_LINK_STATUS, &ok3);
        // if (!ok3)
        // {
        //     char log[512];
        //     glGetProgramInfoLog(program, sizeof(log), NULL, log);
        //     fprintf(stderr, "link error: %s\n", log);
        // }
        // fprintf(stderr, "shader_program: %u\n", program);

        float vertices[] = {
            0.0f,
            0.5f,
            -0.5f,
            -0.5f,
            0.5f,
            -0.5f,
        };

        glGenVertexArrays(1, &state->VAO);
        glBindVertexArray(state->VAO);

        glGenBuffers(1, &state->VBO);
        glBindBuffer(GL_ARRAY_BUFFER, state->VBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);

        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
        glEnableVertexAttribArray(0);
        glViewport(0, 0, width, height);
    }

    draw_frame(state);
}

static void layer_surface_closed(void *data,
                                 struct zwlr_layer_surface_v1 *surface)
{
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static void
registry_global(void *data, struct wl_registry *wl_registry,
                uint32_t name, const char *interface, uint32_t version)
{
    struct client_state *state = (struct client_state *)data;
    if (strcmp(interface, wl_shm_interface.name) == 0)
    {
        state->wl_shm = (struct wl_shm *)wl_registry_bind(
            wl_registry, name, &wl_shm_interface, 1);
    }
    else if (strcmp(interface, wl_compositor_interface.name) == 0)
    {
        state->wl_compositor = (struct wl_compositor *)wl_registry_bind(
            wl_registry, name, &wl_compositor_interface, 4);
    }
    else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
    {
        state->layer_shell = (struct zwlr_layer_shell_v1 *)wl_registry_bind(
            wl_registry, name, &zwlr_layer_shell_v1_interface, 1);
    }
    else if (strcmp(interface, wl_output_interface.name) == 0)
    {
        state->wl_output = (struct wl_output *)wl_registry_bind(
            wl_registry, name, &wl_output_interface, 1);
    }
}

static void
registry_global_remove(void *data,
                       struct wl_registry *wl_registry, uint32_t name)
{
    /* This space deliberately left blank */
}

static const struct wl_registry_listener wl_registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void create_layer_surface(struct client_state *state)
{
    state->layer_wl_surface = wl_compositor_create_surface(state->wl_compositor);

    struct wl_region *input_region =
        wl_compositor_create_region(state->wl_compositor);
    assert(input_region);
    wl_surface_set_input_region(state->layer_wl_surface, input_region);
    wl_region_destroy(input_region); /* compositor keeps its own reference */

    state->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        state->layer_shell,
        state->layer_wl_surface,
        state->wl_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        "yta");
    assert(state->layer_surface);

    zwlr_layer_surface_v1_set_size(state->layer_surface, 640, 480);

    zwlr_layer_surface_v1_set_anchor(state->layer_surface,
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);

    zwlr_layer_surface_v1_set_exclusive_zone(state->layer_surface, -1);

    zwlr_layer_surface_v1_add_listener(state->layer_surface,
                                       &layer_surface_listener, state);

    wl_surface_commit(state->layer_wl_surface);
}

int main(int argc, char *argv[])
{
    struct client_state state = {0};

    state.wl_display = wl_display_connect(NULL);
    state.egl_display = eglGetDisplay((EGLNativeDisplayType)state.wl_display);
    state.wl_registry = wl_display_get_registry(state.wl_display);
    wl_registry_add_listener(state.wl_registry, &wl_registry_listener, &state);
    wl_display_roundtrip(state.wl_display);

    eglInitialize(state.egl_display, NULL, NULL);
    eglBindAPI(EGL_OPENGL_ES_API);

    EGLint attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, // ← fix this
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE};
    EGLint n;
    eglChooseConfig(state.egl_display, attribs, &state.config, 1, &n);
    if (n == 0)
    {
        fprintf(stderr, "eglChooseConfig failed: no matching config\n");
        return 1;
    }
    EGLint ctx_attribs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION, 0,
        EGL_NONE};
    state.egl_context = eglCreateContext(state.egl_display, state.config,
                                         EGL_NO_CONTEXT, ctx_attribs);

    create_layer_surface(&state);
    while (wl_display_dispatch(state.wl_display))
    {
        /* This space deliberately left blank */
    }

    return 0;
}