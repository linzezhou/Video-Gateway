
# AprilTag Bridge-Riddle Extension

## AprilTags

Use four tags from the tag36h11 family:

- ID 0: Player 1, 1 minute
- ID 1: Player 2, 2 minutes
- ID 2: Player 3, 5 minutes
- ID 3: Player 4, 10 minutes

Printable tags:
https://github.com/AprilRobotics/apriltag-imgs/tree/master/tag36h11

## Install dependencies on Raspberry Pi

sudo apt install libapriltag-dev

Do not upgrade the frozen Raspberry Pi kernel.

## Build

cmake -S . -B build
cmake --build build -j2

## Laptop: Start riddle console

python3 scripts/bridge_console.py

The console listens for AprilTag clues on UDP port 6000.

## Raspberry Pi: Test HDMI + AprilTags

./build/gateway -n -t 120 LAPTOP_IP

Replace LAPTOP_IP with your laptop's actual IP address.

The -n option disables H.264 encoding and RTP streaming,
but keeps the HDMI preview and AprilTag detection enabled.

## Full gateway

On the laptop, start the riddle console and the existing
GStreamer video receiver:

python3 scripts/bridge_console.py

scripts/recv_mac.sh gst

On the Raspberry Pi:

./build/gateway LAPTOP_IP

UDP port 5000 carries RTP video.
UDP port 6000 carries AprilTag clues.

## Testing

1. Confirm the live camera preview appears on HDMI.
2. Aim the camera at AprilTag ID 0.
3. Confirm Player 1's crossing time appears on the laptop.
4. Repeat for IDs 1, 2, and 3.
5. Confirm the multiple-choice question unlocks.
6. Choose A and verify the correct 17-minute answer.

## Performance

The display and encoder retain their DMA-BUF zero-copy
video paths.

AprilTag detection copies only the grayscale Y plane of
every tenth camera frame.

Detection runs in a separate thread.

The recognition extension therefore adds some CPU and
memory-copy overhead, but avoids copying video frames
inside the display or encoding paths.
aaaaaaaa
