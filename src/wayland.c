#include "workload.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/un.h>

static int open_wayland(void)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    const char *name = getenv("WAYLAND_DISPLAY");
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!name || !*name) name = "wayland-0";
    if (*name == '/') {
        if (strlen(name) >= sizeof(address.sun_path)) { errno = ENAMETOOLONG; return -1; }
        strcpy(address.sun_path, name);
    } else if (!runtime || !*runtime) {
        errno = ENOENT;
        return -1;
    } else if (!join_path(address.sun_path, sizeof(address.sun_path), runtime, name)) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static void socket_peer(int fd, pid_t *peer)
{
    struct ucred credentials;
    socklen_t len = sizeof(credentials);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &len) == 0 &&
        len == sizeof(credentials) && credentials.pid > 0)
        *peer = credentials.pid;
}

#ifdef WB_WAYLAND
#include "xdg-shell-client.h"

#include <poll.h>
#include <sys/mman.h>
#include <wayland-client.h>

struct session {
    struct inventory *inventory;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    bool xrgb, synced;
    struct wl_output **outputs;
    size_t output_count, output_capacity;
};

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(shell, serial);
}
static const struct xdg_wm_base_listener shell_listener = {.ping = ping};

static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)shm;
    if (format == WL_SHM_FORMAT_XRGB8888) ((struct session *)data)->xrgb = true;
}
static const struct wl_shm_listener shm_listener = {.format = shm_format};

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t width, int32_t height, int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    (void)output;
    (void)subpixel;
    json_object *obj = data;
    json_object_object_add(obj, "x", json_object_new_int(x));
    json_object_object_add(obj, "y", json_object_new_int(y));
    json_object_object_add(obj, "width_mm", json_object_new_int(width));
    json_object_object_add(obj, "height_mm", json_object_new_int(height));
    json_object_object_add(obj, "make", json_object_new_string(make));
    json_object_object_add(obj, "model", json_object_new_string(model));
    json_object_object_add(obj, "transform", json_object_new_int(transform));
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    (void)output;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    json_object *obj = data;
    json_object_object_add(obj, "width_px", json_object_new_int(width));
    json_object_object_add(obj, "height_px", json_object_new_int(height));
    json_object_object_add(obj, "refresh_millihz", json_object_new_int(refresh));
}

static void output_done(void *data, struct wl_output *output)
{
    (void)data;
    (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t scale)
{
    (void)output;
    json_object_object_add(data, "integer_scale", json_object_new_int(scale));
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done, .scale = output_scale
};

static void register_output(struct session *s, struct wl_registry *registry, uint32_t name, uint32_t version)
{
    struct wl_output **next = grow_array(s->outputs, &s->output_capacity, sizeof(*next), s->output_count + 1);
    if (!next) return;
    s->outputs = next;
    struct wl_output *output = wl_registry_bind(registry, name, &wl_output_interface, version < 2 ? version : 2);
    if (!output) return;
    s->outputs[s->output_count++] = output;
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "source", json_object_new_string("wl_output"));
    json_object_object_add(obj, "registry_id", json_object_new_uint64(name));
    json_object_array_add(s->inventory->display, obj);
    wl_output_add_listener(output, &output_listener, obj);
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    struct session *s = data;
    if (s->inventory) {
        json_object *p = json_object_new_object();
        json_object_object_add(p, "interface", json_object_new_string(interface));
        json_object_object_add(p, "version", json_object_new_uint64(version));
        json_object_array_add(s->inventory->wayland, p);
        if (!strcmp(interface, "wl_output")) register_output(s, registry, name, version);
    }
    if (!s->compositor && !strcmp(interface, "wl_compositor"))
        s->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    else if (!s->shm && !strcmp(interface, "wl_shm")) {
        s->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
        if (s->shm) wl_shm_add_listener(s->shm, &shm_listener, s);
    } else if (!s->shell && !strcmp(interface, "xdg_wm_base")) {
        s->shell = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        if (s->shell) xdg_wm_base_add_listener(s->shell, &shell_listener, s);
    }
}
static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data; (void)registry; (void)name;
}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void sync_done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    *(bool *)data = true;
    wl_callback_destroy(callback);
}
static const struct wl_callback_listener sync_listener = {.done = sync_done};

