/* -*- mode: c; -*- */

#include <linux/input-event-codes.h>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <fcft/fcft.h>
#include <libinput.h>
#include <pixman.h>

#include <wayland-server-core.h>

#include <xkbcommon/xkbcommon.h>

#include <wlr/interfaces/wlr_buffer.h>

#include <wlr/backend.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_xdg_system_bell_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>

#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <scenefx/types/wlr_scene.h>

#define LISTEN(src, listener, handler)             \
        do {                                       \
                (listener)->notify = (handler);    \
                wl_signal_add((src), (listener));  \
        } while (0)

#define CLEANMASK(mask) ((mask) & ~(WLR_MODIFIER_CAPS | WLR_MODIFIER_MOD2))

/* classic's color slots, same names, same order */
enum {
        COLOR_NORMAL_BORDER,
        COLOR_NORMAL_BG,
        COLOR_NORMAL_FG,
        COLOR_SELECT_BORDER,
        COLOR_SELECT_BG,
        COLOR_SELECT_FG,
};

/*
 * A client's mutable half, double-buffered as in classic: fullscreen
 * (later) flips current_state instead of remembering geometry ad hoc.
 * min/max size hints stay in wlr_xdg_toplevel's own state — fixed and
 * transient are derived, not stored.
 */
struct state {
        struct wlr_box r;               /* border box, layout coordinates */

        unsigned floating   : 1;
        unsigned fullscreen : 1;
};

struct client {
        struct wl_list link;            /* in clients, global */
        struct wl_list focus_link;      /* in fstack, global MRU */

        struct screen *screen;          /* NULL is legal: orphan */

        pid_t pid;
        struct client *swallowing;      /* hidden terminal replaced by this */
        struct client *swallowed_by;    /* child currently hiding this */

        /*
         * Identity, not geometry: tags and urgency persist across the
         * fullscreen snapshot flip — a tag change made while
         * fullscreen must survive leaving it.
         */
        unsigned tags;
        unsigned urgent : 1;

        struct state state[2];
        int current_state;

        struct wlr_xdg_toplevel *toplevel;
        struct wlr_xdg_toplevel_decoration_v1 *decoration;
        struct wlr_scene_tree *scene;
        struct wlr_scene_tree *scene_surface;
        struct wlr_scene_rect *border;  /* one rect, holed for the surface */
        struct wlr_scene_shadow *glow;  /* beneath it; NULL if glow_size is 0 */

        struct wl_listener commit;
        struct wl_listener map;
        struct wl_listener unmap;
        struct wl_listener destroy;
        struct wl_listener request_fullscreen;
        struct wl_listener set_title;
        struct wl_listener set_parent;

        /* live only while a decoration object exists */
        struct wl_listener set_decoration_mode;
        struct wl_listener destroy_decoration;
};

struct screen {
        struct wl_list link;            /* in screens */

        struct wlr_output *output;      /* invariant: never NULL */
        struct wlr_scene_output *scene_output;

        struct wlr_box area;            /* layout coordinates, full */
        struct wlr_box warea;           /* minus the bar strip */

        unsigned tags;
        float master_ratio;
        int showbar, bh, monocle;

        struct wlr_scene_buffer *bar;

        struct wl_listener frame;
        struct wl_listener request_state;
        struct wl_listener destroy;
};

/*
 * Per-output state that survives the output: written back on death,
 * read on (re)appearance. Keyed by output name; process-lifetime scope
 * is deliberate — hibernation keeps the process alive, and that is the
 * churn case.
 */
struct screen_memory {
        char name[64];
        unsigned tags;
        float master_ratio;
        int showbar, monocle;
};

struct popup {
        struct wlr_xdg_popup *popup;
        struct wlr_surface *surface;

        struct wl_listener commit;
        struct wl_listener destroy;
        struct wl_listener tree_destroy;
};

/*
 * One group per source of keyboards: the main one collects every
 * physical device; each virtual keyboard (the vkbd oracle, on-screen
 * boards) gets a group of its own with the same keymap and handlers.
 */
struct keyboard {
        struct wlr_keyboard_group *group;

        /* a held binding repeats compositor-side; any key re-arms */
        const xkb_keysym_t *repeat_syms;
        int repeat_nsyms;
        uint32_t repeat_mods;
        struct wl_event_source *repeat_timer;

        struct wl_listener key;
        struct wl_listener modifiers;
        struct wl_listener destroy;     /* virtual keyboards only */
};

/* one per live constraint: its destroy listener and nothing else */
struct pointer_constraint {
        struct wlr_pointer_constraint_v1 *constraint;
        struct wl_listener destroy;
};

struct key {
        uint32_t mod;
        xkb_keysym_t keysym;
        void (*func)(unsigned);
        unsigned arg;
};

struct button {
        uint32_t mod;
        uint32_t button;                /* BTN_LEFT and friends */
        void (*func)(struct client *);
};

static struct wl_display *display;
static struct wl_event_loop *event_loop;

static struct wlr_session *session;
static struct wlr_backend *backend;
static struct wlr_renderer *renderer;
static struct wlr_allocator *allocator;
static int renderer_lost;       /* the GPU went away under us: exit 1 */

static struct wlr_scene *scene;
static struct wlr_scene_output_layout *scene_layout;
static struct wlr_output_layout *output_layout;

/*
 * Stacking, bottom to top: tiles and floats, the bars, fullscreen
 * clients over everything. Creation order is the stacking order.
 */
static struct wlr_scene_tree *layer_tile;
static struct wlr_scene_tree *layer_float;  /* floats never sink under tiles */
static struct wlr_scene_tree *layer_bar;
static struct wlr_scene_tree *layer_fs;
static struct wlr_scene_tree *layer_drag;   /* DnD icon, rides the cursor */

static struct fcft_font *font;
static char status[256];
static struct wl_event_source *status_source;
static int status_fd;           /* the pipe's read end, while the source lives */
static pid_t status_pid;

static struct wl_event_source *signal_sources[4];

/*
 * The keyboard backlight (config.h): an LED under /sys/class/leds, lit
 * on a key press, out on the timer. Writes are open/write/close and
 * happen only on a change of state, so typing costs a timer re-arm.
 */
static char kbd_backlight_path[320];   /* empty: no LED, feature off */
static int kbd_backlight_max;
static int kbd_backlight_pct;          /* the live level; keys move it */
static int kbd_backlight_lit;
static struct wl_event_source *kbd_backlight_timer;

/* the menu draws in menu_screen's bar strip while active */
static int menu_active;
static struct screen *menu_screen;

static struct wlr_xdg_shell *xdg_shell;

static struct wlr_seat *seat;
static struct keyboard *kb_main;
static struct xkb_keymap *keymap;
static struct wlr_virtual_keyboard_manager_v1 *vkbd_mgr;

static struct wlr_cursor *cursor;
static struct wlr_xcursor_manager *cursor_mgr;
static struct wlr_virtual_pointer_manager_v1 *vptr_mgr;

/*
 * Pointer constraints (zwp_pointer_constraints_v1): a client locks the
 * pointer in place or confines it to a region of its surface, and reads
 * the movement as deltas through zwp_relative_pointer_v1 -- games and
 * emulators (dosbox's Ctrl+F10). One constraint is active at a time:
 * the one on the surface that holds the keyboard while the pointer is
 * over it. constraint_update() enforces that rule wherever focus or the
 * pointer moves; cursor_move() obeys the active one.
 */
static struct wlr_pointer_constraints_v1 *pointer_constraints;
static struct wlr_relative_pointer_manager_v1 *relative_pointer_mgr;
static struct wlr_pointer_constraint_v1 *active_constraint;

static struct wl_list screens;
static struct wl_list clients;
static struct wl_list fstack;

static struct screen *current_screen;

static struct screen_memory screen_memories[8];

static struct wl_listener backend_destroy_listener;
static struct wl_listener new_output_listener;
static struct wl_listener layout_change_listener;
static struct wl_listener new_toplevel_listener;
static struct wl_listener new_decoration_listener;
static struct wl_listener new_popup_listener;
static struct wl_listener new_input_listener;
static struct wl_listener new_vkbd_listener;
static struct wl_listener new_vptr_listener;
static struct wl_listener new_constraint_listener;
static struct wl_listener cursor_motion_listener;
static struct wl_listener cursor_motion_absolute_listener;
static struct wl_listener cursor_button_listener;
static struct wl_listener cursor_axis_listener;
static struct wl_listener cursor_frame_listener;
static struct wl_listener request_cursor_listener;
static struct wl_listener request_selection_listener;
static struct wl_listener request_primary_selection_listener;
static struct wl_listener request_start_drag_listener;
static struct wl_listener start_drag_listener;
static struct wl_listener drag_destroy_listener;
static struct wl_listener request_activate_listener;
static struct wl_listener bell_ring_listener;
static struct wl_listener renderer_lost_listener;

/* the key table in config.h points at these */
static void zoom(unsigned);
static void spawn_terminal(unsigned);
static void volume_up(unsigned);
static void volume_down(unsigned);
static void volume_mute(unsigned);
static void brightness_up(unsigned);
static void brightness_down(unsigned);
static void kbd_backlight_up(unsigned);
static void kbd_backlight_down(unsigned);
static void toggle_bar(unsigned);
static void focus_next(unsigned);
static void focus_prev(unsigned);
static void focus_last(unsigned);
static void zap(unsigned);
static void focus_prev_screen(unsigned);
static void focus_next_screen(unsigned);
static void move_prev_screen(unsigned);
static void move_next_screen(unsigned);
static void toggle_tiling(unsigned);
static void toggle_fullscreen(unsigned);
static void toggle_monocle(unsigned);
static void view_tag(unsigned);
static void change_tag(unsigned);
static void menu_open(unsigned);
static void screenshot(unsigned);
static void quit(unsigned);

/* the buttons table points at these */
static void mouse_move(struct client *);
static void mouse_resize(struct client *);

/* unmap must be able to kill an active grab (see grab_cancel) */
static struct client *grab_client;
static void grab_cancel(struct client *);

#include "config.h"

/*
 * The colors everything draws in: config.h's, overridden by
 * ~/.config/tyler/colors at startup and on SIGUSR1.
 */
static float palette[sizeof colors / sizeof *colors][4];

static void die(const char *s)
{
        fprintf(stderr, "tyler: %s\n", s);
        exit(1);
}

static struct state *state_of(struct client *c)
{
        return &c->state[c->current_state];
}

static int visible_on(struct client *c, struct screen *s)
{
        return s && 0 == c->swallowed_by && c->screen == s &&
                (c->tags & s->tags);
}

static int tiled_on(struct client *c, struct screen *s)
{
        return visible_on(c, s) &&
                !state_of(c)->floating && !state_of(c)->fullscreen;
}

/*
 * Fullscreen modality follows the scene, not the focus history: a new
 * client can lead fstack while still being covered. Dialogs share their
 * fullscreen ancestor's layer, so the top dialog owns focus in turn.
 */
static struct client *modal_on(struct screen *s)
{
        struct wlr_scene_node *node;

        wl_list_for_each_reverse(node, &layer_fs->children, link) {
                struct client *c = node->data;

                if (c && visible_on(c, s))
                        return c;
        }

        return 0;
}

static struct wlr_scene_tree *client_layer(struct client *c)
{
        struct wlr_xdg_toplevel *t;

        if (state_of(c)->fullscreen)
                return layer_fs;

        for (t = c->toplevel->parent; t; t = t->parent) {
                struct client *p = t->base->data;

                if (p && p->scene && state_of(p)->fullscreen &&
                    visible_on(p, c->screen))
                        return layer_fs;
        }

        return state_of(c)->floating ? layer_float : layer_tile;
}

/*
 * The focused client is never stored, only computed — a dangling
 * "current" pointer is unrepresentable.
 */
static struct client *current_client(void)
{
        struct client *c = modal_on(current_screen);

        if (c)
                return c;

        wl_list_for_each(c, &fstack, focus_link)
                if (visible_on(c, current_screen))
                        return c;

        return 0;
}

/*
 * Scene hit test: the surface under the point (for the seat) and the
 * owning client (for focus). Client scene trees carry their owner in
 * node data, so a hit on a border rect still names the client.
 */
static struct client *client_at(double x, double y,
                                struct wlr_surface **psurface,
                                double *sx, double *sy)
{
        struct wlr_scene_node *node;
        struct wlr_scene_tree *tree;

        *psurface = 0;

        node = wlr_scene_node_at(&scene->tree.node, x, y, sx, sy);
        if (0 == node)
                return 0;

        if (WLR_SCENE_NODE_BUFFER == node->type) {
                struct wlr_scene_surface *s =
                        wlr_scene_surface_try_from_buffer(
                                wlr_scene_buffer_from_node(node));

                if (s)
                        *psurface = s->surface;
        }

        for (tree = node->parent; tree && 0 == tree->node.data;
             tree = tree->node.parent)
                ;

        return tree ? tree->node.data : 0;
}

static int client_is_fixed(struct client *c)
{
        struct wlr_xdg_toplevel_state *s = &c->toplevel->current;

        return 0 < s->min_width && 0 < s->min_height &&
                s->min_width == s->max_width &&
                s->min_height == s->max_height;
}

/* the focus glow: the focused border's color at glow_alpha strength */
static void glow_color(float color[4])
{
        memcpy(color, palette[COLOR_SELECT_BORDER], 4 * sizeof *color);
        color[3] *= glow_alpha;
}

static void show_focus(struct client *c, int focused)
{
        /* an unmapping client's rect is already gone (focus sees it
         * as the outgoing surface) */
        if (0 == c->border)
                return;

        wlr_scene_rect_set_color(
                c->border,
                palette[focused ? COLOR_SELECT_BORDER : COLOR_NORMAL_BORDER]);

        if (c->glow)
                wlr_scene_node_set_enabled(&c->glow->node, focused);
}

/**********************************************************************/
/* Bar                                                                */

/*
 * The bar is a plain pixel buffer the compositor draws itself — no
 * layer-shell, no client. Each redraw allocates a fresh buffer and
 * hands it to the scene; the scene holds the only lock.
 */
struct bar_buffer {
        struct wlr_buffer base;
        uint32_t *data;
};

static void bar_buffer_destroy(struct wlr_buffer *buffer)
{
        struct bar_buffer *buf = wl_container_of(buffer, buf, base);

        free(buf->data);
        free(buf);
}

static bool bar_buffer_begin_data_ptr_access(struct wlr_buffer *buffer,
                                             uint32_t flags, void **data,
                                             uint32_t *format,
                                             size_t *stride)
{
        struct bar_buffer *buf = wl_container_of(buffer, buf, base);

        (void)flags;

        *data = buf->data;
        *format = DRM_FORMAT_ARGB8888;
        *stride = 4 * buffer->width;

        return true;
}

static void bar_buffer_end_data_ptr_access(struct wlr_buffer *buffer)
{
        (void)buffer;
}

static const struct wlr_buffer_impl bar_buffer_impl = {
        .destroy = bar_buffer_destroy,
        .begin_data_ptr_access = bar_buffer_begin_data_ptr_access,
        .end_data_ptr_access = bar_buffer_end_data_ptr_access,
};

static struct bar_buffer *bar_buffer_create(int w, int h)
{
        struct bar_buffer *buf = calloc(1, sizeof *buf);

        if (0 == buf)
                die("calloc failed");

        buf->data = calloc((size_t)w * h, 4);
        if (0 == buf->data)
                die("calloc failed");

        wlr_buffer_init(&buf->base, &bar_buffer_impl, w, h);

        return buf;
}

static pixman_color_t pixman_color(const float rgba[4])
{
        return (pixman_color_t){
                .red = (uint16_t)(rgba[0] * 0xffff),
                .green = (uint16_t)(rgba[1] * 0xffff),
                .blue = (uint16_t)(rgba[2] * 0xffff),
                .alpha = (uint16_t)(rgba[3] * 0xffff),
        };
}

static void fill_rect(pixman_image_t *dst, int x, int y, int w, int h,
                      const float rgba[4])
{
        pixman_color_t c = pixman_color(rgba);

        /*
         * The rectangle's extents are unsigned 16-bit and the opaque
         * SRC fill takes pixman's unclipped fast path: a negative
         * width arrives as a ~64K raw fill straight across the heap
         * (found by ASan when the status line first outgrew the bar).
         * Nothing non-positive gets past this line.
         */
        if (w <= 0 || h <= 0)
                return;

        pixman_image_fill_rectangles(PIXMAN_OP_SRC, dst, &c, 1,
                                     &(pixman_rectangle16_t){
                                             x, y, w, h });
}

static uint32_t utf8_next(const char **s)
{
        const unsigned char *p = (const unsigned char *)*s;
        uint32_t cp;
        int len;

        if (p[0] < 0x80) {
                cp = p[0];
                len = 1;
        } else if (0xc0 == (p[0] & 0xe0)) {
                cp = p[0] & 0x1f;
                len = 2;
        } else if (0xe0 == (p[0] & 0xf0)) {
                cp = p[0] & 0x0f;
                len = 3;
        } else if (0xf0 == (p[0] & 0xf8)) {
                cp = p[0] & 0x07;
                len = 4;
        } else {
                *s += 1;
                return 0xfffd;
        }

        for (int i = 1; i < len; ++i) {
                if (0x80 != (p[i] & 0xc0)) {
                        *s += 1;
                        return 0xfffd;
                }

                cp = cp << 6 | (p[i] & 0x3f);
        }

        *s += len;
        return cp;
}

