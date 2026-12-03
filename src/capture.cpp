/* ==========================================================================
 * capture.cpp — camera -> frame_t, using libcamera (B3)
 * ==========================================================================
 *
 * libcamera model in five nouns (see the Application writer's guide,
 * https://libcamera.org/guides/application-developer.html):
 *
 *   CameraManager   finds cameras; one per process.
 *   Camera          one sensor + ISP pipeline; must be acquire()d.
 *   Configuration   what streams we want (size, pixel format, buffer count).
 *   FrameBuffer     one image buffer = one dmabuf (with 1..3 planes).
 *   Request         "fill this buffer and tell me": we queue a Request with
 *                   a FrameBuffer attached, libcamera completes it later on
 *                   its own thread (requestCompleted signal), we look at the
 *                   pixels, then reuse() and queue the same Request again.
 *
 * We create one Request per FrameBuffer once, at open, and recycle them
 * forever. Each Request is paired with one frame_t (same index, stored as
 * the request "cookie"), so completion -> frame_t is an array lookup and
 * nothing is allocated per frame.
 *
 * Threads:
 *   - on_request_completed() runs on LIBCAMERA's thread. It fills the
 *     frame_t, takes the first reference and calls the user callback, which
 *     (main.c) only queues the frame and wakes the main thread.
 *   - capture_requeue() runs on the MAIN thread (via frame_put at refcount 0).
 *   Camera::queueRequest() is documented thread-safe, so the two threads
 *   never need a lock here; shared counters are atomics.
 * ========================================================================== */
#include <libcamera/libcamera.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "frame.h"
#include "gateway.h"

using namespace libcamera;

namespace {

/* Size of the camera buffer pool. Enough for: one frame being filled by the
 * sensor/ISP, one in the encoder, one on screen (+ one pending flip), and
 * slack so a slow consumer does not immediately stall the camera. */
constexpr unsigned int kBufferCount = 6;

struct CaptureState {
    std::unique_ptr<CameraManager> cm;
    std::shared_ptr<Camera> camera;
    std::unique_ptr<CameraConfiguration> config;
    std::unique_ptr<FrameBufferAllocator> allocator;
    Stream *stream = nullptr;

    std::vector<std::unique_ptr<Request>> requests; /* index == cookie       */
    std::unique_ptr<frame_t[]> frames;              /* frames[i] <-> requests[i] */
    size_t nframes = 0;

    capture_frame_cb cb = nullptr;
    void *user = nullptr;
    uint32_t fps = 30;
    uint32_t exposure_us = 0;

