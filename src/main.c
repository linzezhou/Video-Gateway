/* ==========================================================================
 * main.c — the gateway: options, epoll main loop, statistics (B4, B8)
 * ==========================================================================
 *
 * One process, two threads:
 *   - libcamera's thread runs on_frame(): it only pushes the frame onto a
 *     small locked queue and pokes an eventfd. Nothing slow happens there.
 *   - the main thread sleeps in epoll_wait() on four kinds of fd and does
 *     all the real work:
 *
 *       fd           becomes ready when...           main does
 *       -----------  ------------------------------  ----------------------------
 *       eventfd      a camera frame was queued       pop it, hand it to display
 *                                                    and encoder, drop our ref
 *       encoder fd   input consumed / H.264 ready    encoder_service() ->
 *                                                    on_au() -> rtp_send_au()
 *       timerfd      every 1 s                       print one stats line
 *       signalfd     SIGINT / SIGTERM (Ctrl+C)       leave the loop, clean up
 *       display fd   (only if a display is linked)   display_dispatch()
 *
 * Why fds for timers and signals: a single epoll_wait() can then wait for
 * everything, and signal handling becomes ordinary code in the loop instead
 * of an async handler that may interrupt us anywhere.
 *
 * Per-frame timestamps (frame.h TS_*) are copied into a small ring indexed by
 * sequence number, because the encoded output for frame N arrives after the
 * camera buffer of frame N may already be recycled.
 * ========================================================================== */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "frame.h"
#include "gateway.h"
#include "tag_game.h"


#ifdef BASELINE
#define MODE_NAME "gateway_baseline (memcpy into encoder buffers)"
#else
#define MODE_NAME "gateway (zero-copy dmabuf)"
#endif

/* ------------------------------------------------------------------ options */
typedef struct {
    const char *host;      /* receiver; NULL with -n                          */
    uint16_t port;
    uint32_t width, height, fps;
    uint32_t bitrate, gop;
    uint32_t shutter_us;   /* 0 = auto exposure                               */
    uint32_t duration_s;   /* 0 = run until Ctrl+C                            */
    const char *csv;       /* per-frame timestamp log, or NULL                */
    int no_encode;         /* -n: capture only (no encoder, no network)       */
} opts_t;

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options] RECEIVER_IP\n"
            "       %s -n [options]            (capture only, no encode/network)\n"
            "  -p PORT     UDP port (default 5000, as in scripts/recv_mac.sh)\n"
            "  -W WIDTH    default 1280\n"
            "  -H HEIGHT   default 720\n"
            "  -f FPS      default 30\n"
            "  -b BITRATE  bits/s, default 10000000 (same as the reference)\n"
            "  -g GOP      frames between IDR frames, default 30 (= --intra 30)\n"
            "  -s US       fixed shutter in microseconds (5000 for latency runs)\n"
            "  -t SECONDS  stop after this many seconds\n"
            "  -c FILE     write per-frame timestamps as CSV\n",
            argv0, argv0);
}

static int parse_opts(int argc, char **argv, opts_t *o)
{
    *o = (opts_t){ .port = 5000, .width = 1280, .height = 720, .fps = 30,
                   .bitrate = 10000000, .gop = 30 };
    int c;
    while ((c = getopt(argc, argv, "p:W:H:f:b:g:s:t:c:nh")) != -1) {
        switch (c) {
        case 'p': o->port = (uint16_t)strtoul(optarg, NULL, 10); break;
        case 'W': o->width = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'H': o->height = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'f': o->fps = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'b': o->bitrate = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'g': o->gop = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 's': o->shutter_us = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 't': o->duration_s = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'c': o->csv = optarg; break;
        case 'n': o->no_encode = 1; break;
        default: return -1;
        }
    }
    if (optind < argc)
        o->host = argv[optind];
    if (!o->no_encode && !o->host)
        return -1;
    if (!o->width || !o->height || !o->fps || !o->port)
        return -1;
    return 0;
}