/* the decoder's mirror; out must hold 4 bytes */
static int utf8_encode(uint32_t cp, char *out)
{
        if (cp < 0x80) {
                out[0] = (char)cp;
                return 1;
        }

        if (cp < 0x800) {
                out[0] = (char)(0xc0 | cp >> 6);
                out[1] = (char)(0x80 | (cp & 0x3f));
                return 2;
        }

        if (cp < 0x10000) {
                out[0] = (char)(0xe0 | cp >> 12);
                out[1] = (char)(0x80 | (cp >> 6 & 0x3f));
                out[2] = (char)(0x80 | (cp & 0x3f));
                return 3;
        }

        out[0] = (char)(0xf0 | cp >> 18);
        out[1] = (char)(0x80 | (cp >> 12 & 0x3f));
        out[2] = (char)(0x80 | (cp >> 6 & 0x3f));
        out[3] = (char)(0x80 | (cp & 0x3f));
        return 4;
}

/*
 * Status color escapes: ^#RRGGBBAA switches the text color,
 * ^#! restores the caller's default. Consumes and applies one escape
 * at *s, or leaves *s alone and returns 0 — malformed sequences fall
 * through and draw literally.
 */
static int parse_color(const char **s, const float def[4], float out[4])
{
        const char *p = *s;
        unsigned v = 0;
        int i;

        if ('^' != p[0] || '#' != p[1])
                return 0;

        if ('!' == p[2]) {
                memcpy(out, def, 4 * sizeof *out);
                *s = p + 3;
                return 1;
        }

        for (i = 2; i < 10; ++i) {
                int c = p[i];

                if ('0' <= c && c <= '9')
                        c -= '0';
                else if ('a' <= c && c <= 'f')
                        c -= 'a' - 10;
                else if ('A' <= c && c <= 'F')
                        c -= 'A' - 10;
                else
                        return 0;

                v = v << 4 | (unsigned)c;
        }

        out[0] = (float)(v >> 24 & 0xff) / 255.0f;
        out[1] = (float)(v >> 16 & 0xff) / 255.0f;
        out[2] = (float)(v >> 8 & 0xff) / 255.0f;
        out[3] = (float)(v & 0xff) / 255.0f;

        *s = p + 10;
        return 1;
}

/*
 * Glyphs composite through their alpha mask in the fg color; color
 * glyphs (emoji, nerd icons) blend as-is. With escapes set the
 * color sequences apply; without, they draw as the text they are —
 * only the status field speaks the protocol.
 */
static int draw_text(pixman_image_t *dst, const char *utf8, int x,
                     const float fg[4], int max_x, int bh, int escapes)
{
        pixman_color_t c = pixman_color(fg);
        pixman_image_t *src = pixman_image_create_solid_fill(&c);

        int baseline = (bh + font->ascent - font->descent) / 2;
        float cur[4];

        while (*utf8) {
                const struct fcft_glyph *g;
                uint32_t cp;

                if (escapes && parse_color(&utf8, fg, cur)) {
                        pixman_image_unref(src);
                        c = pixman_color(cur);
                        src = pixman_image_create_solid_fill(&c);
                        continue;
                }

                cp = utf8_next(&utf8);

                g = fcft_rasterize_char_utf32(font, cp, FCFT_SUBPIXEL_NONE);
                if (0 == g)
                        continue;

                if (max_x < x + g->advance.x)
                        break;

                if (g->is_color_glyph)
                        pixman_image_composite32(
                                PIXMAN_OP_OVER, g->pix, 0, dst, 0, 0, 0, 0,
                                x + g->x, baseline - g->y,
                                g->width, g->height);
                else
                        pixman_image_composite32(
                                PIXMAN_OP_OVER, src, g->pix, dst, 0, 0, 0, 0,
                                x + g->x, baseline - g->y,
                                g->width, g->height);

                x += g->advance.x;
        }

        pixman_image_unref(src);

        return x;
}

static int text_width_e(const char *utf8, int escapes)
{
        const float def[4] = { 0 };
        float dump[4];
        int w = 0;

        while (*utf8) {
                const struct fcft_glyph *g;

                if (escapes && parse_color(&utf8, def, dump))
                        continue;

                g = fcft_rasterize_char_utf32(font, utf8_next(&utf8),
                                              FCFT_SUBPIXEL_NONE);
                if (g)
                        w += g->advance.x;
        }

        return w;
}

static int text_width(const char *utf8)
{
        return text_width_e(utf8, 0);
}

/* the drawn buffer's road into the scene, dump hook included */
static void bar_commit(struct screen *s, struct bar_buffer *buf,
                       pixman_image_t *img)
{
        pixman_image_unref(img);

        /* the oracle's eye: TYLER_BAR_DUMP=<dir> writes each redraw */
        if (getenv("TYLER_BAR_DUMP")) {
                char path[256];
                FILE *f;

                snprintf(path, sizeof path, "%s/bar-%s.ppm",
                         getenv("TYLER_BAR_DUMP"), s->output->name);

                f = fopen(path, "w");
                if (f) {
                        int i, n = s->area.width * s->bh;

                        fprintf(f, "P6\n%d %d\n255\n", s->area.width, s->bh);

                        for (i = 0; i < n; ++i) {
                                uint32_t p = buf->data[i];
                                unsigned char rgb[3] = { p >> 16, p >> 8,
                                                         p };

                                fwrite(rgb, 1, 3, f);
                        }

                        fclose(f);
                }
        }

        wlr_scene_buffer_set_buffer(s->bar, &buf->base);
        wlr_buffer_drop(&buf->base);

        wlr_scene_node_set_position(&s->bar->node, s->area.x, s->area.y);
}

static void draw_menu(pixman_image_t *, struct screen *);

/* the screen's top visible client — its title owns the bar */
static struct client *focustop(struct screen *s)
{
        struct client *c;

        wl_list_for_each(c, &fstack, focus_link)
                if (visible_on(c, s))
                        return c;

        return 0;
}

static void drawbar(struct screen *s)
{
        struct bar_buffer *buf;
        pixman_image_t *img;
        struct client *c;

        unsigned occ = 0, urg = 0;
        int i, x = 0, w = s->area.width, sel;
        char tag[2] = { 0 };

        /* the menu borrows the strip even on a hidden bar */
        int menu_here = menu_active && s == menu_screen;

        if (0 == s->bar)
                return;

        /*
         * An empty box is not a small bar, it is no bar at all: a
         * disabled or turned-off output still sits in the screen list
         * and still reaches the layout pass. The allocation cannot
         * catch this for us -- calloc(0, 4) returns non-null, so a
         * zero-width strip becomes a write off the end of a zero-byte
         * buffer. draw_menu, whose only caller is below, inherits this.
         */
        if (w <= 0)
                return;

        wlr_scene_node_set_enabled(&s->bar->node, s->showbar || menu_here);
        if (!s->showbar && !menu_here)
                return;

        buf = bar_buffer_create(w, s->bh);
        img = pixman_image_create_bits_no_clear(PIXMAN_a8r8g8b8, w, s->bh,
                                                buf->data, 4 * w);

        if (menu_here) {
                draw_menu(img, s);
                bar_commit(s, buf, img);
                return;
        }

        fill_rect(img, 0, 0, w, s->bh, palette[COLOR_NORMAL_BG]);

        wl_list_for_each(c, &clients, link) {
                if (c->screen != s)
                        continue;

                occ |= c->tags;

                if (c->urgent)
                        urg |= c->tags;
        }

        /* tags: viewed = select bg, occupied = underline, urgent = swap */
        for (i = 0; i < 9; ++i) {
                const float *fg, *bg;
                int pad = s->bh / 4, tw, cw;

                tag[0] = '1' + i;
                tw = text_width(tag);
                cw = tw + 2 * pad;

                sel = s->tags & 1U << i;

                fg = sel ? palette[COLOR_SELECT_FG] : palette[COLOR_NORMAL_FG];
                bg = sel ? palette[COLOR_SELECT_BG] : palette[COLOR_NORMAL_BG];

                if (urg & 1U << i) {
                        const float *tmp = fg;
                        fg = bg;
                        bg = tmp;
                }

                fill_rect(img, x, 0, cw, s->bh, bg);
                draw_text(img, tag, x + pad, fg, x + cw, s->bh, 0);

                if (occ & 1U << i)
                        fill_rect(img, x + pad,
                                  s->bh - 2 - (0 < font->underline.thickness
                                                       ? font->underline
                                                                 .thickness
                                                       : 1),
                                  tw,
                                  0 < font->underline.thickness
                                          ? font->underline.thickness
                                          : 1,
                                  fg);

                x += cw;
        }

        /* status, right-aligned, on the current screen only */
        if (s == current_screen && status[0]) {
                int sw = text_width_e(status, 1) + s->bh / 4;
                int sx = w - sw;

                /* wider than the space: clip at the tag edge instead
                 * of walking the layout off the left of the bar */
                if (sx < x)
                        sx = x;

                draw_text(img, status, sx, palette[COLOR_NORMAL_FG], w,
                          s->bh, 1);

                w = sx - s->bh / 4;
                if (w < x)
                        w = x;
        }

        /*
         * The title field takes the rest, in the normal colors on every
         * screen: the viewed tags and the focused border already say
         * which screen is current, and a highlighted strip the width of
         * the output said it again, loudly.
         */
        c = focustop(s);

        fill_rect(img, x, 0, w - x, s->bh, palette[COLOR_NORMAL_BG]);

        if (c && c->toplevel->title)
                draw_text(img, c->toplevel->title, x + s->bh / 4,
                          palette[COLOR_NORMAL_FG], w, s->bh, 0);

        bar_commit(s, buf, img);
}

static void drawbars(void)
{
        struct screen *s;

        wl_list_for_each(s, &screens, link)
                drawbar(s);
}

/**********************************************************************/
/* Menu                                                               */

/*
 * The integrated dmenu: no client, no grabs — the compositor owns the
 * keyboard, so menu_active simply reroutes key events here and the
 * drawing rides the bar path. The $PATH run-launcher, as designed.
 */

static void spawn(const char *const *);

static char menu_input[256];

static char **menu_items;               /* the sorted $PATH scan */
static size_t menu_nitems;

static char **menu_matches;             /* pointers into menu_items */
static size_t menu_nmatches;
static size_t menu_sel, menu_first;

static int cmpstrp(const void *a, const void *b)
{
        return strcmp(*(char *const *)a, *(char *const *)b);
}

static void menu_scan_path(void)
{
        static size_t cap;

        char *path, *dir, *save = 0;
        size_t i, n = 0;

        for (i = 0; i < menu_nitems; ++i)
                free(menu_items[i]);
        menu_nitems = 0;

        path = getenv("PATH");
        if (0 == path)
                return;

        path = strdup(path);

        for (dir = strtok_r(path, ":", &save); dir;
             dir = strtok_r(0, ":", &save)) {
                DIR *d = opendir(dir);
                struct dirent *e;

                if (0 == d)
                        continue;

                while ((e = readdir(d))) {
                        struct stat st;

                        if (0 == strcmp(e->d_name, ".") ||
                            0 == strcmp(e->d_name, ".."))
                                continue;

                        if (fstatat(dirfd(d), e->d_name, &st, 0) < 0 ||
                            !S_ISREG(st.st_mode) ||
                            faccessat(dirfd(d), e->d_name, X_OK, 0) < 0)
                                continue;

                        if (menu_nitems == cap) {
                                cap = cap ? 2 * cap : 1024;
                                menu_items = realloc(
                                        menu_items,
                                        cap * sizeof *menu_items);

                                if (0 == menu_items)
                                        die("realloc failed");
                        }

                        menu_items[menu_nitems++] = strdup(e->d_name);
                }

                closedir(d);
        }

        free(path);

        qsort(menu_items, menu_nitems, sizeof *menu_items, cmpstrp);

        /* $PATH dirs shadow each other; adjacent duplicates collapse */
        for (i = 0; i < menu_nitems; ++i)
                if (n && 0 == strcmp(menu_items[n - 1], menu_items[i]))
                        free(menu_items[i]);
                else
                        menu_items[n++] = menu_items[i];

        menu_nitems = n;

        /* matches can never outnumber items */
        menu_matches = realloc(menu_matches,
                               menu_nitems * sizeof *menu_matches);
        if (menu_nitems && 0 == menu_matches)
                die("realloc failed");
}

/* dmenu's ranking, abridged: prefix matches, then substring matches */
static void menu_filter(void)
{
        size_t i, len = strlen(menu_input);

        menu_nmatches = 0;

        for (i = 0; i < menu_nitems; ++i)
                if (0 == strncmp(menu_items[i], menu_input, len))
                        menu_matches[menu_nmatches++] = menu_items[i];

        for (i = 0; i < menu_nitems; ++i)
                if (strncmp(menu_items[i], menu_input, len) &&
                    strstr(menu_items[i], menu_input))
                        menu_matches[menu_nmatches++] = menu_items[i];

        menu_sel = 0;
        menu_first = 0;
}

static void draw_menu(pixman_image_t *img, struct screen *s)
{
        int pad = s->bh / 4;
        int w = s->area.width, inw = w / 4;
        size_t i;
        int x;

        fill_rect(img, 0, 0, w, s->bh, palette[COLOR_NORMAL_BG]);

        /*
         * The input field, caret at the end of the text. It sits on the
         * normal background, so it takes the normal foreground, as dmenu
         * does: the select foreground is paired with the select
         * background and a theme may make it the normal background.
         */
        x = draw_text(img, menu_input, pad, palette[COLOR_NORMAL_FG],
                      inw - pad, s->bh, 0);
        fill_rect(img, x + 1, 2, 1, s->bh - 4, palette[COLOR_NORMAL_FG]);

        /* page so the selection stays visible */
        if (menu_sel < menu_first)
                menu_first = menu_sel;
        else if (menu_nmatches) {
                int avail = w - inw;

                for (i = menu_first; i <= menu_sel; ++i)
                        if ((avail -= text_width(menu_matches[i]) +
                                      2 * pad) < 0) {
                                menu_first = menu_sel;
                                break;
                        }
        }

        x = inw;

        for (i = menu_first; i < menu_nmatches && x < w; ++i) {
                int tw = text_width(menu_matches[i]) + 2 * pad;
                int sel = i == menu_sel;

                fill_rect(img, x, 0, tw < w - x ? tw : w - x, s->bh,
                          palette[sel ? COLOR_SELECT_BG : COLOR_NORMAL_BG]);
                draw_text(img, menu_matches[i], x + pad,
                          palette[sel ? COLOR_SELECT_FG : COLOR_NORMAL_FG],
                          x + tw < w ? x + tw - pad : w, s->bh, 0);

                x += tw;
        }
}

static void menu_open(unsigned unused)
{
        (void)unused;

        if (menu_active || 0 == current_screen)
                return;

        menu_scan_path();

        menu_input[0] = 0;
        menu_filter();

        menu_active = 1;
        menu_screen = current_screen;

        drawbar(menu_screen);
}

static void menu_close(void)
{
        struct screen *s = menu_screen;

        menu_active = 0;
        menu_screen = 0;

        drawbar(s);
}

static void menu_exec(int verbatim)
{
        const char *cmd = !verbatim && menu_nmatches
                                  ? menu_matches[menu_sel]
                                  : menu_input;
        const char *const args[] = { "sh", "-c", cmd, 0 };

        if (cmd[0])
                spawn(args);
}

/* every press is the menu's while it is up — the return says so */
static int menu_key(uint32_t mods, xkb_keysym_t sym)
{
        uint32_t cp;
        size_t n;

        switch (sym) {
        case XKB_KEY_Escape:
                menu_close();
                return 1;

        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter:
                /* shifted runs the input verbatim, as in dmenu */
                menu_exec(mods & WLR_MODIFIER_SHIFT);
                menu_close();
                return 1;

        case XKB_KEY_Left:
                if (0 < menu_sel)
                        --menu_sel;
                break;

        case XKB_KEY_Right:
                if (menu_sel + 1 < menu_nmatches)
                        ++menu_sel;
                break;

        case XKB_KEY_Tab:
                if (menu_nmatches) {
                        snprintf(menu_input, sizeof menu_input, "%s",
                                 menu_matches[menu_sel]);
                        menu_filter();
                }
                break;

        case XKB_KEY_BackSpace:
                n = strlen(menu_input);

                while (0 < n &&
                       0x80 == (0xc0 & (unsigned char)menu_input[--n]))
                        ;

                menu_input[n] = 0;
                menu_filter();
                break;

        default:
                cp = xkb_keysym_to_utf32(sym);

                if (cp < 0x20 || 0x7f == cp)
                        return 1;

                n = strlen(menu_input);

                if (n + 4 < sizeof menu_input) {
                        n += utf8_encode(cp, menu_input + n);
                        menu_input[n] = 0;
                        menu_filter();
                }
                break;
        }

        drawbar(menu_screen);
        return 1;
}

/**********************************************************************/
/* Screens                                                            */

static struct screen_memory *screen_memory_find(const char *name)
{
        size_t i;

        for (i = 0; i < sizeof screen_memories / sizeof *screen_memories; ++i)
                if (0 == strcmp(screen_memories[i].name, name))
                        return &screen_memories[i];

