/*
 * swaybg — stripped to bare Wayland + wlr-layer-shell mechanics.
 * All image-loading code removed. Only solid-color rendering remains.
 *
 * High-level flow:
 *   1. Connect to the Wayland display and get a wl_registry.
 *   2. Enumerate globals: compositor, shm, wl_output, layer_shell, viewporter,
 *      single-pixel-buffer, fractional-scale.
 *   3. For every wl_output the compositor announces, create a layer-surface
 *      anchored to all four edges on the BACKGROUND layer.
 *   4. Wait for the compositor to send a configure event with the output size,
 *      ack it, draw a wl_buffer, attach + commit.
 *   5. Keep dispatching events forever (outputs may appear/disappear at
 *      runtime).
 */

#include <assert.h>
#include <ctype.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wayland-client.h>
#include "cairo_util.h" /* cairo_set_source_u32 helper */
#include "log.h"
#include "pool-buffer.h" /* shared-memory buffer helpers */
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"

/* ---------------------------------------------------------------------------
 * Color parsing
 * -------------------------------------------------------------------------*/

/*
 * Parse a hex color string "rrggbb" or "#rrggbb" into a packed uint32_t in
 * the format 0xRRGGBBAA (alpha always 0xFF, i.e. fully opaque).
 *
 * Returns true on success; *result is left unchanged on failure.
 */
static bool parse_color(const char *color, uint32_t *result)
{
    if (color[0] == '#')
    {
        ++color;
    }

    int len = strlen(color);
    if (len != 6)
    {
        return false;
    }
    for (int i = 0; i < len; ++i)
    {
        if (!isxdigit(color[i]))
        {
            return false;
        }
    }

    /* strtoul gives us 0xRRGGBB; shift left 8 bits and OR in 0xFF alpha. */
    uint32_t val = (uint32_t)strtoul(color, NULL, 16);
    *result = (val << 8) | 0xFF;
    return true;
}

/* ---------------------------------------------------------------------------
 * Data structures
 * -------------------------------------------------------------------------*/

/*
 * Top-level application state.
 *
 * Holds every Wayland global object we bind and the three linked lists
 * (configs, outputs, images) that drive the rendering loop.
 */
struct swaybg_state
{
    struct wl_display *display;       /* connection to the compositor */
    struct wl_compositor *compositor; /* factory for wl_surface objects */
    struct wl_shm *shm;               /* shared-memory buffer allocator */

    /* wlr-layer-shell: lets us place surfaces below normal windows */
    struct zwlr_layer_shell_v1 *layer_shell;

    /* wp-viewporter: lets us attach a 1×1 buffer and scale it up to the
     * full output size — avoids allocating a huge solid-color buffer */
    struct wp_viewporter *viewporter;

    /* wp-single-pixel-buffer: create a 1×1 buffer with a single API call,
     * no shared-memory segment needed at all */
    struct wp_single_pixel_buffer_manager_v1 *single_pixel_buffer_manager;

    /* wp-fractional-scale: compositor tells us the preferred fractional
     * scale factor (e.g. 1.5×) so we can size our buffer precisely */
    struct wp_fractional_scale_manager_v1 *fract_scale_manager;

    struct wl_list configs; /* swaybg_output_config::link */
    struct wl_list outputs; /* swaybg_output::link        */
    struct wl_list images;  /* swaybg_image::link (unused after strip) */

    bool run_display; /* set to false to exit the event loop */
};

/* Placeholder so the stripped code still compiles. */
struct swaybg_image
{
    struct wl_list link;
    const char *path;
    bool load_required;
};

/*
 * Per-output configuration supplied on the command line.
 *   output     — name of the wl_output to target, or "*" for all outputs
 *   color      — packed 0xRRGGBBAA solid fill color
 *   mode       — stretch / fill / center / tile / solid_color / …
 */
struct swaybg_output_config
{
    char *output;
    const char *image_path;     /* unused after image strip */
    struct swaybg_image *image; /* unused after image strip */
    enum background_mode mode;
    uint32_t color;
    struct wl_list link;
};

/*
 * Runtime state for one physical monitor.
 *
 * Created in handle_global() when a wl_output is announced, fully
 * initialised once the compositor fires the output "done" event.
 */
struct swaybg_output
{
    uint32_t wl_name; /* registry name — used to match global_remove */
    struct wl_output *wl_output;
    char *name;       /* e.g. "HDMI-A-1" */
    char *identifier; /* e.g. "Dell U2720Q" (make model serial) */

    struct swaybg_state *state;
    struct swaybg_output_config *config;

