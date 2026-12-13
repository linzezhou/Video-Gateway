
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <drm.h>

#include "gateway.h"

typedef struct {
    frame_t *frame;
    uint32_t fb;
} displayed_t;

static struct {
    int fd;
    uint32_t conn, crtc, plane, mode_blob;
    uint32_t conn_crtc, crtc_active, crtc_mode;
    uint32_t plane_fb, plane_crtc;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t dst_x, dst_y, dst_w, dst_h;
    drmModeModeInfo mode;
    uint32_t width, height, fourcc;
    int configured, pending;
    displayed_t current, next;
} D = { .fd = -1 };

static uint32_t prop_id(uint32_t object, uint32_t type,
                        const char *name)
{
    drmModeObjectProperties *p =
        drmModeObjectGetProperties(D.fd, object, type);

    uint32_t found = 0;
    if (!p) return 0;

    for (uint32_t i = 0; i < p->count_props; ++i) {
        drmModePropertyRes *v =
            drmModeGetProperty(D.fd, p->props[i]);

        if (v) {
            if (!strcmp(v->name, name))
                found = v->prop_id;
            drmModeFreeProperty(v);
        }

        if (found) break;
    }

    drmModeFreeObjectProperties(p);
    return found;
}

static int supports_format(drmModePlane *plane,
                           uint32_t fourcc)
{
    for (uint32_t i = 0; i < plane->count_formats; ++i) {
        if (plane->formats[i] == fourcc)
            return 1;
    }
    return 0;
}

static int choose_output(void)
{
    drmModeRes *res = drmModeGetResources(D.fd);
    if (!res) return -1;

    int result = -1;

    /* Prefer HDMI-A-1, then any connected output. */
    for (int pass = 0; pass < 2 && result; ++pass) {
        for (int c = 0;
             c < res->count_connectors && result; ++c) {

            drmModeConnector *conn =
                drmModeGetConnector(D.fd, res->connectors[c]);

            if (!conn) continue;

            if (conn->connection != DRM_MODE_CONNECTED ||
                conn->count_modes == 0 ||
                (pass == 0 &&
                 !(conn->connector_type ==
                       DRM_MODE_CONNECTOR_HDMIA &&
                   conn->connector_type_id == 1))) {
                drmModeFreeConnector(conn);
                continue;
            }

            uint32_t crtc = 0;
            int crtc_idx = -1;

            if (conn->encoder_id) {
                drmModeEncoder *enc =
                    drmModeGetEncoder(D.fd, conn->encoder_id);

                if (enc) {
                    crtc = enc->crtc_id;
                    drmModeFreeEncoder(enc);
                }
            }

            for (int i = 0; i < res->count_crtcs; ++i) {
                if (res->crtcs[i] == crtc)
                    crtc_idx = i;
            }

            if (crtc_idx < 0) {
                crtc = 0;

                for (int j = 0;
                     j < conn->count_encoders && !crtc; ++j) {
                    drmModeEncoder *enc =
                        drmModeGetEncoder(D.fd, conn->encoders[j]);

                    if (!enc) continue;

                    for (int i = 0; i < res->count_crtcs; ++i) {
                        if (enc->possible_crtcs & (1u << i)) {
                            crtc = res->crtcs[i];
                            crtc_idx = i;
                            break;
                        }
                    }

                    drmModeFreeEncoder(enc);
                }
            }

            if (!crtc || crtc_idx < 0) {
                drmModeFreeConnector(conn);
                continue;
            }

            drmModePlaneRes *planes =
                drmModeGetPlaneResources(D.fd);

            if (planes) {
                for (uint32_t i = 0;
                     i < planes->count_planes && result; ++i) {

                    drmModePlane *p =
                        drmModeGetPlane(D.fd, planes->planes[i]);

                    if (!p) continue;

                    if ((p->possible_crtcs &
                         (1u << crtc_idx)) &&
                        supports_format(p, D.fourcc)) {

                        drmModeObjectProperties *props =
                            drmModeObjectGetProperties(
                                D.fd, p->plane_id,
                                DRM_MODE_OBJECT_PLANE);

                        int primary = 0;

                        if (props) {
                            for (uint32_t k = 0;
                                 k < props->count_props; ++k) {

                                drmModePropertyRes *pr =
                                    drmModeGetProperty(
                                        D.fd, props->props[k]);

                                if (pr) {
                                    if (!strcmp(pr->name, "type") &&
                                        props->prop_values[k] ==
                                        DRM_PLANE_TYPE_PRIMARY)
                                        primary = 1;

                                    drmModeFreeProperty(pr);
                                }
                            }

                            drmModeFreeObjectProperties(props);
                        }

                        if (primary) {
                            D.plane = p->plane_id;
                            result = 0;
                        }
                    }

                    drmModeFreePlane(p);
                }

                drmModeFreePlaneResources(planes);
            }

            if (!result) {
                D.conn = conn->connector_id;
                D.crtc = crtc;
                D.mode = conn->modes[0];

                for (int i = 0; i < conn->count_modes; ++i) {
                    if (conn->modes[i].type &
                        DRM_MODE_TYPE_PREFERRED) {
                        D.mode = conn->modes[i];
                        break;
                    }
                }

                fprintf(stderr,
                    "display: connector %u CRTC %u "
                    "primary plane %u mode %s @ %uHz\n",
                    D.conn, D.crtc, D.plane,
                    D.mode.name, D.mode.vrefresh);
            }

            drmModeFreeConnector(conn);
        }
    }

    drmModeFreeResources(res);
    return result;
}

