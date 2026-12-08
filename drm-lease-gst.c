#define _GNU_SOURCE
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <glib-unix.h>
#include <glib.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <wayland-client.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm-lease-v1-client-protocol.h"

#define NUM_FBS 4

struct lease_connector {
    struct lease_device *device;
    struct wp_drm_lease_connector_v1 *proxy;
    char *name;
    char *description;
    uint32_t connector_id;
    bool done;
    bool withdrawn;
    struct wl_list link;
};

struct lease_device {
    struct app_state *app;
    struct wp_drm_lease_device_v1 *proxy;
    uint32_t registry_name;
    int drm_fd;
    bool done;
    bool released;
    struct wl_list connectors;
    struct wl_list link;
};

struct kms_fb {
    bool allocated;
    uint32_t fb_id;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
    uint8_t *map;
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
};

struct kms_atomic_ctx {
    bool initialized;
    bool modeset_done;
    uint32_t connector_id;
    uint32_t crtc_id;
    uint32_t plane_id;
    drmModeModeInfo mode;
    uint32_t mode_blob_id;

    /* Connector props */
    uint32_t prop_conn_crtc_id;
    /* CRTC props */
    uint32_t prop_crtc_active;
    uint32_t prop_crtc_mode_id;
    /* Plane props */
    uint32_t prop_plane_fb_id;
    uint32_t prop_plane_crtc_id;
    uint32_t prop_plane_src_x;
    uint32_t prop_plane_src_y;
    uint32_t prop_plane_src_w;
    uint32_t prop_plane_src_h;
    uint32_t prop_plane_crtc_x;
    uint32_t prop_plane_crtc_y;
    uint32_t prop_plane_crtc_w;
    uint32_t prop_plane_crtc_h;

    uint32_t fb_fourcc;
    uint32_t fb_width;
    uint32_t fb_height;
    struct kms_fb fbs[NUM_FBS];

    /* 4-slot lock-free-copy mailbox indices (protected by lock) */
    GMutex lock;
    int displayed_idx;
    int pending_idx;
    int queued_idx;
    int writing_idx;

    uint64_t flips_completed;
    uint64_t frames_received;
    uint64_t frames_replaced;
};

struct app_state {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_list devices;

    const char *wanted_connector;
    struct lease_connector *chosen_connector;
    struct wp_drm_lease_v1 *lease;
    int leased_fd;
    bool lease_finished;
    bool shutting_down;

    struct kms_atomic_ctx kms;

    GMainLoop *loop;
    guint timer_id;
    GstElement *pipeline;
    GstElement *appsink;
};

static void normalize_connector_name(const char *src, char *dst, size_t dst_sz) {
    if (!src || dst_sz == 0) {
        if (dst_sz > 0)
            dst[0] = '\0';
        return;
    }
    if (strncasecmp(src, "HDMI-A-", 7) == 0) {
        snprintf(dst, dst_sz, "HDMI-%s", src + 7);
    } else {
        snprintf(dst, dst_sz, "%s", src);
    }
}

static bool connector_name_matches(const char *actual, const char *wanted) {
    if (!actual)
        return false;
    if (!wanted || strcmp(wanted, "auto") == 0)
        return true;
    if (strcasecmp(actual, wanted) == 0)
        return true;

    char norm_a[64], norm_w[64];
    normalize_connector_name(actual, norm_a, sizeof(norm_a));
    normalize_connector_name(wanted, norm_w, sizeof(norm_w));
    return strcasecmp(norm_a, norm_w) == 0;
}

/* --- wp_drm_lease_connector_v1 callbacks --- */

static void connector_handle_name(void *data,
                                  struct wp_drm_lease_connector_v1 *proxy,
                                  const char *name) {
    (void)proxy;
    struct lease_connector *conn = data;
    free(conn->name);
    conn->name = strdup(name);
}

static void connector_handle_description(void *data,
                                         struct wp_drm_lease_connector_v1 *proxy,
                                         const char *description) {
    (void)proxy;
    struct lease_connector *conn = data;
    free(conn->description);
    conn->description = strdup(description);
}

static void connector_handle_id(void *data,
                                struct wp_drm_lease_connector_v1 *proxy,
                                uint32_t connector_id) {
    (void)proxy;
    struct lease_connector *conn = data;
    conn->connector_id = connector_id;
}

static void connector_handle_done(void *data,
                                  struct wp_drm_lease_connector_v1 *proxy) {
    (void)proxy;
    struct lease_connector *conn = data;
    conn->done = true;
}

static void connector_handle_withdrawn(void *data,
                                       struct wp_drm_lease_connector_v1 *proxy) {
    (void)proxy;
    struct lease_connector *conn = data;
    conn->withdrawn = true;
}

static const struct wp_drm_lease_connector_v1_listener connector_listener = {
    .name = connector_handle_name,
    .description = connector_handle_description,
    .connector_id = connector_handle_id,
    .done = connector_handle_done,
    .withdrawn = connector_handle_withdrawn,
};

/* --- wp_drm_lease_device_v1 callbacks --- */

static void device_handle_drm_fd(void *data,
                                 struct wp_drm_lease_device_v1 *proxy,
                                 int32_t fd) {
    (void)proxy;
    struct lease_device *dev = data;
    if (dev->drm_fd >= 0)
        close(dev->drm_fd);
    dev->drm_fd = fd;
}

static void device_handle_connector(void *data,
                                    struct wp_drm_lease_device_v1 *proxy,
                                    struct wp_drm_lease_connector_v1 *id) {
    (void)proxy;
    struct lease_device *dev = data;
    struct lease_connector *conn = calloc(1, sizeof(*conn));
    conn->device = dev;
    conn->proxy = id;
    wl_list_insert(&dev->connectors, &conn->link);
    wp_drm_lease_connector_v1_add_listener(id, &connector_listener, conn);
}

