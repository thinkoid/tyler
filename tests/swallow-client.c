/* -*- mode: c; -*- */

/*
 * Window swallowing oracle. Two headless outputs, real forked Wayland
 * client processes (so /proc/<pid>/stat carries real ancestry) and
 * virtual keyboard input. No part of this client is installed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define MAX_WORKERS 16

struct worker_state {
        int w, h, full, focused;
};

static char ctl_path[100];
static int ctl_listen = -1;
static int worker_fds[MAX_WORKERS];

/* Controller-side virtual keyboard connection. */
static struct wl_display *vk_display;
static struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
static struct zwp_virtual_keyboard_v1 *vk;
static struct xkb_state *vk_xkb;
static unsigned vk_ticks;

static void die(const char *msg)
{
        fprintf(stderr, "swallow oracle: %s\n", msg);
        exit(1);
}

static void require(int ok, const char *msg)
{
        if (!ok)
                die(msg);
}

static void write_all(int fd, const char *s)
{
        size_t len = strlen(s), off = 0;

        while (off < len) {
                ssize_t n = write(fd, s + off, len - off);

                require(n > 0, "control socket write failed");
                off += (size_t)n;
        }
}

static int read_line(int fd, char *buf, size_t cap)
{
        size_t n = 0;

        while (n + 1 < cap) {
                char c;
                ssize_t r = read(fd, &c, 1);

                if (r < 0 && EINTR == errno)
                        continue;
                if (r <= 0)
                        return 0;
                if ('\n' == c)
                        break;
                buf[n++] = c;
        }
        buf[n] = 0;
        return 1;
}

/**********************************************************************/
/* Worker process: one independent Wayland client with its own PID    */

struct client_ctx {
        struct wl_display *display;
        struct wl_compositor *compositor;
        struct wl_shm *shm;
        struct wl_seat *seat;
        struct wl_keyboard *keyboard;
        struct xdg_wm_base *wm;
        struct wl_surface *surface;
        struct xdg_surface *xdg;
        struct xdg_toplevel *top;
        int w, h, full, focused, configured;
        int fixed_w, fixed_h;
};

static void buf_release(void *data, struct wl_buffer *buffer)
{
        (void)data;
        wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buf_listener = { buf_release };

static void xdg_surface_configure(void *data, struct xdg_surface *xdg,
                                  uint32_t serial)
{
        struct client_ctx *c = data;
        int w = c->w > 0 ? c->w : (c->fixed_w > 0 ? c->fixed_w : 320);
        int h = c->h > 0 ? c->h : (c->fixed_h > 0 ? c->fixed_h : 240);
        int size = w * h * 4;
        int fd = memfd_create("swallow-oracle", MFD_CLOEXEC);
        struct wl_shm_pool *pool;
        struct wl_buffer *buffer;
        uint32_t *px;

        require(fd >= 0 && 0 == ftruncate(fd, size), "shm allocation");
        px = mmap(0, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        require(MAP_FAILED != px, "shm mapping");
        memset(px, 0x44, (size_t)size);
        munmap(px, (size_t)size);

        pool = wl_shm_create_pool(c->shm, fd, size);
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
                                           WL_SHM_FORMAT_XRGB8888);
        wl_buffer_add_listener(buffer, &buf_listener, 0);
        wl_shm_pool_destroy(pool);
        close(fd);

        xdg_surface_ack_configure(xdg, serial);
        wl_surface_attach(c->surface, buffer, 0, 0);
        wl_surface_damage_buffer(c->surface, 0, 0, w, h);
        wl_surface_commit(c->surface);
        c->configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
        xdg_surface_configure
};

static void top_configure(void *data, struct xdg_toplevel *top,
                          int32_t w, int32_t h, struct wl_array *states)
{
        struct client_ctx *c = data;
        uint32_t *s;

        (void)top;
        c->full = 0;
        wl_array_for_each(s, states)
                if (XDG_TOPLEVEL_STATE_FULLSCREEN == *s)
                        c->full = 1;
        if (w > 0)
                c->w = w;
        if (h > 0)
                c->h = h;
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

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
        (void)data;
        xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd,
                      uint32_t s)
{
        (void)d;
        (void)k;
        (void)f;
        (void)s;
        close(fd);
}

static void kb_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                     struct wl_surface *surface, struct wl_array *keys)
{
        struct client_ctx *c = data;

        (void)k;
        (void)serial;
        (void)keys;
        c->focused = (surface == c->surface);
}

