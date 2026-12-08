/* -*- mode: c; -*- */

/*
 * Popup lifetime oracle: exercises pointer focus when a popup's
 * xdg_popup/xdg_surface dies before its wl_surface, while a button is
 * held, and when the parent toplevel unmaps underneath an active popup.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

struct window {
        struct wl_surface *surface;
        struct xdg_surface *xdg;
        struct xdg_toplevel *top;
        int width, height;
        int configured;
};

struct popup {
        struct wl_surface *surface;
        struct xdg_surface *xdg;
        struct xdg_popup *pop;
        int width, height;
        int configured;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm;
static struct zwlr_virtual_pointer_manager_v1 *pm;
static struct zwlr_virtual_pointer_v1 *vp;
static struct wl_pointer *pointer;
static struct wl_surface *pointed;
static uint32_t vtime = 1;

static void require(int ok, const char *message)
{
        if (!ok) {
                fprintf(stderr, "popup oracle: %s\n", message);
                exit(1);
        }
}

static void settle(void)
{
        int i;

        for (i = 0; i < 10; ++i) {
                require(wl_display_roundtrip(display) >= 0, "connection lost");
                usleep(10000);
        }
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
        (void)data;
        wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void attach_buffer(struct wl_surface *surface, int width, int height,
                          uint32_t color)
{
        int size = width * height * 4;
        int fd = memfd_create("popup-oracle", MFD_CLOEXEC);
        struct wl_shm_pool *pool;
        struct wl_buffer *buffer;
        uint32_t *pixels;
        int i;

        require(fd >= 0 && ftruncate(fd, size) == 0, "shm allocation");
        pixels = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        require(pixels != MAP_FAILED, "shm mapping");
        for (i = 0; i < size / 4; ++i)
                pixels[i] = color;
        pool = wl_shm_create_pool(shm, fd, size);
        buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4,
                                           WL_SHM_FORMAT_XRGB8888);
        wl_buffer_add_listener(buffer, &buffer_listener, 0);
        wl_shm_pool_destroy(pool);
        munmap(pixels, size);
        close(fd);
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, height);
        wl_surface_commit(surface);
}

static void win_xdg_configure(void *data, struct xdg_surface *xdg,
                              uint32_t serial)
{
        struct window *w = data;

        xdg_surface_ack_configure(xdg, serial);
        attach_buffer(w->surface, w->width, w->height, 0xff304050);
        w->configured = 1;
}

static const struct xdg_surface_listener win_xdg_listener = {
        win_xdg_configure
};

static void top_configure(void *data, struct xdg_toplevel *top,
                          int32_t width, int32_t height,
                          struct wl_array *states)
{
        struct window *w = data;

        (void)top;
        (void)states;
        if (width > 0 && height > 0) {
                w->width = width;
                w->height = height;
        }
}

static void top_close(void *data, struct xdg_toplevel *top)
{
        (void)data;
        (void)top;
}

static const struct xdg_toplevel_listener top_listener = {
        .configure = top_configure,
        .close = top_close,
};

static void pop_xdg_configure(void *data, struct xdg_surface *xdg,
                              uint32_t serial)
{
        struct popup *p = data;

        xdg_surface_ack_configure(xdg, serial);
        attach_buffer(p->surface, p->width, p->height, 0xff6080a0);
        p->configured = 1;
}

static const struct xdg_surface_listener pop_xdg_listener = {
        pop_xdg_configure
};

static void pop_configure(void *data, struct xdg_popup *pop,
                          int32_t x, int32_t y,
                          int32_t width, int32_t height)
{
        struct popup *p = data;

        (void)pop;
        (void)x;
        (void)y;
        if (width > 0 && height > 0) {
                p->width = width;
                p->height = height;
        }
}

static void pop_done(void *data, struct xdg_popup *pop)
{
        (void)data;
        (void)pop;
}

static const struct xdg_popup_listener pop_listener = {
        .configure = pop_configure,
        .popup_done = pop_done,
};

static void pointer_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx,
                          wl_fixed_t sy)
{
        (void)data;
        (void)ptr;
        (void)serial;
        (void)sx;
        (void)sy;
        pointed = surface;
}

static void pointer_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                          struct wl_surface *surface)
{
        (void)data;
        (void)ptr;
        (void)serial;
        if (pointed == surface)
                pointed = 0;
}

static void pointer_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy)
{
        (void)data;
        (void)ptr;
        (void)time;
        (void)sx;
        (void)sy;
}

static void pointer_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state)
{
        (void)data;
        (void)ptr;
        (void)serial;
        (void)time;
        (void)button;
        (void)state;
}

static void pointer_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                         uint32_t axis, wl_fixed_t value)
{
        (void)data;
        (void)ptr;
        (void)time;
        (void)axis;
        (void)value;
}

static void pointer_frame(void *data, struct wl_pointer *ptr)
{
        (void)data;
        (void)ptr;
}

static const struct wl_pointer_listener pointer_listener = {
        .enter = pointer_enter,
        .leave = pointer_leave,
        .motion = pointer_motion,
        .button = pointer_button,
        .axis = pointer_axis,
        .frame = pointer_frame,
};

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{
        (void)data;
        if ((caps & WL_SEAT_CAPABILITY_POINTER) && 0 == pointer) {
                pointer = wl_seat_get_pointer(s);
                wl_pointer_add_listener(pointer, &pointer_listener, 0);
        }
}

static void seat_name(void *data, struct wl_seat *s, const char *name)
{
        (void)data;
        (void)s;
        (void)name;
}

static const struct wl_seat_listener seat_listener = {
        seat_capabilities, seat_name
};

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
        (void)data;
        xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void registry_global(void *data, struct wl_registry *reg,
                            uint32_t name, const char *iface, uint32_t ver)
{
        (void)data;
        (void)ver;
        if (0 == strcmp(iface, wl_compositor_interface.name))
                compositor = wl_registry_bind(reg, name,
                                              &wl_compositor_interface, 4);
        else if (0 == strcmp(iface, wl_shm_interface.name))
                shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        else if (0 == strcmp(iface, wl_seat_interface.name)) {
                seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
                wl_seat_add_listener(seat, &seat_listener, 0);
        } else if (0 == strcmp(iface, xdg_wm_base_interface.name)) {
                wm = wl_registry_bind(reg, name, &xdg_wm_base_interface, 2);
                xdg_wm_base_add_listener(wm, &wm_listener, 0);
        } else if (0 == strcmp(iface,
                               zwlr_virtual_pointer_manager_v1_interface.name))
                pm = wl_registry_bind(
                        reg, name,
                        &zwlr_virtual_pointer_manager_v1_interface, 1);
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
        (void)data;
        (void)reg;
        (void)name;
}

static const struct wl_registry_listener registry_listener = {
        registry_global, registry_remove
};

static void move_to(uint32_t x, uint32_t y)
{
        zwlr_virtual_pointer_v1_motion_absolute(vp, vtime += 10, x, y,
                                                1280, 720);
        zwlr_virtual_pointer_v1_frame(vp);
        settle();
}

static void button(uint32_t state)
{
        zwlr_virtual_pointer_v1_button(vp, vtime += 10, BTN_LEFT, state);
        zwlr_virtual_pointer_v1_frame(vp);
        settle();
}

static void open_window(struct window *w, const char *title)
{
        memset(w, 0, sizeof *w);
        w->width = 400;
        w->height = 400;
        w->surface = wl_compositor_create_surface(compositor);
        w->xdg = xdg_wm_base_get_xdg_surface(wm, w->surface);
        xdg_surface_add_listener(w->xdg, &win_xdg_listener, w);
        w->top = xdg_surface_get_toplevel(w->xdg);
        xdg_toplevel_add_listener(w->top, &top_listener, w);
        xdg_toplevel_set_title(w->top, title);
        wl_surface_commit(w->surface);
        settle();
        require(w->configured, "window configured");
}

static void open_popup(struct popup *p, struct xdg_surface *parent,
                       int x, int y, int width, int height)
{
        struct xdg_positioner *pos;

        memset(p, 0, sizeof *p);
        p->width = width;
        p->height = height;
        pos = xdg_wm_base_create_positioner(wm);
        xdg_positioner_set_size(pos, width, height);
        xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);

        p->surface = wl_compositor_create_surface(compositor);
        p->xdg = xdg_wm_base_get_xdg_surface(wm, p->surface);
        xdg_surface_add_listener(p->xdg, &pop_xdg_listener, p);
        p->pop = xdg_surface_get_popup(p->xdg, parent, pos);
        xdg_popup_add_listener(p->pop, &pop_listener, p);
        xdg_positioner_destroy(pos);
        wl_surface_commit(p->surface);
        settle();
        require(p->configured, "popup configured");
}

int main(void)
{
        struct wl_registry *reg;
        struct window a, b;
        struct popup p1, p2, p3;

        display = wl_display_connect(0);
        require(0 != display, "wl_display_connect");

        reg = wl_display_get_registry(display);
        wl_registry_add_listener(reg, &registry_listener, 0);
        wl_display_roundtrip(display);
        wl_display_roundtrip(display);

        require(compositor && shm && seat && wm && pm && pointer,
                "required globals");

        vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(pm, seat);
        require(0 != vp, "virtual pointer");

        open_window(&a, "popup-host-a");

        /*
         * Case 1: destroy xdg_popup and xdg_surface while keeping the
         * wl_surface alive (GTK/GDK dismissal order), then move the
         * pointer back onto the host window.
         */
        open_popup(&p1, a.xdg, 120, 120, 200, 200);
        move_to(220, 220);
        require(pointed == p1.surface, "pointer enters popup 1");

        xdg_popup_destroy(p1.pop);
        xdg_surface_destroy(p1.xdg);
        settle();

        move_to(640, 400);
        require(pointed == a.surface, "pointer returns to host after popup 1");
        wl_surface_destroy(p1.surface);
        printf("ok: popup destroyed before wl_surface\n");
        fflush(stdout);

        /*
         * Case 2: same dismissal while a pointer button is held, hitting
         * process_motion()'s implicit-grab path on the stale surface.
         */
        open_popup(&p2, a.xdg, 120, 120, 200, 200);
        move_to(220, 220);
        require(pointed == p2.surface, "pointer enters popup 2");
        button(WL_POINTER_BUTTON_STATE_PRESSED);

        xdg_popup_destroy(p2.pop);
        xdg_surface_destroy(p2.xdg);
        settle();

        move_to(640, 400);
        button(WL_POINTER_BUTTON_STATE_RELEASED);
        move_to(650, 400);
        require(pointed == a.surface, "pointer survives implicit grab on dead popup");
        wl_surface_destroy(p2.surface);
        printf("ok: popup destroyed under held button\n");
        fflush(stdout);

        /*
         * Case 3: parent toplevel unmaps while the pointer sits on its
         * popup. unmap_handler() destroys c->scene (and the popup's
         * scene tree) before popup_destroy_handler() runs, then calls
         * focus() -> refresh_pointer().
         */
        open_window(&b, "popup-host-b");
        open_popup(&p3, b.xdg, 80, 80, 200, 200);
        move_to(180, 180);
        require(pointed == p3.surface, "pointer enters popup 3");

        wl_surface_attach(b.surface, 0, 0, 0);
        wl_surface_commit(b.surface);
        settle();

        move_to(640, 400);
        require(pointed == a.surface,
                "pointer moves to surviving window after parent unmap");
        printf("ok: parent unmapped beneath active popup\n");
        fflush(stdout);

        xdg_popup_destroy(p3.pop);
        xdg_surface_destroy(p3.xdg);
        wl_surface_destroy(p3.surface);
        xdg_toplevel_destroy(a.top);
        xdg_surface_destroy(a.xdg);
        wl_surface_destroy(a.surface);
        xdg_toplevel_destroy(b.top);
        xdg_surface_destroy(b.xdg);
        wl_surface_destroy(b.surface);
        zwlr_virtual_pointer_v1_destroy(vp);
        wl_pointer_destroy(pointer);
        wl_display_roundtrip(display);
        wl_display_disconnect(display);
        return 0;
}