        return 0;
}

static void screen_memory_save(struct screen *s)
{
        struct screen_memory *m = screen_memory_find(s->output->name);
        size_t i;

        if (0 == m) {
                for (i = 0;
                     i < sizeof screen_memories / sizeof *screen_memories; ++i)
                        if (0 == screen_memories[i].name[0]) {
                                m = &screen_memories[i];
                                break;
                        }
        }

        /* table full: this output degrades to defaults, never crashes */
        if (0 == m)
                return;

        snprintf(m->name, sizeof m->name, "%s", s->output->name);
        m->tags = s->tags;
        m->master_ratio = s->master_ratio;
        m->showbar = s->showbar;
        m->monocle = s->monocle;
}

static void resize(struct client *, struct wlr_box);

/*
 * Classic's tile: one master column on the left, ratio-split, the rest
 * stacked to the right. Every gap is gap pixels wide: between
 * neighbours, at the screen edges and under the bar alike. The gaps are
 * laid out, not made of insets, so an odd gap stays exact. A lone client
 * gets the whole work area, inside the gaps.
 */
static void tile(struct screen *s)
{
        struct client *c;
        int n = 0, i = 0, left, dist;
        int x, y, w, h;
        int sx, sy, sw, sh, sn;

        wl_list_for_each(c, &clients, link)
                if (tiled_on(c, s))
                        ++n;

        if (0 == n)
                return;

        x = s->warea.x + gap;
        y = s->warea.y + gap;
        w = s->warea.width - 2 * gap;
        h = s->warea.height - 2 * gap;

        left = 1 == n ? w : (int)((w - gap) * s->master_ratio);

        sx = x + left + gap;
        sy = y;
        sw = w - left - gap;
        sh = h - (n - 2) * gap;         /* the stack's rows, gaps taken out */
        sn = n - 1;

        wl_list_for_each(c, &clients, link) {
                if (!tiled_on(c, s))
                        continue;

                if (0 == i++) {
                        resize(c, (struct wlr_box){ x, y, left, h });
                        continue;
                }

                dist = sh / sn--;
                resize(c, (struct wlr_box){ sx, sy, sw, dist });

                sy += dist + gap;
                sh -= dist;
        }
}

/*
 * Every tile fills the same work area, retaining the normal outer gap.
 * Floats and fullscreen keep their own layers and geometry. Preserve
 * the last focused tile on top even when a float currently has focus.
 */
static void monocle(struct screen *s)
{
        struct client *c;
        struct wlr_box r = {
                s->warea.x + gap, s->warea.y + gap,
                s->warea.width - 2 * gap, s->warea.height - 2 * gap
        };

        wl_list_for_each(c, &clients, link)
                if (tiled_on(c, s))
                        resize(c, r);

        wl_list_for_each(c, &fstack, focus_link)
                if (tiled_on(c, s)) {
                        wlr_scene_node_raise_to_top(&c->scene->node);
                        break;
                }
}

static void arrange(struct screen *s)
{
        struct client *c;

        if (0 == s)
                return;

        /* Parents map before their dialogs; promote in that order. */
        wl_list_for_each_reverse(c, &clients, link)
                if (c->screen == s) {
                        wlr_scene_node_reparent(&c->scene->node,
                                                client_layer(c));
                        wlr_scene_node_set_enabled(&c->scene->node,
                                                   visible_on(c, s));
                }

        if (s->monocle)
                monocle(s);
        else
                tile(s);
        drawbar(s);
}

static void screen_update_area(struct screen *s)
{
        wlr_output_layout_get_box(output_layout, s->output, &s->area);

        s->warea = s->area;

        if (s->showbar) {
                s->warea.y += s->bh;
                s->warea.height -= s->bh;
        }
}

/*
 * Fires whenever the layout shifts — outputs added, removed, or
 * repositioned. The one place screen geometry is recomputed wholesale.
 */
static void layout_change_handler(struct wl_listener *unused, void *arg)
{
        struct screen *s;

        (void)unused;
        (void)arg;

        wl_list_for_each(s, &screens, link) {
                screen_update_area(s);
                arrange(s);
        }
}

/* neighbors in layout order, wrapping; NULL when s is alone */
static struct screen *screen_after(struct screen *s)
{
        struct wl_list *l = s->link.next;
        struct screen *n;

        if (l == &screens)
                l = screens.next;

        n = wl_container_of(l, n, link);

        return n == s ? 0 : n;
}

static struct screen *screen_before(struct screen *s)
{
        struct wl_list *l = s->link.prev;
        struct screen *n;

        if (l == &screens)
                l = screens.prev;

        n = wl_container_of(l, n, link);

        return n == s ? 0 : n;
}

static void frame_handler(struct wl_listener *listener, void *arg)
{
        struct screen *s = wl_container_of(listener, s, frame);
        struct timespec now;

        (void)arg;

        wlr_scene_output_commit(s->scene_output, 0);

        clock_gettime(CLOCK_MONOTONIC, &now);
        wlr_scene_output_send_frame_done(s->scene_output, &now);
}

static void layout_arrange(void);

static void request_state_handler(struct wl_listener *listener, void *arg)
{
        struct wlr_output_event_request_state *event = arg;

        (void)listener;

        if (!wlr_output_commit_state(event->output, event->state))
                wlr_log(WLR_ERROR, "screen %s: requested state refused",
                        event->output->name);

        /* a width change moves every output to the right of this one */
        layout_arrange();
}

static void focus(struct client *);

/*
 * Placement policy (criterion 6): the internal panel sits leftmost,
 * externals follow to the right in appearance order — decided by
 * connector TYPE, never by output name in config. One binary, one
 * config, every machine.
 */
static int screen_is_internal(const struct screen *s)
{
        return 0 == strncmp(s->output->name, "eDP-", 4) ||
               0 == strncmp(s->output->name, "LVDS-", 5) ||
               0 == strncmp(s->output->name, "DSI-", 4);
}

/*
 * Re-pack the whole row left-to-right. wlr_output_layout_add is
 * add-or-move, so calling it for every screen is the whole algorithm;
 * screens is newest-first, hence the reverse walks.
 */
static void layout_arrange(void)
{
        struct screen *s;
        int x = 0, pass;

        for (pass = 0; pass < 2; ++pass)
                wl_list_for_each_reverse(s, &screens, link) {
                        if (screen_is_internal(s) != (0 == pass))
                                continue;

                        wlr_output_layout_add(output_layout, s->output,
                                              x, 0);
                        wlr_log(WLR_INFO, "layout: %s at %d",
                                s->output->name, x);

                        x += s->output->width;
                }
}

static void output_destroy_handler(struct wl_listener *listener, void *arg)
{
        struct screen *s = wl_container_of(listener, s, destroy);
        struct screen *survivor = 0;
        struct client *c;

        (void)arg;

        screen_memory_save(s);

        /* the menu's screen dying takes the menu with it */
        if (menu_screen == s) {
                menu_active = 0;
                menu_screen = 0;
        }

        wl_list_remove(&s->frame.link);
        wl_list_remove(&s->request_state.link);
        wl_list_remove(&s->destroy.link);
        wl_list_remove(&s->link);

        wlr_scene_node_destroy(&s->bar->node);

        /*
         * The layout output and the scene-output are addons on the
         * wlr_output; they tear themselves down with it. Only our
         * pointers need dropping.
         */
        s->output->data = 0;

        if (!wl_list_empty(&screens))
                survivor = wl_container_of(screens.next, survivor, link);

        /* clients keep their tags; with no survivor they orphan */
        wl_list_for_each(c, &clients, link) {
                struct client *sw;

                for (sw = c; sw; sw = sw->swallowing)
                        if (sw->screen == s)
                                sw->screen = survivor;
        }

        if (current_screen == s)
                current_screen = survivor;

        free(s);

        layout_arrange();
        arrange(survivor);
        focus(current_client());
}

/*
 * A refused first commit is not proof the output is dead. One machine
 * in this fleet refuses it routinely on its INTERNAL panel -- its only
 * display -- six times over five days, at startup and across
 * suspend/resume, and comes up fine every time: before outputs were
 * rejected at all, enrolment simply continued and wlroots' per-frame
 * retry carried it. Rejecting on the first refusal would leave that
 * machine with no screen at all. So try again before writing an output
 * off.
 *
 * Two retries, and deliberately no more. Every refusal seen so far is
 * one of two kinds. The transient kind -- the above, and "Device or
 * resource busy" -- clears inside a frame. The structural kind does not
 * clear at all: refusing a second 4K head because the gen9 display data
 * buffer cannot be split into two halves that both meet their
 * watermark is a hardware ceiling, and no amount of waiting turns 892
 * blocks into 964. Nothing has ever been observed between those two, so
 * a longer backoff would be a guess with a price attached -- this runs
 * inside the handler and the whole compositor stalls for its duration.
 *
 * The log names the attempt that carried it, which is what classifies
 * the next occurrence as transient or structural without having to
 * instrument anything.
 */
static int commit_initial_state(struct wlr_output *out,
                                const struct wlr_output_state *state)
{
        static const long backoff_ms[] = { 0, 50 };

        struct timespec ts;
        long waited = 0;
        size_t i;

        if (wlr_output_commit_state(out, state))
                return 1;

        for (i = 0; i < sizeof backoff_ms / sizeof *backoff_ms; ++i) {
                if (backoff_ms[i]) {
                        ts.tv_sec  = 0;
                        ts.tv_nsec = backoff_ms[i] * 1000000L;

                        nanosleep(&ts, 0);
                        waited += backoff_ms[i];
                }

                if (wlr_output_commit_state(out, state)) {
                        wlr_log(WLR_INFO, "screen %s: initial commit "
                                "accepted on attempt %zu, %ld ms after "
                                "the first refusal", out->name, i + 2,
                                waited);
                        return 1;
                }

                wlr_log(WLR_ERROR, "screen %s: initial commit refused "
                        "again on attempt %zu, %ld ms in", out->name,
                        i + 2, waited);
        }

        return 0;
}

static void new_output_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_output *out = arg;
        struct wlr_output_layout_output *l_output;
        struct wlr_output_state state;
        struct screen_memory *m;
        struct screen *s;
        struct client *c;
        int adopted;

        (void)unused;

        /* an output that cannot render is an output we do not have */
        if (!wlr_output_init_render(out, allocator, renderer)) {
                wlr_log(WLR_ERROR, "screen %s: init_render failed, "
                        "output rejected", out->name);
                return;
        }

        s = calloc(1, sizeof *s);
        if (0 == s)
                die("calloc failed");

        s->output = out;
        out->data = s;

        /* seed from the memory table — this output was here before —
         * or from config */
        m = screen_memory_find(out->name);

        s->tags = m ? m->tags : 1;
        s->master_ratio = m ? m->master_ratio : master_ratio;
        s->showbar = m ? m->showbar : showbar;
        s->monocle = m ? m->monocle : 0;
        s->bh = font->height + 2;
        s->bar = wlr_scene_buffer_create(layer_bar, 0);

        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, 1);

        if (wlr_output_preferred_mode(out))
                wlr_output_state_set_mode(&state,
                                          wlr_output_preferred_mode(out));

        /*
         * Same rule as init_render above, but only once the connector
         * has had its chances: an output that will not come up is an
         * output we do not have. Enrolling it anyway is worse than
         * dropping it -- wlr_output_layout_add below emits
         * layout-change synchronously, so the layout pass would run
         * against a screen this function has not finished building.
         */
        if (!commit_initial_state(out, &state)) {
                wlr_log(WLR_ERROR, "screen %s: initial commit failed, "
                        "output rejected", out->name);

                wlr_output_state_finish(&state);
                wlr_scene_node_destroy(&s->bar->node);
                out->data = 0;
                free(s);

                return;
        }

        wlr_output_state_finish(&state);

        LISTEN(&out->events.frame, &s->frame, frame_handler);
        LISTEN(&out->events.request_state, &s->request_state,
               request_state_handler);
        LISTEN(&out->events.destroy, &s->destroy, output_destroy_handler);

        wl_list_insert(&screens, &s->link);

        s->scene_output = wlr_scene_output_create(scene, out);

        /* provisional spot; layout_arrange packs the row by policy */
        l_output = wlr_output_layout_add(output_layout, out, 0, 0);
        wlr_scene_output_layout_add_output(scene_layout, l_output,
                                           s->scene_output);

        if (0 == current_screen)
                current_screen = s;

        /*
         * Re-adopt clients orphaned by an earlier output death BEFORE
         * the packing below, so they land arranged on this screen —
         * and give focus back explicitly: nothing else will.
         */
        adopted = 0;
        wl_list_for_each(c, &clients, link) {
                struct client *sw;

                for (sw = c; sw; sw = sw->swallowing)
                        if (0 == sw->screen) {
                                sw->screen = s;
                                adopted = 1;
                        }
        }

        layout_arrange();

        if (adopted) {
                arrange(s);
                focus(current_client());
        }

        wlr_log(WLR_INFO, "screen %s: %dx%d",
                out->name, out->width, out->height);
}

/**********************************************************************/
/* Clients                                                            */

/*
 * focus(NULL) is legal and meaningful: no focusable client, seat focus
 * cleared, current_screen keeps its meaning.
 */
/*
 * The layout position of a constraint's surface: its root surface hangs
 * its scene tree on surface->data (map_handler, new_popup_handler). A
 * constraint on a subsurface reads as its root's; nobody does that.
 */
static int constraint_origin(const struct wlr_pointer_constraint_v1 *k,
                             int *lx, int *ly)
{
        struct wlr_scene_tree *tree =
                wlr_surface_get_root_surface(k->surface)->data;

        if (0 == tree)
                return 0;

        wlr_scene_node_coords(&tree->node, lx, ly);
        return 1;
}

/*
 * A locked client that drew its own pointer says where it left it; the
 * cursor reappears there, not where the lock caught it.
 */
static void constraint_warp_to_hint(const struct wlr_pointer_constraint_v1 *k)
{
        int lx, ly;

        if (0 == (k->current.committed &
                  WLR_POINTER_CONSTRAINT_V1_STATE_CURSOR_HINT))
                return;
        if (!constraint_origin(k, &lx, &ly))
                return;

        wlr_cursor_warp(cursor, 0, lx + k->current.cursor_hint.x,
                        ly + k->current.cursor_hint.y);
        wlr_seat_pointer_warp(seat, k->current.cursor_hint.x,
                              k->current.cursor_hint.y);
}

/*
 * Clear active_constraint BEFORE sending: a oneshot constraint destroys
 * itself on deactivation, and the destroy handler must find it gone.
 */
static void constraint_deactivate(void)
{
        struct wlr_pointer_constraint_v1 *k = active_constraint;

        if (0 == k)
                return;

        active_constraint = 0;
        constraint_warp_to_hint(k);
        wlr_pointer_constraint_v1_send_deactivated(k);
        wlr_log(WLR_INFO, "pointer %s released",
                WLR_POINTER_CONSTRAINT_V1_LOCKED == k->type ? "lock"
                                                            : "confinement");
}

static void constraint_activate(struct wlr_pointer_constraint_v1 *k)
{
        if (k == active_constraint)
                return;

        constraint_deactivate();
        active_constraint = k;
        wlr_pointer_constraint_v1_send_activated(k);
        wlr_log(WLR_INFO, "pointer %s active",
                WLR_POINTER_CONSTRAINT_V1_LOCKED == k->type ? "lock"
                                                            : "confinement");
}

/*
 * The rule, applied after every change of keyboard or pointer focus:
 * the constraint on the keyboard's surface is active while the pointer
 * is over that surface, and nothing else is. A lock survives Alt+Tab
 * away and back; while away the mouse is free.
 */
static void constraint_update(void)
{
        struct wlr_surface *kbd = seat->keyboard_state.focused_surface;
        struct wlr_pointer_constraint_v1 *k = 0;

        if (kbd && kbd == seat->pointer_state.focused_surface)
                k = wlr_pointer_constraints_v1_constraint_for_surface(
                        pointer_constraints, kbd, seat);

        if (k)
                constraint_activate(k);
        else
                constraint_deactivate();
}

static void constraint_destroy_handler(struct wl_listener *listener,
                                       void *arg)
{
        struct pointer_constraint *pc =
                wl_container_of(listener, pc, destroy);

        (void)arg;

        /* no deactivation message: the resource is on its way out */
        if (pc->constraint == active_constraint) {
                constraint_warp_to_hint(pc->constraint);
                active_constraint = 0;
        }

        wl_list_remove(&pc->destroy.link);
        free(pc);
}

static void new_constraint_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_pointer_constraint_v1 *k = arg;
        struct pointer_constraint *pc = calloc(1, sizeof *pc);

        (void)unused;

        if (0 == pc)
                die("calloc failed");

        pc->constraint = k;
        LISTEN(&k->events.destroy, &pc->destroy, constraint_destroy_handler);
        wlr_log(WLR_INFO, "pointer %s requested",
                WLR_POINTER_CONSTRAINT_V1_LOCKED == k->type ? "lock"
                                                            : "confinement");

        constraint_update();
}

static void process_motion(uint32_t);