static void kb_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                     struct wl_surface *surface)
{
        struct client_ctx *c = data;

        (void)k;
        (void)serial;
        if (surface == c->surface)
                c->focused = 0;
}

static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t,
                   uint32_t key, uint32_t st)
{
        (void)d;
        (void)k;
        (void)s;
        (void)t;
        (void)key;
        (void)st;
}

static void kb_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep,
                    uint32_t lat, uint32_t loc, uint32_t grp)
{
        (void)d;
        (void)k;
        (void)s;
        (void)dep;
        (void)lat;
        (void)loc;
        (void)grp;
}

static void kb_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t del)
{
        (void)d;
        (void)k;
        (void)r;
        (void)del;
}

static const struct wl_keyboard_listener kb_listener = {
        kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
        struct client_ctx *c = data;

        if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && 0 == c->keyboard) {
                c->keyboard = wl_seat_get_keyboard(seat);
                wl_keyboard_add_listener(c->keyboard, &kb_listener, c);
        }
}

static void seat_name(void *d, struct wl_seat *s, const char *name)
{
        (void)d;
        (void)s;
        (void)name;
}

static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

static void worker_global(void *data, struct wl_registry *reg, uint32_t name,
                          const char *iface, uint32_t ver)
{
        struct client_ctx *c = data;

        (void)ver;
        if (0 == strcmp(iface, wl_compositor_interface.name))
                c->compositor = wl_registry_bind(reg, name,
                                                 &wl_compositor_interface, 4);
        else if (0 == strcmp(iface, wl_shm_interface.name))
                c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        else if (0 == strcmp(iface, xdg_wm_base_interface.name)) {
                c->wm = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
                xdg_wm_base_add_listener(c->wm, &wm_listener, c);
        } else if (0 == strcmp(iface, wl_seat_interface.name)) {
                c->seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
                wl_seat_add_listener(c->seat, &seat_listener, c);
        }
}

static void global_remove(void *d, struct wl_registry *r, uint32_t n)
{
        (void)d;
        (void)r;
        (void)n;
}

static const struct wl_registry_listener worker_reg_listener = {
        worker_global, global_remove
};

static int connect_ctl(void)
{
        struct sockaddr_un addr;
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

        require(fd >= 0, "worker socket failed");
        memset(&addr, 0, sizeof addr);
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof addr.sun_path, "%s", ctl_path);
        require(0 == connect(fd, (struct sockaddr *)&addr, sizeof addr),
                "worker connect failed");
        return fd;
}