    struct wl_surface *surface;                  /* our drawing canvas */
    struct zwlr_layer_surface_v1 *layer_surface; /* layer-shell wrapper */
    struct wp_viewport *viewport;                /* optional: scale 1×1 up */
    struct wp_fractional_scale_v1 *fract_scale;  /* optional: fractional HiDPI */

    uint32_t width, height;    /* logical output size in compositor coords */
    int32_t scale;             /* integer scale factor (legacy HiDPI) */
    uint32_t pref_fract_scale; /* preferred fractional scale × 120 */

    uint32_t configure_serial; /* serial from the last configure event */
    bool dirty;                /* true → needs a new frame */
    bool needs_ack;            /* true → must ack configure before commit */

    /* Dimensions of the wl_buffer we currently have attached.
     * We only reallocate when these change. */
    uint32_t buffer_width, buffer_height;

    struct wl_list link;
};

/* ---------------------------------------------------------------------------
 * Buffer creation
 * -------------------------------------------------------------------------*/

/*
 * Allocate and fill a wl_buffer for the given output.
 *
 * Optimisation path 1 — single-pixel-buffer:
 *   If the output is solid color AND the compositor supports
 *   wp_single_pixel_buffer_manager_v1, create a 1×1 buffer containing
 *   exactly one pre-multiplied RGBA pixel.  Combined with wp_viewport
 *   (see render_frame) the compositor scales it to fill the output with
 *   zero shm allocation on our side.
 *
 * Normal path — shm pool buffer:
 *   Allocate a full-size shared-memory buffer via pool-buffer helpers,
 *   paint it with Cairo, and return the underlying wl_buffer.
 *   Ownership transfers to the caller; it must call wl_buffer_destroy()
 *   after committing the surface.
 */
static struct wl_buffer *draw_buffer(const struct swaybg_output *output,
                                     cairo_surface_t *surface, uint32_t buffer_width, uint32_t buffer_height)
{

    /* Default to opaque black if no color was configured. */
    uint32_t bg_color = output->config->color ? output->config->color : 0x000000ff;

    if (buffer_width == 1 && buffer_height == 1 &&
        output->config->mode == BACKGROUND_MODE_SOLID_COLOR &&
        output->state->single_pixel_buffer_manager)
    {

        /*
         * wp_single_pixel_buffer uses 32-bit pre-multiplied RGBA.
         * Our color is packed as 0xRRGGBBAA (8-bit channels).
         * Scale each 8-bit channel to 32 bits:
         *   channel_32 = channel_8 * (0xFFFFFFFF / 0xFF)
         *              = channel_8 * 16843009  (exact integer, no rounding)
         *
         * Alpha is always 0xFF (fully opaque), so no pre-multiplication
         * is necessary for the RGB channels.
         */
        uint8_t r8 = (bg_color >> 24) & 0xFF;
        uint8_t g8 = (bg_color >> 16) & 0xFF;
        uint8_t b8 = (bg_color >> 8) & 0xFF;
        uint32_t f = 0xFFFFFFFF / 0xFF; /* = 16843009 */
        return wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(
            output->state->single_pixel_buffer_manager,
            r8 * f, g8 * f, b8 * f, 0xFFFFFFFF);
    }

    /*
     * Normal path: allocate a shared-memory pool buffer of the requested
     * size, paint it with Cairo, then return the wl_buffer handle.
     *
     * create_buffer() mmaps an anonymous file and attaches a Cairo context
     * to it.  We deliberately NULL out buffer.buffer before destroy_buffer()
     * so the wl_buffer isn't destroyed — the caller owns it.
     */
    struct pool_buffer buffer;
    if (!create_buffer(&buffer, output->state->shm,
                       buffer_width, buffer_height, WL_SHM_FORMAT_XRGB8888))
    {
        return NULL;
    }

    cairo_t *cairo = buffer.cairo;
    cairo_set_source_u32(cairo, bg_color); /* set RGBA source color */
    cairo_paint(cairo);                    /* fill the entire surface */

    /* image rendering removed */

    struct wl_buffer *wl_buf = buffer.buffer;
    buffer.buffer = NULL; /* transfer ownership to caller */
    destroy_buffer(&buffer);
    return wl_buf;
}

/* ---------------------------------------------------------------------------
 * Buffer sizing
 * -------------------------------------------------------------------------*/

/*
 * Denominator used by the wp-fractional-scale protocol.
 * The compositor sends scale * 120, so 1.5× == 180, 2× == 240, etc.
 */
#define FRACT_DENOM 120

