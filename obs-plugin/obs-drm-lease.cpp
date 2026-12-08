#include <obs-frontend-api.h>
#include <obs-hotkey.h>
#include <obs-module.h>
#include <obs.h>
#include <util/platform.h>

#include <QAction>
#include <QMessageBox>
#include <QMetaObject>
#include <QString>
#include <QWidget>

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <string>
#include <vector>

#include <wayland-client.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

extern "C" {
#include "drm-lease-v1-client-protocol.h"
}

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("Orhan / Antigravity")

MODULE_EXPORT const char *obs_module_name(void)
{
    return "Wayland DRM Lease Projector";
}

MODULE_EXPORT const char *obs_module_description(void)
{
    return "Detaches an external display from GNOME via wp_drm_lease_device_v1 and presents OBS Program output directly using non-blocking Atomic KMS.";
}

static constexpr int NUM_FBS = 4;

/* ------------------------------------------------------------------------- */
/* Subprocess helper for gnome-lease-ctl.py                                  */
/* ------------------------------------------------------------------------- */

struct HelperResult {
    int exit_code = -1;
    std::string out;
    std::string err;
    std::string connector;
    std::string mode;
};

static HelperResult run_gnome_helper(const char *cmd, const char *arg = nullptr)
{
    HelperResult res;
    char *script_path = obs_module_file("gnome-lease-ctl.py");
    if (!script_path) {
        res.err = "Could not locate module data file gnome-lease-ctl.py";
        return res;
    }

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) < 0 || pipe(err_pipe) < 0) {
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        bfree(script_path);
        res.err = "pipe() failed";
        return res;
    }

    pid_t pid = fork();
    if (pid == 0) {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);

        if (arg) {
            execlp("python3", "python3", script_path, cmd, arg, (char *)nullptr);
        } else {
            execlp("python3", "python3", script_path, cmd, (char *)nullptr);
        }
        _exit(127);
    }

    bfree(script_path);
    close(out_pipe[1]);
    close(err_pipe[1]);

    char buf[512];
    ssize_t n;
    while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0)
        res.out.append(buf, (size_t)n);
    while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0)
        res.err.append(buf, (size_t)n);
    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    if (pid > 0 && waitpid(pid, &status, 0) > 0 && WIFEXITED(status))
        res.exit_code = WEXITSTATUS(status);

    /* Parse CONNECTOR=... and MODE=... lines */
    size_t pos = 0;
    while (pos < res.out.size()) {
        size_t eol = res.out.find('\n', pos);
        std::string line = (eol == std::string::npos)
                               ? res.out.substr(pos)
                               : res.out.substr(pos, eol - pos);
        if (line.rfind("CONNECTOR=", 0) == 0)
            res.connector = line.substr(10);
        else if (line.rfind("MODE=", 0) == 0)
            res.mode = line.substr(5);
        if (eol == std::string::npos)
            break;
        pos = eol + 1;
    }

    return res;
}

/* ------------------------------------------------------------------------- */
/* Wayland wp_drm_lease_device_v1 + Non-Blocking Atomic KMS Session          */
/* ------------------------------------------------------------------------- */

struct LeaseDevice;
struct DrmLeaseSession;

struct LeaseConnector {
    LeaseDevice *device = nullptr;
    struct wp_drm_lease_connector_v1 *proxy = nullptr;
    std::string name;
    std::string description;
    uint32_t connector_id = 0;
    bool done = false;
    bool withdrawn = false;
};

struct LeaseDevice {
    DrmLeaseSession *sess = nullptr;
    struct wp_drm_lease_device_v1 *proxy = nullptr;
    int drm_fd = -1;
    bool done = false;
    bool released = false;
    std::vector<LeaseConnector *> connectors;
};

