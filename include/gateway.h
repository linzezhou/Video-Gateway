/* ==========================================================================
 * gateway.h — internal APIs of the gateway modules (beyond frame.h)
 * ==========================================================================
 *
 * frame.h is the contract shared with the display owner. This header holds
 * everything else the modules need from each other:
 *
 *   capture extras   src/capture.cpp   buffer count / inflight, exposure
 *   encoder          src/encoder.c     V4L2 M2M H.264 encoder (/dev/video11)
 *   rtp              src/rtp.c         RFC 6184 H.264-over-RTP sender (UDP)
 *   display hooks    teammate          optional, weak symbols (see below)
 *
 * Data flow (one frame):
 *
 *   libcamera thread                main thread (epoll loop, src/main.c)
 *   ----------------                ------------------------------------
 *   capture.cpp: frame done  --->   queue + eventfd  --->  main pops frame
 *   (TS_SENSOR, TS_INGEST)                                  |
 *                                       display_submit(f) <-+-> encoder_submit(f)
 *                                                                 | QBUF (dmabuf fd)
 *                                   encoder fd readable  <--------+
 *                                   encoder_service(): DQBUF bitstream
 *                                     -> on_au() -> rtp_send_au() -> UDP
 *                                   (TS_ENCODED, TS_SENT)
 * ========================================================================== */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "frame.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Pixel format codes
 * --------------------------------------------------------------------------
 * A fourcc is four ASCII characters packed little-endian into 32 bits.
 * For the two formats we use, the DRM code (drm_fourcc.h), the V4L2 code
 * (videodev2.h) and libcamera's PixelFormat all have the SAME value, so one
 * constant serves capture, display and encoder. (That is not true for every
 * format, which is why frame.h insists frame_t.fourcc is a DRM code.)
 * Defined here so the C code does not need libdrm headers.
 * -------------------------------------------------------------------------- */
#define GW_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define GW_FMT_YUV420 GW_FOURCC('Y', 'U', '1', '2') /* = DRM_FORMAT_YUV420 = V4L2_PIX_FMT_YUV420 */
#define GW_FMT_NV12   GW_FOURCC('N', 'V', '1', '2') /* = DRM_FORMAT_NV12   = V4L2_PIX_FMT_NV12   */

/* Current time on the frame clock, in ns. Every timestamp we take goes
 * through this, so all of them are comparable with TS_SENSOR (frame.h). */
