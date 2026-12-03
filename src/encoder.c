/* ==========================================================================
 * encoder.c — H.264 hardware encoder via V4L2 memory-to-memory (M2M)
 * ==========================================================================
 *
 * /dev/video11 (bcm2835-codec-encode) is a V4L2 M2M device: it has TWO
 * buffer queues, named from the APPLICATION's point of view: "OUTPUT" is
 * what we output TO the device (raw frames in), and "CAPTURE" is what we
 * capture FROM it (H.264 out). Both use the multi-planar
 * API (_MPLANE), because the driver reports M2M_MPLANE only
 * (data/m2m_probe.txt).
 *
 *        raw YUV frames                         H.264 bitstream
 *   us --QBUF--> [ OUTPUT queue ] --encoder--> [ CAPTURE queue ] --DQBUF--> us
 *   us <-DQBUF-- (input finished)              (we QBUF empty ones back)
 *
 * The zero-copy part is the OUTPUT queue:
 *   gateway           V4L2_MEMORY_DMABUF: we give the encoder the CAMERA's
 *                     dmabuf fd. The hardware reads the pixels where the ISP
 *                     wrote them. No CPU touches the pixels.
 *   gateway_baseline  V4L2_MEMORY_MMAP: the encoder allocates its own input
 *                     buffers, we mmap them and memcpy every frame in. This is
 *                     the "obvious" design; it costs one 1.38 MB copy per
 *                     720p frame (~41 MB/s at 30 fps) and a cache flush.
 * Everything else is identical, so pidstat measures exactly that difference.
 *
 * Event handling: the fd is non-blocking and watched by main's epoll.
 *   EPOLLOUT -> an OUTPUT buffer is done (input consumed): DQBUF it, release
 *               the camera frame (zero-copy) / mark the slot free (baseline).
 *   EPOLLIN  -> a CAPTURE buffer holds a finished frame: DQBUF, hand the
 *               bitstream to the callback (RTP), QBUF the buffer back.
 *
 * Matching output to input: V4L2 M2M copies the OUTPUT buffer's timestamp
 * field onto the CAPTURE buffer it produces. We put the frame's sequence
 * number in it (+1, so frame 0 is not timestamp 0) and get it back with the
 * bitstream: that is how main.c knows which frame an encoded AU belongs to.
 * (Baseline profile has no B-frames, so output order = input order anyway.)
 * ========================================================================== */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/dma-buf.h>
#include <linux/videodev2.h>

#include "gateway.h"

#define ENC_DEVICE   "/dev/video11"
#define NUM_OUT      6u           /* input slots (raw frames in flight)      */
#define NUM_CAP      6u           /* bitstream buffers                       */
#define CAP_SIZE     (1u << 20)   /* 1 MiB per bitstream buffer: a 720p IDR
                                     at 10 Mbit/s is ~100-200 KB             */
#define MAX_CAM_MAPS 16u          /* baseline: camera dmabufs mapped for CPU */

typedef struct {
    frame_t *frame;   /* zero-copy: camera frame being read by the encoder   */
    int      busy;    /* slot queued to the driver                           */
    void    *map;     /* baseline: our mmap of the encoder's input buffer    */
    size_t   map_len;
} out_slot_t;

typedef struct {
    void  *map;
    size_t len;
} cap_slot_t;

typedef struct {
    int    fd;
    void  *map;
    size_t len;
} cam_map_t;

static struct {
    int fd;
    encoder_au_cb cb;
    void *user;

    uint32_t fourcc, width, height;
    uint32_t cam_stride;     /* camera luma stride (bytes per row)            */
    uint32_t enc_stride;     /* encoder input luma stride (from S_FMT)        */
    uint32_t frame_bytes;    /* bytes of one camera frame (all planes)        */
    uint32_t enc_sizeimage;  /* bytes the encoder expects per input frame     */

    out_slot_t out[NUM_OUT];
    cap_slot_t cap[NUM_CAP];
    cam_map_t  cam[MAX_CAM_MAPS];
    unsigned   ncam;