struct KmsFb {
    bool allocated = false;
    uint32_t fb_id = 0;
    uint32_t handle = 0;
    uint32_t pitch = 0;
    uint64_t size = 0;
    uint8_t *map = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct DrmLeaseSession {
    obs_output_t *output = nullptr;

    /* Wayland DRM lease state */
    struct wl_display *display = nullptr;
    struct wl_registry *registry = nullptr;
    std::vector<LeaseDevice *> devices;
    LeaseConnector *chosen_connector = nullptr;
    struct wp_drm_lease_v1 *lease = nullptr;
    int leased_fd = -1;
    std::atomic<bool> lease_finished{false};
    std::atomic<bool> shutting_down{false};
    bool gnome_detached = false;
    std::string last_error;

    /* Atomic KMS state */
    bool kms_initialized = false;
    bool modeset_done = false;
    uint32_t connector_id = 0;
    uint32_t crtc_id = 0;
    uint32_t plane_id = 0;
    drmModeModeInfo mode{};
    uint32_t mode_blob_id = 0;

    uint32_t prop_conn_crtc_id = 0;
    uint32_t prop_crtc_active = 0;
    uint32_t prop_crtc_mode_id = 0;
    uint32_t prop_plane_fb_id = 0;
    uint32_t prop_plane_crtc_id = 0;
    uint32_t prop_plane_src_x = 0;
    uint32_t prop_plane_src_y = 0;
    uint32_t prop_plane_src_w = 0;
    uint32_t prop_plane_src_h = 0;
    uint32_t prop_plane_crtc_x = 0;
    uint32_t prop_plane_crtc_y = 0;
    uint32_t prop_plane_crtc_w = 0;
    uint32_t prop_plane_crtc_h = 0;

    uint32_t fb_width = 0;
    uint32_t fb_height = 0;
    KmsFb fbs[NUM_FBS];

    pthread_mutex_t kms_lock = PTHREAD_MUTEX_INITIALIZER;
    int displayed_idx = -1;
    int pending_idx = -1;
    int queued_idx = -1;
    uint64_t flips_completed = 0;
    uint64_t frames_received = 0;

    /* Background poll thread for DRM vblank events & Wayland lease revocation */
    int wakeup_fd = -1;
    pthread_t poll_thread{};
    bool poll_thread_running = false;
};

static void request_ui_stop_from_revocation();

static std::string normalize_conn_name(const std::string &s)
{
    if (s.size() >= 7 && strncasecmp(s.c_str(), "HDMI-A-", 7) == 0)
        return "HDMI-" + s.substr(7);
    return s;
}

static bool conn_matches(const std::string &actual, const std::string &wanted)
{
    if (actual.empty())
        return false;
    if (wanted.empty() || strcasecmp(wanted.c_str(), "auto") == 0)
        return true;
    return strcasecmp(normalize_conn_name(actual).c_str(),
                      normalize_conn_name(wanted).c_str()) == 0;
}

/* --- Wayland listeners --- */

static void wl_conn_name(void *data, struct wp_drm_lease_connector_v1 *, const char *name)
{
    static_cast<LeaseConnector *>(data)->name = name ? name : "";
}

static void wl_conn_desc(void *data, struct wp_drm_lease_connector_v1 *, const char *desc)
{
    static_cast<LeaseConnector *>(data)->description = desc ? desc : "";
}

static void wl_conn_id(void *data, struct wp_drm_lease_connector_v1 *, uint32_t id)
{
    static_cast<LeaseConnector *>(data)->connector_id = id;
}

static void wl_conn_done(void *data, struct wp_drm_lease_connector_v1 *)
{
    static_cast<LeaseConnector *>(data)->done = true;
}

static void wl_conn_withdrawn(void *data, struct wp_drm_lease_connector_v1 *)
{
    static_cast<LeaseConnector *>(data)->withdrawn = true;
}

static const struct wp_drm_lease_connector_v1_listener kConnListener = {
    .name = wl_conn_name,
    .description = wl_conn_desc,
    .connector_id = wl_conn_id,
    .done = wl_conn_done,
    .withdrawn = wl_conn_withdrawn,
};

static void wl_dev_drm_fd(void *data, struct wp_drm_lease_device_v1 *, int32_t fd)
{
    auto *dev = static_cast<LeaseDevice *>(data);
    if (dev->drm_fd >= 0)
        close(dev->drm_fd);
    dev->drm_fd = fd;
}

static void wl_dev_connector(void *data, struct wp_drm_lease_device_v1 *,
                             struct wp_drm_lease_connector_v1 *id)
{
    auto *dev = static_cast<LeaseDevice *>(data);
    auto *conn = new LeaseConnector();
    conn->device = dev;
    conn->proxy = id;
    dev->connectors.push_back(conn);
    wp_drm_lease_connector_v1_add_listener(id, &kConnListener, conn);
}

static void wl_dev_done(void *data, struct wp_drm_lease_device_v1 *)
{
    static_cast<LeaseDevice *>(data)->done = true;
}

static void wl_dev_released(void *data, struct wp_drm_lease_device_v1 *proxy)
{
    static_cast<LeaseDevice *>(data)->released = true;
    wp_drm_lease_device_v1_destroy(proxy);
}

static const struct wp_drm_lease_device_v1_listener kDevListener = {
    .drm_fd = wl_dev_drm_fd,
    .connector = wl_dev_connector,
    .done = wl_dev_done,
    .released = wl_dev_released,
};

static void wl_lease_fd(void *data, struct wp_drm_lease_v1 *, int32_t fd)
{
    static_cast<DrmLeaseSession *>(data)->leased_fd = fd;
}

static void wl_lease_finished(void *data, struct wp_drm_lease_v1 *)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    blog(LOG_WARNING, "[obs-drm-lease] Compositor revoked or finished DRM lease.");
    sess->lease_finished.store(true);
    if (!sess->shutting_down.load())
        request_ui_stop_from_revocation();
}

static const struct wp_drm_lease_v1_listener kLeaseListener = {
    .lease_fd = wl_lease_fd,
    .finished = wl_lease_finished,
};

static void wl_reg_global(void *data, struct wl_registry *reg, uint32_t name,
                          const char *iface, uint32_t)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    if (strcmp(iface, wp_drm_lease_device_v1_interface.name) == 0) {
        auto *dev = new LeaseDevice();
        dev->sess = sess;
        dev->proxy = static_cast<struct wp_drm_lease_device_v1 *>(
            wl_registry_bind(reg, name, &wp_drm_lease_device_v1_interface, 1));
        sess->devices.push_back(dev);
        wp_drm_lease_device_v1_add_listener(dev->proxy, &kDevListener, dev);
    }
}

static void wl_reg_remove(void *, struct wl_registry *, uint32_t) {}

static const struct wl_registry_listener kRegListener = {
    .global = wl_reg_global,
    .global_remove = wl_reg_remove,
};