static void device_handle_done(void *data,
                               struct wp_drm_lease_device_v1 *proxy) {
    (void)proxy;
    struct lease_device *dev = data;
    dev->done = true;
}

static void device_handle_released(void *data,
                                   struct wp_drm_lease_device_v1 *proxy) {
    struct lease_device *dev = data;
    dev->released = true;
    wp_drm_lease_device_v1_destroy(proxy);
}

static const struct wp_drm_lease_device_v1_listener device_listener = {
    .drm_fd = device_handle_drm_fd,
    .connector = device_handle_connector,
    .done = device_handle_done,
    .released = device_handle_released,
};

/* --- wp_drm_lease_v1 callbacks --- */

static void lease_handle_lease_fd(void *data,
                                  struct wp_drm_lease_v1 *proxy,
                                  int32_t leased_fd) {
    (void)proxy;
    struct app_state *app = data;
    app->leased_fd = leased_fd;
}

static void lease_handle_finished(void *data,
                                  struct wp_drm_lease_v1 *proxy) {
    (void)proxy;
    struct app_state *app = data;
    fprintf(stderr, "[drm-lease] Compositor sent lease finished/revoked event.\n");
    app->lease_finished = true;
    if (app->loop && g_main_loop_is_running(app->loop))
        g_main_loop_quit(app->loop);
}

static const struct wp_drm_lease_v1_listener lease_listener = {
    .lease_fd = lease_handle_lease_fd,
    .finished = lease_handle_finished,
};

/* --- wl_registry callbacks --- */

static void registry_handle_global(void *data,
                                   struct wl_registry *registry,
                                   uint32_t name,
                                   const char *interface,
                                   uint32_t version) {
    (void)version;
    struct app_state *app = data;
    if (strcmp(interface, wp_drm_lease_device_v1_interface.name) == 0) {
        struct lease_device *dev = calloc(1, sizeof(*dev));
        dev->app = app;
        dev->registry_name = name;
        dev->drm_fd = -1;
        wl_list_init(&dev->connectors);
        dev->proxy = wl_registry_bind(registry, name,
                                      &wp_drm_lease_device_v1_interface, 1);
        wl_list_insert(&app->devices, &dev->link);
        wp_drm_lease_device_v1_add_listener(dev->proxy, &device_listener, dev);
    }
}

static void registry_handle_global_remove(void *data,
                                          struct wl_registry *registry,
                                          uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

/* --- Wayland polling helper --- */

static int dispatch_wayland_timeout(struct wl_display *display, int timeout_ms) {
    while (wl_display_prepare_read(display) != 0) {
        if (wl_display_dispatch_pending(display) < 0)
            return -1;
    }
    if (wl_display_flush(display) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(display);
        return -1;
    }

    struct pollfd pfd = {
        .fd = wl_display_get_fd(display),
        .events = POLLIN,
    };
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret > 0) {
        if (wl_display_read_events(display) < 0)
            return -1;
        return wl_display_dispatch_pending(display);
    }
    wl_display_cancel_read(display);
    return ret;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct lease_connector *find_matching_connector(struct app_state *app) {
    struct lease_device *dev;
    wl_list_for_each(dev, &app->devices, link) {
        struct lease_connector *conn;
        wl_list_for_each(conn, &dev->connectors, link) {
            if (conn->done && !conn->withdrawn &&
                connector_name_matches(conn->name, app->wanted_connector)) {
                return conn;
            }
        }
    }
    return NULL;
}

/* --- Non-Blocking Atomic KMS Helpers --- */

static double mode_vrefresh_hz(const drmModeModeInfo *m) {
    if (m->htotal == 0 || m->vtotal == 0)
        return (double)m->vrefresh;
    double hz = ((double)m->clock * 1000.0) / ((double)m->htotal * (double)m->vtotal);
    if (m->flags & DRM_MODE_FLAG_INTERLACE)
        hz *= 2.0;
    if (m->flags & DRM_MODE_FLAG_DBLSCAN)
        hz /= 2.0;
    return hz;
}

static bool parse_mode_spec(const char *spec, int *w, int *h, double *hz) {
    *w = 0;
    *h = 0;
    *hz = 0.0;
    if (!spec || !*spec)
        return false;
    int n = sscanf(spec, "%dx%d@%lf", w, h, hz);
    if (n == 3 && *w > 0 && *h > 0 && *hz > 0.0)
        return true;
    n = sscanf(spec, "%dx%d", w, h);
    if (n == 2 && *w > 0 && *h > 0)
        return true;
    return false;
}

static uint32_t get_drm_prop_id(int fd, uint32_t obj_id, uint32_t obj_type,
                                const char *prop_name, uint64_t *out_val) {
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
    if (!props)
        return 0;
    uint32_t found_id = 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (!p)
            continue;
        if (strcmp(p->name, prop_name) == 0) {
            found_id = p->prop_id;
            if (out_val)
                *out_val = props->prop_values[i];
            drmModeFreeProperty(p);
            break;
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return found_id;
}

static bool alloc_kms_fb(int fd, struct kms_fb *fb, uint32_t width, uint32_t height, uint32_t fourcc) {
    memset(fb, 0, sizeof(*fb));
    uint32_t alloc_w = width;
    uint32_t alloc_h = height;
    uint32_t bpp = 32;

    if (fourcc == DRM_FORMAT_NV12) {
        alloc_w = width;
        alloc_h = height + (height / 2);
        bpp = 8;
    } else if (fourcc == DRM_FORMAT_XRGB8888) {
        alloc_w = width;
        alloc_h = height;
        bpp = 32;
    } else {
        fprintf(stderr, "[drm-lease] Unsupported fourcc 0x%x\n", fourcc);
        return false;
    }

    struct drm_mode_create_dumb creq = {
        .width = alloc_w,
        .height = alloc_h,
        .bpp = bpp,
    };
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        fprintf(stderr, "[drm-lease] CREATE_DUMB failed: %s\n", strerror(errno));
        return false;
    }

    struct drm_mode_map_dumb mreq = { .handle = creq.handle };
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        fprintf(stderr, "[drm-lease] MAP_DUMB failed: %s\n", strerror(errno));
        struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        return false;
    }

    void *map = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    if (map == MAP_FAILED) {
        fprintf(stderr, "[drm-lease] mmap dumb buffer failed: %s\n", strerror(errno));
        struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        return false;
    }

    /* Initialize to black (RGB=0, NV12 Y=16 UV=128) */
    if (fourcc == DRM_FORMAT_NV12) {
        size_t y_bytes = (size_t)creq.pitch * height;
        memset(map, 16, y_bytes);
        memset((uint8_t *)map + y_bytes, 128, creq.size - y_bytes);
    } else {
        memset(map, 0, creq.size);
    }

    uint32_t handles[4] = { 0 };
    uint32_t pitches[4] = { 0 };
    uint32_t offsets[4] = { 0 };
    handles[0] = creq.handle;
    pitches[0] = creq.pitch;
    offsets[0] = 0;
    if (fourcc == DRM_FORMAT_NV12) {
        handles[1] = creq.handle;
        pitches[1] = creq.pitch;
        offsets[1] = creq.pitch * height;
    }

    uint32_t fb_id = 0;
    if (drmModeAddFB2(fd, width, height, fourcc, handles, pitches, offsets, &fb_id, 0) != 0) {
        fprintf(stderr, "[drm-lease] drmModeAddFB2 failed: %s\n", strerror(errno));
        munmap(map, creq.size);
        struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        return false;
    }

    fb->allocated = true;
    fb->fb_id = fb_id;
    fb->handle = creq.handle;
    fb->pitch = creq.pitch;
    fb->size = creq.size;
    fb->map = map;
    fb->width = width;
    fb->height = height;
    fb->fourcc = fourcc;
    return true;
}

