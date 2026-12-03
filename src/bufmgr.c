/* ==========================================================================
 * bufmgr.c — reference counting for camera frames (B5)
 * ==========================================================================
 * A camera buffer may be in use by several consumers at once (main loop,
 * encoder, display). It may only return to the camera when the LAST one is
 * done. Each user holds one reference; the count lives in frame_t.refcnt.
 *
 * Why the atomics and these memory orders:
 *   - frame_get: relaxed is enough. Whoever calls it already holds a
 *     reference, so the frame cannot be recycled concurrently; we only need
 *     the increment itself to be indivisible (same reasoning as
 *     std::shared_ptr's copy).
 *   - frame_put: acq_rel. The thread that drops the LAST reference must see
 *     every write the other holders made before their puts (release on
 *     their side, acquire on ours) before it hands the buffer back to the
 *     camera, which will overwrite it.
 *   - atomic_fetch_sub returns the value BEFORE subtracting: 1 means "I was
 *     the last holder", i.e. the count just reached 0.
 * ========================================================================== */
#include <stdio.h>
#include <stdlib.h>

#include "frame.h"

void frame_get(frame_t *f)
{
    atomic_fetch_add_explicit(&f->refcnt, 1, memory_order_relaxed);
}

void frame_put(frame_t *f)
{
    int before = atomic_fetch_sub_explicit(&f->refcnt, 1, memory_order_acq_rel);
    if (before == 1) {
        capture_requeue(f); /* last user gone: buffer goes back to the camera */
    } else if (before <= 0) {
        /* More puts than gets: a bug that would otherwise show up later as a
         * corrupted frame. Fail loudly at the point of the mistake. */
        fprintf(stderr, "bufmgr: refcount underflow on frame seq=%u\n", f->seq);
        abort();
    }
}