    std::atomic<bool> running{false};
    std::atomic<uint32_t> inflight{0};
    std::atomic<uint32_t> errors{0};
};

CaptureState *g = nullptr;

/* Per-plane layout of the formats we support (frame.h FRAME_MAX_PLANES). */
uint32_t planes_for(uint32_t fourcc)
{
    switch (fourcc) {
    case GW_FMT_YUV420: return 3; /* Y, U, V          */
    case GW_FMT_NV12:   return 2; /* Y, interleaved UV */
    default:            return 0;
    }
}

/* Fill the parts of frame_t that never change for a given buffer: dmabuf
 * fds, plane offsets/lengths and strides. Done once at open. */
int fill_layout(frame_t *f, const FrameBuffer *fb, const StreamConfiguration &sc,
                uint32_t fourcc)
{
    const uint32_t n = planes_for(fourcc);
    const auto planes = fb->planes();
    const uint32_t w = sc.size.width, h = sc.size.height, s0 = sc.stride;

    f->width = w;
    f->height = h;
    f->fourcc = fourcc;
    f->num_planes = n;

    /* Strides. libcamera reports only the luma stride (sc.stride); for the
     * 4:2:0 formats the chroma rows are derived from it:
     *   YUV420: U and V are half as wide  -> stride / 2
     *   NV12:   UV interleaved, same bytes per row as Y -> stride */
    f->stride[0] = s0;
    f->stride[1] = (fourcc == GW_FMT_YUV420) ? s0 / 2 : s0;
    f->stride[2] = (fourcc == GW_FMT_YUV420) ? s0 / 2 : 0;

    if (planes.size() == n) {
        /* Normal case on the Pi: n planes that all share ONE dmabuf fd and
         * differ only in offset. */
        for (uint32_t i = 0; i < n; i++) {
            f->fd[i] = planes[i].fd.get();
            f->offset[i] = planes[i].offset == FrameBuffer::Plane::kInvalidOffset
                               ? 0 : planes[i].offset;
            f->length[i] = planes[i].length;
        }
    } else if (planes.size() == 1) {
        /* Single contiguous plane: split it ourselves (same layout V4L2 uses
         * for single-planar YUV420 / NV12). */
        const uint32_t ysize = s0 * h;
        const uint32_t base = planes[0].offset == FrameBuffer::Plane::kInvalidOffset
                                  ? 0 : planes[0].offset;
        for (uint32_t i = 0; i < n; i++)
            f->fd[i] = planes[0].fd.get();
        f->offset[0] = base;
        f->length[0] = ysize;
        if (fourcc == GW_FMT_YUV420) {
            const uint32_t csize = (s0 / 2) * (h / 2);
            f->offset[1] = base + ysize;         f->length[1] = csize;
            f->offset[2] = base + ysize + csize; f->length[2] = csize;
        } else {
            f->offset[1] = base + ysize;         f->length[1] = s0 * (h / 2);
        }
    } else {
        std::fprintf(stderr, "capture: unexpected plane count %zu for %s\n",
                     planes.size(), sc.pixelFormat.toString().c_str());
        return -EINVAL;
    }
    for (uint32_t i = n; i < FRAME_MAX_PLANES; i++) {
        f->fd[i] = -1;
        f->offset[i] = f->length[i] = f->stride[i] = 0;
    }
    return 0;
}

/* requestCompleted handler. Runs on libcamera's thread. Keep it short. */
void on_request_completed(Request *req)
{
    if (!g || req->status() == Request::RequestCancelled)
        return; /* happens for every queued request during camera->stop() */

    const size_t idx = static_cast<size_t>(req->cookie());
    if (idx >= g->nframes)
        return;
    frame_t *f = &g->frames[idx];

    FrameBuffer *fb = req->findBuffer(g->stream);
    if (!fb || fb->metadata().status != FrameMetadata::FrameSuccess) {
        /* Broken frame: give it straight back to the camera. (We are not on
         * the main thread, but queueRequest is thread-safe and this buffer
         * was never shown to anyone, so nothing else can touch it.) */
        g->errors++;
        if (g->running) {
            req->reuse(Request::ReuseBuffers);
            g->camera->queueRequest(req);
        }
        return;
    }

    const FrameMetadata &md = fb->metadata();
    f->seq = md.sequence;

    /* TS_SENSOR: libcamera's SensorTimestamp (CLOCK_MONOTONIC on the Pi,
     * see frame.h). Fall back to the buffer timestamp, which on this
     * pipeline is the same value. */
    const auto sensor_ts = req->metadata().get(controls::SensorTimestamp);
    f->ts_ns[TS_SENSOR] = sensor_ts ? static_cast<uint64_t>(*sensor_ts) : md.timestamp;
    f->ts_ns[TS_INGEST] = gw_now_ns();
    f->ts_ns[TS_ENCODED] = 0;
    f->ts_ns[TS_SENT] = 0;
    f->request = req;

    /* The buffer leaves the camera: count it, and give the callback the
     * first reference (frame.h: "capture calls frame_get(f) before cb"). */
    g->inflight++;
    frame_get(f);
    g->cb(f, g->user);
}

void destroy_state()
{
    if (!g)
        return;
    if (g->camera) {
        g->camera->requestCompleted.disconnect(on_request_completed);
        g->requests.clear(); /* requests reference buffers: free them first */
        if (g->allocator && g->stream)
            g->allocator->free(g->stream);
        g->allocator.reset();
        g->camera->release();
        g->camera.reset();
    }
    g->config.reset();
    if (g->cm)
        g->cm->stop();
    delete g;
    g = nullptr;
}

} /* namespace */