/* ------------------------------------------- frame queue (camera -> main) */
/* Capacity must exceed the camera buffer pool: each frame can be in the
 * queue at most once, so with QCAP > buffers the queue can never be full and
 * the camera thread never has to drop (it could not release a frame anyway:
 * frame_put is main-thread only). Checked at startup. */
#define QCAP 16

static struct {
    pthread_mutex_t lock;
    frame_t *items[QCAP];
    unsigned head, tail; /* head: next to pop, tail: next free; count = tail - head */
    int efd;
} Q = { .lock = PTHREAD_MUTEX_INITIALIZER, .efd = -1 };

/* capture_frame_cb — LIBCAMERA THREAD. */
static void on_frame(frame_t *f, void *user)
{
    (void)user;
    pthread_mutex_lock(&Q.lock);
    Q.items[Q.tail % QCAP] = f;
    Q.tail++;
    pthread_mutex_unlock(&Q.lock);

    uint64_t one = 1;
    if (write(Q.efd, &one, sizeof one) < 0) {
        /* Cannot really fail for an eventfd counter; nothing to do here. */
    }
}

static frame_t *queue_pop(void)
{
    frame_t *f = NULL;
    pthread_mutex_lock(&Q.lock);
    if (Q.head != Q.tail) {
        f = Q.items[Q.head % QCAP];
        Q.head++;
    }
    pthread_mutex_unlock(&Q.lock);
    return f;
}

/* ------------------------------------------- per-frame trace + statistics */
#define TRACE_N 64 /* power of two, much larger than frames in flight */

typedef struct {
    uint32_t seq;
    int valid;
    uint64_t ts[TS_COUNT];
} trace_t;

typedef struct {
    uint64_t sum, max;
    uint32_t n;
} acc_t;

static void acc_add(acc_t *a, uint64_t v)
{
    a->sum += v;
    if (v > a->max) a->max = v;
    a->n++;
}
static double acc_mean_ms(const acc_t *a) { return a->n ? (double)a->sum / a->n / 1e6 : 0.0; }
static double acc_max_ms(const acc_t *a) { return (double)a->max / 1e6; }

static struct {
    const opts_t *o;
    trace_t trace[TRACE_N];
    FILE *csv;

    /* totals */
    uint64_t frames, drops;
    int have_last;
    uint32_t last_seq;
    uint64_t last_sensor_ns;

    /* this second */
    uint32_t sec_frames;
    uint64_t sec_drops;
    acc_t interval;                 /* TS_SENSOR delta between frames          */
    uint64_t interval_min;
    acc_t sensor_ingest, ingest_enc, enc_sent, total;
    uint64_t sec_bytes;
    uint32_t seconds;

    int encoder_ready;
    int quit;
} S;

/* ------------------------------------------------------- encoder output */
/* encoder_au_cb — MAIN THREAD (called from encoder_service). */
static void on_au(const uint8_t *data, size_t len, uint32_t seq, int keyframe, void *user)
{
    (void)user;
    trace_t *t = &S.trace[seq % TRACE_N];
    const int known = t->valid && t->seq == seq;
    const uint64_t ts_encoded = gw_now_ns();
    const uint64_t ts_sensor = known ? t->ts[TS_SENSOR] : ts_encoded;

    rtp_send_au(data, len, ts_sensor);
    const uint64_t ts_sent = gw_now_ns();
    S.sec_bytes += len;

    if (!known)
        return;
    t->ts[TS_ENCODED] = ts_encoded;
    t->ts[TS_SENT] = ts_sent;
    acc_add(&S.sensor_ingest, t->ts[TS_INGEST] - t->ts[TS_SENSOR]);
    acc_add(&S.ingest_enc, ts_encoded - t->ts[TS_INGEST]);
    acc_add(&S.enc_sent, ts_sent - ts_encoded);
    acc_add(&S.total, ts_sent - t->ts[TS_SENSOR]);
    if (S.csv)
        fprintf(S.csv, "%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,%d\n",
                seq, t->ts[TS_SENSOR], t->ts[TS_INGEST], ts_encoded, ts_sent, len, keyframe);
    t->valid = 0;
}

