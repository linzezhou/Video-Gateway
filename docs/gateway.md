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

See `docs/week0.md` §Metrics for the calibrated targets.

### Setup (2026-12-03)

1280x720@30, YUV420, H.264 baseline, 10 Mbit/s target (VBR, the encoder default), GOP 30, auto exposure,
Wi-Fi to the Mac running `scripts/recv_mac.sh gst`. Kernel `6.18.58-rt9-v8+`.

Each binary was run 3 times, one after the other, with nothing else holding the camera:

```bash
for bin in gateway gateway_baseline; do
  for i in 1 2 3; do
    ./build/$bin -t 65 <MAC_IP> 2> data/${bin}_run$i.log &
    sleep 3                                              # skip startup
    pidstat -u -p $! 1 60 > data/pidstat_${bin}_$i.txt   # this PID only
    wait
  done
done
```

`-p $!` measures only the process just started. An earlier attempt used `-C gateway`, which matched a
leftover `gateway` from a previous session. That process also held the camera, so the new one exited with
`EBUSY`. Before a run, `pgrep -a gateway` and `jobs` must both print nothing.

### CPU (% of one core, `pidstat` 60 s average)

| Binary | Run 1 | Run 2 | Run 3 | Mean | %usr | %system |
| --- | --- | --- | --- | --- | --- | --- |
| `gateway` (zero-copy) | invalid¹ | 11.13 | 10.93 | **11.03** | 6.08 | 4.96 |
| `gateway_baseline` (memcpy) | 19.73 | 19.41 | 19.77 | **19.64** | 15.64 | 4.00 |
| Reference `rpicam-vid` + `gst-launch` (week0 §A3) | | | | **22.51** | 10.59 | 11.92 |

¹ A leftover `gateway` was still holding the camera, so run 1 exited with `EBUSY` and recorded no samples.
TODO: rerun it.

- **The copy costs 8.6 points of one core.** Baseline reports `copy=3.29–3.34 ms/frame`, which is about
  100 ms of CPU per second at 30 fps, or 10% of one core. The measured gap is 8.6 points, and it shows up
  in `%usr` (+9.6), where `memcpy` runs. The copy moves 1.38 MB in 3.3 ms, about 415 MB/s. That is slow
  for a Pi 4. A likely reason is cache maintenance on the dmabuf (`DMA_BUF_IOCTL_SYNC`) and CPU access
  to memory the ISP wrote by DMA.
- **The gateway uses 51% less CPU than the reference** (11.0 vs 22.5). This meets the calibrated target:
  a sender-side total of at most 22.5%. The reference was measured on a different day, so TODO: run
  `mpstat 1 60` during a gateway run and compare it with the reference's system-wide 29.5%.
- `%system` is about 1 point higher in zero-copy than in baseline. A possible cause, not yet verified:
  the encoder's input slot is chosen as "first free", so a slot gets a different camera dmabuf from one
  frame to the next. vb2 may then re-import the dmabuf on every `QBUF`.

### Per-stage latency on the Pi (ms)

These values come from the last 1 s stats line of each run, not from a full-run CSV. Zero-copy uses
runs 2–3.

| Binary | sensor>ingest | ingest>enc | enc>sent | total | max total |
| --- | --- | --- | --- | --- | --- |
| `gateway` | 18.8 | 16.2 | 1.33 | **36.3** | 43.2 |
| `gateway_baseline` | 18.6 | 18.8 | 1.21 | **38.6** | 44.1 |

- `sensor>ingest` is about 18.7 ms in both builds. It covers readout from CSI frame start plus the ISP,
  so the gateway cannot change it.
- About 2.6 ms of the 3.3 ms copy shows up in `ingest>enc`. That is consistent with the copy sitting on
  the path to the encoder.
- TODO: a `-c` CSV run with `-s 5000` for mean and p95 over every frame, and glass-to-glass with the
  week0 §A3 method.

### Health (every run)

| Metric | Value |
| --- | --- |
| Frames per 65 s run | 1937 (30 fps), interval 33.3 ms (min 33.3, max 33.3) |
| Dropped by camera / skipped by encoder / RTP send errors | 0 / 0 / 0 |
| Held at exit | 0: every buffer was returned, so the refcount balances |
| Bitrate | 4.8–5.3 Mbit/s (VBR, mostly static scene; the 10 Mbit/s target is a ceiling) |
| RTP packets | 28.8k–30.3k per run (about 455 per second), 99.6% FU-A |
| Camera errors | 6 in every run, equal to the buffer pool size. Likely counted at stop, not during streaming. TODO: confirm with a `-t 5` run (still 6 means it is a start/stop artifact). |

Bitrate changes the number of packets, and so the RTP CPU cost. CPU comparisons should therefore point
the camera at the same scene.

Raw data (on the Pi, copy into `data/`): `pidstat_gateway_{2,3}.txt`, `pidstat_gateway_baseline_{1,2,3}.txt`,
`gateway_run{2,3}.log`, `gateway_baseline_run{1,2,3}.log`.