static int dispatch_until(struct session *s, uint64_t deadline, const bool *done)
{
    while (!stopped && (!done || !*done)) {
        while (wl_display_prepare_read(s->display) != 0) {
            if (wl_display_dispatch_pending(s->display) < 0) return -1;
            if (done && *done) return 0;
        }
        int flushed = wl_display_flush(s->display);
        if (flushed < 0 && errno != EAGAIN) {
            wl_display_cancel_read(s->display);
            return -1;
        }
        uint64_t now = monotonic_ns();
        if (now >= deadline) {
            wl_display_cancel_read(s->display);
            return 0;
        }
        struct pollfd fd = {wl_display_get_fd(s->display),
            POLLIN | (flushed < 0 ? POLLOUT : 0), 0};
        int ms = (int)((deadline - now + NS_PER_MS - 1) / NS_PER_MS);
        int ready = poll(&fd, 1, ms);
        if (ready > 0 && (fd.revents & POLLIN)) {
            if (wl_display_read_events(s->display) < 0 ||
                wl_display_dispatch_pending(s->display) < 0) return -1;
        } else {
            wl_display_cancel_read(s->display);
            if (ready > 0 && (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                errno = EPIPE;
                return -1;
            }
            if (ready < 0 && errno != EINTR) return -1;
        }
    }
    return 0;
}

static int sync_session(struct session *s)
{
    s->synced = false;
    struct wl_callback *callback = wl_display_sync(s->display);
    if (!callback) return -1;
    wl_callback_add_listener(callback, &sync_listener, &s->synced);
    int result = dispatch_until(s, monotonic_ns() + 2 * NS_PER_SEC, &s->synced);
    if (!s->synced) {
        wl_callback_destroy(callback);
        if (!result) errno = stopped ? EINTR : ETIMEDOUT;
        return -1;
    }
    return result;
}

static int start_session(struct session *s, pid_t *peer)
{
    int fd = open_wayland();
    if (fd < 0) return -1;
    socket_peer(fd, peer);
    s->display = wl_display_connect_to_fd(fd);
    if (!s->display) return -1;
    s->registry = wl_display_get_registry(s->display);
    if (!s->registry) return -1;
    wl_registry_add_listener(s->registry, &registry_listener, s);
    if (sync_session(s) < 0) return -1;
    return sync_session(s);
}

static void end_session(struct session *s)
{
    if (s->shell) xdg_wm_base_destroy(s->shell);
    if (s->shm) wl_shm_destroy(s->shm);
    if (s->compositor) wl_compositor_destroy(s->compositor);
    for (size_t i = 0; i < s->output_count; ++i) wl_output_destroy(s->outputs[i]);
    free(s->outputs);
    if (s->registry) wl_registry_destroy(s->registry);
    if (s->display) {
        wl_display_flush(s->display);
        wl_display_disconnect(s->display);
    }
}

struct window {
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct wl_buffer *buffer;
    struct wl_callback *frame;
    struct workload_report *report;
    bool configured, closed, fullscreen, fullscreen_configured;
    unsigned width, height;
    uint64_t attached_bytes;
};

static void configured(void *data, struct xdg_surface *surface, uint32_t serial)
{
    struct window *w = data;
    xdg_surface_ack_configure(surface, serial);
    w->configured = true;
    w->fullscreen_configured = w->fullscreen;
}
static const struct xdg_surface_listener surface_listener = {.configure = configured};

static void toplevel_configure(void *data, struct xdg_toplevel *top, int32_t w, int32_t h,
                              struct wl_array *states)
{
    (void)top;
    struct window *window = data;
    window->fullscreen = false;
    uint32_t *state;
    wl_array_for_each(state, states)
        if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN) window->fullscreen = true;
    if (w > 0 && h > 0) {
        window->width = (unsigned)w;
        window->height = (unsigned)h;
    }
}
static void toplevel_close(void *data, struct xdg_toplevel *top)
{
    (void)top;
    ((struct window *)data)->closed = true;
}
static const struct xdg_toplevel_listener top_listener = {
    .configure = toplevel_configure, .close = toplevel_close
};