/*
 * Compute the pixel dimensions of the wl_buffer we should attach.
 *
 * Three cases, in priority order:
 *
 * 1. Solid color + viewporter:
 *    Use a 1×1 buffer.  The viewport destination (set in render_frame)
 *    tells the compositor to stretch it to the full output size.
 *
 * 2. Fractional scale + viewporter:
 *    Buffer size = ceil(logical_size * scale / 120).
 *    "Round half up" avoids a 1-pixel gap at fractional boundaries.
 *
 * 3. Legacy integer scale:
 *    Buffer size = logical_size * scale (e.g. 2× HiDPI doubles each dim).
 */
static void get_buffer_size(const struct swaybg_output *output,
                            uint32_t *buffer_width, uint32_t *buffer_height)
{

    if (output->config->mode == BACKGROUND_MODE_SOLID_COLOR &&
        output->state->viewporter)
    {
        *buffer_width = 1;
        *buffer_height = 1;
    }
    else if (output->pref_fract_scale && output->state->viewporter)
    {
        /* Round-half-up: add FRACT_DENOM/2 before integer division. */
        *buffer_width = (output->width * output->pref_fract_scale +
                         FRACT_DENOM / 2) /
                        FRACT_DENOM;
        *buffer_height = (output->height * output->pref_fract_scale +
                          FRACT_DENOM / 2) /
                         FRACT_DENOM;
    }
    else
    {
        *buffer_width = output->width * output->scale;
        *buffer_height = output->height * output->scale;
    }
}

/* ---------------------------------------------------------------------------
 * Frame rendering
 * -------------------------------------------------------------------------*/

/*
 * Produce one frame for an output and commit it to the compositor.
 *
 * We only call draw_buffer() when the desired buffer size changes — if the
 * size is the same we just re-commit (e.g. to update the viewport destination
 * after a scale change without reallocating memory).
 *
 * Sequence:
 *   1. Compute desired buffer size.
 *   2. If size changed, allocate a new wl_buffer and call wl_surface_attach.
 *   3. Set the viewport destination so the compositor knows the logical size.
 *      (If no viewport, fall back to wl_surface_set_buffer_scale.)
 *   4. Commit the surface — this makes the frame visible.
 *   5. Destroy the wl_buffer immediately after commit; the compositor holds
 *      its own reference until it releases the buffer.
 */
static void render_frame(struct swaybg_output *output, cairo_surface_t *surface)
{
    uint32_t buffer_width, buffer_height;
    get_buffer_size(output, &buffer_width, &buffer_height);

    struct wl_buffer *buf = NULL;
    if (buffer_width != output->buffer_width ||
        buffer_height != output->buffer_height)
    {

        buf = draw_buffer(output, surface, buffer_width, buffer_height);
        if (!buf)
        {
            return;
        }

        /*
         * wl_surface_attach: bind this buffer as the pending content.
         * The third and fourth arguments are the (x, y) offset — always
         * (0, 0) for a full-output background.
         */
        wl_surface_attach(output->surface, buf, 0, 0);

        /*
         * Mark the entire buffer as damaged so the compositor repaints it.
         * wl_surface_damage_buffer operates in buffer coordinates (pixels),
         * unlike wl_surface_damage which uses surface (logical) coordinates.
         */
        wl_surface_damage_buffer(output->surface, 0, 0,
                                 buffer_width, buffer_height);

        output->buffer_width = buffer_width;
        output->buffer_height = buffer_height;
    }

    if (output->viewport)
    {
        /*
         * wp_viewport_set_destination tells the compositor to scale the
         * attached buffer to exactly (width × height) logical pixels.
         * This is what makes the 1×1 solid-color trick work — a single
         * pixel fills the entire monitor.
         */
        wp_viewport_set_destination(output->viewport,
                                    output->width, output->height);
    }
    else
    {
        /*
         * Legacy path: tell the compositor what integer factor to divide
         * buffer pixels by when computing logical size.  A 2× buffer on a
         * 2× HiDPI output uses scale=2 so it maps 1:1 logically.
         */
        wl_surface_set_buffer_scale(output->surface, output->scale);
    }

    /*
     * wl_surface_commit makes all pending state (attach, damage, scale,
     * viewport destination) atomic and visible to the compositor.
     */
    wl_surface_commit(output->surface);

    /*
     * Destroy our handle to the wl_buffer.  The compositor keeps its own
     * reference and will send wl_buffer.release when it no longer needs
     * the buffer data, at which point our underlying memory can be reused.
     * For a fire-and-forget background we don't need to track releases.
     */
    if (buf)
    {
        wl_buffer_destroy(buf);
    }
}

/* ---------------------------------------------------------------------------
 * Cleanup helpers
 * -------------------------------------------------------------------------*/

static void destroy_swaybg_image(struct swaybg_image *image)
{
    if (!image)
        return;
    wl_list_remove(&image->link);
    free(image);
}