/* A layer change must not leave a stationary pointer on a covered client. */
static void refresh_pointer(void)
{
        struct wlr_surface *surface = seat->pointer_state.focused_surface;
        struct wlr_scene_tree *tree =
                surface ? wlr_surface_get_root_surface(surface)->data : 0;
        struct client *c, *modal;

        while (tree && 0 == tree->node.data)
                tree = tree->node.parent;
        c = tree ? tree->node.data : 0;
        modal = c ? modal_on(c->screen) : 0;
        if (modal && modal != c)
                wlr_seat_pointer_clear_focus(seat);

        /* Zero refreshes pointer focus without following it with the keyboard. */
        process_motion(0);
}

static void focus(struct client *c)
{
        struct wlr_surface *old = seat->keyboard_state.focused_surface;
        struct wlr_keyboard *kb;
        struct client *modal = modal_on(c ? c->screen : current_screen);

        if (modal)
                c = modal;

        if (c && c->toplevel->base->surface == old) {
                refresh_pointer();
                return;
        }

        if (c) {
                wl_list_remove(&c->focus_link);
                wl_list_insert(&fstack, &c->focus_link);

                /* unconditional: kills classic's abutting-boundary bug */
                current_screen = c->screen;

                c->urgent = 0;
                show_focus(c, 1);
                wlr_scene_node_raise_to_top(&c->scene->node);
        }

        if (old) {
                struct wlr_xdg_toplevel *t =
                        wlr_xdg_toplevel_try_from_wlr_surface(old);

                if (t) {
                        struct client *o = t->base->data;

                        if (o)
                                show_focus(o, 0);

                        wlr_xdg_toplevel_set_activated(t, 0);
                }
        }

        if (0 == c) {
                wlr_seat_keyboard_notify_clear_focus(seat);
                refresh_pointer();
                drawbars();
                return;
        }

        wlr_xdg_toplevel_set_activated(c->toplevel, 1);

        kb = wlr_seat_get_keyboard(seat);
        if (kb)
                wlr_seat_keyboard_notify_enter(seat,
                                               c->toplevel->base->surface,
                                               kb->keycodes,
                                               kb->num_keycodes,
                                               &kb->modifiers);
        else
                wlr_seat_keyboard_notify_enter(seat,
                                               c->toplevel->base->surface,
                                               0, 0, 0);

        constraint_update();
        refresh_pointer();
        drawbars();
}

/*
 * A buffer is rounded at the corners it shares with the window, main
 * surface and subsurfaces alike: Firefox draws its page into a
 * subsurface the size of the window, while a video overlay inside it
 * keeps square corners. The radius is the window's own, concentric
 * with the border's outer arc. The bundled SceneFX is patched
 * (subprojects/packagefiles) to anti-alias every rounded edge half a
 * pixel either side of its line; the border runs one pixel under the
 * surface, so the faded edge blends over border color, not backdrop.
 */
static void round_buffer(struct wlr_scene_buffer *buffer, int sx, int sy,
                         void *data)
{
        struct client *c = data;
        const int full = state_of(c)->fullscreen;
        const int bw = full ? 0 : border_width;
        const int rad = full || 0 == corner_radius ? 0 : corner_radius;
        const struct wlr_box *r = &state_of(c)->r;

        /* the window's content box; sx and sy count from the tree's parent */
        const int w = r->width - 2 * bw, h = r->height - 2 * bw;
        int bufw, bufh;

        if (0 == wlr_scene_surface_try_from_buffer(buffer))
                return;

        sx -= c->scene_surface->node.x;
        sy -= c->scene_surface->node.y;

        bufw = buffer->dst_width ? buffer->dst_width
                : buffer->buffer ? buffer->buffer->width : 0;
        bufh = buffer->dst_height ? buffer->dst_height
                : buffer->buffer ? buffer->buffer->height : 0;

        wlr_scene_buffer_set_corner_radii(
                buffer, (struct fx_corner_radii){
                        .top_left = 0 == sx && 0 == sy ? rad : 0,
                        .top_right = w == sx + bufw && 0 == sy ? rad : 0,
                        .bottom_right =
                                w == sx + bufw && h == sy + bufh ? rad : 0,
                        .bottom_left = 0 == sx && h == sy + bufh ? rad : 0 });
}

/*
 * Clipped to the window geometry first: a client that draws its own
 * shadow margins anyway (Firefox does, under server-side decorations)
 * has a main buffer larger than the window, whose corners no rounding
 * can reach. The clip also keeps those margins out of the gaps.
 */
static void round_corners(struct client *c)
{
        if (0 == c->scene_surface)
                return;

        wlr_scene_subsurface_tree_set_clip(&c->scene_surface->node,
                                           &c->toplevel->base->geometry);
        wlr_scene_node_for_each_buffer(&c->scene_surface->node,
                                       round_buffer, c);
}

static void resize(struct client *c, struct wlr_box r)
{
        /* fullscreen is edge to edge: the border disappears with it */
        const int bw = state_of(c)->fullscreen ? 0 : border_width;
        const int radius = state_of(c)->fullscreen ? 0 : corner_radius;
        const int inset = radius ? 1 : 0;       /* see the border below */

        state_of(c)->r = r;

        wlr_scene_node_set_position(&c->scene->node, r.x, r.y);
        wlr_scene_node_set_position(&c->scene_surface->node, bw, bw);

        /*
         * The border is the whole box with the surface's area cut out,
         * so a translucent client does not show it through. Its outer
         * radius is the surface's plus the width, which keeps the ring
         * even all the way round. With rounded corners the cut stops
         * `inset` pixel short of the surface's edge, concentric with
         * it. Surface edge and cut are each anti-aliased half a pixel
         * either side of their line, so one pixel of overlap is the
         * least that leaves no seam; a translucent client shows it as
         * a one-pixel ring of border color inside its edge.
         */
        wlr_scene_rect_set_size(c->border, r.width, r.height);
        wlr_scene_rect_set_corner_radius(c->border, radius ? radius + bw : 0);
        wlr_scene_rect_set_clipped_region(
                c->border,
                (struct clipped_region){
                        .area = { bw + inset, bw + inset,
                                  r.width - 2 * (bw + inset),
                                  r.height - 2 * (bw + inset) },
                        .corners = corner_radii_all(
                                radius > inset ? radius - inset : 0) });

        /*
         * SceneFX insets the shadow's box by the blur sigma, so a node
         * glow_size larger all round, blurred by glow_size, centers its
         * falloff on the border's outer edge. The box is cut out one
         * pixel inside the border, for the same reason as the border's
         * own cut: the border's faded outer edge blends over glow, and
         * a translucent client does not show the glow through.
         * Fullscreen has no border to glow: an empty node draws nothing.
         */
        if (c->glow) {
                const int g = bw ? glow_size : 0;

                wlr_scene_node_set_position(&c->glow->node, -g, -g);
                wlr_scene_shadow_set_size(c->glow,
                                          g ? r.width + 2 * g : 0,
                                          g ? r.height + 2 * g : 0);
                wlr_scene_shadow_set_corner_radius(c->glow,
                                                   radius ? radius + bw : 0);
                wlr_scene_shadow_set_clipped_region(
                        c->glow,
                        (struct clipped_region){
                                .area = { g + inset, g + inset,
                                          r.width - 2 * inset,
                                          r.height - 2 * inset },
                                .corners = corner_radii_all(
                                        radius ? radius + bw - inset : 0) });
        }

        round_corners(c);

        wlr_xdg_toplevel_set_size(c->toplevel,
                                  r.width - 2 * bw, r.height - 2 * bw);
}

/*
 * Classic's double buffer earns its keep: entering fullscreen flips
 * current_state to a scratch copy; leaving flips back to the saved
 * pre-fullscreen state — geometry and floating restored in one move.
 * Tags and urgency are identity, not snapshot: they live on the
 * client and survive the flip.
 */
static void set_fullscreen(struct client *c, int on)
{
        struct state *from = state_of(c), *to;

        if (on == (int)from->fullscreen)
                return;

        c->current_state ^= 1;
        to = state_of(c);

        if (on) {
                *to = *from;
                to->fullscreen = 1;

                /* over everything, the bar included */
                wlr_scene_node_reparent(&c->scene->node, layer_fs);
                wlr_scene_node_raise_to_top(&c->scene->node);

                if (grab_client && grab_client->screen == c->screen)
                        grab_cancel(grab_client);

                if (c->screen)
                        resize(c, c->screen->area);
        } else {
                /* `to` is the saved normal state, untouched — floats
                 * go home to their own layer, not under the tiles */
                wlr_scene_node_reparent(&c->scene->node,
                                        to->floating ? layer_float
                                                     : layer_tile);
                resize(c, to->r);
        }

        wlr_xdg_toplevel_set_fullscreen(c->toplevel, on);
        arrange(c->screen);

        if (visible_on(c, current_screen))
                focus(c);
}

static void request_fullscreen_handler(struct wl_listener *listener,
                                       void *arg)
{
        struct client *c =
                wl_container_of(listener, c, request_fullscreen);

        (void)arg;

        /* an unmapped client's wish is honored at map */
        if (c->scene && 0 == c->swallowed_by)
                set_fullscreen(c, c->toplevel->requested.fullscreen);
}

/* Parent changes can put a mapped dialog above or below fullscreen. */
static void set_parent_handler(struct wl_listener *listener, void *arg)
{
        struct client *c = wl_container_of(listener, c, set_parent);

        (void)arg;

        if (c->scene && 0 == c->swallowed_by) {
                arrange(c->screen);
                focus(current_client());
        }
}

static void set_title_handler(struct wl_listener *listener, void *arg)
{
        struct client *c = wl_container_of(listener, c, set_title);

        (void)arg;

        if (c->screen && 0 == c->swallowed_by)
                drawbar(c->screen);
}

/*
 * We draw the borders; nobody draws a titlebar. Both decoration
 * protocols are answered server-side — without this foot warns
 * "using CSDs unconditionally" and paints its own titlebar.
 */
static void set_decoration_mode_handler(struct wl_listener *listener,
                                        void *arg)
{
        struct client *c =
                wl_container_of(listener, c, set_decoration_mode);

        (void)arg;

        /* refused before the initial commit; re-applied from there */
        if (c->toplevel->base->initialized)
                wlr_xdg_toplevel_decoration_v1_set_mode(
                        c->decoration,
                        WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void destroy_decoration_handler(struct wl_listener *listener,
                                       void *arg)
{
        struct client *c =
                wl_container_of(listener, c, destroy_decoration);

        (void)arg;

        wl_list_remove(&c->set_decoration_mode.link);
        wl_list_remove(&c->destroy_decoration.link);

        c->decoration = 0;
}

static void new_decoration_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_xdg_toplevel_decoration_v1 *deco = arg;
        struct client *c = deco->toplevel->base->data;

        (void)unused;

        c->decoration = deco;

        LISTEN(&deco->events.request_mode, &c->set_decoration_mode,
               set_decoration_mode_handler);
        LISTEN(&deco->events.destroy, &c->destroy_decoration,
               destroy_decoration_handler);

        set_decoration_mode_handler(&c->set_decoration_mode, deco);
}

static void commit_handler(struct wl_listener *listener, void *arg)
{
        struct client *c = wl_container_of(listener, c, commit);

        (void)arg;

        /*
         * The initial commit must be answered with a configure before
         * the client can map; 0x0 lets it pick a size, tiling overrides
         * at map anyway.
         */
        if (c->toplevel->base->initial_commit) {
                if (c->decoration)
                        set_decoration_mode_handler(&c->set_decoration_mode,
                                                    0);

                wlr_xdg_toplevel_set_size(c->toplevel, 0, 0);
        }

        /* a subsurface may come or resize between arrangements */
        round_corners(c);
}

static int app_id_in(const char *app_id, const char *const *list)
{
        size_t i;

        if (0 == app_id)
                return 0;

        for (i = 0; list[i]; ++i)
                if (0 == strcmp(app_id, list[i]))
                        return 1;

        return 0;
}

/*
 * Parent PID from /proc/<pid>/stat. The comm field is wrapped in
 * parentheses and may itself contain spaces or ')', so parse past the
 * last ')': "<state> <ppid> ...".
 */
static pid_t parent_pid(pid_t pid)
{
        char path[64], buf[512], *p;
        ssize_t n;
        int fd, ppid = 0;

        if (pid <= 1)
                return 0;

        snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
                return 0;

        n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0)
                return 0;

        buf[n] = 0;
        p = strrchr(buf, ')');
        if (0 == p)
                return 0;

        if (1 != sscanf(p + 1, " %*c %d", &ppid))
                return 0;

        return (pid_t)ppid;
}

/*
 * Walk the child's process ancestors to the nearest mapped, eligible
 * terminal. Stopping at an already-swallowed terminal keeps a second
 * child from skipping past its busy parent and stealing a grandparent
 * terminal.
 */
static struct client *swallow_target(struct client *child)
{
        pid_t pid;
        int depth;

        if (child->pid <= 1)
                return 0;

        if (app_id_in(child->toplevel->app_id, swallow_exempt))
                return 0;

        for (pid = parent_pid(child->pid), depth = 0;
             1 < pid && depth < 64; ++depth) {
                struct client *c;
                pid_t next;

                wl_list_for_each(c, &clients, link) {
                        struct client *s;

                        if (c != child && c->pid == pid &&
                            app_id_in(c->toplevel->app_id, swallow_terminals))
                                return c;

                        for (s = c->swallowing; s; s = s->swallowing)
                                if (s->pid == pid &&
                                    app_id_in(s->toplevel->app_id,
                                              swallow_terminals))
                                        return 0;
                }

                next = parent_pid(pid);
                if (next == pid)
                        break;
                pid = next;
        }

        return 0;
}

static struct wlr_box clamp_box(struct wlr_box r, const struct wlr_box *to)
{
        if (r.x + r.width > to->x + to->width)
                r.x = to->x + to->width - r.width;
        if (r.y + r.height > to->y + to->height)
                r.y = to->y + to->height - r.height;
        if (r.x < to->x)
                r.x = to->x;
        if (r.y < to->y)
                r.y = to->y;

        return r;
}

static void map_handler(struct wl_listener *listener, void *arg)
{
        struct client *c = wl_container_of(listener, c, map);
        struct state *state = state_of(c);
        struct client *p = 0, *term = 0;
        int inherit_fs = 0;

        (void)arg;

        c->scene = wlr_scene_tree_create(layer_tile);
        c->scene->node.data = c;        /* client_at walks up to this */
        c->scene_surface =
                wlr_scene_xdg_surface_create(c->scene, c->toplevel->base);

        /* popups look their parent's scene tree up here */
        c->toplevel->base->surface->data = c->scene_surface;

        /* beneath the surface: the rounded corners show the backdrop */
        c->border = wlr_scene_rect_create(c->scene, 0, 0,
                                          palette[COLOR_NORMAL_BORDER]);
        wlr_scene_node_lower_to_bottom(&c->border->node);

        /* beneath the border, lit only while focused */
        if (0 < glow_size) {
                float color[4];

                glow_color(color);
                c->glow = wlr_scene_shadow_create(c->scene, 0, 0, 0,
                                                  glow_size, color);
                wlr_scene_node_lower_to_bottom(&c->glow->node);
                wlr_scene_node_set_enabled(&c->glow->node, 0);
        }

        /*
         * The tiled states, always: a terminal told it is tiled fills
         * the box exactly and pads the cell remainder, instead of
         * committing a smaller cell-multiple buffer that leaves the
         * right and bottom edges unpainted.
         */
        wlr_xdg_toplevel_set_tiled(c->toplevel,
                                   WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
                                           WLR_EDGE_LEFT | WLR_EDGE_RIGHT);

        if (0 == c->toplevel->parent) {
                state->floating = client_is_fixed(c);
                if (!state->floating || swallow_floating)
                        term = swallow_target(c);
        }

        if (term) {
                grab_cancel(term);

                c->swallowing = term;
                term->swallowed_by = c;

                wl_list_insert(&term->link, &c->link);
                wl_list_remove(&term->link);
                wl_list_insert(&term->focus_link, &c->focus_link);
                wl_list_remove(&term->focus_link);

                wlr_scene_node_set_enabled(&term->scene->node, 0);

                c->screen = term->screen;
                c->tags = term->tags;

                if (state_of(term)->fullscreen) {
                        struct state *tnorm =
                                &term->state[term->current_state ^ 1];

                        state->floating = tnorm->floating;
                        if (state->floating)
                                state->r = tnorm->r;
                        inherit_fs = 1;
                } else if (state_of(term)->floating) {
                        state->floating = 1;
                        wlr_scene_node_reparent(&c->scene->node, layer_float);
                        resize(c, state_of(term)->r);
                } else {
                        state->floating = 0;
                }
        } else {
                wl_list_insert(&clients, &c->link);
                /* focus() promotes it only if fullscreen does not cover it. */
                wl_list_insert(fstack.prev, &c->focus_link);

                c->screen = current_screen;     /* no outputs: a legal orphan */

                if (c->toplevel->parent) {
                        p = c->toplevel->parent->base->data;

                        /* transient: the parent's screen and tags, floated */
                        if (p)
                                c->screen = p->screen;

                        c->tags = p ? p->tags : 1;
                        state->floating = 1;
                } else {
                        c->tags = c->screen ? c->screen->tags : 1;
                }

                if (state->floating)
                        wlr_scene_node_reparent(&c->scene->node, layer_float);

                /*
                 * Floating clients keep their own size, centered — a transient
                 * over its parent, the rest over the working area.
                 */
                if (state->floating && c->screen) {
                        struct wlr_box g = c->toplevel->base->geometry;
                        struct wlr_box a = p ? state_of(p)->r
                                             : c->screen->warea;
                        struct wlr_box r = {
                                .width = g.width + 2 * border_width,
                                .height = g.height + 2 * border_width
                        };

                        r.x = a.x + (a.width - r.width) / 2;
                        r.y = a.y + (a.height - r.height) / 2;

                        resize(c, r);
                }
        }

        arrange(c->screen);

        if (inherit_fs || c->toplevel->requested.fullscreen)
                set_fullscreen(c, 1);

        if (0 == term || visible_on(c, current_screen))
                focus(c);
        else if (seat->keyboard_state.focused_surface ==
                 term->toplevel->base->surface)
                focus(current_client());
        else
                refresh_pointer();
}

