#define _GNU_SOURCE
#include <apriltag/apriltag.h>
#include <apriltag/tag36h11.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <unistd.h>

#include "tag_game.h"
#include "gateway.h"

enum { FRAME_INTERVAL = 3, CONTROL_PORT = 6001 };

static struct {
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned char *gray;
    uint32_t width, height;
    unsigned count;
    int busy, stop, started;
    int sock, control_sock;
    struct sockaddr_storage laptop;
    socklen_t laptop_len;
    uint32_t round_id;
    unsigned seen_mask;
    int armed;
    unsigned clear_scans;
    unsigned epoch;
} G = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .sock = -1,
    .control_sock = -1
};

static void send_message(const char *kind, uint32_t round, int id)
{
    if (G.sock < 0) return;
    char msg[80];
    int n;
    if (!strcmp(kind, "HELLO"))
        n = snprintf(msg, sizeof msg, "HELLO\n");
    else if (!strcmp(kind, "TAG"))
        n = snprintf(msg, sizeof msg, "TAG %u %d\n", round, id);
    else
        n = snprintf(msg, sizeof msg, "%s %u\n", kind, round);
    if (n > 0 && sendto(G.sock, msg, (size_t)n, 0,
                      (struct sockaddr *)&G.laptop, G.laptop_len) < 0)
        perror("tag_game: sendto");
}

/* Process a new round on the main thread.
 * Duplicate ROUND packets are safe.
 */
static void process_commands(void)
{
    char msg[100];
    for (;;) {
        ssize_t n = recvfrom(G.control_sock, msg, sizeof msg - 1,
                             MSG_DONTWAIT, NULL, NULL);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                perror("tag_game: control recvfrom");
            break;
        }
        msg[n] = '\0';
        unsigned round;
        char extra;
        if (sscanf(msg, "ROUND %u %c", &round, &extra) != 1 || round == 0)
            continue;
        pthread_mutex_lock(&G.mu);
        if (G.round_id != round) {
            G.round_id = round;
            G.seen_mask = 0;
            G.armed = 0;
            G.clear_scans = 0;
            G.epoch++;
            fprintf(stderr, "tag_game: new round %u; point camera away from tags\n", round);
        }
        pthread_mutex_unlock(&G.mu);
        send_message("READY", round, 0);
    }
}

/* Copy the Y plane while the input frame is still owned by main.c. */
static int snapshot_y(const frame_t *f)
{
    if ((f->fourcc != GW_FMT_YUV420 && f->fourcc != GW_FMT_NV12) ||
        f->num_planes < 1 || f->fd[0] < 0 ||
        f->width != G.width || f->height != G.height ||
        !G.height || f->stride[0] < f->width) return -1;

    uint64_t end = (uint64_t)f->offset[0] +
                   (uint64_t)(f->height - 1) * f->stride[0] + f->width;
    struct stat st;
    if (fstat(f->fd[0], &st) || st.st_size <= 0 ||
        end > (uint64_t)st.st_size) return -1;

    void *base = mmap(NULL, (size_t)st.st_size, PROT_READ,
                      MAP_SHARED, f->fd[0], 0);
    if (base == MAP_FAILED) return -1;

    struct dma_buf_sync sync = {
        .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ
    };
    int ok = ioctl(f->fd[0], DMA_BUF_IOCTL_SYNC, &sync);
    if (ok == 0) {
        const unsigned char *y = (const unsigned char *)base + f->offset[0];
        for (uint32_t row = 0; row < G.height; row++)
            memcpy(G.gray + (size_t)row * G.width,
                   y + (size_t)row * f->stride[0], G.width);
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        if (ioctl(f->fd[0], DMA_BUF_IOCTL_SYNC, &sync))
            perror("tag_game: DMA_BUF_SYNC_END");
    }
    munmap(base, (size_t)st.st_size);
    return ok;
}