static void destroy_swaybg_output_config(struct swaybg_output_config *config)
{
    if (!config)
        return;
    wl_list_remove(&config->link);
    free(config->output);
    free(config);
}

/*
 * Tear down all Wayland objects associated with one monitor, then free the
 * struct.  Safe to call in any order — NULL-checks guard each field.
 *
 * Note: wl_list_remove must be called before freeing so the list stays
 * consistent when the caller is iterating with wl_list_for_each_safe.
 */
static void destroy_swaybg_output(struct swaybg_output *output)
{
    if (!output)
        return;
    wl_list_remove(&output->link);

    if (output->layer_surface)
    {
        /* Tell the compositor we're done with the layer surface. */
        zwlr_layer_surface_v1_destroy(output->layer_surface);
    }
    if (output->surface)
    {
        wl_surface_destroy(output->surface);
    }
    if (output->viewport)
    {
        wp_viewport_destroy(output->viewport);
    }
    if (output->fract_scale)
    {
        wp_fractional_scale_v1_destroy(output->fract_scale);
    }
    wl_output_destroy(output->wl_output);
    free(output->name);
    free(output->identifier);
    free(output);
}

/* ---------------------------------------------------------------------------
 * zwlr_layer_surface_v1 event handlers
 * -------------------------------------------------------------------------*/

/*
 * configure — fired by the compositor after we create the layer surface and
 * whenever the output geometry changes (resolution, rotation, etc.).
 *
 * We store the new dimensions and the serial, then set dirty so the event
 * loop will call render_frame.  The ack must be sent before the next commit
 * (handled in the main loop).
 */
static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *surface,
                                    uint32_t serial, uint32_t width, uint32_t height)
{
    struct swaybg_output *output = data;
    output->width = width;
    output->height = height;
    output->dirty = true;
    output->configure_serial = serial;
    output->needs_ack = true;
}

/*
 * closed — the compositor wants to destroy this layer surface (e.g. the
 * output was disconnected).  We destroy our output struct entirely; the
 * compositor will clean up its own end.
 */
static void layer_surface_closed(void *data,
                                 struct zwlr_layer_surface_v1 *surface)
{
    struct swaybg_output *output = data;
    swaybg_log(LOG_DEBUG, "Destroying output %s (%s)",
               output->name, output->identifier);
    destroy_swaybg_output(output);
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

/* ---------------------------------------------------------------------------
 * wp_fractional_scale_v1 event handler
 * -------------------------------------------------------------------------*/

/*
 * preferred_scale — compositor sends this whenever the ideal fractional scale
 * for the surface changes (e.g. a surface is dragged between monitors).
 *
 * The value is multiplied by FRACT_DENOM (120) to avoid floating point:
 *   1.0× → 120,  1.5× → 180,  2.0× → 240
 *
 * We store it and let the next dirty render pick it up via get_buffer_size.
 */
static void fract_preferred_scale(void *data,
                                  struct wp_fractional_scale_v1 *f, uint32_t scale)
{
    struct swaybg_output *output = data;
    output->pref_fract_scale = scale;
}

static const struct wp_fractional_scale_v1_listener fract_scale_listener = {
    .preferred_scale = fract_preferred_scale,
};

/* ---------------------------------------------------------------------------
 * wl_output event handlers
 * -------------------------------------------------------------------------*/

/* geometry / mode — we don't use these directly; logical size comes from the
 * layer-surface configure event instead. */
static void output_geometry(void *data, struct wl_output *output, int32_t x,
                            int32_t y, int32_t width_mm, int32_t height_mm, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh) {}

/*
 * Create the layer surface for this output.
 *
 * Steps:
 *   1. Create a wl_surface via the compositor.
 *   2. Attach an empty input region so the background never steals input.
 *   3. Optionally attach a wp_fractional_scale_v1 so the compositor can tell
 *      us the ideal sub-pixel scale.
 *   4. Optionally create a wp_viewport so we can use 1×1 buffers.
 *   5. Call zwlr_layer_shell_v1_get_layer_surface to wrap the wl_surface in
 *      a layer-shell surface pinned to the BACKGROUND layer.
 *   6. Set size to (0, 0) and anchor to all four edges — this is the
 *      layer-shell idiom for "stretch to fill the output".
 *   7. Set exclusive zone to -1 so the background ignores every panel's
 *      exclusive zone and always fills the entire output, including areas
 *      covered by docks/panels.
 *   8. Commit to trigger the first configure event from the compositor.
 */
static void create_layer_surface(struct swaybg_output *output)
{
    output->surface = wl_compositor_create_surface(output->state->compositor);
    assert(output->surface);

    /*
     * Empty input region: a region with no area, so no pointer or touch
     * events are delivered to our surface.  The background should be fully
     * transparent to input.
     */
    struct wl_region *input_region =
        wl_compositor_create_region(output->state->compositor);
    assert(input_region);
    wl_surface_set_input_region(output->surface, input_region);
    wl_region_destroy(input_region); /* compositor keeps its own reference */

    /* Fractional scale — optional protocol for sub-pixel-accurate HiDPI */
    if (output->state->fract_scale_manager)
    {
        output->fract_scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(
                output->state->fract_scale_manager, output->surface);
        assert(output->fract_scale);
        wp_fractional_scale_v1_add_listener(output->fract_scale,
                                            &fract_scale_listener, output);
    }

    /*
     * Viewport — create only when we can actually use it:
     *   - Always for solid color (1×1 buffer optimisation).
     *   - When fractional scale is available (precise HiDPI buffer sizing).
     */
    if (output->state->viewporter &&
        (output->config->mode == BACKGROUND_MODE_SOLID_COLOR ||
         output->state->fract_scale_manager))
    {
        output->viewport = wp_viewporter_get_viewport(
            output->state->viewporter, output->surface);
    }

    /*
     * Get the layer surface.
     * Arguments:
     *   layer_shell  — the zwlr_layer_shell_v1 global
     *   surface      — our wl_surface
     *   wl_output    — pin to this specific output (NULL = compositor picks)
     *   layer        — BACKGROUND puts us below everything, including panels
     *   namespace    — arbitrary string identifying the surface type
     */
    output->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        output->state->layer_shell,
        output->surface,
        output->wl_output,
        ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
        "wallpaper");
    assert(output->layer_surface);