static int64_t monotonic_ms()
{
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int dispatch_wl_timeout(struct wl_display *display, int timeout_ms)
{
    while (wl_display_prepare_read(display) != 0) {
        if (wl_display_dispatch_pending(display) < 0)
            return -1;
    }
    if (wl_display_flush(display) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(display);
        return -1;
    }
    struct pollfd pfd = {.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0};
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret > 0) {
        if (wl_display_read_events(display) < 0)
            return -1;
        return wl_display_dispatch_pending(display);
    }
    wl_display_cancel_read(display);
    return ret;
}

static LeaseConnector *find_connector(DrmLeaseSession *sess, const std::string &wanted)
{
    for (auto *dev : sess->devices) {
        for (auto *conn : dev->connectors) {
            if (conn->done && !conn->withdrawn && conn_matches(conn->name, wanted))
                return conn;
        }
    }
    return nullptr;
}

/* --- Atomic KMS helpers --- */

static double mode_hz(const drmModeModeInfo *m)
{
    if (m->htotal == 0 || m->vtotal == 0)
        return (double)m->vrefresh;
    double hz = ((double)m->clock * 1000.0) / ((double)m->htotal * (double)m->vtotal);
    if (m->flags & DRM_MODE_FLAG_INTERLACE)
        hz *= 2.0;
    if (m->flags & DRM_MODE_FLAG_DBLSCAN)
        hz /= 2.0;
    return hz;
}

static bool parse_mode(const std::string &spec, int *w, int *h, double *hz)
{
    *w = 0; *h = 0; *hz = 0.0;
    if (spec.empty())
        return false;
    if (sscanf(spec.c_str(), "%dx%d@%lf", w, h, hz) == 3 && *w > 0 && *h > 0)
        return true;
    if (sscanf(spec.c_str(), "%dx%d", w, h) == 2 && *w > 0 && *h > 0)
        return true;
    return false;
}

static uint32_t get_prop_id(int fd, uint32_t obj_id, uint32_t obj_type,
                            const char *name, uint64_t *out_val = nullptr)
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
    if (!props)
        return 0;
    uint32_t id = 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (!p)
            continue;
        if (strcmp(p->name, name) == 0) {
            id = p->prop_id;
            if (out_val)
                *out_val = props->prop_values[i];
            drmModeFreeProperty(p);
            break;
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

static bool alloc_nv12_fb(int fd, KmsFb *fb, uint32_t width, uint32_t height)
{
    *fb = KmsFb{};
    struct drm_mode_create_dumb creq{};
    creq.width = width;
    creq.height = height + (height / 2);
    creq.bpp = 8;

    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
        return false;

    struct drm_mode_map_dumb mreq{};
    mreq.handle = creq.handle;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        struct drm_mode_destroy_dumb dreq{.handle = creq.handle};
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        return false;
    }

    void *map = mmap(nullptr, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    if (map == MAP_FAILED) {
        struct drm_mode_destroy_dumb dreq{.handle = creq.handle};
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        return false;
    }

    size_t y_bytes = (size_t)creq.pitch * height;
    memset(map, 16, y_bytes);
    memset(static_cast<uint8_t *>(map) + y_bytes, 128, creq.size - y_bytes);

    uint32_t handles[4] = {creq.handle, creq.handle, 0, 0};
    uint32_t pitches[4] = {creq.pitch, creq.pitch, 0, 0};
    uint32_t offsets[4] = {0, creq.pitch * height, 0, 0};
    uint32_t fb_id = 0;

    if (drmModeAddFB2(fd, width, height, DRM_FORMAT_NV12,
                      handles, pitches, offsets, &fb_id, 0) != 0) {
        munmap(map, creq.size);
        struct drm_mode_destroy_dumb dreq{.handle = creq.handle};
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        return false;
    }

    fb->allocated = true;
    fb->fb_id = fb_id;
    fb->handle = creq.handle;
    fb->pitch = creq.pitch;
    fb->size = creq.size;
    fb->map = static_cast<uint8_t *>(map);
    fb->width = width;
    fb->height = height;
    return true;
}

static void free_nv12_fb(int fd, KmsFb *fb)
{
    if (!fb->allocated)
        return;
    if (fb->map && fb->size)
        munmap(fb->map, fb->size);
    if (fd >= 0) {
        drmModeRmFB(fd, fb->fb_id);
        struct drm_mode_destroy_dumb dreq{.handle = fb->handle};
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    *fb = KmsFb{};
}

static void compute_aspect_rect(uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h,
                                int32_t *out_x, int32_t *out_y,
                                uint32_t *out_w, uint32_t *out_h)
{
    if (src_w == 0 || src_h == 0 || (src_w == dst_w && src_h == dst_h)) {
        *out_x = 0; *out_y = 0;
        *out_w = dst_w; *out_h = dst_h;
        return;
    }
    uint64_t lhs = (uint64_t)src_w * dst_h;
    uint64_t rhs = (uint64_t)dst_w * src_h;
    if (lhs >= rhs) {
        *out_w = dst_w;
        *out_h = ((uint32_t)(((uint64_t)dst_w * src_h) / src_w)) & ~1u;
        if (*out_h < 2) *out_h = 2;
        *out_x = 0;
        *out_y = (int32_t)(dst_h - *out_h) / 2;
    } else {
        *out_h = dst_h;
        *out_w = ((uint32_t)(((uint64_t)dst_h * src_w) / src_h)) & ~1u;
        if (*out_w < 2) *out_w = 2;
        *out_y = 0;
        *out_x = (int32_t)(dst_w - *out_w) / 2;
    }
}

static bool commit_flip_locked(DrmLeaseSession *sess, int buf_idx)
{
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req)
        return false;

    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_fb_id,
                             sess->fbs[buf_idx].fb_id);
    int ret = drmModeAtomicCommit(sess->leased_fd, req,
                                  DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
                                  sess);
    drmModeAtomicFree(req);

    if (ret != 0) {
        if (errno == EBUSY) {
            sess->queued_idx = buf_idx;
            return true;
        }
        blog(LOG_WARNING, "[obs-drm-lease] drmModeAtomicCommit failed: %s", strerror(errno));
        return false;
    }

    sess->pending_idx = buf_idx;
    return true;
}