static void run_worker(int id, const char *app_id, int fixed, int req_fs)
{
        struct client_ctx c;
        struct wl_registry *reg;
        int ctl_fd, wl_fd;
        char line[256];
        char next_app[64];

again:
        memset(&c, 0, sizeof c);
        if (fixed) {
                c.fixed_w = 300;
                c.fixed_h = 200;
        }

        c.display = wl_display_connect(0);
        require(0 != c.display, "worker wl_display_connect failed");

        reg = wl_display_get_registry(c.display);
        wl_registry_add_listener(reg, &worker_reg_listener, &c);
        wl_display_roundtrip(c.display);
        wl_display_roundtrip(c.display);
        require(c.compositor && c.shm && c.wm && c.seat,
                "worker missing globals");

        c.surface = wl_compositor_create_surface(c.compositor);
        c.xdg = xdg_wm_base_get_xdg_surface(c.wm, c.surface);
        xdg_surface_add_listener(c.xdg, &xdg_surface_listener, &c);
        c.top = xdg_surface_get_toplevel(c.xdg);
        xdg_toplevel_add_listener(c.top, &top_listener, &c);
        xdg_toplevel_set_app_id(c.top, app_id);
        xdg_toplevel_set_title(c.top, app_id);

        if (fixed) {
                xdg_toplevel_set_min_size(c.top, c.fixed_w, c.fixed_h);
                xdg_toplevel_set_max_size(c.top, c.fixed_w, c.fixed_h);
        }
        if (req_fs)
                xdg_toplevel_set_fullscreen(c.top, 0);

        wl_surface_commit(c.surface);

        while (!c.configured)
                require(wl_display_dispatch(c.display) >= 0,
                        "worker initial dispatch failed");
        wl_display_roundtrip(c.display);

        ctl_fd = connect_ctl();
        snprintf(line, sizeof line, "HELLO %d\n", id);
        write_all(ctl_fd, line);

        wl_fd = wl_display_get_fd(c.display);

        for (;;) {
                struct pollfd pfds[2] = {
                        { .fd = wl_fd,  .events = POLLIN },
                        { .fd = ctl_fd, .events = POLLIN },
                };

                while (wl_display_prepare_read(c.display) != 0)
                        wl_display_dispatch_pending(c.display);
                wl_display_flush(c.display);

                if (poll(pfds, 2, -1) < 0) {
                        wl_display_cancel_read(c.display);
                        if (EINTR == errno)
                                continue;
                        break;
                }

                if (pfds[0].revents & POLLIN)
                        wl_display_read_events(c.display);
                else
                        wl_display_cancel_read(c.display);

                if (wl_display_dispatch_pending(c.display) < 0)
                        break;

                if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                        if (!read_line(ctl_fd, line, sizeof line))
                                break;

                        if (0 == strcmp(line, "QUERY")) {
                                wl_display_roundtrip(c.display);
                                snprintf(line, sizeof line,
                                         "STATE %d %d %d %d\n",
                                         c.w, c.h, c.full, c.focused);
                                write_all(ctl_fd, line);
                        } else if (0 == strncmp(line, "FORK ", 5)) {
                                int cid, cfix, cfs, hops;
                                pid_t p;

                                require(5 == sscanf(line + 5,
                                                    "%d %63s %d %d %d",
                                                    &cid, next_app, &cfix, &cfs,
                                                    &hops),
                                        "bad FORK command");

                                p = fork();
                                require(p >= 0, "worker fork failed");
                                if (0 == p) {
                                        /*
                                         * Drop inherited fds from the parent
                                         * worker so the child has its own
                                         * independent Wayland socket and PID.
                                         */
                                        close(ctl_fd);
                                        close(wl_fd);

                                        while (hops-- > 0) {
                                                pid_t mid = fork();

                                                require(mid >= 0,
                                                        "hop fork failed");
                                                if (mid > 0) {
                                                        waitpid(mid, 0, 0);
                                                        _exit(0);
                                                }
                                        }
                                        id = cid;
                                        app_id = next_app;
                                        fixed = cfix;
                                        req_fs = cfs;
                                        goto again;
                                }
                                write_all(ctl_fd, "FORKED\n");
                        } else if (0 == strcmp(line, "HOLD")) {
                                /* Stay mapped until the compositor disconnects. */
                                write_all(ctl_fd, "HELD\n");
                                close(ctl_fd);
                                while (wl_display_dispatch(c.display) >= 0)
                                        ;
                                wl_display_disconnect(c.display);
                                _exit(0);
                        } else if (0 == strcmp(line, "CLOSE")) {
                                break;
                        }
                }
        }

        /* Reap any already-exited direct children without blocking. */
        while (waitpid(-1, 0, WNOHANG) > 0)
                ;

        xdg_toplevel_destroy(c.top);
        xdg_surface_destroy(c.xdg);
        wl_surface_destroy(c.surface);
        wl_display_roundtrip(c.display);
        wl_display_disconnect(c.display);
        close(ctl_fd);
        _exit(0);
}

/**********************************************************************/
/* Controller: virtual keyboard + worker orchestration                */

static void vk_global(void *data, struct wl_registry *reg, uint32_t name,
                      const char *iface, uint32_t ver)
{
        (void)data;
        (void)ver;
        if (0 == strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name))
                vk_mgr = wl_registry_bind(
                        reg, name,
                        &zwp_virtual_keyboard_manager_v1_interface, 1);
        else if (0 == strcmp(iface, wl_seat_interface.name))
                *(struct wl_seat **)data =
                        wl_registry_bind(reg, name, &wl_seat_interface, 1);
}

static const struct wl_registry_listener vk_reg_listener = {
        vk_global, global_remove
};