    /*
     * Size (0, 0) combined with anchoring all four edges means:
     * "I don't request a specific size; please give me the full output area."
     * The compositor resolves this to the actual output dimensions and sends
     * them in the configure event.
     */
    zwlr_layer_surface_v1_set_size(output->layer_surface, 0, 0);

    zwlr_layer_surface_v1_set_anchor(output->layer_surface,
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);

    /*
     * Exclusive zone = -1: ignore all other surfaces' exclusive zones.
     * Positive values would request that panels leave this much space free
     * for us; -1 means we want the entire output, including the area under
     * panels and docks.
     */
    zwlr_layer_surface_v1_set_exclusive_zone(output->layer_surface, -1);

    zwlr_layer_surface_v1_add_listener(output->layer_surface,
                                       &layer_surface_listener, output);

    /*
     * Initial commit with no buffer — required to make the layer surface
     * visible to the compositor so it sends the configure event.
     */
    wl_surface_commit(output->surface);
}

/*
 * done — fired once per batch of wl_output property events.
 *
 * By this point name and description (and therefore config) have been set.
 * If no matching config exists, destroy the output and ignore it.
 * If this is the first done event, create the layer surface.
 */
static void output_done(void *data, struct wl_output *wl_output)
{
    struct swaybg_output *output = data;
    if (!output->config)
    {
        swaybg_log(LOG_DEBUG, "Could not find config for output %s (%s)",
                   output->name, output->identifier);
        destroy_swaybg_output(output);
    }
    else if (!output->layer_surface)
    {
        swaybg_log(LOG_DEBUG, "Found config %s for output %s (%s)",
                   output->config->output, output->name, output->identifier);
        create_layer_surface(output);
    }
}

/*
 * scale — integer scale factor update (legacy, before fractional-scale).
 *
 * Mark the output dirty so the next event-loop iteration re-renders with the
 * new scale, but only if we're already running (avoids a premature render
 * before configure has given us a size).
 */
static void output_scale(void *data, struct wl_output *wl_output,
                         int32_t scale)
{
    struct swaybg_output *output = data;
    output->scale = scale;
    if (output->state->run_display && output->width > 0 && output->height > 0)
    {
        output->dirty = true;
    }
}

/*
 * Walk the config list looking for a config that matches `name` exactly.
 * Fall back to the wildcard "*" config if no exact match exists.
 * An exact match always wins even if a wildcard was found first.
 */
static void find_config(struct swaybg_output *output, const char *name)
{
    struct swaybg_output_config *config = NULL;
    wl_list_for_each(config, &output->state->configs, link)
    {
        if (strcmp(config->output, name) == 0)
        {
            output->config = config; /* exact match — done */
            return;
        }
        else if (!output->config && strcmp(config->output, "*") == 0)
        {
            output->config = config; /* wildcard — keep looking */
        }
    }
}

/*
 * name — wl_output sends the connector name ("HDMI-A-1", "eDP-1", …).
 * Try to match a config by name.  If description arrived first and set an
 * identifier-based config, only override it if no exact match was found yet
 * (i.e. only a wildcard is currently set).
 */