/* ===================================================================== API */

extern "C" int capture_open(uint32_t width, uint32_t height, uint32_t fps,
                            uint32_t fourcc, capture_frame_cb cb, void *user)
{
    if (g || !cb || !planes_for(fourcc) || fps == 0)
        return -EINVAL;

    g = new CaptureState;
    g->cb = cb;
    g->user = user;
    g->fps = fps;

    /* 1. Camera manager: enumerates cameras, starts libcamera's threads.
     *    (main.c blocks SIGINT/SIGTERM before this, so those threads inherit
     *    the mask and signals only reach the main thread's signalfd.) */
    g->cm = std::make_unique<CameraManager>();
    int ret = g->cm->start();
    if (ret) {
        std::fprintf(stderr, "capture: CameraManager start failed: %s\n", std::strerror(-ret));
        destroy_state();
        return ret;
    }
    if (g->cm->cameras().empty()) {
        std::fprintf(stderr, "capture: no cameras available "
                             "(check `rpicam-hello --list-cameras`, `dmesg | grep -i imx708`)\n");
        destroy_state();
        return -ENODEV;
    }

    /* 2. Take exclusive ownership of the first camera. Fails with -EBUSY if
     *    rpicam-vid / ref_pi.sh is still running. */
    g->camera = g->cm->cameras()[0];
    ret = g->camera->acquire();
    if (ret) {
        std::fprintf(stderr, "capture: cannot acquire camera: %s (is rpicam-* running?)\n",
                     std::strerror(-ret));
        g->camera.reset();
        destroy_state();
        return ret;
    }

    /* 3. Configuration. VideoRecording = the role tuned for video: YUV420
     *    by default (data/libcamera_formats.txt). We ask for our exact size,
     *    format and pool size; validate() may adjust what it cannot do. */
    g->config = g->camera->generateConfiguration({ StreamRole::VideoRecording });
    if (!g->config || g->config->size() != 1) {
        std::fprintf(stderr, "capture: generateConfiguration failed\n");
        destroy_state();
        return -EINVAL;
    }
    StreamConfiguration &sc = g->config->at(0);
    sc.pixelFormat = PixelFormat(fourcc); /* libcamera PixelFormat == DRM fourcc */
    sc.size = Size(width, height);
    sc.bufferCount = kBufferCount;

    switch (g->config->validate()) {
    case CameraConfiguration::Valid:
        break;
    case CameraConfiguration::Adjusted:
        std::fprintf(stderr, "capture: configuration adjusted to %s\n", sc.toString().c_str());
        break;
    case CameraConfiguration::Invalid:
        std::fprintf(stderr, "capture: configuration invalid\n");
        destroy_state();
        return -EINVAL;
    }
    if (sc.pixelFormat != PixelFormat(fourcc)) {
        std::fprintf(stderr, "capture: camera cannot output the requested format\n");
        destroy_state();
        return -EINVAL;
    }

    ret = g->camera->configure(g->config.get());
    if (ret) {
        std::fprintf(stderr, "capture: configure failed: %s\n", std::strerror(-ret));
        destroy_state();
        return ret;
    }
    g->stream = sc.stream();

    /* 4. Allocate the buffer pool (dmabufs, exported by the ISP driver). */
    g->allocator = std::make_unique<FrameBufferAllocator>(g->camera);
    ret = g->allocator->allocate(g->stream);
    if (ret < 0) {
        std::fprintf(stderr, "capture: buffer allocation failed: %s\n", std::strerror(-ret));
        destroy_state();
        return ret;
    }
    const auto &buffers = g->allocator->buffers(g->stream);
    g->nframes = buffers.size();
    g->frames.reset(new frame_t[g->nframes]()); /* value-init: all zero */

    /* 5. One Request per buffer, paired with one frame_t (cookie = index). */
    for (size_t i = 0; i < g->nframes; i++) {
        std::unique_ptr<Request> req = g->camera->createRequest(i);
        if (!req || req->addBuffer(g->stream, buffers[i].get()) < 0) {
            std::fprintf(stderr, "capture: cannot create request %zu\n", i);
            destroy_state();
            return -ENOMEM;
        }
        frame_t *f = &g->frames[i];
        ret = fill_layout(f, buffers[i].get(), sc, fourcc);
        if (ret) {
            destroy_state();
            return ret;
        }
        f->refcnt.store(0);
        f->request = req.get();
        g->requests.push_back(std::move(req));
    }

    g->camera->requestCompleted.connect(on_request_completed);

    /* The README "measured buffer layout" section comes from this line. */
    const frame_t *f0 = &g->frames[0];
    std::fprintf(stderr,
                 "capture: %s, %zu buffers, planes=%u\n"
                 "capture:   Y  fd=%d offset=%u length=%u stride=%u\n"
                 "capture:   %-2s fd=%d offset=%u length=%u stride=%u\n",
                 sc.toString().c_str(), g->nframes, f0->num_planes,
                 f0->fd[0], f0->offset[0], f0->length[0], f0->stride[0],
                 fourcc == GW_FMT_YUV420 ? "U" : "UV",
                 f0->fd[1], f0->offset[1], f0->length[1], f0->stride[1]);
    if (f0->num_planes == 3)
        std::fprintf(stderr, "capture:   V  fd=%d offset=%u length=%u stride=%u\n",
                     f0->fd[2], f0->offset[2], f0->length[2], f0->stride[2]);
    return 0;
}