    encoder_stats_t st;
} E = { .fd = -1 };

#ifdef BASELINE
static const int kZeroCopy = 0;
#else
static const int kZeroCopy = 1;
#endif

/* ioctl that retries when a signal interrupts it. */
static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r < 0 && errno == EINTR);
    return r < 0 ? -errno : 0;
}

static int set_ctrl(uint32_t id, int32_t value, const char *name)
{
    struct v4l2_control c = { .id = id, .value = value };
    int r = xioctl(E.fd, VIDIOC_S_CTRL, &c);
    if (r)
        fprintf(stderr, "encoder: cannot set %s=%d: %s\n", name, value, strerror(-r));
    return r;
}

/* Size of a dmabuf: lseek(SEEK_END) on a dmabuf fd returns its size. */
static size_t dmabuf_size(int fd)
{
    off_t end = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    return end > 0 ? (size_t)end : 0;
}

/* -------------------------------------------------------------------------
 * Layout check. The encoder takes ONE plane per buffer (num_planes = 1) and
 * assumes the chroma planes follow the luma plane directly, with the
 * standard single-planar layout. Zero-copy only works if the camera buffer
 * is laid out exactly like that (week0.md §A4, "chroma stride" risk).
 * ------------------------------------------------------------------------- */
static int check_layout(const frame_t *f)
{
    const uint32_t s = f->stride[0], h = f->height;
    for (uint32_t i = 1; i < f->num_planes; i++) {
        if (f->fd[i] != f->fd[0]) {
            fprintf(stderr, "encoder: planes are in different dmabufs\n");
            return -EINVAL;
        }
    }
    if (f->offset[0] != 0) {
        fprintf(stderr, "encoder: luma does not start at offset 0 (%u)\n", f->offset[0]);
        return -EINVAL;
    }
    if (f->fourcc == GW_FMT_YUV420) {
        const uint32_t u = s * h, v = u + (s / 2) * (h / 2);
        if (f->stride[1] != s / 2 || f->stride[2] != s / 2 ||
            f->offset[1] != u || f->offset[2] != v) {
            fprintf(stderr, "encoder: YUV420 layout not contiguous: U@%u (want %u) "
                            "V@%u (want %u) chroma stride %u (want %u)\n",
                    f->offset[1], u, f->offset[2], v, f->stride[1], s / 2);
            return -EINVAL;
        }
    } else if (f->fourcc == GW_FMT_NV12) {
        if (f->stride[1] != s || f->offset[1] != s * h) {
            fprintf(stderr, "encoder: NV12 layout not contiguous\n");
            return -EINVAL;
        }
    } else {
        fprintf(stderr, "encoder: unsupported format\n");
        return -EINVAL;
    }
    return 0;
}

/* ------------------------------------------------------------------ setup */

static int setup_controls(const encoder_cfg_t *cfg)
{
    /* Same encoder settings as the reference pipeline (ref_pi.sh) so the
     * comparison is fair: baseline profile, IDR every `gop` frames, inline
     * SPS/PPS. Errors on optional controls are reported but not fatal. */
    set_ctrl(V4L2_CID_MPEG_VIDEO_BITRATE, (int32_t)cfg->bitrate, "bitrate");
    set_ctrl(V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE, "profile");
    set_ctrl(V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_0, "level");
    set_ctrl(V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, (int32_t)cfg->gop, "i_period");
    /* Repeat SPS/PPS before every IDR: a receiver that starts late (or loses
     * the first packets) can still decode. Equivalent to rpicam-vid --inline. */
    return set_ctrl(V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1, "repeat_seq_header");
}