static void vk_init(void)
{
        struct wl_seat *seat = 0;
        struct wl_registry *reg;
        struct xkb_context *ctx;
        struct xkb_keymap *map;
        char *str;
        int fd;

        vk_display = wl_display_connect(0);
        require(0 != vk_display, "controller wl_display_connect failed");

        reg = wl_display_get_registry(vk_display);
        wl_registry_add_listener(reg, &vk_reg_listener, &seat);
        wl_display_roundtrip(vk_display);
        require(vk_mgr && seat, "missing virtual keyboard globals");

        vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vk_mgr,
                                                                     seat);
        ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        map = xkb_keymap_new_from_names(ctx, 0, XKB_KEYMAP_COMPILE_NO_FLAGS);
        vk_xkb = xkb_state_new(map);
        str = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);

        fd = memfd_create("swallow-keymap", MFD_CLOEXEC);
        require(fd >= 0 &&
                write(fd, str, strlen(str) + 1) == (ssize_t)strlen(str) + 1,
                "keymap upload");
        lseek(fd, 0, SEEK_SET);
        zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                       fd, (uint32_t)(strlen(str) + 1));
        close(fd);
        free(str);
        xkb_keymap_unref(map);
        xkb_context_unref(ctx);
        wl_display_roundtrip(vk_display);
}