static void unmap_handler(struct wl_listener *listener, void *arg)
{
        struct client *c = wl_container_of(listener, c, unmap);
        struct client *term = c->swallowing;
        struct screen *s = c->screen;

        (void)arg;

        /*
         * A swallowed client dying while hidden (e.g. "cmd & exit") is
         * already detached from clients and fstack. Unlink it from its
         * swallower (splicing any deeper chain) and drop its scene.
         */
        if (c->swallowed_by) {
                struct client *by = c->swallowed_by;

                by->swallowing = term;
                if (term)
                        term->swallowed_by = by;

                c->swallowed_by = 0;
                c->swallowing = 0;

                grab_cancel(c);

                if (state_of(c)->fullscreen)
                        c->current_state ^= 1;

                c->toplevel->base->surface->data = 0;

                wlr_scene_node_destroy(&c->scene->node);
                c->scene = 0;
                c->scene_surface = 0;
                c->border = 0;
                c->glow = 0;
                return;
        }

        if (term) {
                c->swallowing = 0;
                term->swallowed_by = 0;

                wl_list_insert(&c->link, &term->link);
                wl_list_insert(&c->focus_link, &term->focus_link);
        }

        wl_list_remove(&c->link);
        wl_list_remove(&c->focus_link);

        grab_cancel(c);

        /*
         * Fullscreen dies with the mapped scene: flip back to the
         * saved normal slot so a remap starts from truth (map re-reads
         * requested.fullscreen and re-enters through the mechanism).
         */
        if (state_of(c)->fullscreen)
                c->current_state ^= 1;

        c->toplevel->base->surface->data = 0;

        wlr_scene_node_destroy(&c->scene->node);
        c->scene = 0;
        c->scene_surface = 0;
        c->border = 0;
        c->glow = 0;

        if (term) {
                term->screen = s;
                term->tags = c->tags;

                if (s) {
                        if (state_of(term)->fullscreen) {
                                struct state *tnorm =
                                        &term->state[term->current_state ^ 1];

                                if (tnorm->floating)
                                        tnorm->r = clamp_box(tnorm->r,
                                                             &s->warea);
                                wlr_scene_node_raise_to_top(&term->scene->node);
                                resize(term, s->area);
                        } else if (state_of(term)->floating) {
                                struct wlr_box r =
                                        state_of(c)->floating
                                                ? state_of(c)->r
                                                : clamp_box(state_of(term)->r,
                                                            &s->warea);

                                resize(term, r);
                        }
                }
        }

        arrange(s);
        focus(current_client());
}

static void toplevel_destroy_handler(struct wl_listener *listener, void *arg)
{
        struct client *c = wl_container_of(listener, c, destroy);

        (void)arg;

        wl_list_remove(&c->commit.link);
        wl_list_remove(&c->map.link);
        wl_list_remove(&c->unmap.link);
        wl_list_remove(&c->destroy.link);
        wl_list_remove(&c->request_fullscreen.link);
        wl_list_remove(&c->set_title.link);
        wl_list_remove(&c->set_parent.link);

        /*
         * A client that disconnects without destroying its decoration
         * object loses the toplevel first; wlroots then destroys the
         * decoration from the toplevel's own destroy signal, after this
         * handler, and would signal into the freed client.
         */
        if (c->decoration)
                destroy_decoration_handler(&c->destroy_decoration, 0);

        free(c);
}

/*
 * Criterion 1, five lines as promised (twice): an activation request
 * or a bell ring for a client that isn't focused marks it urgent; the
 * bar swaps its tag's colors. focus() clears the flag when the user
 * gets there.
 */
static void set_urgent(struct wlr_surface *surface)
{
        struct wlr_xdg_toplevel *t =
                surface ? wlr_xdg_toplevel_try_from_wlr_surface(surface)
                        : 0;
        struct client *c = t ? t->base->data : 0;

        if (0 == c || c->swallowed_by || c == current_client())
                return;

        c->urgent = 1;

        if (c->screen)
                drawbar(c->screen);
}

static void request_activate_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_xdg_activation_v1_request_activate_event *event = arg;

        (void)unused;

        set_urgent(event->surface);
}

static void bell_ring_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_xdg_system_bell_v1_ring_event *event = arg;

        (void)unused;

        set_urgent(event->surface);
}

static void new_toplevel_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_xdg_toplevel *toplevel = arg;
        struct client *c;

        (void)unused;

        c = calloc(1, sizeof *c);
        if (0 == c)
                die("calloc failed");

        c->toplevel = toplevel;
        toplevel->base->data = c;
        wl_client_get_credentials(toplevel->base->client->client, &c->pid, 0,
                                  0);

        LISTEN(&toplevel->base->surface->events.commit, &c->commit,
               commit_handler);
        LISTEN(&toplevel->base->surface->events.map, &c->map, map_handler);
        LISTEN(&toplevel->base->surface->events.unmap, &c->unmap,
               unmap_handler);
        LISTEN(&toplevel->events.destroy, &c->destroy,
               toplevel_destroy_handler);
        LISTEN(&toplevel->events.request_fullscreen, &c->request_fullscreen,
               request_fullscreen_handler);
        LISTEN(&toplevel->events.set_title, &c->set_title,
               set_title_handler);
        LISTEN(&toplevel->events.set_parent, &c->set_parent,
               set_parent_handler);
}

static void popup_commit_handler(struct wl_listener *listener, void *arg)
{
        struct popup *p = wl_container_of(listener, p, commit);

        (void)arg;

        if (p->popup->base->initial_commit)
                wlr_xdg_surface_schedule_configure(p->popup->base);
}

static void popup_tree_destroy_handler(struct wl_listener *listener, void *arg)
{
        struct popup *p = wl_container_of(listener, p, tree_destroy);

        (void)arg;

        p->surface->data = 0;
        wl_list_remove(&p->tree_destroy.link);
        wl_list_init(&p->tree_destroy.link);
}

static void popup_destroy_handler(struct wl_listener *listener, void *arg)
{
        struct popup *p = wl_container_of(listener, p, destroy);

        (void)arg;

        /*
         * A client may destroy xdg_popup and xdg_surface before its
         * wl_surface; clear surface->data before wlroots frees the
         * scene tree on xdg_surface destroy.
         */
        p->surface->data = 0;

        wl_list_remove(&p->commit.link);
        wl_list_remove(&p->destroy.link);
        wl_list_remove(&p->tree_destroy.link);

        free(p);
}

static void new_popup_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_xdg_popup *popup = arg;
        struct wlr_scene_tree *parent, *tree;
        struct popup *p;

        (void)unused;

        /* a popup for an unmapped parent has nowhere to render */
        parent = popup->parent ? popup->parent->data : 0;
        if (0 == parent) {
                wlr_xdg_popup_destroy(popup);
                return;
        }

        tree = wlr_scene_xdg_surface_create(parent, popup->base);
        if (0 == tree) {
                wlr_xdg_popup_destroy(popup);
                return;
        }

        p = calloc(1, sizeof *p);
        if (0 == p)
                die("calloc failed");

        p->popup = popup;
        p->surface = popup->base->surface;

        /* nested popups hook into this one the same way */
        p->surface->data = tree;

        LISTEN(&popup->base->surface->events.commit, &p->commit,
               popup_commit_handler);
        LISTEN(&popup->events.destroy, &p->destroy, popup_destroy_handler);
        LISTEN(&tree->node.events.destroy, &p->tree_destroy,
               popup_tree_destroy_handler);
}

/**********************************************************************/
/* Screenshots                                                        */

/*
 * Internal scene->PNG, as designed: no wlr-screencopy, no external
 * grabber. The PNG is hand-rolled with stored deflate blocks — bigger
 * files, zero dependencies.
 */

static uint32_t crc32_of(uint32_t crc, const unsigned char *p, size_t n)
{
        static uint32_t table[256];

        if (0 == table[1]) {
                uint32_t i, j, c;

                for (i = 0; i < 256; ++i) {
                        for (c = i, j = 0; j < 8; ++j)
                                c = c & 1 ? 0xedb88320 ^ c >> 1 : c >> 1;

                        table[i] = c;
                }
        }

        while (n--)
                crc = table[(crc ^ *p++) & 0xff] ^ crc >> 8;

        return crc;
}

static void png_chunk(FILE *f, const char *tag, const unsigned char *data,
                      size_t n)
{
        unsigned char b[4] = { n >> 24, n >> 16, n >> 8, n };
        uint32_t crc;

        fwrite(b, 1, 4, f);
        fwrite(tag, 1, 4, f);

        if (n)
                fwrite(data, 1, n, f);

        crc = crc32_of(0xffffffff, (const unsigned char *)tag, 4);

        if (n)
                crc = crc32_of(crc, data, n);

        crc ^= 0xffffffff;

        b[0] = crc >> 24;
        b[1] = crc >> 16;
        b[2] = crc >> 8;
        b[3] = crc;

        fwrite(b, 1, 4, f);
}

static int png_write(const char *path, const uint32_t *px, int w, int h)
{
        /* one filter byte per row, RGB triples after */
        size_t raw = (size_t)h * (1 + 3 * (size_t)w);
        size_t zn = 2 + 5 * ((raw + 65534) / 65535) + raw + 4;
        size_t i, n, left;

        unsigned char *filt, *z, *p;
        unsigned char ihdr[13] = { (unsigned)w >> 24, (unsigned)w >> 16,
                                   (unsigned)w >> 8,  (unsigned)w,
                                   (unsigned)h >> 24, (unsigned)h >> 16,
                                   (unsigned)h >> 8,  (unsigned)h,
                                   8, 2, 0, 0, 0 };
        uint32_t a = 1, b = 0;
        int x, y;
        FILE *f;

        filt = malloc(raw);
        z = malloc(zn);
        if (0 == filt || 0 == z)
                die("malloc failed");

        p = filt;

        for (y = 0; y < h; ++y) {
                *p++ = 0;

                for (x = 0; x < w; ++x) {
                        uint32_t c = px[(size_t)y * w + x];

                        *p++ = c >> 16;
                        *p++ = c >> 8;
                        *p++ = c;
                }
        }

        /* zlib: header, stored blocks, adler32 of the filtered bytes */
        for (i = 0; i < raw; ++i) {
                a = (a + filt[i]) % 65521;
                b = (b + a) % 65521;
        }

        p = z;
        *p++ = 0x78;
        *p++ = 0x01;

        for (left = raw; 0 < left; left -= n) {
                n = 65535 < left ? 65535 : left;

                *p++ = n == left;
                *p++ = n;
                *p++ = n >> 8;
                *p++ = ~n;
                *p++ = ~n >> 8;

                memcpy(p, filt + (raw - left), n);
                p += n;
        }

        *p++ = b >> 8;
        *p++ = b;
        *p++ = a >> 8;
        *p++ = a;

        f = fopen(path, "w");
        if (f) {
                fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
                png_chunk(f, "IHDR", ihdr, sizeof ihdr);
                png_chunk(f, "IDAT", z, p - z);
                png_chunk(f, "IEND", 0, 0);
                fclose(f);
        }

        free(filt);
        free(z);

        return 0 != f;
}

static void screenshot(unsigned unused)
{
        struct screen *s = current_screen;
        struct wlr_output_state state;
        struct wlr_texture *tex;
        uint32_t *px;

        char stamp[32], path[512];
        const char *dir;
        time_t now;

        (void)unused;

        if (0 == s)
                return;

        wlr_output_state_init(&state);

        if (!wlr_scene_output_build_state(s->scene_output, &state, 0) ||
            0 == state.buffer) {
                wlr_output_state_finish(&state);
                return;
        }

        tex = wlr_texture_from_buffer(renderer, state.buffer);
        if (0 == tex) {
                wlr_output_state_finish(&state);
                return;
        }

        px = malloc(4 * (size_t)tex->width * tex->height);
        if (0 == px)
                die("malloc failed");

        if (!wlr_texture_read_pixels(
                    tex, &(struct wlr_texture_read_pixels_options){
                                 .data = px,
                                 .format = DRM_FORMAT_ARGB8888,
                                 .stride = 4 * tex->width })) {
                wlr_log(WLR_ERROR, "screenshot: pixel readback failed");
                goto out;
        }

        dir = getenv("TYLER_SHOT_DIR");
        if (0 == dir) {
                static char pictures[256];
                const char *home = getenv("HOME");

                snprintf(pictures, sizeof pictures, "%s/Pictures",
                         home ? home : ".");
                mkdir(pictures, 0755);

                dir = pictures;
        }

        now = time(0);
        strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));
        snprintf(path, sizeof path, "%s/tyler-%s-%s.png", dir, stamp,
                 s->output->name);

        if (png_write(path, px, tex->width, tex->height))
                wlr_log(WLR_INFO, "screenshot: %s", path);
        else
                wlr_log(WLR_ERROR, "screenshot: writing %s failed", path);

out:
        free(px);
        wlr_texture_destroy(tex);
        wlr_output_state_finish(&state);
}

/**********************************************************************/
/* Actions                                                            */

/*
 * wl_event_loop_add_signal delivers through signalfd, which BLOCKS
 * its signals — and the blocked mask inherits across fork and exec.
 * Without this reset every spawned child shrugs off SIGTERM (found
 * when fini's feeder kill returned 0 and killed nothing).
 */
static void unblock_signals(void)
{
        sigset_t set;

        sigemptyset(&set);
        sigprocmask(SIG_SETMASK, &set, 0);
}

static void spawn(const char *const *args)
{
        if (0 == fork()) {
                setsid();
                unblock_signals();
                execvp(args[0], (char *const *)args);

                fprintf(stderr, "tyler: execvp %s failed\n", args[0]);
                exit(1);
        }
}

static void spawn_terminal(unsigned unused)
{
        (void)unused;

        spawn(termcmd);
}

static void volume_up(unsigned unused)
{
        (void)unused;

        spawn(volupcmd);
}

static void volume_down(unsigned unused)
{
        (void)unused;

        spawn(voldowncmd);
}

static void volume_mute(unsigned unused)
{
        (void)unused;

        spawn(volmutecmd);
}

static void brightness_up(unsigned unused)
{
        (void)unused;

        spawn(brightupcmd);
}

static void brightness_down(unsigned unused)
{
        (void)unused;

        spawn(brightdowncmd);
}

static int kbd_backlight_write(int value)
{
        char buf[16];
        int fd, len, n;

        fd = open(kbd_backlight_path, O_WRONLY | O_CLOEXEC);
        if (fd < 0)
                return -1;

        len = snprintf(buf, sizeof buf, "%d", value);
        n = write(fd, buf, len);
        close(fd);

        return n == len ? 0 : -1;
}

static void kbd_backlight_set(int lit)
{
        int value = lit ? kbd_backlight_max * kbd_backlight_pct / 100 : 0;

        if (0 == kbd_backlight_write(value))
                kbd_backlight_lit = lit;
}

static int kbd_backlight_timer_handler(void *arg)
{
        (void)arg;

        kbd_backlight_set(0);

        return 0;
}

/* a key press: light it if it is out, and start the clock again */
static void kbd_backlight_touch(void)
{
        if (0 == kbd_backlight_path[0])
                return;

        if (!kbd_backlight_lit)
                kbd_backlight_set(1);

        if (0 < kbd_backlight_timeout)
                wl_event_source_timer_update(kbd_backlight_timer,
                                             kbd_backlight_timeout);
}

static void kbd_backlight_step_by(int delta)
{
        if (0 == kbd_backlight_path[0])
                return;

        kbd_backlight_pct += delta;
        if (kbd_backlight_pct < 0)
                kbd_backlight_pct = 0;
        if (100 < kbd_backlight_pct)
                kbd_backlight_pct = 100;

        kbd_backlight_set(1);
}

static void kbd_backlight_up(unsigned unused)
{
        (void)unused;

        kbd_backlight_step_by(kbd_backlight_step);
}

static void kbd_backlight_down(unsigned unused)
{
        (void)unused;

        kbd_backlight_step_by(-kbd_backlight_step);
}

/*
 * Find the LED: the first /sys/class/leds entry named *kbd_backlight
 * with a readable maximum and a writable brightness. None, or level 0
 * in config.h, leaves the path empty and every other call a no-op.
 */