static int setup_formats(const encoder_cfg_t *cfg)
{
    struct v4l2_format fmt;
    int r;

    /* OUTPUT (raw in). bytesperline = the camera's stride, so the encoder
     * walks the camera buffer with the right row pitch. */
    memset(&fmt, 0, sizeof fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.width = E.width;
    fmt.fmt.pix_mp.height = E.height;
    fmt.fmt.pix_mp.pixelformat = E.fourcc; /* GW_FMT_* == V4L2_PIX_FMT_* */
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.colorspace = V4L2_COLORSPACE_REC709;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].bytesperline = E.cam_stride;
    r = xioctl(E.fd, VIDIOC_S_FMT, &fmt);
    if (r) {
        fprintf(stderr, "encoder: S_FMT(OUTPUT) failed: %s\n", strerror(-r));
        return r;
    }
    E.enc_stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    E.enc_sizeimage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (kZeroCopy && E.enc_stride != E.cam_stride) {
        /* The driver insists on a different row pitch than the camera's:
         * it would read the camera buffer with the wrong stride. */
        fprintf(stderr, "encoder: driver stride %u != camera stride %u, zero-copy impossible "
                        "(try gateway_baseline, or NV12)\n", E.enc_stride, E.cam_stride);
        return -EINVAL;
    }

    /* CAPTURE (H.264 out). */
    memset(&fmt, 0, sizeof fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = E.width;
    fmt.fmt.pix_mp.height = E.height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix_mp.field = V4L2_FIELD_ANY;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = CAP_SIZE;
    r = xioctl(E.fd, VIDIOC_S_FMT, &fmt);
    if (r) {
        fprintf(stderr, "encoder: S_FMT(CAPTURE) failed: %s\n", strerror(-r));
        return r;
    }

    /* Frame rate hint for the rate control. */
    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof parm);
    parm.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    parm.parm.output.timeperframe.numerator = 1;
    parm.parm.output.timeperframe.denominator = cfg->fps;
    if (xioctl(E.fd, VIDIOC_S_PARM, &parm))
        fprintf(stderr, "encoder: S_PARM (frame rate) not accepted, continuing\n");
    return 0;
}

static int setup_buffers(void)
{
    struct v4l2_requestbuffers rb;
    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    int r;

    /* OUTPUT: DMABUF (zero-copy) or MMAP (baseline). */
    memset(&rb, 0, sizeof rb);
    rb.count = NUM_OUT;
    rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    rb.memory = kZeroCopy ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
    r = xioctl(E.fd, VIDIOC_REQBUFS, &rb);
    if (r || rb.count < 2) {
        fprintf(stderr, "encoder: REQBUFS(OUTPUT) failed: %s\n", strerror(r ? -r : ENOMEM));
        return r ? r : -ENOMEM;
    }
    if (rb.count < NUM_OUT)
        fprintf(stderr, "encoder: driver gave %u input slots\n", rb.count);
    for (uint32_t i = rb.count; i < NUM_OUT; i++)
        E.out[i].busy = 1; /* slots the driver did not give us: never use */

    if (!kZeroCopy) {
        for (uint32_t i = 0; i < rb.count; i++) {
            memset(&buf, 0, sizeof buf);
            memset(planes, 0, sizeof planes);
            buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = i;
            buf.length = 1;
            buf.m.planes = planes;
            r = xioctl(E.fd, VIDIOC_QUERYBUF, &buf);
            if (r)
                return r;
            E.out[i].map_len = planes[0].length;
            E.out[i].map = mmap(NULL, planes[0].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                E.fd, planes[0].m.mem_offset);
            if (E.out[i].map == MAP_FAILED) {
                E.out[i].map = NULL;
                return -errno;
            }
        }
    }

    /* CAPTURE: always MMAP. Map each buffer and hand them all to the driver. */
    memset(&rb, 0, sizeof rb);
    rb.count = NUM_CAP;
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    rb.memory = V4L2_MEMORY_MMAP;
    r = xioctl(E.fd, VIDIOC_REQBUFS, &rb);
    if (r || rb.count < 2) {
        fprintf(stderr, "encoder: REQBUFS(CAPTURE) failed: %s\n", strerror(r ? -r : ENOMEM));
        return r ? r : -ENOMEM;
    }
    for (uint32_t i = 0; i < rb.count && i < NUM_CAP; i++) {
        memset(&buf, 0, sizeof buf);
        memset(planes, 0, sizeof planes);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;
        r = xioctl(E.fd, VIDIOC_QUERYBUF, &buf);
        if (r)
            return r;
        E.cap[i].len = planes[0].length;
        E.cap[i].map = mmap(NULL, planes[0].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                            E.fd, planes[0].m.mem_offset);
        if (E.cap[i].map == MAP_FAILED) {
            E.cap[i].map = NULL;
            return -errno;
        }
        r = xioctl(E.fd, VIDIOC_QBUF, &buf);
        if (r)
            return r;
    }
    return 0;
}