static void on_drm_page_flip(int, unsigned int, unsigned int, unsigned int, void *data)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    pthread_mutex_lock(&sess->kms_lock);
    if (sess->pending_idx >= 0) {
        sess->displayed_idx = sess->pending_idx;
        sess->pending_idx = -1;
        sess->flips_completed++;
    }
    if (!sess->shutting_down.load() && sess->queued_idx >= 0) {
        int next = sess->queued_idx;
        sess->queued_idx = -1;
        commit_flip_locked(sess, next);
    }
    pthread_mutex_unlock(&sess->kms_lock);
}

static void *session_poll_thread(void *arg)
{
    auto *sess = static_cast<DrmLeaseSession *>(arg);
    int wl_fd = wl_display_get_fd(sess->display);

    while (!sess->shutting_down.load()) {
        while (wl_display_prepare_read(sess->display) != 0) {
            if (wl_display_dispatch_pending(sess->display) < 0)
                break;
        }
        wl_display_flush(sess->display);

        struct pollfd pfds[3] = {
            {.fd = sess->wakeup_fd, .events = POLLIN, .revents = 0},
            {.fd = sess->leased_fd, .events = POLLIN, .revents = 0},
            {.fd = wl_fd,           .events = POLLIN, .revents = 0},
        };

        int ret = poll(pfds, 3, 250);
        if (ret > 0 && (pfds[2].revents & (POLLIN | POLLERR | POLLHUP))) {
            if (wl_display_read_events(sess->display) == 0)
                wl_display_dispatch_pending(sess->display);
        } else {
            wl_display_cancel_read(sess->display);
        }

        if (pfds[0].revents & POLLIN) {
            uint64_t v = 0;
            if (read(sess->wakeup_fd, &v, sizeof(v)) < 0) {}
            break;
        }

        if (pfds[1].revents & POLLIN) {
            drmEventContext evctx{};
            evctx.version = DRM_EVENT_CONTEXT_VERSION;
            evctx.page_flip_handler = on_drm_page_flip;
            drmHandleEvent(sess->leased_fd, &evctx);
        }
    }
    return nullptr;
}