/* ------------------------------------------------------- one camera frame */

/* Track whether the HDMI display initialized successfully. */
static int display_ready = 0;

static int handle_frame(frame_t *f)
{
    /* Drop detection: libcamera's sequence numbers are consecutive unless the
     * camera had no buffer to fill (i.e. we held them too long). */
    if (S.have_last) {
        if (f->seq != S.last_seq + 1) {
            uint32_t gap = f->seq - S.last_seq - 1;
            S.drops += gap;
            S.sec_drops += gap;
        }
        uint64_t dt = f->ts_ns[TS_SENSOR] - S.last_sensor_ns;
        acc_add(&S.interval, dt);
        if (!S.interval_min || dt < S.interval_min)
            S.interval_min = dt;
    }
    S.have_last = 1;
    S.last_seq = f->seq;
    S.last_sensor_ns = f->ts_ns[TS_SENSOR];
    S.frames++;
    S.sec_frames++;

    trace_t *t = &S.trace[f->seq % TRACE_N];
    t->seq = f->seq;
    t->valid = 1;
    memcpy(t->ts, f->ts_ns, sizeof t->ts);

    tag_game_submit(f);
    
    /* Consumer 1: local display (only if the teammate's module is linked).
     * The reference we take here belongs to display (frame.h contract). */
    if (display_ready && display_submit) {
        frame_get(f);
        display_submit(f);
    }

    /* Consumer 2: encoder. Opened on the first frame, because its input
     * format must match the camera buffer layout exactly. */
    if (!S.o->no_encode) {
        if (!S.encoder_ready) {
            encoder_cfg_t cfg = { .bitrate = S.o->bitrate, .fps = S.o->fps, .gop = S.o->gop };
            int r = encoder_open(&cfg, f, on_au, NULL);
            if (r) {
                fprintf(stderr, "gateway: encoder_open failed: %s\n", strerror(-r));
                frame_put(f);
                return r;
            }
            S.encoder_ready = 1;
        }
        int r = encoder_submit(f);
        if (r < 0) {
            frame_put(f);
            return r;
        }
    }

    /* Drop the reference the capture callback gave us. If nobody else took
     * one (e.g. -n, or baseline after the copy), the buffer goes straight
     * back to the camera here. */
    frame_put(f);
    return 0;
}

/* ------------------------------------------------------------- stats line */
static void print_stats(void)
{
    capture_info_t ci;
    capture_get_info(&ci);
    S.seconds++;

    fprintf(stderr, "[%4us] fps=%2u drop=%" PRIu64 " interval=%.1fms (%.1f/%.1f) inflight=%u/%u",
            S.seconds, S.sec_frames, S.sec_drops, acc_mean_ms(&S.interval),
            (double)S.interval_min / 1e6, acc_max_ms(&S.interval), ci.inflight, ci.buffers);
    if (!S.o->no_encode) {
        encoder_stats_t es;
        rtp_stats_t rs;
        encoder_get_stats(&es);
        rtp_get_stats(&rs);
        fprintf(stderr, " | %.0f kbit/s enc_skip=%" PRIu64 " rtp_err=%" PRIu64
                        " | lat ms sensor>ingest %.1f ingest>enc %.1f enc>sent %.2f total %.1f (max %.1f)",
                (double)S.sec_bytes * 8 / 1000, es.frames_dropped, rs.send_errors,
                acc_mean_ms(&S.sensor_ingest), acc_mean_ms(&S.ingest_enc),
                acc_mean_ms(&S.enc_sent), acc_mean_ms(&S.total), acc_max_ms(&S.total));
#ifdef BASELINE
        if (es.frames_in)
            fprintf(stderr, " copy=%.2fms/frame", (double)es.copy_ns / es.frames_in / 1e6);
#endif
    }
    fputc('\n', stderr);

    S.sec_frames = 0;
    S.sec_drops = 0;
    S.sec_bytes = 0;
    S.interval_min = 0;
    memset(&S.interval, 0, sizeof S.interval);
    memset(&S.sensor_ingest, 0, sizeof S.sensor_ingest);
    memset(&S.ingest_enc, 0, sizeof S.ingest_enc);
    memset(&S.enc_sent, 0, sizeof S.enc_sent);
    memset(&S.total, 0, sizeof S.total);

    if (S.o->duration_s && S.seconds >= S.o->duration_s)
        S.quit = 1;
}