static int stream(int on)
{
    int types[2] = { V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    for (int i = 0; i < 2; i++) {
        int r = xioctl(E.fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &types[i]);
        if (r && on) {
            fprintf(stderr, "encoder: STREAMON failed: %s\n", strerror(-r));
            return r;
        }
    }
    return 0;
}

int encoder_open(const encoder_cfg_t *cfg, const frame_t *first, encoder_au_cb cb, void *user)
{
    int r;

    if (E.fd >= 0 || !cfg || !first || !cb)
        return -EINVAL;
    if (kZeroCopy && (r = check_layout(first)) != 0)
        return r;

    E.cb = cb;
    E.user = user;
    E.fourcc = first->fourcc;
    E.width = first->width;
    E.height = first->height;
    E.cam_stride = first->stride[0];
    E.frame_bytes = first->offset[first->num_planes - 1] + first->length[first->num_planes - 1];

    E.fd = open(ENC_DEVICE, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (E.fd < 0) {
        r = -errno;
        fprintf(stderr, "encoder: cannot open %s: %s\n", ENC_DEVICE, strerror(errno));
        return r;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof cap);
    r = xioctl(E.fd, VIDIOC_QUERYCAP, &cap);
    if (r || !(cap.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE)) {
        fprintf(stderr, "encoder: %s is not an M2M_MPLANE device\n", ENC_DEVICE);
        encoder_close();
        return r ? r : -ENODEV;
    }

    if ((r = setup_controls(cfg)) != 0 ||
        (r = setup_formats(cfg)) != 0 ||
        (r = setup_buffers()) != 0 ||
        (r = stream(1)) != 0) {
        encoder_close();
        return r;
    }

    fprintf(stderr, "encoder: %s %ux%u %s, input %s, stride %u, %u bytes/frame, "
                    "%u bit/s, gop %u\n",
            (const char *)cap.card, E.width, E.height,
            E.fourcc == GW_FMT_YUV420 ? "YUV420" : "NV12",
            kZeroCopy ? "DMABUF (zero-copy)" : "MMAP + memcpy (baseline)",
            E.enc_stride, E.frame_bytes, cfg->bitrate, cfg->gop);
    return 0;
}

int encoder_fd(void)
{
    return E.fd;
}

/* ----------------------------------------------------------- baseline copy */
#ifdef BASELINE
/* CPU mapping of a camera dmabuf, created once per buffer and cached. */
static void *cam_map(int fd, size_t *len)
{
    for (unsigned i = 0; i < E.ncam; i++) {
        if (E.cam[i].fd == fd) {
            *len = E.cam[i].len;
            return E.cam[i].map;
        }
    }
    if (E.ncam == MAX_CAM_MAPS)
        return NULL;
    size_t sz = dmabuf_size(fd);
    void *p = sz ? mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (p == MAP_FAILED)
        return NULL;
    E.cam[E.ncam++] = (cam_map_t){ .fd = fd, .map = p, .len = sz };
    *len = sz;
    return p;
}

/* Copy one camera frame into an encoder input buffer. Handles a stride
 * mismatch row by row; with equal strides it is one big memcpy. */
static int copy_frame(const frame_t *f, uint8_t *dst, size_t dst_len)
{
    size_t src_len;
    const uint8_t *src = cam_map(f->fd[0], &src_len);
    if (!src)
        return -ENOMEM;

    /* The ISP wrote the buffer through DMA; the CPU may still hold stale
     * cache lines for it. DMA_BUF_IOCTL_SYNC brackets the CPU access so the
     * kernel can invalidate/flush caches as needed. Part of the real cost
     * of copying, so it is inside the timed region. */
    struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    xioctl(f->fd[0], DMA_BUF_IOCTL_SYNC, &sync);

    if (E.enc_stride == E.cam_stride) {
        size_t n = E.frame_bytes;
        if (n > dst_len) n = dst_len;
        if (n > src_len) n = src_len;
        memcpy(dst, src, n);
    } else {
        /* Plane by plane, row by row: rows are width bytes of payload. */
        const uint32_t h = f->height, ds = E.enc_stride;
        uint8_t *d = dst;
        for (uint32_t p = 0; p < f->num_planes; p++) {
            uint32_t rows = p == 0 ? h : h / 2;
            uint32_t sstride = f->stride[p];
            uint32_t dstride = (f->fourcc == GW_FMT_YUV420 && p > 0) ? ds / 2 : ds;
            uint32_t rowbytes = (f->fourcc == GW_FMT_YUV420 && p > 0) ? f->width / 2 : f->width;
            const uint8_t *s = src + f->offset[p];
            for (uint32_t y = 0; y < rows; y++) {
                if ((size_t)(d - dst) + rowbytes > dst_len) break;
                memcpy(d, s, rowbytes);
                d += dstride;
                s += sstride;
            }
        }
    }

    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    xioctl(f->fd[0], DMA_BUF_IOCTL_SYNC, &sync);
    return 0;
}
#endif /* BASELINE */

/* ------------------------------------------------------------------ submit */

int encoder_submit(frame_t *f)
{
    if (E.fd < 0)
        return -EINVAL;

    int slot = -1;
    for (unsigned i = 0; i < NUM_OUT; i++) {
        if (!E.out[i].busy) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* Encoder is behind: skip this frame rather than block the loop. */
        E.st.frames_dropped++;
        return 1;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof buf);
    memset(planes, 0, sizeof planes);
    buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buf.index = (uint32_t)slot;
    buf.field = V4L2_FIELD_NONE;
    buf.length = 1;
    buf.m.planes = planes;
    /* Tag: comes back on the encoded buffer (see header comment). */
    buf.timestamp.tv_sec = (time_t)f->seq + 1;
    buf.timestamp.tv_usec = 0;

#ifdef BASELINE
    buf.memory = V4L2_MEMORY_MMAP;
    uint64_t t0 = gw_now_ns();
    int r = copy_frame(f, E.out[slot].map, E.out[slot].map_len);
    E.st.copy_ns += gw_now_ns() - t0;
    if (r)
        return r;
    planes[0].bytesused = E.enc_sizeimage ? E.enc_sizeimage : E.frame_bytes;
    if (planes[0].bytesused > E.out[slot].map_len)
        planes[0].bytesused = (uint32_t)E.out[slot].map_len;
    /* The pixels are now in our own buffer: the camera frame is not needed
     * any more, so no reference is taken (the caller's put releases it). */
#else
    buf.memory = V4L2_MEMORY_DMABUF;
    planes[0].m.fd = f->fd[0];
    planes[0].bytesused = E.frame_bytes;
    /* length = size of the whole dmabuf; the driver checks it is at least
     * the size of one frame. 0 would also work (vb2 then uses the dmabuf
     * size), but being explicit makes errors easier to read. */
    planes[0].length = (uint32_t)dmabuf_size(f->fd[0]);
    frame_get(f); /* the encoder now reads this buffer: keep it alive */
#endif

    int q = xioctl(E.fd, VIDIOC_QBUF, &buf);
    if (q) {
        fprintf(stderr, "encoder: QBUF(OUTPUT) failed: %s\n", strerror(-q));
#ifndef BASELINE
        frame_put(f);
#endif
        return q;
    }
    E.out[slot].busy = 1;
    E.out[slot].frame = kZeroCopy ? f : NULL;
    E.st.frames_in++;
    return 0;
}

/* ----------------------------------------------------------------- service */

/* Input buffers the encoder has finished reading. */
static int reap_output(void)
{
    for (;;) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof buf);
        memset(planes, 0, sizeof planes);
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = kZeroCopy ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
        buf.length = 1;
        buf.m.planes = planes;
        int r = xioctl(E.fd, VIDIOC_DQBUF, &buf);
        if (r == -EAGAIN)
            return 0;
        if (r)
            return r;
        if (buf.index >= NUM_OUT)
            continue;
        out_slot_t *s = &E.out[buf.index];
        if (s->frame) {
            frame_t *f = s->frame;
            s->frame = NULL;
            frame_put(f); /* encoder done reading: camera may reuse it */
        }
        s->busy = 0;
    }
}

