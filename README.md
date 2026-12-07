
# Zero-Copy Low-Latency Video Gateway

ECE 4725/5725 Final Project

Team: Linze Zhou, Karan Keerthy

## Project Overview

This project implements a low-latency live-video gateway
on the Raspberry Pi 4 using a Camera Module 3.

The camera captures 1280x720 video at 30 FPS. Frames
are shared between two independent consumers:

1. A local HDMI monitor using DRM/KMS.
2. An H.264 encoder that streams video to a laptop.

The main objective is to minimize latency and CPU
overhead by eliminating unnecessary video-frame copies.

## Video Pipeline

Camera Module 3
    |
    v
libcamera + ISP
    |
    v
DMA-BUF frame manager
    |
    +----> DRM/KMS ----> HDMI Monitor
    |
    +----> V4L2 H.264 Encoder
                   |
                   v
                RTP/UDP
                   |
                   v
            Laptop Receiver

The same camera buffers are shared between hardware
components without copying their pixel data.

## Hardware

- Raspberry Pi 4 Model B
- Raspberry Pi Camera Module 3
- HDMI monitor
- Micro-HDMI cable
- Laptop connected to the Pi's network

## Software

- Debian 13
- libcamera
- libdrm / DRM/KMS
- V4L2 H.264 encoder
- C and C++
- CMake
- POSIX sockets
- epoll
- GStreamer

## Source Files

include/frame.h
    Shared camera frame structure and buffer API.

include/gateway.h
    Internal gateway interfaces.

src/capture.cpp
    Camera capture using libcamera.

src/bufmgr.c
    Atomic reference counting for frame buffers.

src/display.c
    Zero-copy HDMI preview using DRM/KMS.

src/encoder.c
    Hardware H.264 encoding.

src/rtp.c
    RTP/UDP packet transmission.

src/main.c
    Main event loop and integration.

## HDMI Display Implementation

The display subsystem uses DRM/KMS with the Raspberry
Pi 4's vc4 driver.

At initialization, the program:

1. Opens the vc4 DRM device.
2. Finds a connected HDMI connector.
3. Selects a compatible CRTC.
4. Selects a primary display plane.
5. Configures the output resolution.

For each camera frame:

1. Receives a frame_t pointer.
2. Imports DMA-BUF file descriptors using
   drmPrimeFDToHandle().
3. Creates a DRM framebuffer using drmModeAddFB2().
4. Submits the framebuffer with an atomic commit.
5. Waits for page-flip completion.
6. Releases the previous frame using frame_put().

The display supports the YUV420 pixel format and
NV12 as an alternative format.

Frame strides and offsets come directly from
the capture module.

## Frame Buffer Management

The camera uses a fixed pool of DMA-BUF buffers.

Each consumer retains a reference to a buffer
while using it.

The HDMI display releases the previous frame only
after a replacement page flip has completed.

When all consumers have released a frame, it can
be requeued to libcamera.

This prevents the camera from overwriting buffers
that are still being displayed or encoded.

## HDMI Setup

Connect the monitor to HDMI-A-1, the micro-HDMI
connector next to the USB-C power input.

Verify the connection:

    modetest -M vc4 -c -e -p

The output should show a connected HDMI connector,
supported resolutions, CRTCs and display planes.

The application selects the connector and plane
automatically instead of hard-coding IDs.

## Dependencies

Install the required development libraries:

    sudo apt install cmake pkg-config libdrm-dev

The libcamera development package must also be
installed on the Raspberry Pi.

Do not perform a full operating system or kernel
upgrade during the project, since the kernel
version is frozen for latency measurements.

## Build

From the repository root:

    cmake -S . -B build
    cmake --build build -j2

This produces:

- gateway
- gateway_baseline
- m2m_probe

## Test HDMI Preview

Run:

    ./build/gateway -n -t 15

This starts the camera and attempts to display
live video on the HDMI monitor for 15 seconds.

The -n option disables the H.264 encoder and
network transmission.

Expected behavior:

- The camera is detected.
- The DRM device opens.
- A connected HDMI output is selected.
- The display shows live camera frames.
- The program reports frame statistics.
- Buffers are released during shutdown.

If no HDMI monitor is connected, the gateway
continues without the local preview.

## Run HDMI and Laptop Streaming Together

First start the receiver on the laptop:

    scripts/recv_mac.sh gst

Then run the gateway on the Pi:

    ./build/gateway <LAPTOP_IP>

Replace <LAPTOP_IP> with the laptop's IP address.

Both the local HDMI display and the laptop should
receive video from the same camera.

## Performance Testing

Target performance:

- Resolution: 1280x720
- Frame rate: 30 FPS
- Low frame-drop rate
- No unnecessary application pixel copies
- Low CPU utilization
- Low glass-to-glass latency

Compare the zero-copy implementation:

    ./build/gateway <LAPTOP_IP>

With the baseline implementation:

    ./build/gateway_baseline <LAPTOP_IP>

The baseline intentionally copies camera data
before feeding the encoder.

Measure CPU utilization, frame drops, memory
usage, and video latency.

## Known Limitations

- HDMI requires a connected monitor and DRM access.
- The DRM implementation assumes ownership of the
  selected display output.
- Only one process can own the camera at a time.
- The HDMI pipeline must be tested on the actual Pi.
- Frame formats must match the supported DRM planes.
- Performance targets are not yet verified.

## Final Demo

The final demonstration will show:

1. Live camera video on an HDMI monitor.
2. Simultaneous video streaming to a laptop.
3. Low-latency frame delivery.
4. Performance comparison between zero-copy and
   memcpy-based implementations.
5. Object recognition and transmission of information
   associated with recognized images, if completed.

The project demonstrates the integration of camera
hardware, DMA-BUF sharing, DRM/KMS display,
hardware encoding, and network communication in
an embedded Linux system.