static void kbd_backlight_init(void)
{
        static const char bare[] = "kbd_backlight";
        char path[sizeof kbd_backlight_path];
        struct dirent *ent;
        DIR *dir;
        FILE *fp;

        /* nested and headless backends have no session, and no business with the LED */
        if (kbd_backlight_level <= 0 || 0 == session)
                return;

        dir = opendir("/sys/class/leds");
        if (0 == dir)
                return;

        while ((ent = readdir(dir))) {
                size_t n = strlen(ent->d_name), m = sizeof bare - 1;
                int got;

                /*
                 * Only the bare name. A vendor prefix (dell::kbd_backlight)
                 * names the driver of an EC that already runs the level and
                 * the idle timer itself; driving it here would fight that.
                 */
                if (n > m && 0 == strcmp(ent->d_name + n - m, bare)) {
                        wlr_log(WLR_INFO, "keyboard backlight: %s is the "
                                "firmware's, left alone", ent->d_name);
                        continue;
                }
                if (strcmp(ent->d_name, bare))
                        continue;

                snprintf(path, sizeof path, "/sys/class/leds/%s/max_brightness",
                         ent->d_name);
                fp = fopen(path, "r");
                if (0 == fp)
                        continue;
                got = fscanf(fp, "%d", &kbd_backlight_max);
                fclose(fp);
                if (1 != got || kbd_backlight_max <= 0)
                        continue;

                snprintf(path, sizeof path, "/sys/class/leds/%s/brightness",
                         ent->d_name);
                if (access(path, W_OK))
                        continue;

                snprintf(kbd_backlight_path, sizeof kbd_backlight_path, "%s",
                         path);
                break;
        }

        closedir(dir);

        if (0 == kbd_backlight_path[0]) {
                wlr_log(WLR_INFO, "keyboard backlight: no LED to drive");
                return;
        }

        kbd_backlight_pct = kbd_backlight_level;
        kbd_backlight_timer = wl_event_loop_add_timer(
                event_loop, kbd_backlight_timer_handler, 0);

        wlr_log(WLR_INFO, "keyboard backlight: %s, %d%% of %d, %d ms",
                kbd_backlight_path, kbd_backlight_pct, kbd_backlight_max,
                kbd_backlight_timeout);

        /* the login that started us was typed */
        kbd_backlight_touch();
}

static void kbd_backlight_fini(void)
{
        if (0 == kbd_backlight_path[0])
                return;

        kbd_backlight_set(0);
        wl_event_source_remove(kbd_backlight_timer);
}

static void quit(unsigned unused)
{
        (void)unused;

        wl_display_terminate(display);
}

static void zap(unsigned unused)
{
        struct client *c = current_client();

        (void)unused;

        if (c)
                wlr_xdg_toplevel_send_close(c->toplevel);
}

static void toggle_bar(unsigned unused)
{
        struct screen *s = current_screen;

        (void)unused;

        if (0 == s)
                return;

        s->showbar = !s->showbar;

        screen_update_area(s);
        arrange(s);
}

static void zoom(unsigned unused)
{
        struct client *cur = current_client(), *c = 0, *it;
        struct wl_list *l;

        (void)unused;

        if (0 == cur || !tiled_on(cur, current_screen))
                return;

        /* the first tiled client in list order is the master */
        wl_list_for_each(it, &clients, link)
                if (tiled_on(it, current_screen)) {
                        c = it;
                        break;
                }

        if (c != cur) {
                c = cur;
        } else {
                /* the master zooms the next tile up instead */
                c = 0;

                for (l = cur->link.next; l != &clients; l = l->next) {
                        it = wl_container_of(l, it, link);

                        if (tiled_on(it, current_screen)) {
                                c = it;
                                break;
                        }
                }

                if (0 == c)
                        return;
        }

        wl_list_remove(&c->link);
        wl_list_insert(&clients, &c->link);

        arrange(current_screen);
        focus(c);
}

/*
 * The walk rings over the client list in tile order, skipping the
 * sentinel when it wraps; with nothing focused it starts anywhere.
 */
static void focus_next(unsigned unused)
{
        struct client *cur = current_client(), *c = 0, *it;
        struct wl_list *l, *start = cur ? &cur->link : &clients;

        (void)unused;

        for (l = start->next; l != start; l = l->next) {
                if (l == &clients)
                        continue;

                it = wl_container_of(l, it, link);

                if (visible_on(it, current_screen)) {
                        c = it;
                        break;
                }
        }

        if (c && c != cur)
                focus(c);
}

static void focus_prev(unsigned unused)
{
        struct client *cur = current_client(), *c = 0, *it;
        struct wl_list *l, *start = cur ? &cur->link : &clients;

        (void)unused;

        for (l = start->prev; l != start; l = l->prev) {
                if (l == &clients)
                        continue;

                it = wl_container_of(l, it, link);

                if (visible_on(it, current_screen)) {
                        c = it;
                        break;
                }
        }

        if (c && c != cur)
                focus(c);
}

/*
 * Back to the window that had focus before this one, wherever it
 * went: the MRU stack is global, so the target may sit on another
 * screen or behind a hidden tag. focus() follows it across screens
 * on its own; a hidden tag must be viewed first, or the very next
 * current_client() would disown it. Two presses land where you
 * started -- the stack top and its runner-up trade places.
 */
static void focus_last(unsigned unused)
{
        struct client *cur = current_client(), *c = 0, *it;

        (void)unused;

        wl_list_for_each(it, &fstack, focus_link)
                if (it != cur && it->screen) {
                        c = it;
                        break;
                }

        if (0 == c)
                return;

        if (0 == (c->tags & c->screen->tags)) {
                c->screen->tags = c->tags;
                arrange(c->screen);
        }

        focus(c);
}

static void view_tag(unsigned n)
{
        unsigned mask = 1U << (n - 1);

        if (0 == current_screen || mask == current_screen->tags)
                return;

        current_screen->tags = mask;

        arrange(current_screen);
        focus(current_client());
}

static void change_tag(unsigned n)
{
        unsigned mask = 1U << (n - 1);
        struct client *c = current_client();

        if (0 == c || mask == c->tags)
                return;

        c->tags = mask;

        arrange(current_screen);
        focus(current_client());
}

/* Fullscreen has its own toggle; tiling never changes its saved state. */
static void toggle_tiling(unsigned unused)
{
        struct client *c = current_client();
        struct state *state;

        (void)unused;

        if (0 == c || state_of(c)->fullscreen)
                return;

        state = state_of(c);
        state->floating = !state->floating;
        arrange(c->screen);
        focus(c);
}

static void toggle_fullscreen(unsigned unused)
{
        struct client *c = current_client();

        (void)unused;

        if (c)
                set_fullscreen(c, !state_of(c)->fullscreen);
}

static void toggle_monocle(unsigned unused)
{
        struct screen *s = current_screen;

        (void)unused;

        if (0 == s)
                return;

        s->monocle = !s->monocle;
        arrange(s);
        focus(current_client());
}

static void focus_other_screen(struct screen *s)
{
        if (0 == s)
                return;

        current_screen = s;
        focus(current_client());
}

static void focus_next_screen(unsigned unused)
{
        (void)unused;

        if (current_screen)
                focus_other_screen(screen_after(current_screen));
}

static void focus_prev_screen(unsigned unused)
{
        (void)unused;

        if (current_screen)
                focus_other_screen(screen_before(current_screen));
}

/*
 * A float's box, carried from one working area to another: the same
 * offset from the corner, then held inside the destination so a
 * smaller panel cannot lose it. A tile needs none of this — tile()
 * hands it fresh geometry — and dwl only clamps; the translation is
 * what makes the move read as a move.
 */
static struct wlr_box rehome(struct wlr_box r, const struct wlr_box *from,
                             const struct wlr_box *to)
{
        r.x = to->x + (r.x - from->x);
        r.y = to->y + (r.y - from->y);

        if (r.x + r.width > to->x + to->width)
                r.x = to->x + to->width - r.width;
        if (r.y + r.height > to->y + to->height)
                r.y = to->y + to->height - r.height;
        if (r.x < to->x)
                r.x = to->x;
        if (r.y < to->y)
                r.y = to->y;

        return r;
}

/*
 * As in classic: the client keeps its tags, focus stays on this
 * screen, and the mover sits atop the target's focus stack — it
 * becomes current the moment you look over there.
 *
 * The owner and the box move together. A float whose box stayed
 * behind was a window painted on one screen and accounted to another:
 * over every tag view on the source, unreachable by the focus walk
 * there, and zap closed whatever sat beneath it. A fullscreen client
 * refits to the new screen's area, and its saved normal state comes
 * along so leaving fullscreen lands on the same screen.
 */
static void move_other_screen(struct screen *s)
{
        struct client *c = current_client();
        struct screen *old = current_screen;
        struct state *state;

        if (0 == c || 0 == s)
                return;

        c->screen = s;
        state = state_of(c);

        if (state->fullscreen) {
                struct state *saved = &c->state[c->current_state ^ 1];

                if (saved->floating)
                        saved->r = rehome(saved->r, &old->warea, &s->warea);

                resize(c, s->area);
        } else if (state->floating) {
                resize(c, rehome(state->r, &old->warea, &s->warea));
        }

        arrange(old);
        arrange(s);
        focus(current_client());
}

static void move_next_screen(unsigned unused)
{
        (void)unused;

        if (current_screen)
                move_other_screen(screen_after(current_screen));
}

static void move_prev_screen(unsigned unused)
{
        (void)unused;

        if (current_screen)
                move_other_screen(screen_before(current_screen));
}

/**********************************************************************/
/* Pointer                                                            */

enum { GRAB_NONE, GRAB_MOVE, GRAB_RESIZE };

static int grab_mode;
static double grab_dx, grab_dy;         /* cursor offset into the client */
static struct wlr_box grab_box;         /* geometry at grab start */

/* a button is down and the press went to a client (implicit grab) */
static int button_held;

/*
 * Every way a grab ends funnels through here — button release (any
 * grab, c = 0), but also the grabbed client unmapping mid-drag (its
 * own grab only), which otherwise leaves grab_client dangling for
 * the next motion to dereference.
 */
static void grab_cancel(struct client *c)
{
        if (GRAB_NONE == grab_mode || (c && c != grab_client))
                return;

        grab_mode = GRAB_NONE;
        grab_client = 0;

        wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");
}

/*
 * A float dragged onto another screen lands there: the screen under
 * the cursor takes it, as in dwl. Focus is already on it and the box
 * is wherever the hand left it, so only the owner changes — and the
 * current screen with it, since a grab in flight skips the
 * output-crossing rule in process_motion.
 */
static void grab_drop(struct client *c)
{
        struct wlr_output *out = wlr_output_layout_output_at(output_layout,
                                                             cursor->x,
                                                             cursor->y);
        struct screen *s = out ? out->data : 0, *old = c->screen;

        if (0 == s || s == old)
                return;

        c->screen = s;
        current_screen = s;

        arrange(old);
        arrange(s);
        focus(current_client());
        drawbars();
}

static void grab_start(struct client *c, int mode)
{
        struct state *state = state_of(c);

        if (state->fullscreen ||
            (modal_on(c->screen) && modal_on(c->screen) != c))
                return;

        /* dragging a tile tears it out of the tiling, dwm-style */
        if (!state->floating) {
                state->floating = 1;
                wlr_scene_node_reparent(&c->scene->node, layer_float);
                arrange(c->screen);
        }

        focus(c);
        wlr_scene_node_raise_to_top(&c->scene->node);

        grab_client = c;
        grab_mode = mode;
        grab_box = state->r;
        grab_dx = cursor->x - grab_box.x;
        grab_dy = cursor->y - grab_box.y;

        wlr_cursor_set_xcursor(cursor, cursor_mgr,
                               GRAB_MOVE == mode ? "fleur"
                                                 : "bottom_right_corner");
}

static void mouse_move(struct client *c)
{
        grab_start(c, GRAB_MOVE);
}

static void mouse_resize(struct client *c)
{
        grab_start(c, GRAB_RESIZE);
}

/*
 * Sloppy focus, motion-driven: focus moves only when the pointer
 * does. A window appearing under a stationary cursor steals nothing —
 * classic's EnterNotify ghosts do not port.
 */
static void process_motion(uint32_t time)
{
        /* the DnD icon layer rides the cursor; empty otherwise, free */
        wlr_scene_node_set_position(&layer_drag->node,
                                    (int)cursor->x, (int)cursor->y);

        if (GRAB_MOVE == grab_mode) {
                struct wlr_box r = state_of(grab_client)->r;

                r.x = (int)(cursor->x - grab_dx);
                r.y = (int)(cursor->y - grab_dy);

                resize(grab_client, r);
                return;
        }

        if (GRAB_RESIZE == grab_mode) {
                struct wlr_box r = grab_box;
                int w = (int)(cursor->x - grab_box.x);
                int h = (int)(cursor->y - grab_box.y);

                r.width = 32 < w ? w : 32;
                r.height = 32 < h ? h : 32;

                resize(grab_client, r);
                return;
        }

        double sx = 0, sy = 0;
        struct wlr_surface *surface;
        struct wlr_output *out;
        struct client *c;
        struct screen *s;

        c = client_at(cursor->x, cursor->y, &surface, &sx, &sy);

        if (c && modal_on(c->screen) && modal_on(c->screen) != c) {
                c = 0;
                surface = 0;
        }

        /*
         * The implicit grab: while a button is down, the surface that
         * took the press keeps the motion stream wherever the cursor
         * wanders — otherwise a selection drag dies at the window edge
         * and sloppy focus steals the window mid-drag. An active DnD
         * session is exempt: its grab reads the surface under the
         * cursor to find the drop target. Toplevels and popups both
         * hang their scene tree on surface->data, so the tree's
         * absolute position recovers surface-local coordinates.
         */
        if (button_held && 0 == seat->drag &&
            surface != seat->pointer_state.focused_surface) {
                struct wlr_surface *held =
                        seat->pointer_state.focused_surface;
                struct wlr_scene_tree *tree =
                        held ? wlr_surface_get_root_surface(held)->data : 0;

                if (tree) {
                        int lx, ly;

                        wlr_scene_node_coords(&tree->node, &lx, &ly);
                        if (time)
                                wlr_seat_pointer_notify_motion(seat, time,
                                                               cursor->x - lx,
                                                               cursor->y - ly);
                        return;
                }
        }

        /*
         * Criterion 2: crossing into another output moves screen
         * focus unconditionally — clients there or not.
         */
        out = wlr_output_layout_output_at(output_layout,
                                          cursor->x, cursor->y);
        s = out ? out->data : 0;

        if (time && s && s != current_screen) {
                current_screen = s;

                if (0 == c)
                        focus(current_client());
        }

        /*
         * Unconditional: focus() itself no-ops when the surface already
         * holds seat focus. Guarding on the COMPUTED current here once
         * skipped the seat entirely (computed said "already current"
         * while the keyboard sat on another screen's client).
         */
        if (time && c)
                focus(c);

        if (surface) {
                wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
                if (time)
                        wlr_seat_pointer_notify_motion(seat, time, sx, sy);
        } else {
                wlr_seat_pointer_clear_focus(seat);
                wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");
        }

        /* pointer focus is settled only now; the keyboard's, in focus() */
        constraint_update();
}

/*
 * Every pointer movement funnels through here as a layout delta. The
 * delta goes to the constrained client raw first: reading motion with
 * the cursor pinned is what it locked the pointer for. Then the
 * constraint decides what the cursor itself does: a lock pins it, a
 * confinement clips the step to the region (wlr_region_confine slides
 * along the edge). A compositor grab outranks both: the user is moving
 * the window, not aiming in it.
 */
static void cursor_move(struct wlr_input_device *device, uint32_t time,
                        double dx, double dy, double udx, double udy)
{
        wlr_relative_pointer_manager_v1_send_relative_motion(
                relative_pointer_mgr, seat, (uint64_t)time * 1000,
                dx, dy, udx, udy);

        if (active_constraint && GRAB_NONE == grab_mode) {
                int lx, ly;

                if (WLR_POINTER_CONSTRAINT_V1_LOCKED ==
                    active_constraint->type)
                        return;

                if (constraint_origin(active_constraint, &lx, &ly)) {
                        double sx = cursor->x - lx, sy = cursor->y - ly;
                        double cx, cy;

                        if (!wlr_region_confine(&active_constraint->region,
                                                sx, sy, sx + dx, sy + dy,
                                                &cx, &cy))
                                return;

                        dx = cx - sx;
                        dy = cy - sy;
                }
        }

        wlr_cursor_move(cursor, device, dx, dy);
        process_motion(time);
}

static void cursor_motion_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_pointer_motion_event *event = arg;

        (void)unused;

        cursor_move(&event->pointer->base, event->time_msec,
                    event->delta_x, event->delta_y,
                    event->unaccel_dx, event->unaccel_dy);
}

/* absolute devices (tablets, the oracle's vptr) become a delta too */
static void cursor_motion_absolute_handler(struct wl_listener *unused,
                                           void *arg)
{
        struct wlr_pointer_motion_absolute_event *event = arg;
        double lx, ly;

        (void)unused;

        wlr_cursor_absolute_to_layout_coords(cursor, &event->pointer->base,
                                             event->x, event->y, &lx, &ly);
        cursor_move(&event->pointer->base, event->time_msec,
                    lx - cursor->x, ly - cursor->y,
                    lx - cursor->x, ly - cursor->y);
}