/* Finished bitstream buffers. */
static int reap_capture(void)
{
    for (;;) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof buf);
        memset(planes, 0, sizeof planes);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.length = 1;
        buf.m.planes = planes;
        int r = xioctl(E.fd, VIDIOC_DQBUF, &buf);
        if (r == -EAGAIN)
            return 0;
        if (r)
            return r;
        if (buf.index >= NUM_CAP)
            continue;

        uint32_t off = planes[0].data_offset, used = planes[0].bytesused;
        if (used > off && !(buf.flags & V4L2_BUF_FLAG_ERROR)) {
            uint32_t seq = (uint32_t)(buf.timestamp.tv_sec - 1);
            int key = (buf.flags & V4L2_BUF_FLAG_KEYFRAME) != 0;
            E.st.aus_out++;
            E.st.bytes_out += used - off;
            E.cb((const uint8_t *)E.cap[buf.index].map + off, used - off, seq, key, E.user);
        }

        /* Give the (now consumed) buffer back for the next frame. */
        buf.m.planes = planes;
        planes[0].bytesused = 0;
        planes[0].length = (uint32_t)E.cap[buf.index].len;
        r = xioctl(E.fd, VIDIOC_QBUF, &buf);
        if (r)
            return r;
    }
}

int encoder_service(void)
{
    if (E.fd < 0)
        return -EINVAL;
    int r = reap_output();
    if (r) {
        fprintf(stderr, "encoder: DQBUF(OUTPUT) failed: %s\n", strerror(-r));
        return r;
    }
    r = reap_capture();
    if (r)
        fprintf(stderr, "encoder: DQBUF/QBUF(CAPTURE) failed: %s\n", strerror(-r));
    return r;
}