static bool setup_kms_and_initial_modeset(DrmLeaseSession *sess,
                                          const std::string &mode_spec,
                                          uint32_t canvas_w, uint32_t canvas_h)
{
    int fd = sess->leased_fd;
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
        drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
        sess->last_error = "Failed to enable Atomic KMS client capabilities on leased FD.";
        return false;
    }

    drmModeRes *res = drmModeGetResources(fd);
    if (!res || res->count_crtcs < 1) {
        if (res) drmModeFreeResources(res);
        sess->last_error = "DRM lease contains no CRTCs.";
        return false;
    }
    sess->crtc_id = res->crtcs[0];
    uint32_t crtc_mask = 1u << 0;

    drmModeConnector *conn = drmModeGetConnector(fd, sess->connector_id);
    if (!conn || conn->count_modes < 1) {
        if (conn) drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        sess->last_error = "Connector has no display modes.";
        return false;
    }

    int want_w = 0, want_h = 0;
    double want_hz = 0.0;
    bool have_spec = parse_mode(mode_spec, &want_w, &want_h, &want_hz);

    const drmModeModeInfo *best = nullptr;
    double best_diff = 1e9;
    for (int i = 0; i < conn->count_modes; i++) {
        const drmModeModeInfo *m = &conn->modes[i];
        if (m->flags & DRM_MODE_FLAG_INTERLACE)
            continue;
        if (have_spec) {
            if ((int)m->hdisplay != want_w || (int)m->vdisplay != want_h)
                continue;
            double hz = mode_hz(m);
            if (want_hz <= 0.0) {
                if (!best || (m->type & DRM_MODE_TYPE_PREFERRED)) {
                    best = m;
                    if (m->type & DRM_MODE_TYPE_PREFERRED) break;
                }
            } else {
                double diff = hz > want_hz ? (hz - want_hz) : (want_hz - hz);
                if (diff < best_diff) {
                    best_diff = diff;
                    best = m;
                }
            }
        } else if (!best || (m->type & DRM_MODE_TYPE_PREFERRED)) {
            best = m;
            if (m->type & DRM_MODE_TYPE_PREFERRED) break;
        }
    }
    if (!best)
        best = &conn->modes[0];
    sess->mode = *best;

    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
    if (!pres) {
        sess->last_error = "drmModeGetPlaneResources failed.";
        return false;
    }
    for (uint32_t i = 0; i < pres->count_planes; i++) {
        drmModePlane *p = drmModeGetPlane(fd, pres->planes[i]);
        if (!p) continue;
        if (p->possible_crtcs & crtc_mask) {
            uint64_t ptype = 0;
            if (get_prop_id(fd, p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &ptype) != 0) {
                if (ptype == DRM_PLANE_TYPE_PRIMARY || sess->plane_id == 0)
                    sess->plane_id = p->plane_id;
            }
        }
        drmModeFreePlane(p);
        if (sess->plane_id != 0) {
            uint64_t ptype = 0;
            get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "type", &ptype);
            if (ptype == DRM_PLANE_TYPE_PRIMARY)
                break;
        }
    }
    drmModeFreePlaneResources(pres);

    if (sess->plane_id == 0) {
        sess->last_error = "No primary KMS plane found in DRM lease.";
        return false;
    }

    sess->prop_conn_crtc_id  = get_prop_id(fd, sess->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
    sess->prop_crtc_active   = get_prop_id(fd, sess->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
    sess->prop_crtc_mode_id  = get_prop_id(fd, sess->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
    sess->prop_plane_fb_id   = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
    sess->prop_plane_crtc_id = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
    sess->prop_plane_src_x   = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
    sess->prop_plane_src_y   = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
    sess->prop_plane_src_w   = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
    sess->prop_plane_src_h   = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
    sess->prop_plane_crtc_x  = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
    sess->prop_plane_crtc_y  = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
    sess->prop_plane_crtc_w  = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
    sess->prop_plane_crtc_h  = get_prop_id(fd, sess->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");

    if (!sess->prop_conn_crtc_id || !sess->prop_crtc_active || !sess->prop_crtc_mode_id ||
        !sess->prop_plane_fb_id || !sess->prop_plane_crtc_id) {
        sess->last_error = "Missing required Atomic KMS properties.";
        return false;
    }

    if (drmModeCreatePropertyBlob(fd, &sess->mode, sizeof(sess->mode), &sess->mode_blob_id) != 0) {
        sess->last_error = "drmModeCreatePropertyBlob failed.";
        return false;
    }

    sess-> kms_initialized = true;
    sess->fb_width = canvas_w;
    sess->fb_height = canvas_h;
    for (int i = 0; i < NUM_FBS; i++) {
        if (!alloc_nv12_fb(fd, &sess->fbs[i], canvas_w, canvas_h)) {
            sess->last_error = "Failed to allocate NV12 KMS framebuffers.";
            return false;
        }
    }

    int32_t dst_x = 0, dst_y = 0;
    uint32_t dst_w = sess->mode.hdisplay, dst_h = sess->mode.vdisplay;
    compute_aspect_rect(canvas_w, canvas_h,
                        sess->mode.hdisplay, sess->mode.vdisplay,
                        &dst_x, &dst_y, &dst_w, &dst_h);

    drmModeAtomicReq *req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, sess->connector_id, sess->prop_conn_crtc_id, sess->crtc_id);
    drmModeAtomicAddProperty(req, sess->crtc_id, sess->prop_crtc_active, 1);
    drmModeAtomicAddProperty(req, sess->crtc_id, sess->prop_crtc_mode_id, sess->mode_blob_id);

    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_crtc_id, sess->crtc_id);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_fb_id, sess->fbs[0].fb_id);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_src_x, 0);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_src_y, 0);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_src_w, (uint64_t)canvas_w << 16);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_src_h, (uint64_t)canvas_h << 16);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_crtc_x, (uint64_t)(int64_t)dst_x);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_crtc_y, (uint64_t)(int64_t)dst_y);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_crtc_w, dst_w);
    drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_crtc_h, dst_h);

    int ret = drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
    drmModeAtomicFree(req);
    if (ret != 0) {
        sess->last_error = std::string("Initial Atomic KMS modeset failed: ") + strerror(errno);
        return false;
    }

    sess->modeset_done = true;
    sess->displayed_idx = 0;
    sess->pending_idx = -1;
    sess->queued_idx = -1;
    return true;
}