static void free_kms_fb(int fd, struct kms_fb *fb) {
    if (!fb->allocated)
        return;
    if (fb->map && fb->size)
        munmap(fb->map, fb->size);
    if (fd >= 0) {
        drmModeRmFB(fd, fb->fb_id);
        struct drm_mode_destroy_dumb dreq = { .handle = fb->handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    memset(fb, 0, sizeof(*fb));
}

static void compute_aspect_rect(uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h,
                                int32_t *out_x, int32_t *out_y,
                                uint32_t *out_w, uint32_t *out_h) {
    if (src_w == 0 || src_h == 0 || (src_w == dst_w && src_h == dst_h)) {
        *out_x = 0;
        *out_y = 0;
        *out_w = dst_w;
        *out_h = dst_h;
        return;
    }
    uint64_t lhs = (uint64_t)src_w * dst_h;
    uint64_t rhs = (uint64_t)dst_w * src_h;
    if (lhs >= rhs) {
        *out_w = dst_w;
        *out_h = (uint32_t)(((uint64_t)dst_w * src_h) / src_w);
        *out_x = 0;
        *out_y = (int32_t)(dst_h - *out_h) / 2;
    } else {
        *out_h = dst_h;
        *out_w = (uint32_t)(((uint64_t)dst_h * src_w) / src_h);
        *out_y = 0;
        *out_x = (int32_t)(dst_w - *out_w) / 2;
    }
}

static bool init_kms_atomic(int fd, uint32_t connector_id, const char *mode_spec,
                            struct kms_atomic_ctx *kms) {
    memset(kms, 0, sizeof(*kms));
    g_mutex_init(&kms->lock);
    kms->displayed_idx = -1;
    kms->pending_idx = -1;
    kms->queued_idx = -1;
    kms->writing_idx = -1;
    kms->connector_id = connector_id;

    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0) {
        fprintf(stderr, "[drm-lease] DRM_CLIENT_CAP_UNIVERSAL_PLANES failed: %s\n", strerror(errno));
        return false;
    }
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
        fprintf(stderr, "[drm-lease] DRM_CLIENT_CAP_ATOMIC failed: %s\n", strerror(errno));
        return false;
    }

    drmModeRes *res = drmModeGetResources(fd);
    if (!res || res->count_crtcs < 1) {
        fprintf(stderr, "[drm-lease] Lease has no CRTCs\n");
        if (res)
            drmModeFreeResources(res);
        return false;
    }
    kms->crtc_id = res->crtcs[0];
    uint32_t crtc_mask = 1u << 0;

    drmModeConnector *conn = drmModeGetConnector(fd, connector_id);
    if (!conn || conn->count_modes < 1) {
        fprintf(stderr, "[drm-lease] Failed to read modes on connector %u\n", connector_id);
        if (conn)
            drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        return false;
    }

    int want_w = 0, want_h = 0;
    double want_hz = 0.0;
    bool have_spec = parse_mode_spec(mode_spec, &want_w, &want_h, &want_hz);

    const drmModeModeInfo *best = NULL;
    double best_diff = 1e9;
    for (int i = 0; i < conn->count_modes; i++) {
        const drmModeModeInfo *m = &conn->modes[i];
        if (m->flags & DRM_MODE_FLAG_INTERLACE)
            continue;
        if (have_spec) {
            if ((int)m->hdisplay != want_w || (int)m->vdisplay != want_h)
                continue;
            double hz = mode_vrefresh_hz(m);
            if (want_hz <= 0.0) {
                if (!best || (m->type & DRM_MODE_TYPE_PREFERRED)) {
                    best = m;
                    if (m->type & DRM_MODE_TYPE_PREFERRED)
                        break;
                }
            } else {
                double diff = hz > want_hz ? (hz - want_hz) : (want_hz - hz);
                if (diff < best_diff) {
                    best_diff = diff;
                    best = m;
                }
            }
        } else {
            if (!best || (m->type & DRM_MODE_TYPE_PREFERRED)) {
                best = m;
                if (m->type & DRM_MODE_TYPE_PREFERRED)
                    break;
            }
        }
    }
    if (!best)
        best = &conn->modes[0];
    kms->mode = *best;

    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    /* Find leased primary plane */
    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
    if (!pres) {
        fprintf(stderr, "[drm-lease] drmModeGetPlaneResources failed\n");
        return false;
    }
    for (uint32_t i = 0; i < pres->count_planes; i++) {
        drmModePlane *p = drmModeGetPlane(fd, pres->planes[i]);
        if (!p)
            continue;
        if (p->possible_crtcs & crtc_mask) {
            uint64_t ptype = 0;
            if (get_drm_prop_id(fd, p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &ptype) != 0) {
                if (ptype == DRM_PLANE_TYPE_PRIMARY || kms->plane_id == 0)
                    kms->plane_id = p->plane_id;
            }
        }
        drmModeFreePlane(p);
        if (kms->plane_id != 0) {
            uint64_t ptype = 0;
            get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "type", &ptype);
            if (ptype == DRM_PLANE_TYPE_PRIMARY)
                break;
        }
    }
    drmModeFreePlaneResources(pres);

    if (kms->plane_id == 0) {
        fprintf(stderr, "[drm-lease] Could not find primary plane in lease\n");
        return false;
    }

    /* Resolve atomic property IDs */
    kms->prop_conn_crtc_id  = get_drm_prop_id(fd, kms->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
    kms->prop_crtc_active   = get_drm_prop_id(fd, kms->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
    kms->prop_crtc_mode_id  = get_drm_prop_id(fd, kms->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
    kms->prop_plane_fb_id   = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
    kms->prop_plane_crtc_id = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
    kms->prop_plane_src_x   = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X", NULL);
    kms->prop_plane_src_y   = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y", NULL);
    kms->prop_plane_src_w   = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W", NULL);
    kms->prop_plane_src_h   = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H", NULL);
    kms->prop_plane_crtc_x  = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X", NULL);
    kms->prop_plane_crtc_y  = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y", NULL);
    kms->prop_plane_crtc_w  = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W", NULL);
    kms->prop_plane_crtc_h  = get_drm_prop_id(fd, kms->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H", NULL);

    if (!kms->prop_conn_crtc_id || !kms->prop_crtc_active || !kms->prop_crtc_mode_id ||
        !kms->prop_plane_fb_id || !kms->prop_plane_crtc_id) {
        fprintf(stderr, "[drm-lease] Missing required atomic KMS properties\n");
        return false;
    }

    if (drmModeCreatePropertyBlob(fd, &kms->mode, sizeof(kms->mode), &kms->mode_blob_id) != 0) {
        fprintf(stderr, "[drm-lease] drmModeCreatePropertyBlob failed: %s\n", strerror(errno));
        return false;
    }

    fprintf(stderr,
            "[drm-lease] Atomic KMS ready: connector=%u crtc=%u plane=%u mode=%ux%u@%.3fHz\n",
            kms->connector_id, kms->crtc_id, kms->plane_id,
            kms->mode.hdisplay, kms->mode.vdisplay, mode_vrefresh_hz(&kms->mode));

    kms->initialized = true;
    return true;
}

static bool ensure_kms_fb_pool(int fd, struct kms_atomic_ctx *kms,
                               uint32_t width, uint32_t height, uint32_t fourcc) {
    if (kms->fbs[0].allocated &&
        kms->fb_width == width && kms->fb_height == height && kms->fb_fourcc == fourcc) {
        return true;
    }
    for (int i = 0; i < NUM_FBS; i++)
        free_kms_fb(fd, &kms->fbs[i]);

    for (int i = 0; i < NUM_FBS; i++) {
        if (!alloc_kms_fb(fd, &kms->fbs[i], width, height, fourcc))
            return false;
    }
    kms->fb_width = width;
    kms->fb_height = height;
    kms->fb_fourcc = fourcc;
    return true;
}

/* Must be called with kms->lock held */
static bool commit_atomic_buffer_locked(struct app_state *app, int buf_idx) {
    struct kms_atomic_ctx *kms = &app->kms;
    struct kms_fb *fb = &kms->fbs[buf_idx];

    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req)
        return false;

    uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;

    if (!kms->modeset_done) {
        /* Single initial modeset commit to activate the leased CRTC */
        int32_t dst_x = 0, dst_y = 0;
        uint32_t dst_w = kms->mode.hdisplay, dst_h = kms->mode.vdisplay;
        compute_aspect_rect(fb->width, fb->height,
                            kms->mode.hdisplay, kms->mode.vdisplay,
                            &dst_x, &dst_y, &dst_w, &dst_h);

        drmModeAtomicAddProperty(req, kms->connector_id, kms->prop_conn_crtc_id, kms->crtc_id);
        drmModeAtomicAddProperty(req, kms->crtc_id, kms->prop_crtc_active, 1);
        drmModeAtomicAddProperty(req, kms->crtc_id, kms->prop_crtc_mode_id, kms->mode_blob_id);

        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_crtc_id, kms->crtc_id);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_fb_id, fb->fb_id);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_src_x, 0);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_src_y, 0);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_src_w, (uint64_t)fb->width << 16);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_src_h, (uint64_t)fb->height << 16);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_crtc_x, (uint64_t)(int64_t)dst_x);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_crtc_y, (uint64_t)(int64_t)dst_y);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_crtc_w, dst_w);
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_crtc_h, dst_h);

        flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT;
    } else {
        /* Fast-path non-blocking plane FB flip: only touches plane FB_ID (~30 us, never locks eDP-1) */
        drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_fb_id, fb->fb_id);
    }

    int ret = drmModeAtomicCommit(app->leased_fd, req, flags, app);
    drmModeAtomicFree(req);

    if (ret != 0) {
        if (errno == EBUSY) {
            /* Vblank flip still in flight; keep queued for page_flip_handler */
            kms->queued_idx = buf_idx;
            return true;
        }
        fprintf(stderr, "[drm-lease] drmModeAtomicCommit failed: %s\n", strerror(errno));
        return false;
    }

    kms->modeset_done = true;
    kms->pending_idx = buf_idx;
    return true;
}