/* ------------------------------------------------------------------- epoll */
enum { EV_FRAME = 1, EV_ENCODER, EV_TIMER, EV_SIGNAL, EV_DISPLAY };

static int ep_add(int ep, int fd, uint32_t events, int tag)
{
    struct epoll_event ev = { .events = events, .data.u32 = (uint32_t)tag };
    return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
}

int main(int argc, char **argv)
{
    opts_t o;
    if (parse_opts(argc, argv, &o)) {
        usage(argv[0]);
        return 2;
    }
    S.o = &o;
    fprintf(stderr, "%s: %ux%u@%u%s%s\n", MODE_NAME, o.width, o.height, o.fps,
            o.no_encode ? ", capture only" : ", RTP to ", o.no_encode ? "" : o.host);

    /* 1. Signals -> signalfd. Block them BEFORE any thread exists (capture
     *    starts libcamera's threads), so every thread inherits the mask and
     *    Ctrl+C is only ever seen through the signalfd. SIGPIPE ignored. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    int sfd = signalfd(-1, &mask, SFD_CLOEXEC);

    /* 2. eventfd (frames), timerfd (1 s stats), epoll. */
    Q.efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct itimerspec its = { .it_interval = { 1, 0 }, .it_value = { 1, 0 } };
    timerfd_settime(tfd, 0, &its, NULL);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (sfd < 0 || Q.efd < 0 || tfd < 0 || ep < 0) {
        perror("gateway: fd setup");
        return 1;
    }
    ep_add(ep, sfd, EPOLLIN, EV_SIGNAL);
    ep_add(ep, Q.efd, EPOLLIN, EV_FRAME);
    ep_add(ep, tfd, EPOLLIN, EV_TIMER);

    if (o.csv) {
        S.csv = fopen(o.csv, "w");
        if (!S.csv) {
            perror("gateway: csv");
            return 1;
        }
        fprintf(S.csv, "seq,ts_sensor_ns,ts_ingest_ns,ts_encoded_ns,ts_sent_ns,bytes,keyframe\n");
    }

    /* 3. Network first (cheap, fails fast on a bad address). */
    if (!o.no_encode && rtp_open(o.host, o.port, 1400)) {
        fprintf(stderr, "gateway: cannot open RTP socket\n");
        return 1;
    }

    /* 4. Camera. */
    int ret = capture_open(o.width, o.height, o.fps, GW_FMT_YUV420, on_frame, NULL);
    if (ret) {
        fprintf(stderr, "gateway: capture_open failed: %s\n", strerror(-ret));
        return 1;
    }
    capture_info_t ci;
    capture_get_info(&ci);
    if (ci.buffers >= QCAP) {
        fprintf(stderr, "gateway: %u camera buffers but queue holds %d\n", ci.buffers, QCAP);
        capture_close();
        return 1;
    }
    if (o.shutter_us)
        capture_set_exposure_us(o.shutter_us);

    /* 5. Optional display (weak symbols: NULL unless display.c is linked). */
    if (display_open && display_open(o.width, o.height, GW_FMT_YUV420) == 0) {
        display_ready = 1;
        if (display_fd && ep_add(ep, display_fd(), EPOLLIN, EV_DISPLAY) != 0) {
            perror("gateway: display epoll add");
            display_ready = 0;
            if (display_close) display_close();
        }
    } else {
        fprintf(stderr, "gateway: HDMI display unavailable; continuing without preview\n");
    }

    /* AprilTags: clue messages use UDP 6000, separate from RTP video.
     * With -n, an optional receiver IP still enables the laptop console. */
    if (o.host && tag_game_open(o.host, 6000, o.width, o.height))
        fprintf(stderr, "gateway: AprilTag detection unavailable\n");

    ret = capture_start();
    if (ret) {
        fprintf(stderr, "gateway: capture_start failed: %s\n", strerror(-ret));
        tag_game_close();
        capture_close();
        return 1;
    }

    /* 6. Main loop. */
    int encoder_watched = 0;
    int exit_code = 0;
    while (!S.quit) {
        struct epoll_event evs[8];
        int n = epoll_wait(ep, evs, 8, -1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("gateway: epoll_wait");
            exit_code = 1;
            break;
        }
        for (int i = 0; i < n && !S.quit; i++) {
            switch (evs[i].data.u32) {
            case EV_FRAME: {
                uint64_t cnt;
                if (read(Q.efd, &cnt, sizeof cnt) < 0 && errno != EAGAIN)
                    perror("gateway: eventfd read");
                frame_t *f;
                while ((f = queue_pop()) != NULL) {
                    if (handle_frame(f)) {
                        S.quit = 1;
                        exit_code = 1;
                        break;
                    }
                }
                /* The encoder opens on the first frame; watch it from then on.
                 * EPOLLOUT = an input buffer is done, EPOLLIN = bitstream ready. */
                if (S.encoder_ready && !encoder_watched) {
                    ep_add(ep, encoder_fd(), EPOLLIN | EPOLLOUT, EV_ENCODER);
                    encoder_watched = 1;
                }
                break;
            }
            case EV_ENCODER:
                if (evs[i].events & EPOLLERR) {
                    fprintf(stderr, "gateway: encoder reported an error\n");
                    S.quit = 1;
                    exit_code = 1;
                    break;
                }
                if (encoder_service()) {
                    S.quit = 1;
                    exit_code = 1;
                }
                break;
            case EV_TIMER: {
                uint64_t ticks;
                if (read(tfd, &ticks, sizeof ticks) > 0)
                    print_stats();
                break;
            }
            case EV_SIGNAL: {
                struct signalfd_siginfo si;
                if (read(sfd, &si, sizeof si) == sizeof si)
                    fprintf(stderr, "\ngateway: %s, stopping\n", strsignal((int)si.ssi_signo));
                S.quit = 1;
                break;
            }
            case EV_DISPLAY:
                if (display_dispatch)
                    display_dispatch();
                break;
            }
        }
    }

    /* 7. Orderly shutdown. Order matters:
     *    stop the camera (no more callbacks) -> release frames still queued ->
     *    encoder and display give back theirs -> only then free the camera
     *    buffers. capture_close() warns if any frame is still held. */
    capture_stop();
    frame_t *f;
    while ((f = queue_pop()) != NULL)
        frame_put(f);
    encoder_close();
    tag_game_close();
    if (display_close)
        display_close();
    capture_get_info(&ci);
    capture_close();
    rtp_close();

    encoder_stats_t es;
    rtp_stats_t rs;
    encoder_get_stats(&es);
    rtp_get_stats(&rs);
    fprintf(stderr,
            "gateway: %" PRIu64 " frames, %" PRIu64 " dropped by camera, %" PRIu64
            " skipped by encoder, %" PRIu64 " AUs, %" PRIu64 " RTP packets (%" PRIu64
            " FU-A), %" PRIu64 " send errors, %u camera errors, %u held at exit\n",
            S.frames, S.drops, es.frames_dropped, es.aus_out, rs.packets, rs.fu_a,
            rs.send_errors, ci.errors, ci.inflight);

    if (S.csv)
        fclose(S.csv);
    close(ep);
    close(tfd);
    close(Q.efd);
    close(sfd);
    return exit_code;
}