static void cleanup_session_resources(DrmLeaseSession *sess)
{
    sess->shutting_down.store(true);

    if (sess->poll_thread_running) {
        uint64_t v = 1;
        if (sess->wakeup_fd >= 0 && write(sess->wakeup_fd, &v, sizeof(v)) < 0) {}
        pthread_join(sess->poll_thread, nullptr);
        sess->poll_thread_running = false;
    }
    if (sess->wakeup_fd >= 0) {
        close(sess->wakeup_fd);
        sess->wakeup_fd = -1;
    }

    if (sess->kms_initialized && sess->leased_fd >= 0) {
        /* Drain any single in-flight flip event */
        for (int tries = 0; tries < 4; tries++) {
            pthread_mutex_lock(&sess->kms_lock);
            bool inflight = (sess->pending_idx >= 0);
            pthread_mutex_unlock(&sess->kms_lock);
            if (!inflight)
                break;
            struct pollfd pfd{.fd = sess->leased_fd, .events = POLLIN, .revents = 0};
            if (poll(&pfd, 1, 25) > 0) {
                drmEventContext evctx{};
                evctx.version = DRM_EVENT_CONTEXT_VERSION;
                evctx.page_flip_handler = on_drm_page_flip;
                drmHandleEvent(sess->leased_fd, &evctx);
            }
        }

        if (sess->modeset_done && !sess->lease_finished.load()) {
            drmModeAtomicReq *req = drmModeAtomicAlloc();
            if (req) {
                drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_fb_id, 0);
                drmModeAtomicAddProperty(req, sess->plane_id, sess->prop_plane_crtc_id, 0);
                drmModeAtomicAddProperty(req, sess->crtc_id, sess->prop_crtc_active, 0);
                drmModeAtomicAddProperty(req, sess->crtc_id, sess->prop_crtc_mode_id, 0);
                drmModeAtomicAddProperty(req, sess->connector_id, sess->prop_conn_crtc_id, 0);
                drmModeAtomicCommit(sess->leased_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                drmModeAtomicFree(req);
            }
        }

        for (int i = 0; i < NUM_FBS; i++)
            free_nv12_fb(sess->leased_fd, &sess->fbs[i]);

        if (sess->mode_blob_id) {
            drmModeDestroyPropertyBlob(sess->leased_fd, sess->mode_blob_id);
            sess->mode_blob_id = 0;
        }
        sess->kms_initialized = false;
        sess->modeset_done = false;
    }

    if (sess->lease) {
        wp_drm_lease_v1_destroy(sess->lease);
        sess->lease = nullptr;
        if (sess->display)
            wl_display_roundtrip(sess->display);
    }
    if (sess->leased_fd >= 0) {
        close(sess->leased_fd);
        sess->leased_fd = -1;
    }

    if (sess->display) {
        for (auto *dev : sess->devices) {
            for (auto *conn : dev->connectors) {
                if (conn->proxy)
                    wp_drm_lease_connector_v1_destroy(conn->proxy);
                delete conn;
            }
            dev->connectors.clear();
            if (dev->drm_fd >= 0)
                close(dev->drm_fd);
            if (dev->proxy && !dev->released)
                wp_drm_lease_device_v1_release(dev->proxy);
        }
        wl_display_roundtrip(sess->display);
        for (auto *dev : sess->devices)
            delete dev;
        sess->devices.clear();

        if (sess->registry) {
            wl_registry_destroy(sess->registry);
            sess->registry = nullptr;
        }
        wl_display_disconnect(sess->display);
        sess->display = nullptr;
    }

    if (sess->gnome_detached) {
        run_gnome_helper("restore");
        sess->gnome_detached = false;
    }
}

/* ------------------------------------------------------------------------- */
/* obs_output_info callbacks                                                 */
/* ------------------------------------------------------------------------- */

static const char *drm_output_get_name(void *)
{
    return "Wayland DRM Lease Output";
}

static void *drm_output_create(obs_data_t *, obs_output_t *output)
{
    auto *sess = new DrmLeaseSession();
    sess->output = output;
    return sess;
}

static void drm_output_destroy(void *data)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    cleanup_session_resources(sess);
    pthread_mutex_destroy(&sess->kms_lock);
    delete sess;
}

static bool fail_start(DrmLeaseSession *sess)
{
    if (!sess->last_error.empty()) {
        blog(LOG_ERROR, "[obs-drm-lease] Start failed: %s", sess->last_error.c_str());
        obs_output_set_last_error(sess->output, sess->last_error.c_str());
    }
    cleanup_session_resources(sess);
    return false;
}