static void on_page_flip_event(int fd, unsigned int frame,
                               unsigned int sec, unsigned int usec,
                               void *data) {
    (void)fd;
    (void)frame;
    (void)sec;
    (void)usec;
    struct app_state *app = data;
    struct kms_atomic_ctx *kms = &app->kms;

    g_mutex_lock(&kms->lock);
    if (kms->pending_idx >= 0) {
        kms->displayed_idx = kms->pending_idx;
        kms->pending_idx = -1;
        kms->flips_completed++;
    }
    if (!app->shutting_down && kms->queued_idx >= 0) {
        int next = kms->queued_idx;
        kms->queued_idx = -1;
        commit_atomic_buffer_locked(app, next);
    }
    g_mutex_unlock(&kms->lock);
}

static gboolean on_drm_fd_ready(gint fd, GIOCondition condition, gpointer user_data) {
    (void)user_data;
    if (condition & (G_IO_ERR | G_IO_HUP))
        return G_SOURCE_REMOVE;

    drmEventContext evctx = {
        .version = DRM_EVENT_CONTEXT_VERSION,
        .page_flip_handler = on_page_flip_event,
    };
    drmHandleEvent(fd, &evctx);
    return G_SOURCE_CONTINUE;
}

static void teardown_kms_atomic(int fd, struct kms_atomic_ctx *kms) {
    if (!kms->initialized)
        return;

    /* Drain any single in-flight non-blocking page flip before disabling CRTC */
    for (int tries = 0; tries < 5; tries++) {
        g_mutex_lock(&kms->lock);
        bool inflight = (kms->pending_idx >= 0);
        g_mutex_unlock(&kms->lock);
        if (!inflight)
            break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (poll(&pfd, 1, 25) > 0) {
            drmEventContext evctx = {
                .version = DRM_EVENT_CONTEXT_VERSION,
                .page_flip_handler = on_page_flip_event,
            };
            drmHandleEvent(fd, &evctx);
        }
    }

    if (kms->modeset_done && fd >= 0) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        if (req) {
            drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_fb_id, 0);
            drmModeAtomicAddProperty(req, kms->plane_id, kms->prop_plane_crtc_id, 0);
            drmModeAtomicAddProperty(req, kms->crtc_id, kms->prop_crtc_active, 0);
            drmModeAtomicAddProperty(req, kms->crtc_id, kms->prop_crtc_mode_id, 0);
            drmModeAtomicAddProperty(req, kms->connector_id, kms->prop_conn_crtc_id, 0);
            drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
            drmModeAtomicFree(req);
        }
    }

    for (int i = 0; i < NUM_FBS; i++)
        free_kms_fb(fd, &kms->fbs[i]);

    if (kms->mode_blob_id && fd >= 0)
        drmModeDestroyPropertyBlob(fd, kms->mode_blob_id);

    g_mutex_clear(&kms->lock);
    kms->initialized = false;
}

