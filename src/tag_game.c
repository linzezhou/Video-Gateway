#define _GNU_SOURCE
#include <apriltag/apriltag.h>
#include <apriltag/tag36h11.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netdb.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tag_game.h"
#include "gateway.h"

enum { FRAME_INTERVAL = 10 }; /* 3 detection attempts/sec at 30 FPS around that :) */

static struct {
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned char *gray;
    uint32_t width, height;
    unsigned count;
    int busy, stop, started;
    atomic_uint seen_mask;
    int sock;
    struct sockaddr_storage addr;
    socklen_t addrlen;
} G = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .sock = -1
};

/*
 * A separate worker-owned snapshot prevents camera buffer starvation.
 */
static int snapshot_y(const frame_t *f)
{
    if ((f->fourcc != GW_FMT_YUV420 && f->fourcc != GW_FMT_NV12) ||
        f->num_planes < 1 || f->fd[0] < 0 ||
        f->width != G.width || f->height != G.height ||
        f->stride[0] < f->width) return -1;

    uint64_t required = (uint64_t)f->offset[0] +
                        (uint64_t)(f->height - 1) * f->stride[0] + f->width;
    struct stat st;
    if (fstat(f->fd[0], &st) || st.st_size <= 0 ||
        required > (uint64_t)st.st_size) return -1;

    void *base = mmap(NULL, (size_t)st.st_size, PROT_READ,
                      MAP_SHARED, f->fd[0], 0);
    if (base == MAP_FAILED) return -1;

    struct dma_buf_sync sync = {
        .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ
    };
    int ok = ioctl(f->fd[0], DMA_BUF_IOCTL_SYNC, &sync);
    if (ok == 0) {
        const unsigned char *y = (const unsigned char *)base + f->offset[0];
        for (uint32_t row = 0; row < G.height; ++row)
            memcpy(G.gray + (size_t)row * G.width,
                   y + (size_t)row * f->stride[0], G.width);
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        if (ioctl(f->fd[0], DMA_BUF_IOCTL_SYNC, &sync))
            perror("tag_game: DMA_BUF_SYNC_END");
    }
    munmap(base, (size_t)st.st_size);
    return ok;
}

static void send_clue(int id)
{
    char msg[32];
    int n = snprintf(msg, sizeof msg, "TAG %d\n", id);
    ssize_t sent = sendto(G.sock, msg, (size_t)n, 0,
                          (struct sockaddr *)&G.addr, G.addrlen);
    if (sent < 0) perror("tag_game: sendto");
}

static void *detect_worker(void *arg)
{
    (void)arg;
    apriltag_family_t *tf = tag36h11_create();
    apriltag_detector_t *td = apriltag_detector_create();
    apriltag_detector_add_family(td, tf);
    td->quad_decimate = 2.0;
    td->nthreads = 2;
    td->refine_edges = 1;

    image_u8_t img = {
        .width = (int)G.width,
        .height = (int)G.height,
        .stride = (int)G.width,
        .buf = G.gray
    };

    pthread_mutex_lock(&G.mu);
    for (;;) {
        while (!G.busy && !G.stop)
            pthread_cond_wait(&G.cv, &G.mu);
        if (G.stop) break;
        pthread_mutex_unlock(&G.mu);

        zarray_t *detections = apriltag_detector_detect(td, &img);
        for (int i = 0; i < zarray_size(detections); ++i) {
            apriltag_detection_t *det;
            zarray_get(detections, i, &det);
            if (det->id >= 0 && det->id < 4 && det->hamming == 0) {
                unsigned bit = 1u << det->id;
                if (!(atomic_fetch_or(&G.seen_mask, bit) & bit)) {
                    static const int minutes[4] = {1, 2, 5, 10};
                    fprintf(stderr, "tag_game: player %d = %d min (tag %d)\n",
                            det->id + 1, minutes[det->id], det->id);
                    send_clue(det->id);
                }
            }
        }
        apriltag_detections_destroy(detections);

        pthread_mutex_lock(&G.mu);
        G.busy = 0;
    }
    pthread_mutex_unlock(&G.mu);

    apriltag_detector_destroy(td);
    tag36h11_destroy(tf);
    return NULL;
}

int tag_game_open(const char *host, unsigned short port,
                  uint32_t width, uint32_t height)
{
    if (!host || !width || !height || G.started) return -1;
    char portbuf[16];
    snprintf(portbuf, sizeof portbuf, "%hu", port);
    struct addrinfo hints = { .ai_socktype = SOCK_DGRAM, .ai_family = AF_UNSPEC };
    struct addrinfo *result = NULL;
    if (getaddrinfo(host, portbuf, &hints, &result)) return -1;
    if (!result || result->ai_addrlen > sizeof G.addr) {
        freeaddrinfo(result);
        return -1;
    }
    G.sock = socket(result->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (G.sock < 0) {
        freeaddrinfo(result);
        return -1;
    }
    memcpy(&G.addr, result->ai_addr, result->ai_addrlen);
    G.addrlen = result->ai_addrlen;
    freeaddrinfo(result);

    G.gray = malloc((size_t)width * height);
    if (!G.gray) { close(G.sock); G.sock = -1; return -1; }
    G.width = width;
    G.height = height;
    G.count = 0;
    G.busy = G.stop = 0;
    atomic_store(&G.seen_mask, 0);
    if (pthread_create(&G.thread, NULL, detect_worker, NULL)) {
        free(G.gray); G.gray = NULL;
        close(G.sock); G.sock = -1;
        return -1;
    }
    G.started = 1;
    fprintf(stderr, "tag_game: scanning tag36h11 IDs 0-3; clues -> %s:%hu\n",
            host, port);
    return 0;
}

void tag_game_submit(const frame_t *f)
{
    if (!G.started || !f || atomic_load(&G.seen_mask) == 15) return;
    if (++G.count % FRAME_INTERVAL) return;
    pthread_mutex_lock(&G.mu);
    if (!G.busy) {
        if (snapshot_y(f) == 0) {
            G.busy = 1;
            pthread_cond_signal(&G.cv);
        }
    }
    pthread_mutex_unlock(&G.mu);
}

void tag_game_close(void)
{
    if (!G.started) return;
    pthread_mutex_lock(&G.mu);
    G.stop = 1;
    pthread_cond_signal(&G.cv);
    pthread_mutex_unlock(&G.mu);
    pthread_join(G.thread, NULL);
    free(G.gray); G.gray = NULL;
    close(G.sock); G.sock = -1;
    G.started = 0;
}