static void output_name(void *data, struct wl_output *wl_output,
                        const char *name)
{
    struct swaybg_output *output = data;
    output->name = strdup(name);

    if (!output->config || strcmp(output->config->output, "*") == 0)
    {
        find_config(output, name);
    }
}

/*
 * description — wlroots formats this as "make model serial (name)".
 * We extract the portion before the trailing " (name)" as the identifier
 * so users can write configs like "--output 'Dell U2720Q '".
 *
 * find_config is called with the identifier; the name event may later
 * upgrade a wildcard config to an exact match.
 */
static void output_description(void *data, struct wl_output *wl_output,
                               const char *description)
{
    struct swaybg_output *output = data;

    char *paren = strrchr(description, '(');
    if (paren)
    {
        /* length includes the space before '(' */
        size_t length = paren - description;
        output->identifier = malloc(length);
        if (!output->identifier)
        {
            swaybg_log(LOG_ERROR, "Failed to allocate output identifier");
            return;
        }
        strncpy(output->identifier, description, length);
        output->identifier[length - 1] = '\0'; /* overwrite trailing space */

        find_config(output, output->identifier);
    }
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

/* ---------------------------------------------------------------------------
 * wl_registry event handlers
 * -------------------------------------------------------------------------*/

/*
 * handle_global — called once for each Wayland global the compositor
 * advertises.  We pattern-match on interface name and bind the ones we need.
 *
 * "Binding" a global creates a versioned proxy object on our side and
 * registers it with the compositor.  The version number we pass must be
 * ≤ the version the compositor supports.
 *
 * For wl_output specifically we also allocate a swaybg_output struct and
 * start listening for its events right away; the full initialisation happens
 * later in output_done.
 */
static void handle_global(void *data, struct wl_registry *registry,
                          uint32_t name, const char *interface, uint32_t version)
{
    struct swaybg_state *state = data;

    if (strcmp(interface, wl_compositor_interface.name) == 0)
    {
        /* version 4 adds wl_surface_damage_buffer, which we use */
        state->compositor = wl_registry_bind(registry, name,
                                             &wl_compositor_interface, 4);
    }
    else if (strcmp(interface, wl_shm_interface.name) == 0)
    {
        state->shm = wl_registry_bind(registry, name,
                                      &wl_shm_interface, 1);
    }
    else if (strcmp(interface, wl_output_interface.name) == 0)
    {
        /* Allocate runtime state for this output. */
        struct swaybg_output *output = calloc(1, sizeof(struct swaybg_output));
        output->state = state;
        output->scale = 1;      /* safe default until scale event arrives */
        output->wl_name = name; /* saved so we can find it in global_remove */
        output->wl_output = wl_registry_bind(registry, name,
                                             &wl_output_interface, 4);
        wl_output_add_listener(output->wl_output, &output_listener, output);
        wl_list_insert(&state->outputs, &output->link);
    }
    else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
    {
        state->layer_shell = wl_registry_bind(registry, name,
                                              &zwlr_layer_shell_v1_interface, 1);
    }
    else if (strcmp(interface, wp_viewporter_interface.name) == 0)
    {
        state->viewporter = wl_registry_bind(registry, name,
                                             &wp_viewporter_interface, 1);
    }
    else if (strcmp(interface,
                    wp_single_pixel_buffer_manager_v1_interface.name) == 0)
    {
        state->single_pixel_buffer_manager = wl_registry_bind(registry, name,
                                                              &wp_single_pixel_buffer_manager_v1_interface, 1);
    }
    else if (strcmp(interface,
                    wp_fractional_scale_manager_v1_interface.name) == 0)
    {
        state->fract_scale_manager = wl_registry_bind(registry, name,
                                                      &wp_fractional_scale_manager_v1_interface, 1);
    }
}

/*
 * handle_global_remove — a previously advertised global has disappeared
 * (e.g. a monitor was unplugged).
 *
 * We find the swaybg_output with the matching registry name and destroy it.
 * The compositor will automatically invalidate the wl_output proxy; we just
 * need to clean up our side.
 */
static void handle_global_remove(void *data, struct wl_registry *registry,
                                 uint32_t name)
{
    struct swaybg_state *state = data;
    struct swaybg_output *output, *tmp;
    wl_list_for_each_safe(output, tmp, &state->outputs, link)
    {
        if (output->wl_name == name)
        {
            swaybg_log(LOG_DEBUG, "Destroying output %s (%s)",
                       output->name, output->identifier);
            destroy_swaybg_output(output);
            break;
        }
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = handle_global,
    .global_remove = handle_global_remove,
};

/* ---------------------------------------------------------------------------
 * Config management
 * -------------------------------------------------------------------------*/

/*
 * Store a config, merging it onto an existing one with the same output name
 * if one exists.  Returns true if the config was inserted as a new entry,
 * false if it was merged (and can therefore be freed by the caller).
 *
 * Merge semantics: later flags override earlier ones field-by-field, so
 *   -o eDP-1 -c ff0000 -o eDP-1 -m fill
 * results in color=ff0000 AND mode=fill for eDP-1.
 */
static bool store_swaybg_output_config(struct swaybg_state *state,
                                       struct swaybg_output_config *config)
{
    struct swaybg_output_config *oc = NULL;
    wl_list_for_each(oc, &state->configs, link)
    {
        if (strcmp(config->output, oc->output) == 0)
        {
            if (config->image_path)
                oc->image_path = config->image_path;
            if (config->color)
                oc->color = config->color;
            if (config->mode != BACKGROUND_MODE_INVALID)
                oc->mode = config->mode;
            return false; /* merged; caller should free config */
        }
    }
    wl_list_insert(&state->configs, &config->link);
    return true; /* new entry */
}

/* ---------------------------------------------------------------------------
 * Command-line parsing
 * -------------------------------------------------------------------------*/

static void parse_command_line(int argc, char **argv,
                               struct swaybg_state *state)
{
    static struct option long_options[] = {
        {"color", required_argument, NULL, 'c'},
        {"help", no_argument, NULL, 'h'},
        {"image", required_argument, NULL, 'i'},
        {"mode", required_argument, NULL, 'm'},
        {"output", required_argument, NULL, 'o'},
        {"version", no_argument, NULL, 'v'},
        {0, 0, 0, 0}};

    const char *usage =
        "Usage: swaybg <options...>\n"
        "\n"
        "  -c, --color RRGGBB     Set the background color.\n"
        "  -h, --help             Show help message and quit.\n"
        "  -i, --image <path>     Set the image to display.\n"
        "  -m, --mode <mode>      Set the mode to use for the image.\n"
        "  -o, --output <name>    Set the output to operate on or * for all.\n"
        "  -v, --version          Show the version number and quit.\n"
        "\n"
        "Background Modes:\n"
        "  stretch, fit, fill, center, tile, or solid_color\n";

    /*
     * Start with an implicit wildcard config that accumulates flags until
     * the first -o is seen.  Each -o flushes the current config (merging
     * or inserting it) and starts a fresh one for the named output.
     */
    struct swaybg_output_config *config = calloc(1, sizeof(*config));
    config->output = strdup("*");
    config->mode = BACKGROUND_MODE_INVALID;
    wl_list_init(&config->link);

    int c;
    while (1)
    {
        int option_index = 0;
        c = getopt_long(argc, argv, "c:hi:m:o:v", long_options, &option_index);
        if (c == -1)
            break;

        switch (c)
        {
        case 'c':
            if (!parse_color(optarg, &config->color))
            {
                swaybg_log(LOG_ERROR, "%s is not a valid color. "
                                      "Use rrggbb or #rrggbb.",
                           optarg);
            }
            break;
        case 'i':
            config->image_path = optarg;
            break;
        case 'm':
            config->mode = parse_background_mode(optarg);
            if (config->mode == BACKGROUND_MODE_INVALID)
            {
                swaybg_log(LOG_ERROR, "Invalid mode: %s", optarg);
            }
            break;
        case 'o':
            /*
             * Flush the current config before starting a new output scope.
             * If store returns false, the config was merged; free it.
             */
            if (config && !store_swaybg_output_config(state, config))
            {
                destroy_swaybg_output_config(config);
            }
            config = calloc(1, sizeof(*config));
            config->output = strdup(optarg);
            config->mode = BACKGROUND_MODE_INVALID;
            wl_list_init(&config->link);
            break;
        case 'v':
            fprintf(stdout, "swaybg version " SWAYBG_VERSION "\n");
            exit(EXIT_SUCCESS);
        default:
            fprintf(c == 'h' ? stdout : stderr, "%s", usage);
            exit(c == 'h' ? EXIT_SUCCESS : EXIT_FAILURE);
        }
    }

    /* Flush the last in-progress config. */
    if (config && !store_swaybg_output_config(state, config))
    {
        destroy_swaybg_output_config(config);
    }

    /* Reject any non-option arguments. */
    if (optind < argc)
    {
        struct swaybg_output_config *cfg = NULL, *tmp = NULL;
        wl_list_for_each_safe(cfg, tmp, &state->configs, link)
        {
            destroy_swaybg_output_config(cfg);
        }
    }

    if (wl_list_empty(&state->configs))
    {
        fprintf(stderr, "%s", usage);
        exit(EXIT_FAILURE);
    }

    /*
     * Post-processing:
     *   - Remove configs that specify neither a color nor an image.
     *   - Assign a sensible default mode to configs that didn't set one.
     */
    struct swaybg_output_config *cfg = NULL, *tmp = NULL;
    wl_list_for_each_safe(cfg, tmp, &state->configs, link)
    {
        if (!cfg->image_path && !cfg->color)
        {
            destroy_swaybg_output_config(cfg);
        }
        else if (cfg->mode == BACKGROUND_MODE_INVALID)
        {
            cfg->mode = cfg->image_path
                            ? BACKGROUND_MODE_STRETCH
                            : BACKGROUND_MODE_SOLID_COLOR;
        }
    }
}

/* ---------------------------------------------------------------------------
 * Entry point
 * -------------------------------------------------------------------------*/

int main(int argc, char **argv)
{
    swaybg_log_init(LOG_DEBUG);

    /* Zero-init the whole state struct (all pointers NULL, all ints 0). */
    struct swaybg_state state = {0};
    wl_list_init(&state.configs);
    wl_list_init(&state.outputs);
    wl_list_init(&state.images);

    parse_command_line(argc, argv, &state);

    /*
     * Connect to the Wayland compositor.
     * wl_display_connect(NULL) reads WAYLAND_DISPLAY from the environment
     * (typically "wayland-0") and opens a Unix domain socket to the
     * compositor.
     */
    state.display = wl_display_connect(NULL);
    if (!state.display)
    {
        swaybg_log(LOG_ERROR, "Unable to connect to the compositor. "
                              "Check the WAYLAND_DISPLAY environment variable.");
        return 1;
    }

    /*
     * Get the global registry and add our listener.
     * The registry is the Wayland object that lists every global interface
     * the compositor supports.
     *
     * wl_display_roundtrip flushes our request to the compositor and waits
     * for all pending events (including the global announcements) to be
     * processed.  After this call, handle_global has been called for every
     * global the compositor advertises.
     */
    struct wl_registry *registry = wl_display_get_registry(state.display);
    wl_registry_add_listener(registry, &registry_listener, &state);
    if (wl_display_roundtrip(state.display) < 0)
    {
        swaybg_log(LOG_ERROR, "wl_display_roundtrip failed");
        return 1;
    }

    /* Verify mandatory globals were found. */
    if (!state.compositor || !state.shm || !state.layer_shell)
    {
        swaybg_log(LOG_ERROR, "Missing a required Wayland interface");
        return 1;
    }

    /*
     * Main event loop.
     *
     * wl_display_dispatch blocks until at least one event arrives, then
     * dispatches all queued events to their listeners before returning.
     * Returns -1 on error (compositor closed the connection).
     *
     * Each iteration:
     *   1. Ack any pending layer-surface configures.
     *      (Must happen before the next commit on that surface.)
     *   2. For outputs that became dirty, determine if the buffer size will
     *      change and if so trigger an image reload (image path stripped here).
     *   3. Render dirty outputs that have no image (solid color only after strip).
     */
    state.run_display = true;
    while (wl_display_dispatch(state.display) != -1 && state.run_display)
    {

        struct swaybg_output *output;

        /* Step 1 — send acks. */
        wl_list_for_each(output, &state.outputs, link)
        {
            if (output->needs_ack)
            {
                output->needs_ack = false;
                /*
                 * zwlr_layer_surface_v1_ack_configure: acknowledge the
                 * configure event identified by configure_serial.  The
                 * compositor requires this before the next wl_surface_commit
                 * or it will close the surface with a protocol error.
                 */
                zwlr_layer_surface_v1_ack_configure(
                    output->layer_surface,
                    output->configure_serial);
            }
        }

        /* Step 2 — image loading omitted (stripped). */

        /* Step 3 — render solid-color outputs. */
        wl_list_for_each(output, &state.outputs, link)
        {
            if (output->dirty)
            {
                output->dirty = false;
                render_frame(output, NULL);
            }
        }
    }

    /* Cleanup — destroy all outputs, configs, and image stubs. */
    struct swaybg_output *output, *tmp_output;
    wl_list_for_each_safe(output, tmp_output, &state.outputs, link)
    {
        destroy_swaybg_output(output);
    }

    struct swaybg_output_config *config = NULL, *tmp_config = NULL;
    wl_list_for_each_safe(config, tmp_config, &state.configs, link)
    {
        destroy_swaybg_output_config(config);
    }

    struct swaybg_image *image, *tmp_image;
    wl_list_for_each_safe(image, tmp_image, &state.images, link)
    {
        destroy_swaybg_image(image);
    }

    return 0;
}