static void dispose(displayed_t *v)
{
    if (v->fb)
        drmModeRmFB(D.fd, v->fb);

    if (v->frame)
        frame_put(v->frame);

    *v = (displayed_t){0};
}

static void release_gem(uint32_t handles[4],
                        uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (!handles[i]) continue;

        int duplicate = 0;

        for (uint32_t j = 0; j < i; ++j) {
            if (handles[j] == handles[i])
                duplicate = 1;
        }

        if (!duplicate) {
            struct drm_gem_close gc = {
                .handle = handles[i]
            };

            if (drmIoctl(D.fd, DRM_IOCTL_GEM_CLOSE, &gc))
                perror("display: GEM_CLOSE");
        }
    }
}

static uint32_t import_fb(frame_t *f)
{
    if (f->fourcc != D.fourcc ||
        f->width != D.width ||
        f->height != D.height ||
        !((f->fourcc == DRM_FORMAT_YUV420 &&
           f->num_planes == 3) ||
          (f->fourcc == DRM_FORMAT_NV12 &&
           f->num_planes == 2)))
        return 0;

    uint32_t handles[4] = {0};
    uint32_t pitches[4] = {0};
    uint32_t offsets[4] = {0};
    uint32_t fb = 0;

    uint32_t n = f->num_planes;

    for (uint32_t i = 0; i < n; ++i) {
        if (f->fd[i] < 0 ||
            f->stride[i] == 0 ||
            drmPrimeFDToHandle(
                D.fd, f->fd[i], &handles[i])) {

            perror("display: PRIME import");
            release_gem(handles, i + 1);
            return 0;
        }

        pitches[i] = f->stride[i];
        offsets[i] = f->offset[i];
    }

    int r = drmModeAddFB2(
        D.fd, f->width, f->height, f->fourcc,
        handles, pitches, offsets, &fb, 0);

    release_gem(handles, n);

    if (r) {
        perror("display: AddFB2");
        return 0;
    }

    return fb;
}

static int add(drmModeAtomicReq *req,
               uint32_t obj, uint32_t prop,
               uint64_t value)
{
    return prop &&
           drmModeAtomicAddProperty(
               req, obj, prop, value) >= 0 ? 0 : -1;
}