static void frame_done(void *data, struct wl_callback *frame, uint32_t time)
{
    (void)time;
    struct window *w = data;
    ++w->report->frame_callbacks;
    wl_callback_destroy(frame);
    w->frame = NULL;
}
static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void close_window(struct window *w)
{
    if (w->frame) wl_callback_destroy(w->frame);
    if (w->toplevel) xdg_toplevel_destroy(w->toplevel);
    if (w->xdg) xdg_surface_destroy(w->xdg);
    if (w->surface) wl_surface_destroy(w->surface);
    if (w->buffer) wl_buffer_destroy(w->buffer);
}

static int commit_frame(struct session *s, struct window *w, unsigned width, unsigned height,
                        uint64_t limit)
{
    uint64_t size = (uint64_t)width * height * 4;
    if (!size || w->attached_bytes > limit || size > limit - w->attached_bytes || size > INT_MAX) { errno = ENOMEM; return -1; }
    int fd = memfd_create("waybench-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    uint32_t *pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) { close(fd); return -1; }
    for (size_t i = 0; i < size / 4; ++i)
        pixels[i] = ((i / width / 32 + i % width / 32) & 1) ? 0x002f596e : 0x00b0cfd6;
    struct wl_shm_pool *pool = wl_shm_create_pool(s->shm, fd, (int32_t)size);
    struct wl_buffer *buffer = NULL;
    if (pool) {
        buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)width, (int32_t)height,
                                              (int32_t)width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
    }
    munmap(pixels, (size_t)size);
    close(fd);
    if (!buffer) return -1;
    if (w->buffer) wl_buffer_destroy(w->buffer);
    if (w->frame) wl_callback_destroy(w->frame);
    w->buffer = buffer;
    w->attached_bytes = size;
    wl_surface_attach(w->surface, w->buffer, 0, 0);
    wl_surface_damage(w->surface, 0, 0, (int32_t)width, (int32_t)height);
    w->frame = wl_surface_frame(w->surface);
    if (w->frame) wl_callback_add_listener(w->frame, &frame_listener, w);
    wl_surface_commit(w->surface);
    if (sync_session(s) < 0) return -1;
    w->report->width = width;
    w->report->height = height;
    return 0;
}

static int draw_window(struct session *s, struct window *w, bool fullscreen, uint64_t limit)
{
    w->surface = wl_compositor_create_surface(s->compositor);
    if (!w->surface) return -1;
    w->xdg = xdg_wm_base_get_xdg_surface(s->shell, w->surface);
    if (!w->xdg) return -1;
    xdg_surface_add_listener(w->xdg, &surface_listener, w);
    w->toplevel = xdg_surface_get_toplevel(w->xdg);
    if (!w->toplevel) return -1;
    xdg_toplevel_add_listener(w->toplevel, &top_listener, w);
    xdg_toplevel_set_title(w->toplevel, "WayBench");
    xdg_toplevel_set_app_id(w->toplevel, "org.waybench.client");
    if (!fullscreen) {
        xdg_toplevel_set_min_size(w->toplevel, 640, 480);
        xdg_toplevel_set_max_size(w->toplevel, 640, 480);
    }
    wl_surface_commit(w->surface);
    if (dispatch_until(s, monotonic_ns() + 2 * NS_PER_SEC, &w->configured) < 0) return -1;
    if (!w->configured || w->closed) { errno = ETIMEDOUT; return -1; }
    if (commit_frame(s, w, 640, 480, limit) < 0) return -1;
    if (fullscreen) {
        /* Некоторые композиторы обрабатывают полноэкранный запрос только после отображения окна. */
        xdg_toplevel_set_fullscreen(w->toplevel, NULL);
        if (dispatch_until(s, monotonic_ns() + 2 * NS_PER_SEC, &w->fullscreen_configured) < 0)
            return -1;
        if (!w->fullscreen_configured || w->closed) { errno = EOPNOTSUPP; return -1; }
        if (commit_frame(s, w, w->width, w->height, limit) < 0) return -1;
    }
    ++w->report->windows;
    return 0;
}