static void cursor_button_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_pointer_button_event *event = arg;

        (void)unused;

        if (WL_POINTER_BUTTON_STATE_RELEASED == event->state) {
                button_held = 0;

                /*
                 * Ending a compositor grab must not eat the release.
                 * The grab's own press was swallowed, but the seat may
                 * have counted an earlier one — swallowing its release
                 * leaves the seat's button ledger claiming a button
                 * down forever (a DnD then never destroys, and the
                 * grab-serial gate rejects every future drag). The
                 * seat discards releases it never saw pressed, so
                 * falling through is always safe.
                 */
                if (GRAB_MOVE == grab_mode)
                        grab_drop(grab_client);
                if (GRAB_NONE != grab_mode)
                        grab_cancel(0);
        } else {
                button_held = 1;

                struct wlr_keyboard *kb = wlr_seat_get_keyboard(seat);
                uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;

                struct wlr_surface *surface;
                double sx, sy;
                struct client *c = client_at(cursor->x, cursor->y,
                                             &surface, &sx, &sy);
                const struct button *b;

                if (c)
                        for (b = buttons;
                             b < buttons + sizeof buttons / sizeof *buttons;
                             ++b)
                                if (b->button == event->button &&
                                    CLEANMASK(b->mod) == CLEANMASK(mods)) {
                                        b->func(c);
                                        return;
                                }
        }

        wlr_seat_pointer_notify_button(seat, event->time_msec,
                                       event->button, event->state);
}

static void cursor_axis_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_pointer_axis_event *event = arg;

        (void)unused;

        wlr_seat_pointer_notify_axis(seat, event->time_msec,
                                     event->orientation, event->delta,
                                     event->delta_discrete, event->source,
                                     event->relative_direction);
}

static void cursor_frame_handler(struct wl_listener *unused, void *arg)
{
        (void)unused;
        (void)arg;

        wlr_seat_pointer_notify_frame(seat);
}

static void request_cursor_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_seat_pointer_request_set_cursor_event *event = arg;

        (void)unused;

        /* only the pointer-focused client may set the image */
        if (event->seat_client == seat->pointer_state.focused_client)
                wlr_cursor_set_surface(cursor, event->surface,
                                       event->hotspot_x, event->hotspot_y);
}

static void new_vptr_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_virtual_pointer_v1_new_pointer_event *event = arg;

        (void)unused;

        wlr_cursor_attach_input_device(cursor,
                                       &event->new_pointer->pointer.base);
}

static void cursor_init(void)
{
        char size[16];

        cursor = wlr_cursor_create();
        if (0 == cursor)
                die("wlr_cursor_create failed");
        wlr_cursor_attach_output_layout(cursor, output_layout);

        cursor_mgr = wlr_xcursor_manager_create(cursor_theme, cursor_size);
        if (0 == cursor_mgr)
                die("wlr_xcursor_manager_create failed");

        /*
         * A theme compiled in here is invisible to clients, which draw
         * their own pointer out of the environment -- so tell them, or
         * the image changes shape at every window edge. config.h naming
         * nothing means we touch nothing: the environment is the
         * machine's, not ours to overwrite.
         */
        if (0 != cursor_theme) {
                snprintf(size, sizeof size, "%d", cursor_size);
                setenv("XCURSOR_THEME", cursor_theme, 1);
                setenv("XCURSOR_SIZE", size, 1);
        }

        LISTEN(&cursor->events.motion, &cursor_motion_listener,
               cursor_motion_handler);
        LISTEN(&cursor->events.motion_absolute,
               &cursor_motion_absolute_listener,
               cursor_motion_absolute_handler);
        LISTEN(&cursor->events.button, &cursor_button_listener,
               cursor_button_handler);
        LISTEN(&cursor->events.axis, &cursor_axis_listener,
               cursor_axis_handler);
        LISTEN(&cursor->events.frame, &cursor_frame_listener,
               cursor_frame_handler);

        LISTEN(&seat->events.request_set_cursor, &request_cursor_listener,
               request_cursor_handler);

        vptr_mgr = wlr_virtual_pointer_manager_v1_create(display);
        LISTEN(&vptr_mgr->events.new_virtual_pointer, &new_vptr_listener,
               new_vptr_handler);
}

/**********************************************************************/
/* Input                                                              */

static int keybinding(uint32_t mods, xkb_keysym_t sym)
{
        const struct key *k;

        for (k = keys; k < keys + sizeof keys / sizeof *keys; ++k)
                if (CLEANMASK(k->mod) == CLEANMASK(mods) &&
                    xkb_keysym_to_lower(k->keysym) ==
                            xkb_keysym_to_lower(sym)) {
                        k->func(k->arg);
                        return 1;
                }

        return 0;
}

/* an active menu owns every key; the repeat machinery serves both */
static int key_dispatch(uint32_t mods, xkb_keysym_t sym)
{
        /*
         * VT switching outranks everything, the menu included — it is
         * the escape hatch. Nested backends have no session; the
         * keysyms then fall through to the tables, matching nothing.
         */
        if (session && XKB_KEY_XF86Switch_VT_1 <= sym &&
            sym <= XKB_KEY_XF86Switch_VT_12) {
                wlr_session_change_vt(session,
                                      sym - XKB_KEY_XF86Switch_VT_1 + 1);
                return 1;
        }

        /*
         * Escape cancels an active DnD. wlroots' drag keyboard grab
         * swallows every key, so the source client never sees Escape
         * and cannot cancel its own drag — and libinput's edge auto
         * drag-lock can hold the button down indefinitely, so this is
         * the only sure way out. Killing the source sends the client
         * wl_data_source.cancelled (ending the grab instead would
         * not — oracle-verified), and the drag's teardown funnels
         * into drag_destroy_handler, restoring cursor and focus.
         * Sourceless drags are legal; only the grab exists to end.
         */
        if (seat->drag && XKB_KEY_Escape == sym) {
                if (seat->drag->source)
                        wlr_data_source_destroy(seat->drag->source);
                else
                        wlr_seat_pointer_end_grab(seat);
                return 1;
        }

        return menu_active ? menu_key(mods, sym) : keybinding(mods, sym);
}

static void kb_key_handler(struct wl_listener *listener, void *arg)
{
        struct keyboard *kb = wl_container_of(listener, kb, key);
        struct wlr_keyboard_key_event *event = arg;

        /* libinput keycode -> xkb */
        uint32_t keycode = event->keycode + 8;
        uint32_t mods = wlr_keyboard_get_modifiers(&kb->group->keyboard);

        const xkb_keysym_t *syms;
        int i, handled = 0;
        int nsyms = xkb_state_key_get_syms(kb->group->keyboard.xkb_state,
                                           keycode, &syms);

        if (WL_KEYBOARD_KEY_STATE_PRESSED == event->state) {
                kbd_backlight_touch();

                for (i = 0; i < nsyms; ++i)
                        handled |= key_dispatch(mods, syms[i]);
        }

        /*
         * Held bindings repeat compositor-side — X gave classic this
         * for free. Any further key event re-arms or disarms.
         */
        if (handled && 0 < kb->group->keyboard.repeat_info.delay) {
                kb->repeat_mods = mods;
                kb->repeat_syms = syms;
                kb->repeat_nsyms = nsyms;

                wl_event_source_timer_update(
                        kb->repeat_timer,
                        kb->group->keyboard.repeat_info.delay);
        } else {
                kb->repeat_nsyms = 0;
                wl_event_source_timer_update(kb->repeat_timer, 0);
        }

        if (handled)
                return;

        /* releases of keys the menu swallowed stay swallowed */
        if (menu_active)
                return;

        wlr_seat_set_keyboard(seat, &kb->group->keyboard);
        wlr_seat_keyboard_notify_key(seat, event->time_msec,
                                     event->keycode, event->state);
}

static void kb_modifiers_handler(struct wl_listener *listener, void *arg)
{
        struct keyboard *kb = wl_container_of(listener, kb, modifiers);

        (void)arg;

        /*
         * A modifier change invalidates the armed binding: releasing
         * Alt with j still down must not keep walking focus at 60 Hz.
         * dwl inherits that surprise; normal key repeat does not.
         */
        if (kb->repeat_nsyms &&
            CLEANMASK(kb->repeat_mods) !=
                    CLEANMASK(wlr_keyboard_get_modifiers(
                            &kb->group->keyboard))) {
                kb->repeat_nsyms = 0;
                wl_event_source_timer_update(kb->repeat_timer, 0);
        }

        wlr_seat_set_keyboard(seat, &kb->group->keyboard);
        wlr_seat_keyboard_notify_modifiers(seat,
                                           &kb->group->keyboard.modifiers);
}

static int kb_repeat_handler(void *arg)
{
        struct keyboard *kb = arg;
        int i, rate = kb->group->keyboard.repeat_info.rate;

        if (0 == kb->repeat_nsyms || 0 >= rate)
                return 0;

        wl_event_source_timer_update(kb->repeat_timer, 1000 / rate);

        for (i = 0; i < kb->repeat_nsyms; ++i)
                key_dispatch(kb->repeat_mods, kb->repeat_syms[i]);

        return 0;
}

static struct keyboard *keyboard_create(void)
{
        struct keyboard *kb = calloc(1, sizeof *kb);

        if (0 == kb)
                die("calloc failed");

        kb->group = wlr_keyboard_group_create();

        wlr_keyboard_set_keymap(&kb->group->keyboard, keymap);
        wlr_keyboard_set_repeat_info(&kb->group->keyboard,
                                     repeat_rate, repeat_delay);

        LISTEN(&kb->group->keyboard.events.key, &kb->key, kb_key_handler);
        LISTEN(&kb->group->keyboard.events.modifiers, &kb->modifiers,
               kb_modifiers_handler);

        wl_list_init(&kb->destroy.link);

        kb->repeat_timer =
                wl_event_loop_add_timer(event_loop, kb_repeat_handler, kb);

        return kb;
}

static void keyboard_destroy(struct keyboard *kb)
{
        wl_list_remove(&kb->key.link);
        wl_list_remove(&kb->modifiers.link);
        wl_list_remove(&kb->destroy.link);

        wl_event_source_remove(kb->repeat_timer);
        wlr_keyboard_group_destroy(kb->group);

        free(kb);
}

static void vkbd_destroy_handler(struct wl_listener *listener, void *arg)
{
        struct keyboard *kb = wl_container_of(listener, kb, destroy);

        (void)arg;

        keyboard_destroy(kb);
}

static void new_vkbd_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_virtual_keyboard_v1 *v = arg;
        struct keyboard *kb = keyboard_create();

        (void)unused;

        LISTEN(&v->keyboard.base.events.destroy, &kb->destroy,
               vkbd_destroy_handler);

        /* our keymap, not the client's — bindings must stay coherent */
        wlr_keyboard_set_keymap(&v->keyboard, keymap);
        wlr_keyboard_group_add_keyboard(kb->group, &v->keyboard);
}

/*
 * The libinput knobs from config.h, set whenever a pointer appears —
 * like keyboard repeat, nothing to revert and nothing reverts. Only
 * the DRM backend hands out libinput devices; nested and virtual
 * pointers fall through untouched.
 */
static void pointer_configure(struct wlr_input_device *device)
{
        struct libinput_device *d;

        if (!wlr_input_device_is_libinput(device))
                return;

        d = wlr_libinput_get_device_handle(device);

        if (libinput_device_config_scroll_has_natural_scroll(d))
                libinput_device_config_scroll_set_natural_scroll_enabled(
                        d, natural_scrolling);

        /* only touchpads can tap; the rest is touchpad policy too */
        if (0 == libinput_device_config_tap_get_finger_count(d))
                return;

        libinput_device_config_tap_set_enabled(
                d, tap_to_click ? LIBINPUT_CONFIG_TAP_ENABLED
                                : LIBINPUT_CONFIG_TAP_DISABLED);

        if (libinput_device_config_accel_is_available(d)) {
                libinput_device_config_accel_set_profile(d, accel_profile);
                libinput_device_config_accel_set_speed(d, accel_speed);
        }
}

static void new_input_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_input_device *device = arg;

        (void)unused;

        /*
         * Every keyboard joins the group and inherits keymap and repeat
         * settings the moment it appears — the whole xset-reverts bug
         * class from X11 dissolves here.
         */
        if (WLR_INPUT_DEVICE_KEYBOARD == device->type) {
                struct wlr_keyboard *kb =
                        wlr_keyboard_from_input_device(device);

                wlr_keyboard_set_keymap(kb, keymap);
                wlr_keyboard_group_add_keyboard(kb_main->group, kb);
        } else if (WLR_INPUT_DEVICE_POINTER == device->type) {
                pointer_configure(device);
                wlr_cursor_attach_input_device(cursor, device);
        }
}

static void keyboard_init(void)
{
        struct xkb_context *context;

        context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (0 == context)
                die("xkb_context_new failed");

        /* NULL rules: layout comes from the XKB_DEFAULT_* environment */
        keymap = xkb_keymap_new_from_names(context, 0,
                                           XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (0 == keymap)
                die("xkb_keymap_new_from_names failed");

        xkb_context_unref(context);

        kb_main = keyboard_create();

        wlr_seat_set_keyboard(seat, &kb_main->group->keyboard);

        /*
         * The group keyboard exists and the compositor draws the
         * cursor whether or not hardware ever shows up, so both
         * capabilities are unconditional — headless included.
         */
        wlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_KEYBOARD |
                                                WL_SEAT_CAPABILITY_POINTER);
}

/*
 * DnD, dwl's shape: the serial gate lets only a live pointer press
 * open a drag; wlroots' pointer grab then owns enter/motion until the
 * drop. The icon (a tab thumbnail, a dragged file) joins the scene
 * under layer_drag, which process_motion keeps glued to the cursor.
 */
static void request_start_drag_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_seat_request_start_drag_event *event = arg;

        (void)unused;

        if (wlr_seat_validate_pointer_grab_serial(seat, event->origin,
                                                  event->serial))
                wlr_seat_start_pointer_drag(seat, event->drag,
                                            event->serial);
        else
                wlr_data_source_destroy(event->drag->source);
}

/*
 * The drop signal: the drag grab swallowed every enter on the way, so
 * hand pointer focus back to whatever the cursor is over now, and take
 * the grabbing hand with it. The icon's scene node minds itself.
 */
static void drag_destroy_handler(struct wl_listener *listener, void *arg)
{
        struct timespec now;

        (void)arg;

        clock_gettime(CLOCK_MONOTONIC, &now);

        wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");

        focus(current_client());
        process_motion((uint32_t)(now.tv_sec * 1000 +
                                  now.tv_nsec / 1000000));

        wl_list_remove(&listener->link);
}

static void start_drag_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_drag *drag = arg;

        (void)unused;

        /*
         * The grabbing hand for the duration; a drop target that sets
         * its own image (copy/move arrows) wins while hovered, as it
         * should. The listener is a re-armed static — one drag per
         * seat. An iconless drag still works; there is just nothing
         * to show.
         */
        wlr_cursor_set_xcursor(cursor, cursor_mgr, "grabbing");
        LISTEN(&drag->events.destroy, &drag_destroy_listener,
               drag_destroy_handler);

        if (drag->icon)
                wlr_scene_drag_icon_create(layer_drag, drag->icon);
}

/*
 * Selections travel client-to-client; the seat only brokers them.
 * Both requests are granted unconditionally, as everywhere else.
 */
static void request_selection_handler(struct wl_listener *unused, void *arg)
{
        struct wlr_seat_request_set_selection_event *event = arg;

        (void)unused;

        wlr_seat_set_selection(seat, event->source, event->serial);
}

static void request_primary_selection_handler(struct wl_listener *unused,
                                              void *arg)
{
        struct wlr_seat_request_set_primary_selection_event *event = arg;

        (void)unused;

        wlr_seat_set_primary_selection(seat, event->source, event->serial);
}

/**********************************************************************/
/* Colors                                                             */

/*
 * ~/.config/tyler/colors names config.h's colors, one per line:
 * "normal_bg #222222", alpha #rrggbbaa optional. The compositor reads
 * it at startup and again on SIGUSR1.
 */
static const char *const color_names[] = {
        [COLOR_NORMAL_BORDER] = "normal_border",
        [COLOR_NORMAL_BG]     = "normal_bg",
        [COLOR_NORMAL_FG]     = "normal_fg",
        [COLOR_SELECT_BORDER] = "select_border",
        [COLOR_SELECT_BG]     = "select_bg",
        [COLOR_SELECT_FG]     = "select_fg",
};

/* #rrggbb or #rrggbbaa and nothing after it; 0 if neither */
static int parse_hex(const char *s, float out[4])
{
        size_t n;
        unsigned long v;

        if ('#' != s[0])
                return 0;

        n = strspn(s + 1, "0123456789abcdefABCDEF");
        if ((6 != n && 8 != n) || s[1 + n])
                return 0;

        v = strtoul(s + 1, 0, 16);
        if (6 == n)
                v = v << 8 | 0xff;

        out[0] = (float)(v >> 24 & 0xff) / 255.0f;
        out[1] = (float)(v >> 16 & 0xff) / 255.0f;
        out[2] = (float)(v >> 8 & 0xff) / 255.0f;
        out[3] = (float)(v & 0xff) / 255.0f;

        return 1;
}

/*
 * Every load starts from config.h, so a name the file leaves out keeps
 * its compiled color, and no file at all is the compiled palette. A bad
 * line is logged and skipped, never fatal.
 */