static int set_plane(drmModeAtomicReq *r, uint32_t fb)
{
    return add(r, D.plane, D.plane_fb, fb) ||
           add(r, D.plane, D.plane_crtc,
               fb ? D.crtc : 0) ||
           add(r, D.plane, D.src_x, 0) ||
           add(r, D.plane, D.src_y, 0) ||
           add(r, D.plane, D.src_w,
               (uint64_t)D.width << 16) ||
           add(r, D.plane, D.src_h,
               (uint64_t)D.height << 16) ||
           add(r, D.plane, D.dst_x, 0) ||
           add(r, D.plane, D.dst_y, 0) ||
           add(r, D.plane, D.dst_w,
               D.mode.hdisplay) ||
           add(r, D.plane, D.dst_h,
               D.mode.vdisplay) ? -1 : 0;
}

static void flip_done(int fd, unsigned int sequence,
                      unsigned int sec,
                      unsigned int usec, void *data)
{
    (void)fd;
    (void)sequence;
    (void)sec;
    (void)usec;
    (void)data;

    /* Previous frame is no longer displayed. */
    dispose(&D.current);
    D.current = D.next;
    D.next = (displayed_t){0};
    D.pending = 0;
}

void display_close(void);

int display_open(uint32_t width,
                 uint32_t height,
                 uint32_t fourcc)
{
    D.fd = -1;
    D.width = width;
    D.height = height;
    D.fourcc = fourcc;

    const char *paths[] = {
        "/dev/dri/card0",
        "/dev/dri/card1",
        "/dev/dri/card2"
    };

    for (unsigned i = 0;
         i < sizeof(paths) / sizeof(paths[0]); ++i) {

        int fd = open(paths[i],
                      O_RDWR | O_CLOEXEC | O_NONBLOCK);

        if (fd < 0) continue;

        drmVersionPtr ver = drmGetVersion(fd);

        int vc4 = ver && ver->name &&
                  !strcmp(ver->name, "vc4");

        if (ver)
            drmFreeVersion(ver);

        if (vc4) {
            D.fd = fd;
            break;
        }

        close(fd);
    }

    if (D.fd < 0) {
        fprintf(stderr,
            "display: cannot open vc4 DRM device\n");
        return -1;
    }

    /* Only the DRM master may commit. If another process (a compositor such
     * as labwc/Xorg, or a leftover gateway) holds master, every atomic commit
     * fails with EACCES, so fail here once instead of once per frame. */
    if (!drmIsMaster(D.fd) && drmSetMaster(D.fd)) {
        fprintf(stderr,
            "display: not DRM master; another process owns the display "
            "(check: sudo fuser -v /dev/dri/card*)\n");
        goto fail;
    }

    if (drmSetClientCap(
            D.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
        drmSetClientCap(
            D.fd, DRM_CLIENT_CAP_ATOMIC, 1) ||
        choose_output()) {

        fprintf(stderr,
            "display: no connected HDMI / primary plane "
            "(check modetest)\n");
        goto fail;
    }

    D.conn_crtc =
        prop_id(D.conn, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");

    D.crtc_active =
        prop_id(D.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE");

    D.crtc_mode =
        prop_id(D.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID");

    D.plane_fb =
        prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "FB_ID");

    D.plane_crtc =
        prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID");

    D.src_x = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "SRC_X");
    D.src_y = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "SRC_Y");
    D.src_w = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "SRC_W");
    D.src_h = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "SRC_H");

    D.dst_x = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "CRTC_X");
    D.dst_y = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
    D.dst_w = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "CRTC_W");
    D.dst_h = prop_id(D.plane, DRM_MODE_OBJECT_PLANE, "CRTC_H");

    if (!D.conn_crtc ||
        !D.crtc_active ||
        !D.crtc_mode ||
        !D.plane_fb ||
        !D.plane_crtc ||
        !D.src_x ||
        !D.src_y ||
        !D.src_w ||
        !D.src_h ||
        !D.dst_x ||
        !D.dst_y ||
        !D.dst_w ||
        !D.dst_h ||
        drmModeCreatePropertyBlob(
            D.fd, &D.mode,
            sizeof D.mode, &D.mode_blob)) {

        fprintf(stderr,
            "display: missing atomic properties "
            "or mode blob\n");
        goto fail;
    }

    return 0;