static void key_send(uint32_t code, int down)
{
        xkb_state_update_key(vk_xkb, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
        zwp_virtual_keyboard_v1_key(vk, ++vk_ticks, code,
                                    down ? WL_KEYBOARD_KEY_STATE_PRESSED
                                         : WL_KEYBOARD_KEY_STATE_RELEASED);
        zwp_virtual_keyboard_v1_modifiers(
                vk,
                xkb_state_serialize_mods(vk_xkb, XKB_STATE_MODS_DEPRESSED),
                xkb_state_serialize_mods(vk_xkb, XKB_STATE_MODS_LATCHED),
                xkb_state_serialize_mods(vk_xkb, XKB_STATE_MODS_LOCKED),
                xkb_state_serialize_layout(vk_xkb, XKB_STATE_LAYOUT_EFFECTIVE));
        wl_display_roundtrip(vk_display);
}

static void shortcut(uint32_t key, int shift)
{
        key_send(KEY_LEFTALT, 1);
        if (shift)
                key_send(KEY_LEFTSHIFT, 1);
        key_send(key, 1);
        key_send(key, 0);
        if (shift)
                key_send(KEY_LEFTSHIFT, 0);
        key_send(KEY_LEFTALT, 0);
        usleep(40000);
}

static void accept_worker(int expect_id)
{
        int fd = accept(ctl_listen, 0, 0);
        char line[128];
        int id = -1;

        require(fd >= 0, "accept failed");
        require(read_line(fd, line, sizeof line), "worker HELLO read failed");
        require(1 == sscanf(line, "HELLO %d", &id) && id == expect_id,
                "unexpected worker HELLO");
        worker_fds[id] = fd;
        usleep(40000);
}

static void spawn_root(int id, const char *app_id, int fixed, int req_fs)
{
        pid_t p = fork();

        require(p >= 0, "root fork failed");
        if (0 == p) {
                close(ctl_listen);
                run_worker(id, app_id, fixed, req_fs);
                _exit(0);
        }
        accept_worker(id);
}

static void spawn_child(int parent_id, int child_id, const char *app_id,
                        int fixed, int req_fs, int hops)
{
        char cmd[128], resp[64];

        snprintf(cmd, sizeof cmd, "FORK %d %s %d %d %d\n",
                 child_id, app_id, fixed, req_fs, hops);
        write_all(worker_fds[parent_id], cmd);
        require(read_line(worker_fds[parent_id], resp, sizeof resp) &&
                0 == strcmp(resp, "FORKED"),
                "FORK ack failed");
        accept_worker(child_id);
}

static struct worker_state query(int id)
{
        struct worker_state st;
        char line[128];

        write_all(worker_fds[id], "QUERY\n");
        require(read_line(worker_fds[id], line, sizeof line),
                "QUERY read failed");
        require(4 == sscanf(line, "STATE %d %d %d %d",
                            &st.w, &st.h, &st.full, &st.focused),
                "bad STATE line");
        return st;
}

static void close_worker(int id)
{
        write_all(worker_fds[id], "CLOSE\n");
        /* Wait until the worker drops its control socket (after unmap). */
        char buf[16];

        while (read(worker_fds[id], buf, sizeof buf) > 0)
                ;
        close(worker_fds[id]);
        worker_fds[id] = -1;
        usleep(40000);
}

static void hold_worker(int id)
{
        char resp[64];

        write_all(worker_fds[id], "HOLD\n");
        require(read_line(worker_fds[id], resp, sizeof resp) &&
                0 == strcmp(resp, "HELD"),
                "HOLD ack failed");
        close(worker_fds[id]);
        worker_fds[id] = -1;
}

static void pass(const char *msg)
{
        printf("ok: %s\n", msg);
        fflush(stdout);
}

int main(void)
{
        const char *rt = getenv("XDG_RUNTIME_DIR");
        struct sockaddr_un addr;
        struct worker_state s1, s2, s3;
        int i, full_w, full_h, stack_w, stack_h;

        require(0 != rt, "XDG_RUNTIME_DIR unset");
        signal(SIGCHLD, SIG_IGN);
        signal(SIGPIPE, SIG_IGN);

        for (i = 0; i < MAX_WORKERS; ++i)
                worker_fds[i] = -1;

        snprintf(ctl_path, sizeof ctl_path, "%s/swallow-ctl.sock", rt);
        unlink(ctl_path);

        ctl_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        require(ctl_listen >= 0, "listen socket failed");
        memset(&addr, 0, sizeof addr);
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof addr.sun_path, "%s", ctl_path);
        require(0 == bind(ctl_listen, (struct sockaddr *)&addr, sizeof addr),
                "bind failed");
        require(0 == listen(ctl_listen, 16), "listen failed");

        vk_init();

        /* 1. Multi-hop swallow (foot -> intermediate shell -> viewer) and restore. */
        spawn_root(1, "foot", 0, 0);
        s1 = query(1);
        require(s1.focused && s1.w > 0 && s1.h > 0, "terminal T1 mapped and focused");
        full_w = s1.w;
        full_h = s1.h;

        spawn_child(1, 2, "viewer", 0, 0, 1);
        s1 = query(1);
        s2 = query(2);
        require(!s1.focused && s2.focused,
                "viewer C1 takes focus from swallowed terminal T1");
        require(s2.w == full_w && s2.h == full_h,
                "viewer C1 occupies full single-tile area instead of splitting");

        shortcut(KEY_J, 0);
        s1 = query(1);
        s2 = query(2);
        require(!s1.focused && s2.focused,
                "focus_next cannot reach swallowed terminal T1");
        pass("multi-hop swallow replaces tile and hides terminal from focus ring");

        close_worker(2);
        s1 = query(1);
        require(s1.focused && s1.w == full_w && s1.h == full_h,
                "closing viewer C1 restores terminal T1 with focus and geometry");
        pass("closing child unswallows terminal");

        /* 2. Exact slot preservation: stack terminal stays in stack, not master. */
        spawn_root(3, "other-a", 0, 0);
        spawn_root(4, "other-b", 0, 0);
        /* T1 was oldest so it sits in the stack (clients is newest-first). */
        s1 = query(1);
        stack_w = s1.w;
        stack_h = s1.h;
        require(stack_w < full_w && stack_h < full_h,
                "T1 sits in a stack slot");

        spawn_child(1, 5, "viewer", 0, 0, 0);
        s2 = query(5);
        require(s2.w == stack_w && s2.h == stack_h && s2.focused,
                "swallowing child keeps terminal's exact stack slot");
        close_worker(5);
        s1 = query(1);
        require(s1.w == stack_w && s1.h == stack_h && s1.focused,
                "unswallowed terminal returns to its stack slot");
        close_worker(4);
        close_worker(3);
        s1 = query(1);
        require(s1.w == full_w && s1.h == full_h, "T1 back to lone tile");
        pass("tile slot preserved across swallow and unswallow");

        /* 3. foot inside foot does not swallow; second child does not steal grandparent. */
        spawn_child(1, 6, "foot", 0, 0, 0);
        s1 = query(1);
        s2 = query(6);
        require(s1.w < full_w && s2.w < full_w && s2.focused,
                "foot inside foot opens side by side");
        pass("foot inside foot exempt from swallowing");

        spawn_child(6, 7, "viewer", 0, 0, 0);
        s1 = query(1);
        s2 = query(7);
        require(s1.w < full_w && s2.w < full_w && s2.focused,
                "viewer from child foot swallows child foot, leaving T1 visible");

        spawn_child(6, 8, "viewer", 0, 0, 0);
        s1 = query(1);
        s2 = query(7);
        s3 = query(8);
        require(s3.focused && s1.h < full_h && s2.h < full_h && s3.w < full_w,
                "second child of swallowed foot tiles instead of stealing grandparent T1");
        pass("busy child terminal blocks grandparent terminal steal");

        close_worker(8);
        close_worker(7);
        s2 = query(6);
        require(s2.focused && s2.w < full_w, "child foot restored");
        close_worker(6);
        s1 = query(1);
        require(s1.focused && s1.w == full_w, "T1 lone tile again");

        /* 4. Fixed-size floating child does not swallow (swallow_floating = 0). */
        spawn_child(1, 9, "picker", 1, 0, 0);
        s1 = query(1);
        s2 = query(9);
        require(s2.focused && s2.w == 300 && s2.h == 200,
                "fixed-size child floats at its requested size");
        shortcut(KEY_J, 0);
        s1 = query(1);
        require(s1.focused && s1.w == full_w,
                "T1 stayed mapped and reachable beside floating child");
        close_worker(9);
        pass("fixed-size floating child does not swallow");

        /* 5. Tag and screen moves carry the swallowed terminal along. */
        spawn_child(1, 10, "viewer", 0, 0, 0);
        require(query(10).focused, "C10 swallowed T1 on screen 1 tag 1");
        shortcut(KEY_2, 1); /* move C10 to tag 2 */
        shortcut(KEY_2, 0); /* view tag 2 */
        require(query(10).focused, "C10 focused on screen 1 tag 2");
        shortcut(KEY_DOT, 1); /* move C10 to screen 2 */
        shortcut(KEY_DOT, 0); /* focus screen 2 */
        shortcut(KEY_2, 0); /* view tag 2 on screen 2 */
        require(query(10).focused, "C10 focused on screen 2 tag 2");
        close_worker(10);
        s1 = query(1);
        require(s1.focused && s1.w == full_w,
                "T1 restored on screen 2 tag 2 after child moved across tags and screens");
        /* Bring T1 back to screen 1 tag 1 for the remaining checks. */
        shortcut(KEY_COMMA, 1); /* move T1 from screen 2 to screen 1 (still tag 2) */
        shortcut(KEY_COMMA, 0); /* focus screen 1 (viewing tag 2) -> T1 focused */
        shortcut(KEY_1, 1);     /* move T1 to tag 1 */
        shortcut(KEY_1, 0);     /* view tag 1 on screen 1 -> T1 focused */
        require(query(1).focused, "T1 back on screen 1 tag 1");
        pass("tag and screen moves persist on unswallow");

        /* 6. Fullscreen interactions: child self-fs and fullscreen terminal swallow. */
        spawn_child(1, 11, "viewer", 0, 1, 0);
        s2 = query(11);
        require(s2.focused && s2.full && s2.h > full_h,
                "self-fullscreen child enters fullscreen over swallowed tiled terminal");
        close_worker(11);
        s1 = query(1);
        require(s1.focused && !s1.full && s1.h == full_h,
                "closing fullscreen child restores tiled terminal un-fullscreened");

        shortcut(KEY_F, 0);
        s1 = query(1);
        require(s1.focused && s1.full, "T1 enters fullscreen");
        spawn_child(1, 12, "viewer", 0, 0, 0);
        s2 = query(12);
        require(s2.focused && s2.full,
                "child swallowing fullscreen terminal inherits fullscreen");
        close_worker(12);
        s1 = query(1);
        require(s1.focused && s1.full,
                "closing child restores fullscreen terminal in fullscreen");
        shortcut(KEY_F, 0);
        require(!query(1).full, "T1 leaves fullscreen cleanly");
        pass("fullscreen swallow and restore");

        /* 7. Swallowed terminal dying while hidden (cmd & exit). */
        spawn_child(1, 13, "viewer", 0, 0, 0);
        require(query(13).focused, "C13 swallowed T1");
        close_worker(1);
        s2 = query(13);
        require(s2.focused && s2.w == full_w,
                "child stays mapped and focused after hidden terminal exits");
        close_worker(13);
        pass("hidden swallowed terminal death is clean");

        /* 8. Leave an active swallowed pair open for 2-output compositor teardown. */
        spawn_root(14, "foot", 0, 0);
        spawn_child(14, 15, "viewer", 0, 0, 0);
        require(query(15).focused && query(15).w == full_w,
                "final swallowed pair active before compositor quit");
        hold_worker(14);
        hold_worker(15);
        pass("swallowed pair ready for 2-output teardown");

        wl_display_disconnect(vk_display);
        close(ctl_listen);
        unlink(ctl_path);
        return 0;
}
