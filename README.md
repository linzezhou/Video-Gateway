# Video Gateway

Zero-copy, low-latency video gateway on a Raspberry Pi 4. The data path is:

```
Camera Module 3 ─dmabuf─► libcamera ─dmabuf─► V4L2 H.264 encoder (/dev/video11) ─► RTP/UDP ─► Mac (GStreamer)
                                       └─dmabuf─► DRM/KMS display (teammate, optional)
```

The application never copies a pixel. The encoder reads the camera's dmabuf directly.
`gateway_baseline` is the same program with one `memcpy` per frame, so the two can be compared.

## Source map

| File | What it does |
| --- | --- |
| `include/frame.h` | `frame_t` (one camera frame), capture API, refcount API. This is the contract with the display module. |
| `include/gateway.h` | Internal APIs: encoder, RTP, capture extras, display hooks. |
| `src/capture.cpp` | libcamera: configure 1280x720 YUV420, a pool of 6 dmabufs, recycled Requests, `SensorTimestamp`. |
| `src/bufmgr.c` | `frame_get` / `frame_put`: an atomic refcount. When it reaches 0, the buffer goes back to the camera. |
| `src/encoder.c` | V4L2 M2M encoder. The OUTPUT queue uses `DMABUF` (zero-copy), or `MMAP` + `memcpy` under `-DBASELINE`. |
| `src/rtp.c` | RFC 6184 packetizer: single-NAL packets plus FU-A fragments, sent with `sendmsg` without copying in user space. |
| `src/main.c` | epoll loop over eventfd (frames), the encoder fd, timerfd (stats), signalfd (Ctrl+C), and the optional display fd. |
| `tools/m2m_probe.c` | Week 0 encoder capability probe. |

## Build (on the Pi)

```bash
cmake -B build && cmake --build build                         # performance runs
cmake -B build-asan -DASAN=ON && cmake --build build-asan     # leak / memory-error checks
```

This builds three targets: `gateway` (zero-copy), `gateway_baseline` (the same code plus one `memcpy` per frame),
and `m2m_probe`.

## Run

Start the Mac receiver first, then the gateway on the Pi. Stop the reference pipeline before starting the
gateway, because only one process can own the camera.

```bash
# Mac
scripts/recv_mac.sh gst

# Pi
./build/gateway 192.168.1.142                  # Ctrl+C to stop
./build/gateway -n -t 10                       # capture only, 10 s (no encoder, no network)
./build/gateway -s 5000 -t 60 -c data/gw.csv 192.168.1.142   # latency run: 5 ms shutter, CSV of timestamps
./build/gateway_baseline 192.168.1.142         # copy version, for the CPU comparison
```

Options: `-p` port (5000), `-W/-H/-f` size and fps (1280x720@30), `-b` bitrate (10 Mbit/s), `-g` GOP (30),
`-s` shutter in µs, `-t` seconds, `-c` CSV file.

The program prints one line per second. The numbers below only illustrate the format; they are not measurements:

```
[  12s] fps=30 drop=0 interval=33.3ms (33.2/33.4) inflight=1/6 | 9850 kbit/s enc_skip=0 rtp_err=0 | lat ms sensor>ingest 9.1 ingest>enc 7.4 enc>sent 0.21 total 16.7 (max 21.0)
```

| Field | Meaning |
| --- | --- |
| `drop` | Gaps in the camera sequence number. Non-zero means we held buffers too long. |
| `inflight` | Camera buffers currently held by the gateway, out of the pool size. |
| `enc_skip` | Frames skipped because all encoder input slots were busy. |
| `rtp_err` | Packets the kernel refused: send buffer full, or the receiver is not running. |
| `sensor>ingest` | Frame start at CSI to our callback: readout plus ISP. |
| `ingest>enc` | Our callback to the encoded bitstream being ready: queueing plus encoding (plus the `memcpy` in baseline). |
| `enc>sent` | Packetizing and `sendmsg` of the whole frame. |
| `total` | Frame start to last packet sent: the on-Pi part of the glass-to-glass latency. |

## Measured buffer layout

TODO: paste the `capture:` lines printed at startup (format, stride per plane, plane offsets, number of
buffers) and the selected sensor mode (`LIBCAMERA_LOG_LEVELS=RPI:INFO ./build/gateway -n -t 3`).

## Measurements

See `docs/week0.md` §Metrics for the calibrated targets. TODO after the runs:

- CPU: 3 runs × `pidstat -u -C 'gateway' 1 60` for `gateway` and for `gateway_baseline`, plus `mpstat 1 60`.
  Compare with the reference total of 22.5% of one core.
- Glass-to-glass: 20 photos, same method as week0 §A3, run with `-s 5000`.
- Per-stage latency: summarize the `-c` CSV (mean and p95 for each stage).