static void palette_load(void)
{
        const char *home = getenv("HOME");
        char path[320], *line = 0;
        size_t cap = 0;
        int lineno = 0;
        FILE *f;

        memcpy(palette, colors, sizeof palette);

        snprintf(path, sizeof path, "%s/.config/tyler/colors",
                 home ? home : ".");

        f = fopen(path, "r");
        if (0 == f)
                return;

        while (0 < getline(&line, &cap, f)) {
                char name[32], value[32], extra;
                float rgba[4];
                size_t i;
                int n;

                ++lineno;

                n = sscanf(line, "%31s %31s %c", name, value, &extra);
                if (n <= 0 || '#' == name[0])
                        continue;

                for (i = 0; i < sizeof color_names / sizeof *color_names; ++i)
                        if (0 == strcmp(name, color_names[i]))
                                break;

                if (sizeof color_names / sizeof *color_names == i) {
                        wlr_log(WLR_ERROR, "colors: %s:%d: unknown color %s",
                                path, lineno, name);
                        continue;
                }

                if (2 != n || !parse_hex(value, rgba)) {
                        wlr_log(WLR_ERROR,
                                "colors: %s:%d: %s wants #rrggbb or #rrggbbaa",
                                path, lineno, name);
                        continue;
                }

                memcpy(palette[i], rgba, sizeof rgba);
        }

        free(line);
        fclose(f);
}

/* repaint what the old palette drew: borders, glows, bars, launcher */
static void palette_repaint(void)
{
        struct wlr_surface *focused = seat->keyboard_state.focused_surface;
        struct client *c;

        wl_list_for_each(c, &clients, link) {
                struct client *sw;

                for (sw = c; sw; sw = sw->swallowing) {
                        show_focus(sw, sw->toplevel->base->surface == focused);

                        if (sw->glow) {
                                float color[4];

                                glow_color(color);
                                wlr_scene_shadow_set_color(sw->glow, color);
                        }
                }
        }

        /* an open launcher draws in its screen's bar strip */
        drawbars();
}

/**********************************************************************/

/*
 * Session loss can destroy the backend inside wl_display_run(), before
 * fini(). In either order wlroots checks for listeners as soon as the
 * destroy signal returns, so detach them here.
 */
static void backend_destroy_handler(struct wl_listener *listener, void *arg)
{
        (void)arg;

        wl_list_remove(&new_input_listener.link);
        wl_list_remove(&new_output_listener.link);
        wl_list_remove(&listener->link);

        backend = 0;
        session = 0;
        wl_display_terminate(display);
}

static int terminate_handler(int signo, void *unused)
{
        (void)unused;

        wlr_log(WLR_INFO, "caught signal %d, terminating", signo);
        wl_display_terminate(display);

        return 0;
}

/*
 * The renderer's lost signal means the GPU was reset under us. wlroots'
 * advice is to build a new renderer, but every texture in the scene,
 * the bars, the cursor theme and each output's render state hang off
 * this one, and rebuilding all of that is a second compositor. Without
 * this handler the session runs blind on a dead GL context -- one
 * GL_CONTEXT_LOST line per frame, input still working, nothing drawn --
 * until someone finds the quit binding, and the shim then records
 * exit=0 as if nothing had happened (armok, 2026-09-20). Exit instead,
 * under a named reason, so the shim's exit line says what went wrong.
 */
static void renderer_lost_handler(struct wl_listener *unused, void *arg)
{
        (void)unused;
        (void)arg;

        wlr_log(WLR_ERROR, "renderer lost (GPU reset), exiting");
        renderer_lost = 1;
        wl_display_terminate(display);
}

static int reap_handler(int signo, void *unused)
{
        (void)signo;
        (void)unused;

        while (0 < waitpid(-1, 0, WNOHANG))
                ;

        return 0;
}

/*
 * The status feeder: the compositor's child, one line of stdout per
 * bar update — the xprop/root-WM_NAME transport is dead on Wayland,
 * the feeder script lives on.
 */
static int status_handler(int fd, uint32_t mask, void *unused)
{
        /*
         * Reads are not records: any line-producing feeder is promised
         * to work, and a line may arrive split across reads. The
         * accumulator carries the partial tail; only a complete line
         * ever reaches the bar, newest one wins.
         */
        static char acc[512];
        static size_t fill;

        char *nl, *line;
        ssize_t n;

        (void)unused;

        if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
                wl_event_source_remove(status_source);
                status_source = 0;
                status_pid = 0; /* the feeder died on its own */
                close(fd);

                return 0;
        }

        n = read(fd, acc + fill, sizeof acc - 1 - fill);
        if (n <= 0)
                return 0;

        fill += (size_t)n;
        acc[fill] = 0;

        nl = strrchr(acc, '\n');
        if (0 == nl) {
                /* no complete line yet; a runaway one is dropped */
                if (sizeof acc - 1 == fill)
                        fill = 0;

                return 0;
        }

        *nl = 0;
        line = strrchr(acc, '\n');
        line = line ? line + 1 : acc;

        /* a line longer than the bar's field truncates, deliberately */
        snprintf(status, sizeof status, "%.*s",
                 (int)sizeof status - 1, line);

        fill -= (size_t)(nl + 1 - acc);
        memmove(acc, nl + 1, fill);

        drawbars();

        return 0;
}

static void status_spawn(void)
{
        int fds[2];

        if (0 == statuscmd[0] || pipe(fds) < 0)
                return;

        /*
         * Neither end may leak into spawned applications: an inherited
         * read end keeps the feeder from ever seeing EPIPE after a
         * compositor crash — it blocks on a full pipe instead. dup2
         * below clears the flag on the feeder's own stdout.
         */
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);

        status_pid = fork();
        if (0 == status_pid) {
                dup2(fds[1], STDOUT_FILENO);
                close(fds[0]);
                close(fds[1]);
                setsid();
                unblock_signals();

                execvp(statuscmd[0], (char *const *)statuscmd);
                exit(1);
        }

        close(fds[1]);

        status_fd = fds[0];
        status_source = wl_event_loop_add_fd(event_loop, fds[0],
                                             WL_EVENT_READABLE,
                                             status_handler, 0);
}

/*
 * A new feeder reads its own colors at startup. The old pipe comes off
 * the loop before the new one goes on: its hangup would reach
 * status_handler, which takes down whatever source is current. The bar
 * keeps the last line until the new feeder prints its first.
 */
static void status_restart(void)
{
        if (0 < status_pid)
                kill(-status_pid, SIGTERM);
        status_pid = 0;

        if (status_source) {
                wl_event_source_remove(status_source);
                close(status_fd);
                status_source = 0;
        }

        status_spawn();
}

/*
 * SIGUSR1 rereads the colors file, repaints and restarts the feeder.
 * Not SIGHUP: a hangup of the login VT keeps its meaning.
 */
static int reload_handler(int signo, void *unused)
{
        (void)unused;

        wlr_log(WLR_INFO, "caught signal %d, reloading the colors", signo);

        palette_load();
        palette_repaint();
        status_restart();

        return 0;
}

static void init(void)
{
        display = wl_display_create();
        if (0 == display)
                die("wl_display_create failed");

        event_loop = wl_display_get_event_loop(display);

        signal_sources[0] = wl_event_loop_add_signal(
                event_loop, SIGINT, terminate_handler, 0);
        signal_sources[1] = wl_event_loop_add_signal(
                event_loop, SIGTERM, terminate_handler, 0);
        signal_sources[2] = wl_event_loop_add_signal(
                event_loop, SIGCHLD, reap_handler, 0);
        signal_sources[3] = wl_event_loop_add_signal(
                event_loop, SIGUSR1, reload_handler, 0);

        backend = wlr_backend_autocreate(event_loop, &session);
        if (0 == backend)
                die("wlr_backend_autocreate failed");

        /* after the backend: the session it may have opened gates the LED */
        kbd_backlight_init();

        renderer = fx_renderer_create(backend);
        if (0 == renderer)
                die("fx_renderer_create failed");
        LISTEN(&renderer->events.lost, &renderer_lost_listener,
               renderer_lost_handler);

        /* without this, no buffer-bearing client can attach */
        if (!wlr_renderer_init_wl_shm(renderer, display))
                die("wlr_renderer_init_wl_shm failed");

        allocator = wlr_allocator_autocreate(backend, renderer);
        if (0 == allocator)
                die("wlr_allocator_autocreate failed");

        wlr_compositor_create(display, 6, renderer);
        wlr_subcompositor_create(display);
        wlr_data_device_manager_create(display);
        wlr_primary_selection_v1_device_manager_create(display);

        /*
         * Both scale protocols, zero handlers — the scene renders
         * viewports natively. Chrome is the reason: its fractional
         * device-scale path attaches odd-sized buffers under an
         * integer wl_surface scale (a protocol violation that killed
         * it on map) unless wp_viewporter is there to express the
         * true size.
         */
        wlr_viewporter_create(display);
        wlr_fractional_scale_manager_v1_create(display, 1);

        scene = wlr_scene_create();
        if (0 == scene)
                die("wlr_scene_create failed");

        /*
         * Without linux-dmabuf every client is shm-only: Mesa and
         * NVIDIA alike give up on the Wayland EGL platform and Firefox
         * lands on llvmpipe. Advertise it whenever the renderer can
         * import a dma-buf, plus legacy wl_drm for the clients that
         * still look for it; the scene owns the per-surface feedback.
         */
        if (wlr_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DMABUF)) {
                wlr_drm_create(display, renderer);
                wlr_scene_set_linux_dmabuf_v1(
                        scene,
                        wlr_linux_dmabuf_v1_create_with_renderer(
                                display, 5, renderer));
        }

        layer_tile = wlr_scene_tree_create(&scene->tree);
        layer_float = wlr_scene_tree_create(&scene->tree);
        layer_bar = wlr_scene_tree_create(&scene->tree);
        layer_fs = wlr_scene_tree_create(&scene->tree);
        layer_drag = wlr_scene_tree_create(&scene->tree);

        if (!fcft_init(FCFT_LOG_COLORIZE_NEVER, 0, FCFT_LOG_CLASS_ERROR))
                die("fcft_init failed");

        font = fcft_from_name(1, &fontname, 0);
        if (0 == font)
                die("fcft_from_name failed");

        /* before the first bar and the first border are drawn */
        palette_load();

        status_spawn();

        output_layout = wlr_output_layout_create(display);
        scene_layout = wlr_scene_attach_output_layout(scene, output_layout);

        /*
         * Publish that layout to clients. Without this the row packed
         * by layout_arrange is ours alone: every wl_output still
         * advertises position 0,0, so a client is told the screens sit
         * on top of one another. Moving windows between them is
         * unaffected -- that is our geometry, not theirs -- but a
         * client cannot tell the outputs apart, which bites hardest
         * where they differ, as a 252 DPI panel does beside a 163 DPI
         * monitor.
         */
        wlr_xdg_output_manager_v1_create(display, output_layout);

        wl_list_init(&screens);
        wl_list_init(&clients);
        wl_list_init(&fstack);

        LISTEN(&output_layout->events.change, &layout_change_listener,
               layout_change_handler);
        LISTEN(&backend->events.destroy, &backend_destroy_listener,
               backend_destroy_handler);
        LISTEN(&backend->events.new_output, &new_output_listener,
               new_output_handler);

        xdg_shell = wlr_xdg_shell_create(display, 6);

        LISTEN(&xdg_shell->events.new_toplevel, &new_toplevel_listener,
               new_toplevel_handler);
        LISTEN(&xdg_shell->events.new_popup, &new_popup_listener,
               new_popup_handler);

        /* both decoration protocols: ours is the only chrome */
        wlr_server_decoration_manager_set_default_mode(
                wlr_server_decoration_manager_create(display),
                WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
        LISTEN(&wlr_xdg_decoration_manager_v1_create(display)
                        ->events.new_toplevel_decoration,
               &new_decoration_listener, new_decoration_handler);

        LISTEN(&wlr_xdg_activation_v1_create(display)->events
                        .request_activate,
               &request_activate_listener, request_activate_handler);
        LISTEN(&wlr_xdg_system_bell_v1_create(display, 1)->events.ring,
               &bell_ring_listener, bell_ring_handler);

        seat = wlr_seat_create(display, "seat0");
        if (0 == seat)
                die("wlr_seat_create failed");

        LISTEN(&seat->events.request_start_drag,
               &request_start_drag_listener, request_start_drag_handler);
        LISTEN(&seat->events.start_drag, &start_drag_listener,
               start_drag_handler);
        LISTEN(&seat->events.request_set_selection,
               &request_selection_listener, request_selection_handler);
        LISTEN(&seat->events.request_set_primary_selection,
               &request_primary_selection_listener,
               request_primary_selection_handler);

        LISTEN(&backend->events.new_input, &new_input_listener,
               new_input_handler);

        vkbd_mgr = wlr_virtual_keyboard_manager_v1_create(display);
        LISTEN(&vkbd_mgr->events.new_virtual_keyboard, &new_vkbd_listener,
               new_vkbd_handler);

        pointer_constraints = wlr_pointer_constraints_v1_create(display);
        if (0 == pointer_constraints)
                die("wlr_pointer_constraints_v1_create failed");
        LISTEN(&pointer_constraints->events.new_constraint,
               &new_constraint_listener, new_constraint_handler);

        relative_pointer_mgr = wlr_relative_pointer_manager_v1_create(display);
        if (0 == relative_pointer_mgr)
                die("wlr_relative_pointer_manager_v1_create failed");

        keyboard_init();
        cursor_init();
}

static void run(void)
{
        const char *socket = wl_display_add_socket_auto(display);

        if (0 == socket)
                die("wl_display_add_socket_auto failed");

        if (!wlr_backend_start(backend))
                die("wlr_backend_start failed");

        setenv("WAYLAND_DISPLAY", socket, 1);
        wlr_log(WLR_INFO, "running on %s", socket);

        wl_display_run(display);
        if (0 == backend)
                wlr_log(WLR_INFO, "backend destroyed, exiting");
}

static void fini(void)
{
        /*
         * The feeder outlives the display on its own (setsid; it only
         * dies on SIGPIPE at its next write) and anything holding our
         * stderr keeps the shim's tee waiting for EOF — the lingering
         * process the first ride's exit left behind. Kill its whole
         * group, by saved PID only, never by name.
         */
        if (0 < status_pid)
                kill(-status_pid, SIGTERM);

        wl_display_destroy_clients(display);

        wl_list_remove(&layout_change_listener.link);
        wl_list_remove(&new_toplevel_listener.link);
        wl_list_remove(&new_decoration_listener.link);
        wl_list_remove(&new_popup_listener.link);
        wl_list_remove(&new_vkbd_listener.link);
        wl_list_remove(&new_vptr_listener.link);
        wl_list_remove(&new_constraint_listener.link);
        wl_list_remove(&cursor_motion_listener.link);
        wl_list_remove(&cursor_motion_absolute_listener.link);
        wl_list_remove(&cursor_button_listener.link);
        wl_list_remove(&cursor_axis_listener.link);
        wl_list_remove(&cursor_frame_listener.link);
        wl_list_remove(&request_cursor_listener.link);
        wl_list_remove(&request_start_drag_listener.link);
        wl_list_remove(&start_drag_listener.link);
        wl_list_remove(&request_selection_listener.link);
        wl_list_remove(&request_primary_selection_listener.link);
        wl_list_remove(&request_activate_listener.link);
        wl_list_remove(&bell_ring_listener.link);
        wl_list_remove(&renderer_lost_listener.link);

        kbd_backlight_fini();
        keyboard_destroy(kb_main);
        xkb_keymap_unref(keymap);

        if (status_source)
                wl_event_source_remove(status_source);

        for (size_t i = 0; i < sizeof signal_sources / sizeof *signal_sources;
             ++i)
                wl_event_source_remove(signal_sources[i]);

        /*
         * Reverse order, with one local constraint on top of tinywl's
         * recipe: the backend goes before the scene, because output
         * death runs our handlers and they touch scene state (bars);
         * the scene goes before the renderer, whose buffers it holds.
         * Exit would mask the leaks; the sanitizer does not.
         *
         * The font is scene state too, by the same argument, and so it
         * outlives all of them. wlr_backend_destroy emits destroy on
         * every output; output_destroy_handler repacks the layout and
         * arranges the SURVIVING screen, and drawing that screen's bar
         * rasterizes glyphs. Tearing the font down first left that path
         * calling into a dead fcft -- a segfault on every clean quit
         * with two or more outputs up, and none with one, because the
         * last output leaves a null survivor and arrange() returns on
         * it. The comment above already made this argument; it simply
         * did not carry it as far as the font.
         */
        if (backend)
                wlr_backend_destroy(backend);
        wlr_scene_node_destroy(&scene->tree.node);
        wlr_cursor_destroy(cursor);
        wlr_xcursor_manager_destroy(cursor_mgr);
        wlr_allocator_destroy(allocator);
        wlr_renderer_destroy(renderer);

        fcft_destroy(font);
        fcft_fini();

        wl_display_destroy(display);
}

int main(void)
{
        wlr_log_init(WLR_INFO, 0);

        init();
        run();
        fini();

        return renderer_lost ? EXIT_FAILURE : EXIT_SUCCESS;
}