void encoder_get_stats(encoder_stats_t *out)
{
    if (out)
        *out = E.st;
}

void encoder_close(void)
{
    if (E.fd >= 0) {
        stream(0); /* STREAMOFF returns every queued buffer to us */
        for (unsigned i = 0; i < NUM_OUT; i++) {
            if (E.out[i].frame) {
                frame_put(E.out[i].frame);
                E.out[i].frame = NULL;
            }
            if (E.out[i].map)
                munmap(E.out[i].map, E.out[i].map_len);
            E.out[i].map = NULL;
            E.out[i].busy = 0;
        }
        for (unsigned i = 0; i < NUM_CAP; i++) {
            if (E.cap[i].map)
                munmap(E.cap[i].map, E.cap[i].len);
            E.cap[i].map = NULL;
        }
        /* REQBUFS(0) frees the driver's buffers. */
        struct v4l2_requestbuffers rb;
        memset(&rb, 0, sizeof rb);
        rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        rb.memory = kZeroCopy ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
        xioctl(E.fd, VIDIOC_REQBUFS, &rb);
        memset(&rb, 0, sizeof rb);
        rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        rb.memory = V4L2_MEMORY_MMAP;
        xioctl(E.fd, VIDIOC_REQBUFS, &rb);
        close(E.fd);
        E.fd = -1;
    }
    for (unsigned i = 0; i < E.ncam; i++)
        munmap(E.cam[i].map, E.cam[i].len);
    E.ncam = 0;
}