static bool drm_output_start(void *data)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    sess->shutting_down.store(false);
    sess->lease_finished.store(false);
    sess->flips_completed = 0;
    sess->frames_received = 0;
    sess->last_error.clear();

    struct obs_video_info ovi{};
    if (!obs_get_video_info(&ovi) || ovi.output_width == 0 || ovi.output_height == 0) {
        sess->last_error = "OBS video subsystem is not ready.";
        return fail_start(sess);
    }

    /* 1. Detach external display from GNOME desktop via Mutter DisplayConfig */
    std::string target_conn = "auto";
    std::string target_mode;
    HelperResult hres = run_gnome_helper("detach", "auto");
    if (hres.exit_code == 0) {
        sess->gnome_detached = true;
        if (!hres.connector.empty())
            target_conn = hres.connector;
        target_mode = hres.mode;
    } else {
        /* If not on GNOME or no external display, check whether a non-desktop connector is already leaseable */
        blog(LOG_WARNING, "[obs-drm-lease] gnome-lease-ctl detach returned %d: %s",
             hres.exit_code, hres.err.c_str());
    }

    /* 2. Connect to Wayland and request wp_drm_lease_v1 */
    sess->display = wl_display_connect(nullptr);
    if (!sess->display) {
        sess->last_error = "Failed to connect to Wayland display.";
        return fail_start(sess);
    }

    sess->registry = wl_display_get_registry(sess->display);
    wl_registry_add_listener(sess->registry, &kRegListener, sess);
    wl_display_roundtrip(sess->display);
    wl_display_roundtrip(sess->display);

    if (sess->devices.empty()) {
        sess->last_error = "Wayland compositor does not advertise wp_drm_lease_device_v1.";
        return fail_start(sess);
    }

    int64_t deadline = monotonic_ms() + 4000;
    sess->chosen_connector = find_connector(sess, target_conn);
    while (!sess->chosen_connector) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0 || dispatch_wl_timeout(sess->display, (int)rem) < 0)
            break;
        sess->chosen_connector = find_connector(sess, target_conn);
    }

    if (!sess->chosen_connector) {
        sess->last_error = !hres.err.empty()
                               ? hres.err
                               : ("Timed out waiting for leaseable connector '" + target_conn + "'.");
        return fail_start(sess);
    }

    sess->connector_id = sess->chosen_connector->connector_id;
    struct wp_drm_lease_request_v1 *req =
        wp_drm_lease_device_v1_create_lease_request(sess->chosen_connector->device->proxy);
    wp_drm_lease_request_v1_request_connector(req, sess->chosen_connector->proxy);
    sess->lease = wp_drm_lease_request_v1_submit(req);
    wp_drm_lease_v1_add_listener(sess->lease, &kLeaseListener, sess);

    deadline = monotonic_ms() + 4000;
    while (sess->leased_fd < 0 && !sess->lease_finished.load()) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0 || dispatch_wl_timeout(sess->display, (int)rem) < 0)
            break;
    }

    if (sess->leased_fd < 0) {
        sess->last_error = "Compositor denied or timed out granting DRM lease FD.";
        return fail_start(sess);
    }

    /* 3. Initialize Non-Blocking Atomic KMS and perform initial modeset */
    if (!setup_kms_and_initial_modeset(sess, target_mode, ovi.output_width, ovi.output_height)) {
        return fail_start(sess);
    }

    /* 4. Start background poll thread for DRM vblank events & Wayland lease status */
    sess->wakeup_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (sess->wakeup_fd < 0 ||
        pthread_create(&sess->poll_thread, nullptr, session_poll_thread, sess) != 0) {
        sess->last_error = "Failed to spawn DRM vblank event thread.";
        return fail_start(sess);
    }
    sess->poll_thread_running = true;

    /* 5. Attach directly to OBS raw NV12 program output */
    struct video_scale_info conv{};
    conv.format = VIDEO_FORMAT_NV12;
    conv.width = ovi.output_width;
    conv.height = ovi.output_height;
    conv.range = VIDEO_RANGE_PARTIAL;
    conv.colorspace = VIDEO_CS_709;

    obs_output_set_media(sess->output, obs_get_video(), nullptr);
    obs_output_set_video_conversion(sess->output, &conv);

    if (!obs_output_begin_data_capture(sess->output, 0)) {
        sess->last_error = "obs_output_begin_data_capture failed.";
        return fail_start(sess);
    }

    blog(LOG_INFO,
         "[obs-drm-lease] Active on '%s' (%s): KMS %ux%u@%.3fHz, OBS canvas %ux%u NV12",
         sess->chosen_connector->name.c_str(),
         sess->chosen_connector->description.c_str(),
         sess->mode.hdisplay, sess->mode.vdisplay, mode_hz(&sess->mode),
         ovi.output_width, ovi.output_height);
    return true;
}

static void drm_output_stop(void *data, uint64_t)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    obs_output_end_data_capture(sess->output);
    uint64_t flips = sess->flips_completed;
    uint64_t frames = sess->frames_received;
    cleanup_session_resources(sess);
    blog(LOG_INFO,
         "[obs-drm-lease] Stopped cleanly (frames=%" PRIu64 ", flips=%" PRIu64 ") and restored display.",
         frames, flips);
}

static void drm_output_raw_video(void *data, struct video_data *frame)
{
    auto *sess = static_cast<DrmLeaseSession *>(data);
    if (!frame || !frame->data[0] || !frame->data[1] ||
        sess->shutting_down.load() || sess->lease_finished.load())
        return;

    int write_idx = -1;
    pthread_mutex_lock(&sess->kms_lock);
    for (int i = 0; i < NUM_FBS; i++) {
        if (i != sess->displayed_idx && i != sess->pending_idx && i != sess->queued_idx) {
            write_idx = i;
            break;
        }
    }
    pthread_mutex_unlock(&sess->kms_lock);

    if (write_idx < 0)
        return;

    KmsFb &fb = sess->fbs[write_idx];
    const uint32_t w = fb.width;
    const uint32_t h = fb.height;

    /* Lock-free userspace copy into disjoint 4th mailbox buffer */
    const uint8_t *src_y = frame->data[0];
    const uint32_t stride_y = frame->linesize[0];
    if (stride_y == fb.pitch && stride_y == w) {
        memcpy(fb.map, src_y, (size_t)w * h);
    } else {
        for (uint32_t y = 0; y < h; y++)
            memcpy(fb.map + (size_t)y * fb.pitch, src_y + (size_t)y * stride_y, w);
    }

    const uint8_t *src_uv = frame->data[1];
    const uint32_t stride_uv = frame->linesize[1];
    uint8_t *dst_uv = fb.map + (size_t)fb.pitch * h;
    const uint32_t uv_h = h / 2;
    if (stride_uv == fb.pitch && stride_uv == w) {
        memcpy(dst_uv, src_uv, (size_t)w * uv_h);
    } else {
        for (uint32_t y = 0; y < uv_h; y++)
            memcpy(dst_uv + (size_t)y * fb.pitch, src_uv + (size_t)y * stride_uv, w);
    }

    pthread_mutex_lock(&sess->kms_lock);
    sess->frames_received++;
    if (sess->pending_idx < 0) {
        commit_flip_locked(sess, write_idx);
    } else {
        sess->queued_idx = write_idx;
    }
    pthread_mutex_unlock(&sess->kms_lock);
}

static struct obs_output_info g_drm_output_info = {};

/* ------------------------------------------------------------------------- */
/* Frontend Tools Menu Action + Hotkey Controller                            */
/* ------------------------------------------------------------------------- */