/* --- GStreamer appsink callback (lock-free frame copy + non-blocking atomic flip) --- */

static void copy_video_frame_to_fb(const GstVideoFrame *vframe, struct kms_fb *fb) {
    uint32_t w = fb->width;
    uint32_t h = fb->height;

    if (fb->fourcc == DRM_FORMAT_NV12) {
        const uint8_t *src_y = GST_VIDEO_FRAME_PLANE_DATA(vframe, 0);
        uint32_t stride_y = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 0);
        uint8_t *dst_y = fb->map;
        if (stride_y == fb->pitch && stride_y == w) {
            memcpy(dst_y, src_y, (size_t)w * h);
        } else {
            for (uint32_t y = 0; y < h; y++)
                memcpy(dst_y + (size_t)y * fb->pitch, src_y + (size_t)y * stride_y, w);
        }

        const uint8_t *src_uv = GST_VIDEO_FRAME_PLANE_DATA(vframe, 1);
        uint32_t stride_uv = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 1);
        uint8_t *dst_uv = fb->map + (size_t)fb->pitch * h;
        uint32_t uv_h = h / 2;
        if (stride_uv == fb->pitch && stride_uv == w) {
            memcpy(dst_uv, src_uv, (size_t)w * uv_h);
        } else {
            for (uint32_t y = 0; y < uv_h; y++)
                memcpy(dst_uv + (size_t)y * fb->pitch, src_uv + (size_t)y * stride_uv, w);
        }
    } else {
        /* BGRx / BGRA -> XRGB8888 */
        const uint8_t *src = GST_VIDEO_FRAME_PLANE_DATA(vframe, 0);
        uint32_t src_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vframe, 0);
        uint32_t row_bytes = w * 4;
        if (src_stride == fb->pitch) {
            memcpy(fb->map, src, (size_t)fb->pitch * h);
        } else {
            for (uint32_t y = 0; y < h; y++)
                memcpy(fb->map + (size_t)y * fb->pitch, src + (size_t)y * src_stride, row_bytes);
        }
    }
}