extern "C" void capture_set_exposure_us(uint32_t us)
{
    if (g)
        g->exposure_us = us;
}

extern "C" int capture_start(void)
{
    if (!g || g->running)
        return -EINVAL;

    /* Controls applied at start:
     *   FrameDurationLimits {min, max} in us: pinning both to 1/fps forces a
     *   fixed frame rate (auto exposure may otherwise lower it in the dark).
     *   ExposureTime: optional fixed shutter for the latency measurement. */
    ControlList ctrls(controls::controls);
    const int64_t frame_us = 1000000 / g->fps;
    const int64_t limits[2] = { frame_us, frame_us };
    ctrls.set(controls::FrameDurationLimits, std::span<const int64_t, 2>(limits));
    if (g->exposure_us) {
        ctrls.set(controls::ExposureTimeMode, controls::ExposureTimeModeManual);
        ctrls.set(controls::ExposureTime, static_cast<int32_t>(g->exposure_us));
    }

    int ret = g->camera->start(&ctrls);
    if (ret) {
        std::fprintf(stderr, "capture: start failed: %s\n", std::strerror(-ret));
        return ret;
    }
    g->running = true;

    for (auto &req : g->requests) {
        ret = g->camera->queueRequest(req.get());
        if (ret) {
            std::fprintf(stderr, "capture: queueRequest failed: %s\n", std::strerror(-ret));
            return ret;
        }
    }
    return 0;
}

extern "C" void capture_requeue(frame_t *f)
{
    if (!g || !f)
        return;
    g->inflight--;
    if (!g->running)
        return; /* stopping: the buffer just stays with us until close */

    Request *req = static_cast<Request *>(f->request);
    req->reuse(Request::ReuseBuffers); /* keep the same buffer attached */
    g->camera->queueRequest(req);
}

extern "C" void capture_stop(void)
{
    if (!g || !g->running)
        return;
    g->running = false;
    /* Completes every queued request as RequestCancelled (ignored by our
     * handler) and stops libcamera from calling us. */
    g->camera->stop();
}

extern "C" void capture_close(void)
{
    if (!g)
        return;
    if (g->running)
        capture_stop();
    if (g->inflight)
        std::fprintf(stderr, "capture: warning: closing with %u frame(s) still held\n",
                     g->inflight.load());
    destroy_state();
}

extern "C" void capture_get_info(capture_info_t *out)
{
    if (!out)
        return;
    out->buffers = g ? static_cast<uint32_t>(g->nframes) : 0;
    out->inflight = g ? g->inflight.load() : 0;
    out->errors = g ? g->errors.load() : 0;
}