static inline uint64_t gw_now_ns(void)
{
    struct timespec ts;
    clock_gettime(FRAME_CLOCK_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* --------------------------------------------------------------------------
 * Capture extras (src/capture.cpp)
 * -------------------------------------------------------------------------- */
typedef struct {
    uint32_t buffers;   /* camera buffers allocated (size of the pool)        */
    uint32_t inflight;  /* buffers currently out of the camera (held by us)  */
    uint32_t errors;    /* frames the camera reported as failed (requeued)   */
} capture_info_t;

void capture_get_info(capture_info_t *out);

/* Fixed exposure time in microseconds (0 = auto exposure, the default).
 * Must be called after capture_open() and before capture_start().
 * The latency measurements use 5000 us, same as the reference (week0 §A3),
 * so the clock digits in the video are sharp. */
void capture_set_exposure_us(uint32_t us);

/* --------------------------------------------------------------------------
 * Encoder (src/encoder.c)
 * --------------------------------------------------------------------------
 * Build-time mode:
 *   gateway           (default)   zero-copy: the encoder's input queue imports
 *                                 the camera dmabuf (V4L2_MEMORY_DMABUF).
 *   gateway_baseline  -DBASELINE  the encoder allocates its own input buffers
 *                                 (V4L2_MEMORY_MMAP) and we memcpy every frame
 *                                 into them. Same code otherwise, so the CPU
 *                                 comparison isolates the cost of the copy.
 * -------------------------------------------------------------------------- */
typedef struct {
    uint32_t bitrate;   /* bits per second, e.g. 10000000                     */
    uint32_t fps;       /* frame rate the rate control assumes                */
    uint32_t gop;       /* frames between IDR frames, e.g. 30                 */
} encoder_cfg_t;

/* Called (on the main thread, from encoder_service) for every encoded
 * access unit = one frame of H.264 in Annex-B format (start codes included;
 * IDR frames carry SPS/PPS in front because Repeat Sequence Header = 1).
 * data points straight into the encoder's capture buffer: valid only during
 * the call, do not keep it. */
typedef void (*encoder_au_cb)(const uint8_t *data, size_t len, uint32_t seq,
                              int keyframe, void *user);

typedef struct {
    uint64_t frames_in;      /* frames queued to the encoder                  */
    uint64_t frames_dropped; /* frames skipped: no free encoder input slot    */
    uint64_t aus_out;        /* encoded access units delivered                */
    uint64_t bytes_out;      /* total bitstream bytes                         */
    uint64_t copy_ns;        /* BASELINE only: total time spent in memcpy     */
} encoder_stats_t;

/* Opens /dev/video11 and configures it for frames laid out like `first`
 * (size, format, strides come from the camera, never assumed).
 * Returns 0 or negative errno. */
int  encoder_open(const encoder_cfg_t *cfg, const frame_t *first,
                  encoder_au_cb cb, void *user);

/* The device fd, to be watched by epoll for EPOLLIN | EPOLLOUT. */
int  encoder_fd(void);

/* Queue one frame for encoding (main thread).
 * Zero-copy: takes its own reference (frame_get) and drops it when the
 *            encoder has finished reading the frame.
 * Baseline:  copies the pixels, takes no reference.
 * Returns 0 if queued, 1 if dropped (encoder busy), negative errno on error.
 * Either way the caller still owns (and must put) its own reference. */
int  encoder_submit(frame_t *f);

/* Handle encoder events (main thread, when encoder_fd() is ready):
 * returns finished input buffers and delivers finished bitstream via cb.
 * Returns 0 or negative errno. */
int  encoder_service(void);

void encoder_get_stats(encoder_stats_t *out);

/* Stop streaming, give back every frame still held, free everything.
 * Call after capture_stop() and before capture_close(). */
void encoder_close(void);

/* --------------------------------------------------------------------------
 * RTP sender (src/rtp.c) — RFC 6184, packetization mode 1
 * -------------------------------------------------------------------------- */
typedef struct {
    uint64_t aus;           /* access units sent                              */
    uint64_t packets;       /* RTP packets sent                               */
    uint64_t bytes;         /* RTP payload bytes sent (without headers)       */
    uint64_t fu_a;          /* packets that were FU-A fragments               */
    uint64_t send_errors;   /* packets the kernel refused (EAGAIN, ...)       */
} rtp_stats_t;

/* host: receiver IP or name; port: UDP port (5000 matches recv_mac.sh);
 * mtu_payload: max RTP payload per packet, 1400 keeps the IP packet under a
 * 1500-byte Ethernet/Wi-Fi MTU. Returns 0 or negative errno. */
int  rtp_open(const char *host, uint16_t port, size_t mtu_payload);

/* Send one access unit (Annex-B) as RTP packets.
 * ts_sensor_ns becomes the 90 kHz RTP timestamp, so the receiver sees the
 * real capture timing. Returns packets sent, or negative errno. */
int  rtp_send_au(const uint8_t *data, size_t len, uint64_t ts_sensor_ns);

void rtp_get_stats(rtp_stats_t *out);
void rtp_close(void);

/* --------------------------------------------------------------------------
 * Display hooks (teammate) — OPTIONAL, weak symbols
 * --------------------------------------------------------------------------
 * main.c calls these only if a display module is linked in (add
 * src/display.c to SRCS in CMakeLists.txt). Without it, the weak symbols are
 * NULL and the gateway runs headless. Contract (frame.h, handoff §5):
 *   - main calls frame_get(f) and then display_submit(f): that reference
 *     belongs to display, which frame_put()s it after the NEXT flip completes;
 *   - display_fd() is added to main's epoll; when it is readable main calls
 *     display_dispatch(), where display handles page-flip events (and may
 *     call frame_put, which is fine: that is the main thread);
 *   - display_close() must frame_put every frame it still holds.
 * -------------------------------------------------------------------------- */
int  display_open(uint32_t width, uint32_t height, uint32_t fourcc) __attribute__((weak));
int  display_fd(void) __attribute__((weak));
void display_dispatch(void) __attribute__((weak));
void display_submit(frame_t *f) __attribute__((weak));
void display_close(void) __attribute__((weak));

#ifdef __cplusplus
}
#endif