static QAction *g_menu_action = nullptr;
static obs_output_t *g_active_output = nullptr;
static obs_hotkey_id g_toggle_hotkey = OBS_INVALID_HOTKEY_ID;

static void stop_drm_projector()
{
    if (g_active_output) {
        if (obs_output_active(g_active_output))
            obs_output_force_stop(g_active_output);
        obs_output_release(g_active_output);
        g_active_output = nullptr;
    }
    if (g_menu_action && g_menu_action->isChecked()) {
        g_menu_action->blockSignals(true);
        g_menu_action->setChecked(false);
        g_menu_action->blockSignals(false);
    }
}

static bool start_drm_projector(bool show_dialog_on_error)
{
    if (g_active_output && obs_output_active(g_active_output))
        return true;

    stop_drm_projector();

    g_active_output = obs_output_create("wayland_drm_lease_output",
                                        "drm_lease_projector", nullptr, nullptr);
    if (!g_active_output)
        return false;

    if (!obs_output_start(g_active_output)) {
        auto *sess = static_cast<DrmLeaseSession *>(obs_output_get_type_data(g_active_output));
        /* Note: obs_output_get_type_data returns info.type_data, so store error via obs_output_set_last_error in start if needed */
        (void)sess;
        const char *err = obs_output_get_last_error(g_active_output);
        QString msg = (err && *err)
                          ? QString::fromUtf8(err)
                          : QStringLiteral("Failed to acquire Wayland DRM lease for external display.\nCheck that an external HDMI/DP monitor is connected.");
        obs_output_release(g_active_output);
        g_active_output = nullptr;

        if (g_menu_action) {
            g_menu_action->blockSignals(true);
            g_menu_action->setChecked(false);
            g_menu_action->blockSignals(false);
        }
        if (show_dialog_on_error) {
            auto *main_win = static_cast<QWidget *>(obs_frontend_get_main_window());
            QMessageBox::warning(main_win,
                                 QStringLiteral("DRM Lease Projector"),
                                 msg);
        }
        return false;
    }

    if (g_menu_action && !g_menu_action->isChecked()) {
        g_menu_action->blockSignals(true);
        g_menu_action->setChecked(true);
        g_menu_action->blockSignals(false);
    }
    return true;
}

static void request_ui_stop_from_revocation()
{
    if (!g_menu_action)
        return;
    QMetaObject::invokeMethod(
        g_menu_action,
        []() { stop_drm_projector(); },
        Qt::QueuedConnection);
}

static void on_toggle_hotkey(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
    if (!pressed)
        return;
    if (g_active_output && obs_output_active(g_active_output))
        stop_drm_projector();
    else
        start_drm_projector(false);
}

static void on_frontend_save(obs_data_t *save_data, bool saving, void *)
{
    if (g_toggle_hotkey == OBS_INVALID_HOTKEY_ID)
        return;
    if (saving) {
        obs_data_array_t *arr = obs_hotkey_save(g_toggle_hotkey);
        obs_data_set_array(save_data, "obs_drm_lease.toggle_hotkey", arr);
        obs_data_array_release(arr);
    } else {
        obs_data_array_t *arr = obs_data_get_array(save_data, "obs_drm_lease.toggle_hotkey");
        obs_hotkey_load(g_toggle_hotkey, arr);
        obs_data_array_release(arr);
    }
}

static void on_frontend_event(enum obs_frontend_event event, void *)
{
    if (event == OBS_FRONTEND_EVENT_EXIT ||
        event == OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN) {
        stop_drm_projector();
    }
}

bool obs_module_load(void)
{
    memset(&g_drm_output_info, 0, sizeof(g_drm_output_info));
    g_drm_output_info.id = "wayland_drm_lease_output";
    g_drm_output_info.flags = OBS_OUTPUT_VIDEO;
    g_drm_output_info.get_name = drm_output_get_name;
    g_drm_output_info.create = drm_output_create;
    g_drm_output_info.destroy = drm_output_destroy;
    g_drm_output_info.start = drm_output_start;
    g_drm_output_info.stop = drm_output_stop;
    g_drm_output_info.raw_video = drm_output_raw_video;
    obs_register_output(&g_drm_output_info);

    g_menu_action = static_cast<QAction *>(
        obs_frontend_add_tools_menu_qaction("DRM Lease Projector (External Display)"));
    if (g_menu_action) {
        g_menu_action->setCheckable(true);
        g_menu_action->setChecked(false);
        QObject::connect(g_menu_action, &QAction::triggered, [](bool checked) {
            if (checked)
                start_drm_projector(true);
            else
                stop_drm_projector();
        });
    }

    g_toggle_hotkey = obs_hotkey_register_frontend(
        "obs_drm_lease.toggle",
        "Toggle DRM Lease Projector (External Display)",
        on_toggle_hotkey,
        nullptr);

    obs_frontend_add_save_callback(on_frontend_save, nullptr);
    obs_frontend_add_event_callback(on_frontend_event, nullptr);

    blog(LOG_INFO, "[obs-drm-lease] Loaded Wayland DRM Lease Projector plugin.");
    return true;
}

void obs_module_unload(void)
{
    stop_drm_projector();
    obs_frontend_remove_event_callback(on_frontend_event, nullptr);
    obs_frontend_remove_save_callback(on_frontend_save, nullptr);
}
