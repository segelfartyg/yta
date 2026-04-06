#define _POSIX_C_SOURCE 200112L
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

/* Wayland code */
struct client_state
{
    struct wl_display *wl_display;
    struct wl_registry *wl_registry;
    struct wl_shm *wl_shm;
    struct wl_compositor *wl_compositor;
    struct xdg_wm_base *xdg_wm_base;
    struct wl_surface *wl_surface;
    struct wl_surface *layer_wl_surface;
    struct wl_output *wl_output;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwlr_layer_surface_v1 *layer_surface;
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

static struct wl_buffer *
draw_frame(struct client_state *state)
{
    const int width = 640, height = 480;
    int stride = width * 4;
    int size = stride * height;

    int fd = allocate_shm_file(size);
    if (fd == -1)
    {
        return NULL;
    }

    uint32_t *data = mmap(NULL, size,
                          PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED)
    {
        close(fd);
        return NULL;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(state->wl_shm, fd, size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0,
                                                         width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    /* Draw checkerboxed background */
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            if ((x + y / 8 * 8) % 16 < 8)
                data[y * width + x] = 0xFF666666;
            else
                data[y * width + x] = 0xFFEEEEEE;
        }
    }

    munmap(data, size);
    wl_buffer_add_listener(buffer, &wl_buffer_listener, NULL);
    return buffer;
}

static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *surface,
                                    uint32_t serial, uint32_t width, uint32_t height)
{
    struct client_state *state = (struct client_state *)data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);

    struct wl_buffer *buffer = draw_frame(state);
    wl_surface_attach(state->layer_wl_surface, buffer, 0, 0);
    wl_surface_commit(state->layer_wl_surface);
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
    state.wl_registry = wl_display_get_registry(state.wl_display);
    wl_registry_add_listener(state.wl_registry, &wl_registry_listener, &state);
    wl_display_roundtrip(state.wl_display);

    create_layer_surface(&state);
    while (wl_display_dispatch(state.wl_display))
    {
        /* This space deliberately left blank */
    }

    return 0;
}