int run_wayland_workload(const char *scenario, uint64_t byte_limit, int ready_fd,
                         struct workload_report *report)
{
    struct session s = {0};
    pid_t peer = 0;
    bool leak = !strcmp(scenario, "memory_leak");
    bool fullscreen = !strcmp(scenario, "fullscreen");
    bool ready = false;
    uint64_t next = monotonic_ns();
    int result = start_session(&s, &peer);
    if (!result && (!s.shell || !s.shm || !s.compositor || !s.xrgb)) {
        errno = EPROTONOSUPPORT;
        result = -1;
    }
    while (!result && !stopped) {
        struct window w = {.report = report, .width = 640, .height = 480};
        result = draw_window(&s, &w, fullscreen, byte_limit);
        if (!result && !ready) {
            char signal = 'R';
            if (write(ready_fd, &signal, 1) != 1) result = -1;
            ready = true;
            next = monotonic_ns();
        }
        if (!result && leak) {
            next += 250 * NS_PER_MS;
            result = dispatch_until(&s, next, &w.closed);
        }
        while (!result && !leak && !stopped && !w.closed)
            result = dispatch_until(&s, monotonic_ns() + NS_PER_SEC, &w.closed);
        if (w.closed && !stopped) {
            result = -1;
            errno = ECANCELED;
        }
        int error = errno;
        close_window(&w);
        errno = error;
        if (!leak) break;
        uint64_t now = monotonic_ns();
        if (now > next && now - next >= 250 * NS_PER_MS) {
            uint64_t missed = (now - next) / (250 * NS_PER_MS);
            report->missed_actions += missed;
            next += missed * 250 * NS_PER_MS;
        }
    }
    if (result < 0 && !(stopped && ready)) report->error = errno ? errno : EIO;
    end_session(&s);
    close(ready_fd);
    return report->error ? -1 : 0;
}

#endif

void discover_wayland(struct inventory *inv, const struct options *o)
{
    pid_t peer = 0;
#ifdef WB_WAYLAND
    struct session s = {.inventory = inv};
    int result = start_session(&s, &peer);
    int error = errno;
    if (!result && s.compositor && s.shm && s.shell && s.xrgb) {
        inv->window_status = AVAILABLE;
    } else if (!result) {
        inv->window_status = UNSUPPORTED;
        snprintf(inv->window_reason, sizeof(inv->window_reason),
                 "Требуются wl_compositor, wl_shm XRGB8888 и xdg_wm_base");
    } else {
        inv->window_status = error == ENOENT || error == ECONNREFUSED || error == ETIMEDOUT
            ? TEMPORARILY_UNAVAILABLE : status_errno(error, true);
        snprintf(inv->window_reason, sizeof(inv->window_reason), "%s", strerror(error));
    }
    json_object_object_add(inv->interfaces, "wayland",
        status_json(result == 0 ? AVAILABLE : inv->window_status,
                    result == 0 ? "Реестр Wayland прочитан" : inv->window_reason));
    end_session(&s);
#else
    int fd = open_wayland();
    if (fd >= 0) {
        socket_peer(fd, &peer);
        close(fd);
    }
    inv->window_status = DEPENDENCY_MISSING;
    strcpy(inv->window_reason, "Сборка без libwayland-client и xdg-shell");
    json_object_object_add(inv->interfaces, "wayland", status_json(inv->window_status, inv->window_reason));
#endif
    pid_t selected = o->pid > 0 ? o->pid : peer;
    json_object *obj = json_object_new_object();
    if (selected > 0 && get_process_identity(selected, &inv->compositor_start, inv->compositor_name)) {
        inv->compositor = selected;
        json_object_object_add(obj, "pid", json_object_new_int64(selected));
        json_object_object_add(obj, "name", json_object_new_string(inv->compositor_name));
        json_object_object_add(obj, "start_ticks", json_object_new_uint64(inv->compositor_start));
        json_object_object_add(obj, "identification", json_object_new_string(o->pid > 0 ? "--pid" : "SO_PEERCRED"));
    }
    json_object_object_add(obj, "socket_peer_matches_target",
                           peer > 0 && inv->compositor > 0 ? json_object_new_boolean(peer == inv->compositor) : NULL);
    if (o->compositor[0] && (!inv->compositor || strcmp(inv->compositor_name, o->compositor))) {
        inv->window_status = TEMPORARILY_UNAVAILABLE;
        strcpy(inv->window_reason, "Имя обнаруженного процесса не совпадает с --compositor");
    }
    if (o->pid > 0 && peer != o->pid) {
        inv->window_status = TEMPORARILY_UNAVAILABLE;
        strcpy(inv->window_reason, "PID Wayland-сокета не совпадает с --pid");
    }
    json_object_object_add(inv->software, "compositor", obj);
}