fail:
    display_close();
    return -1;
}

int display_fd(void)
{
    return D.fd;
}

void display_submit(frame_t *f)
{
    if (!f) return;

    if (D.fd < 0 || D.pending) {
        frame_put(f);
        return;
    }

    uint32_t fb = import_fb(f);

    if (!fb) {
        frame_put(f);
        return;
    }

    drmModeAtomicReq *r = drmModeAtomicAlloc();

    if (!r) {
        drmModeRmFB(D.fd, fb);
        frame_put(f);
        return;
    }

    int bad = set_plane(r, fb);

    if (!D.configured) {
        bad |= add(r, D.conn, D.conn_crtc, D.crtc);
        bad |= add(r, D.crtc, D.crtc_active, 1);
        bad |= add(r, D.crtc, D.crtc_mode, D.mode_blob);
    }

    int flags = D.configured ?
        DRM_MODE_ATOMIC_NONBLOCK |
        DRM_MODE_PAGE_FLIP_EVENT :
        DRM_MODE_ATOMIC_ALLOW_MODESET;

    int ret = bad ? -1 :
        drmModeAtomicCommit(D.fd, r, flags, NULL);

    drmModeAtomicFree(r);

    if (ret) {
        perror("display: atomic commit");
        drmModeRmFB(D.fd, fb);
        frame_put(f);
        return;
    }

    if (!D.configured) {
        D.current = (displayed_t){ f, fb };
        D.configured = 1;
    } else {
        D.next = (displayed_t){ f, fb };
        D.pending = 1;
    }
}

void display_dispatch(void)
{
    if (D.fd < 0) return;

    drmEventContext events = {0};
    events.version = DRM_EVENT_CONTEXT_VERSION;
    events.page_flip_handler = flip_done;

    if (drmHandleEvent(D.fd, &events))
        perror("display: drmHandleEvent");
}

void display_close(void)
{
    if (D.fd < 0) return;

    for (int i = 0; D.pending && i < 20; ++i) {
        struct pollfd p = {
            .fd = D.fd,
            .events = POLLIN
        };

        int r = poll(&p, 1, 100);

        if (r > 0 && (p.revents & POLLIN))
            display_dispatch();
        else if (r < 0 && errno != EINTR)
            break;
    }

    int disabled = !D.configured;

    if (D.configured) {
        drmModeAtomicReq *r = drmModeAtomicAlloc();

        if (r) {
            int bad =
                add(r, D.plane, D.plane_fb, 0) ||
                add(r, D.plane, D.plane_crtc, 0) ||
                add(r, D.conn, D.conn_crtc, 0) ||
                add(r, D.crtc, D.crtc_active, 0) ||
                add(r, D.crtc, D.crtc_mode, 0);

            if (!bad) {
                if (drmModeAtomicCommit(
                        D.fd, r,
                        DRM_MODE_ATOMIC_ALLOW_MODESET,
                        NULL) == 0)
                    disabled = 1;
                else
                    perror("display: disable atomic");
            }

            drmModeAtomicFree(r);
        }
    }

    if (D.pending || !disabled) {
        fprintf(stderr,
            "display: KMS still owns scanout; "
            "retaining frame references for safety\n");
    } else {
        dispose(&D.current);
        dispose(&D.next);
    }

    if (D.mode_blob)
        drmModeDestroyPropertyBlob(D.fd, D.mode_blob);

    close(D.fd);
    D.fd = -1;
}