static GstFlowReturn on_new_sample(GstAppSink *appsink, gpointer user_data) {
    struct app_state *app = user_data;
    struct kms_atomic_ctx *kms = &app->kms;

    GstSample *sample = gst_app_sink_pull_sample(appsink);
    if (!sample)
        return GST_FLOW_EOS;

    if (app->shutting_down || app->lease_finished) {
        gst_sample_unref(sample);
        return GST_FLOW_EOS;
    }

    GstCaps *caps = gst_sample_get_caps(sample);
    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstVideoInfo vinfo;
    if (!caps || !buf || !gst_video_info_from_caps(&vinfo, caps)) {
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }

    uint32_t w = (uint32_t)GST_VIDEO_INFO_WIDTH(&vinfo);
    uint32_t h = (uint32_t)GST_VIDEO_INFO_HEIGHT(&vinfo);
    GstVideoFormat fmt = GST_VIDEO_INFO_FORMAT(&vinfo);
    uint32_t fourcc = (fmt == GST_VIDEO_FORMAT_NV12) ? DRM_FORMAT_NV12 : DRM_FORMAT_XRGB8888;

    int write_idx = -1;
    g_mutex_lock(&kms->lock);
    if (!ensure_kms_fb_pool(app->leased_fd, kms, w, h, fourcc)) {
        g_mutex_unlock(&kms->lock);
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }
    /* Pick the guaranteed-free 4th buffer disjoint from displayed, pending, and queued */
    for (int i = 0; i < NUM_FBS; i++) {
        if (i != kms->displayed_idx && i != kms->pending_idx && i != kms->queued_idx) {
            write_idx = i;
            break;
        }
    }
    kms->writing_idx = write_idx;
    g_mutex_unlock(&kms->lock);

    if (write_idx < 0) {
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    /* Copy pixels in userspace WITHOUT holding any mutex or kernel lock */
    GstVideoFrame vframe;
    if (!gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }
    copy_video_frame_to_fb(&vframe, &kms->fbs[write_idx]);
    gst_video_frame_unmap(&vframe);
    gst_sample_unref(sample);

    /* Submit non-blocking atomic flip (or update mailbox slot if a flip is in flight) */
    g_mutex_lock(&kms->lock);
    kms->writing_idx = -1;
    kms->frames_received++;
    if (kms->pending_idx < 0) {
        commit_atomic_buffer_locked(app, write_idx);
    } else {
        if (kms->queued_idx >= 0)
            kms->frames_replaced++;
        kms->queued_idx = write_idx;
    }
    g_mutex_unlock(&kms->lock);

    return GST_FLOW_OK;
}

static void log_leased_objects(int leased_fd) {
    drmModeObjectListPtr objs = drmModeGetLease(leased_fd);
    if (!objs)
        return;
    fprintf(stderr, "[drm-lease] Granted lease FD=%d with %u kernel DRM objects:",
            leased_fd, objs->count);
    for (uint32_t i = 0; i < objs->count; i++)
        fprintf(stderr, " %u", objs->objects[i]);
    fprintf(stderr, "\n");
    drmFree(objs);
}

/* --- GLib mainloop callbacks --- */

static gboolean on_wayland_fd_ready(gint fd, GIOCondition condition, gpointer user_data) {
    (void)fd;
    struct app_state *app = user_data;
    if (condition & (G_IO_ERR | G_IO_HUP)) {
        fprintf(stderr, "[drm-lease] Wayland socket hangup/error.\n");
        if (app->loop)
            g_main_loop_quit(app->loop);
        return G_SOURCE_REMOVE;
    }
    if (wl_display_dispatch(app->display) < 0) {
        fprintf(stderr, "[drm-lease] wl_display_dispatch failed: %s\n", strerror(errno));
        if (app->loop)
            g_main_loop_quit(app->loop);
        return G_SOURCE_REMOVE;
    }
    wl_display_flush(app->display);
    return G_SOURCE_CONTINUE;
}

static gboolean on_unix_signal(gpointer user_data) {
    struct app_state *app = user_data;
    fprintf(stderr, "\n[drm-lease] Signal received, shutting down cleanly...\n");
    app->shutting_down = true;
    if (app->loop && g_main_loop_is_running(app->loop))
        g_main_loop_quit(app->loop);
    return G_SOURCE_REMOVE;
}

static gboolean on_duration_timeout(gpointer user_data) {
    struct app_state *app = user_data;
    app->timer_id = 0;
    app->shutting_down = true;
    fprintf(stderr, "[drm-lease] Duration elapsed, stopping pipeline...\n");
    if (app->loop && g_main_loop_is_running(app->loop))
        g_main_loop_quit(app->loop);
    return G_SOURCE_REMOVE;
}

static gboolean on_gst_bus_msg(GstBus *bus, GstMessage *msg, gpointer user_data) {
    (void)bus;
    struct app_state *app = user_data;
    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_EOS:
        fprintf(stderr, "[drm-lease] End of stream.\n");
        if (app->loop)
            g_main_loop_quit(app->loop);
        break;
    case GST_MESSAGE_ERROR: {
        GError *err = NULL;
        gchar *dbg = NULL;
        gst_message_parse_error(msg, &err, &dbg);
        fprintf(stderr, "[drm-lease] GStreamer ERROR from %s: %s\n",
                GST_OBJECT_NAME(msg->src), err ? err->message : "unknown");
        if (dbg)
            fprintf(stderr, "[drm-lease] Debug details: %s\n", dbg);
        g_clear_error(&err);
        g_free(dbg);
        if (app->loop)
            g_main_loop_quit(app->loop);
        break;
    }
    default:
        break;
    }
    return G_SOURCE_CONTINUE;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [OPTIONS]\n"
            "\n"
            "Options:\n"
            "  -c, --connector NAME   Target connector (default: HDMI-1; matches HDMI-A-1 too)\n"
            "  -m, --mode WxH[@HZ]    Target KMS mode (default: connector preferred, or e.g. 1920x1080@60)\n"
            "  -p, --pipeline STR     GStreamer source pipeline feeding our non-blocking Atomic KMS sink\n"
            "                         (default: videotestsrc is-live=true pattern=smpte !\n"
            "                                   video/x-raw,format=NV12,width=1920,height=1080,framerate=60/1 ! queue)\n"
            "  -d, --duration SEC     Auto-exit after SEC seconds (0 = run until Ctrl+C)\n"
            "  -t, --timeout MS       Max wait for connector/lease in ms (default: 5000)\n"
            "  -l, --list             List currently leaseable Wayland connectors and exit\n"
            "  -h, --help             Show this help\n",
            prog);
}