static void *detect_worker(void *unused)
{
    (void)unused;
    apriltag_family_t *family = tag36h11_create();
    apriltag_detector_t *detector = apriltag_detector_create();
    if (!family || !detector) {
        fprintf(stderr, "tag_game: AprilTag library initialization failed\n");
        if (detector) apriltag_detector_destroy(detector);
        if (family) tag36h11_destroy(family);
        return NULL;
    }
    apriltag_detector_add_family(detector, family);
    detector->quad_decimate = 2.0;
    detector->nthreads = 2;
    detector->refine_edges = 1;
    image_u8_t image = {
        .width = (int)G.width, .height = (int)G.height,
        .stride = (int)G.width, .buf = G.gray
    };

    pthread_mutex_lock(&G.mu);
    while (!G.stop) {
        while (!G.busy && !G.stop)
            pthread_cond_wait(&G.cv, &G.mu);
        if (G.stop) break;
        unsigned epoch = G.epoch;
        pthread_mutex_unlock(&G.mu);

        zarray_t *results = apriltag_detector_detect(detector, &image);
        unsigned mask = 0;
        if (results) {
            for (int i = 0; i < zarray_size(results); i++) {
                apriltag_detection_t *d = NULL;
                zarray_get(results, i, &d);
                if (d && d->id >= 0 && d->id < 4 && d->hamming == 0)
                    mask |= 1u << d->id;
            }
            apriltag_detections_destroy(results);
        }

        pthread_mutex_lock(&G.mu);
        if (epoch == G.epoch && G.round_id != 0) {
            if (!G.armed) {
                /* Two consecutive scans without a tag
                 * arm a new question.
                 */
                G.clear_scans = mask == 0 ? G.clear_scans + 1 : 0;
                if (G.clear_scans >= 2) {
                    G.armed = 1;
                    fprintf(stderr, "tag_game: round %u armed; scan tags\n", G.round_id);
                    send_message("ARMED", G.round_id, 0);
                }
            } else {
                unsigned fresh = mask & ~G.seen_mask;
                G.seen_mask |= fresh;
                for (int id = 0; id < 4; id++) {
                    if (fresh & (1u << id)) {
                        fprintf(stderr, "tag_game: round %u tag %d detected\n", G.round_id, id);
                        send_message("TAG", G.round_id, id);
                    }
                }
            }
        }
        G.busy = 0;
    }
    pthread_mutex_unlock(&G.mu);
    apriltag_detector_destroy(detector);
    tag36h11_destroy(family);
    return NULL;
}

int tag_game_open(const char *host, unsigned short port,
                  uint32_t width, uint32_t height)
{
    if (!host || !width || !height || G.started) return -1;
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%hu", port);
    struct addrinfo hints = {
        .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM
    };
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, portstr, &hints, &res) || !res) return -1;
    G.sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    G.control_sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (G.sock < 0 || G.control_sock < 0) goto fail;
    if (res->ai_addrlen > sizeof G.laptop) goto fail;
    memcpy(&G.laptop, res->ai_addr, res->ai_addrlen);
    G.laptop_len = res->ai_addrlen;
    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(CONTROL_PORT)
    };
    if (bind(G.control_sock, (struct sockaddr *)&local, sizeof local)) {
        perror("tag_game: bind UDP 6001");
        goto fail;
    }
    G.gray = malloc((size_t)width * height);
    if (!G.gray) goto fail;
    G.width = width; G.height = height;
    G.count = 0; G.busy = 0; G.stop = 0;
    G.round_id = 0; G.seen_mask = 0;
    G.armed = 0; G.epoch = 0;
    if (pthread_create(&G.thread, NULL, detect_worker, NULL)) goto fail;
    G.started = 1;
    freeaddrinfo(res);
    fprintf(stderr, "tag_game: waiting for laptop rounds; clues -> %s:%hu, control UDP 6001\n",
            host, port);
    send_message("HELLO", 0, 0);
    return 0;
fail:
    freeaddrinfo(res);
    free(G.gray); G.gray = NULL;
    if (G.sock >= 0) close(G.sock);
    if (G.control_sock >= 0) close(G.control_sock);
    G.sock = G.control_sock = -1;
    return -1;
}

void tag_game_submit(const frame_t *f)
{
    if (!G.started || !f) return;
    process_commands();
    if (++G.count % 30 == 0) {
        send_message("HELLO", 0, 0);
        pthread_mutex_lock(&G.mu);
        if (G.armed) {
            send_message("ARMED", G.round_id, 0);
            /* UDP may drop a clue, and a found tag is never detected as new
             * again, so repeat every clue of this round once a second. The
             * laptop ignores duplicates. */
            for (int id = 0; id < 4; id++)
                if (G.seen_mask & (1u << id))
                    send_message("TAG", G.round_id, id);
        }
        pthread_mutex_unlock(&G.mu);
    }
    if (G.count % FRAME_INTERVAL) return;
    pthread_mutex_lock(&G.mu);
    if (G.round_id && !G.busy && G.seen_mask != 15) {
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
    close(G.sock); close(G.control_sock);
    G.sock = G.control_sock = -1;
    G.started = 0;
}