int main(int argc, char **argv) {
    const char *connector_arg = "HDMI-1";
    const char *mode_arg = "1920x1080@60";
    const char *pipeline_arg =
        "videotestsrc is-live=true pattern=smpte ! "
        "video/x-raw,format=NV12,width=1920,height=1080,framerate=60/1 ! queue";
    int duration_sec = 0;
    int timeout_ms = 5000;
    bool list_only = false;

    static const struct option long_opts[] = {
        { "connector", required_argument, NULL, 'c' },
        { "mode",      required_argument, NULL, 'm' },
        { "pipeline",  required_argument, NULL, 'p' },
        { "duration",  required_argument, NULL, 'd' },
        { "timeout",   required_argument, NULL, 't' },
        { "list",      no_argument,       NULL, 'l' },
        { "help",      no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "c:m:p:d:t:lh", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'c': connector_arg = optarg; break;
        case 'm': mode_arg = optarg; break;
        case 'p': pipeline_arg = optarg; break;
        case 'd': duration_sec = atoi(optarg); break;
        case 't': timeout_ms = atoi(optarg); break;
        case 'l': list_only = true; break;
        case 'h':
            print_usage(argv[0]);
            return 0;
        default:
            print_usage(argv[0]);
            return 1;
        }
    }

    gst_init(&argc, &argv);

    struct app_state app = {
        .wanted_connector = connector_arg,
        .leased_fd = -1,
    };
    wl_list_init(&app.devices);

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "[drm-lease] Failed to connect to Wayland display.\n");
        return 1;
    }

    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &registry_listener, &app);
    wl_display_roundtrip(app.display);
    wl_display_roundtrip(app.display);

    if (wl_list_empty(&app.devices)) {
        fprintf(stderr, "[drm-lease] Compositor did not advertise wp_drm_lease_device_v1.\n");
        wl_display_disconnect(app.display);
        return 1;
    }

    if (list_only) {
        int count = 0;
        struct lease_device *dev;
        wl_list_for_each(dev, &app.devices, link) {
            struct lease_connector *conn;
            wl_list_for_each(conn, &dev->connectors, link) {
                if (conn->done && !conn->withdrawn) {
                    printf("Connector: %-10s  DRM ID: %-4u  Description: %s\n",
                           conn->name ? conn->name : "(null)",
                           conn->connector_id,
                           conn->description ? conn->description : "");
                    count++;
                }
            }
        }
        if (count == 0)
            printf("No connectors currently marked available for lease (use gdctl --for-lease-monitor).\n");
        wl_display_disconnect(app.display);
        return 0;
    }

    int64_t deadline = now_ms() + timeout_ms;
    app.chosen_connector = find_matching_connector(&app);
    while (!app.chosen_connector) {
        int64_t rem = deadline - now_ms();
        if (rem <= 0)
            break;
        if (dispatch_wayland_timeout(app.display, (int)rem) < 0)
            break;
        app.chosen_connector = find_matching_connector(&app);
    }

    if (!app.chosen_connector) {
        fprintf(stderr,
                "[drm-lease] Timed out waiting for leaseable connector '%s'.\n"
                "            Use: gdctl set ... --for-lease-monitor %s\n",
                connector_arg, connector_arg);
        wl_display_disconnect(app.display);
        return 1;
    }

    fprintf(stderr, "[drm-lease] Found leaseable connector '%s' (DRM connector_id=%u, '%s')\n",
            app.chosen_connector->name,
            app.chosen_connector->connector_id,
            app.chosen_connector->description ? app.chosen_connector->description : "");

    struct wp_drm_lease_request_v1 *req =
        wp_drm_lease_device_v1_create_lease_request(app.chosen_connector->device->proxy);
    wp_drm_lease_request_v1_request_connector(req, app.chosen_connector->proxy);
    app.lease = wp_drm_lease_request_v1_submit(req);
    wp_drm_lease_v1_add_listener(app.lease, &lease_listener, &app);

    deadline = now_ms() + timeout_ms;
    while (app.leased_fd < 0 && !app.lease_finished) {
        int64_t rem = deadline - now_ms();
        if (rem <= 0)
            break;
        if (dispatch_wayland_timeout(app.display, (int)rem) < 0)
            break;
    }

    if (app.leased_fd < 0) {
        fprintf(stderr, "[drm-lease] Failed to acquire DRM lease FD.\n");
        if (app.lease)
            wp_drm_lease_v1_destroy(app.lease);
        wl_display_disconnect(app.display);
        return 1;
    }

    log_leased_objects(app.leased_fd);

    if (!init_kms_atomic(app.leased_fd, app.chosen_connector->connector_id, mode_arg, &app.kms)) {
        wp_drm_lease_v1_destroy(app.lease);
        close(app.leased_fd);
        wl_display_disconnect(app.display);
        return 1;
    }

    gchar *full_pipeline = g_strdup_printf(
        "%s ! videoconvert ! video/x-raw,format=(string){NV12,BGRx} ! "
        "appsink name=leasesink max-buffers=2 drop=true sync=true",
        pipeline_arg);

    fprintf(stderr, "[drm-lease] Launching GStreamer pipeline (Non-Blocking Atomic KMS):\n            %s\n",
            full_pipeline);
    GError *gst_err = NULL;
    app.pipeline = gst_parse_launch(full_pipeline, &gst_err);
    g_free(full_pipeline);

    if (!app.pipeline || gst_err) {
        fprintf(stderr, "[drm-lease] Failed to parse pipeline: %s\n",
                gst_err ? gst_err->message : "unknown");
        g_clear_error(&gst_err);
        teardown_kms_atomic(app.leased_fd, &app.kms);
        wp_drm_lease_v1_destroy(app.lease);
        close(app.leased_fd);
        wl_display_disconnect(app.display);
        return 1;
    }

    app.appsink = gst_bin_get_by_name(GST_BIN(app.pipeline), "leasesink");
    GstAppSinkCallbacks cbs = {
        .new_sample = on_new_sample,
    };
    gst_app_sink_set_callbacks(GST_APP_SINK(app.appsink), &cbs, &app, NULL);

    app.loop = g_main_loop_new(NULL, FALSE);

    GstBus *bus = gst_element_get_bus(app.pipeline);
    guint bus_watch_id = gst_bus_add_watch(bus, on_gst_bus_msg, &app);
    gst_object_unref(bus);

    guint wl_watch_id = g_unix_fd_add(wl_display_get_fd(app.display),
                                      G_IO_IN | G_IO_ERR | G_IO_HUP,
                                      on_wayland_fd_ready,
                                      &app);
    guint drm_watch_id = g_unix_fd_add(app.leased_fd,
                                       G_IO_IN | G_IO_ERR | G_IO_HUP,
                                       on_drm_fd_ready,
                                       &app);
    guint sigint_id = g_unix_signal_add(SIGINT, on_unix_signal, &app);
    guint sigterm_id = g_unix_signal_add(SIGTERM, on_unix_signal, &app);
    if (duration_sec > 0)
        app.timer_id = g_timeout_add_seconds((guint)duration_sec, on_duration_timeout, &app);

    int64_t t_start = now_ms();
    GstStateChangeReturn sret = gst_element_set_state(app.pipeline, GST_STATE_PLAYING);
    if (sret == GST_STATE_CHANGE_FAILURE) {
        fprintf(stderr, "[drm-lease] GStreamer failed to enter PLAYING state.\n");
    } else {
        wl_display_flush(app.display);
        g_main_loop_run(app.loop);
    }
    app.shutting_down = true;
    double elapsed_s = (double)(now_ms() - t_start) / 1000.0;

    if (app.timer_id)
        g_source_remove(app.timer_id);
    g_source_remove(sigint_id);
    g_source_remove(sigterm_id);
    g_source_remove(drm_watch_id);
    g_source_remove(wl_watch_id);
    g_source_remove(bus_watch_id);

    gst_element_set_state(app.pipeline, GST_STATE_NULL);
    gst_object_unref(app.appsink);
    gst_object_unref(app.pipeline);
    g_main_loop_unref(app.loop);

    double fps = elapsed_s > 0.0 ? ((double)app.kms.flips_completed / elapsed_s) : 0.0;
    fprintf(stderr,
            "[drm-lease] Atomic KMS stats: flips=%" PRIu64 " frames_in=%" PRIu64
            " mailbox_replaced=%" PRIu64 " elapsed=%.2fs fps=%.2f\n",
            app.kms.flips_completed, app.kms.frames_received,
            app.kms.frames_replaced, elapsed_s, fps);

    teardown_kms_atomic(app.leased_fd, &app.kms);

    if (app.lease) {
        wp_drm_lease_v1_destroy(app.lease);
        wl_display_roundtrip(app.display);
    }
    if (app.leased_fd >= 0)
        close(app.leased_fd);

    struct lease_device *dev, *dev_tmp;
    wl_list_for_each_safe(dev, dev_tmp, &app.devices, link) {
        struct lease_connector *conn, *conn_tmp;
        wl_list_for_each_safe(conn, conn_tmp, &dev->connectors, link) {
            wp_drm_lease_connector_v1_destroy(conn->proxy);
            free(conn->name);
            free(conn->description);
            free(conn);
        }
        if (dev->drm_fd >= 0)
            close(dev->drm_fd);
        wp_drm_lease_device_v1_release(dev->proxy);
    }
    wl_display_roundtrip(app.display);
    wl_registry_destroy(app.registry);
    wl_display_disconnect(app.display);

    fprintf(stderr, "[drm-lease] Cleanly released DRM lease.\n");
    return 0;
}
