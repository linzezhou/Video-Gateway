
# AprilTag Ten-Riddle Extension

Intro: The laptop console asks ten riddles in random order. Each riddle has four
hidden clues, one per AprilTag. Scanning a tag with the Pi camera reveals
that tag's clue. After all four are found, the console shows a shuffled
multiple-choice question with one attempt. 7/10 passes. The console prints
the score and the total time at the end.

## AprilTags

Use four tags from the tag36h11 family, IDs 0, 1, 2 and 3. The same four
tags are reused in every round; what each ID reveals depends on the riddle.

Printable tags:
https://github.com/AprilRobotics/apriltag-imgs/tree/master/tag36h11

## Install dependencies on Raspberry Pi

    sudo apt install libapriltag-dev

Do not upgrade the frozen Raspberry Pi kernel.

## Build

    cmake -S . -B build
    cmake --build build -j2

## Run

Start the two sides in any order. Until the console hears from the Pi it
prints "waiting for Pi HELLO".

Laptop, window version (pygame):

    python3 -m venv .venv && .venv/bin/pip install pygame-ce   # once
    .venv/bin/python scripts/game_gui.py

The console shows the riddle, the four clue cards filling in as tags are found, and
clickable answers (keys A-D also work, Enter for the next question, R to
play again, Esc to quit). The footer turns red if the Pi has been silent for
more than 3 seconds.

Laptop, terminal version (same game, no extra packages):

    python3 scripts/bridge_console.py

Run only one of the two: both listen on UDP 6000.

Raspberry Pi, HDMI preview and AprilTags only (no H.264, no RTP):

    ./build/gateway -n LAPTOP_IP

Raspberry Pi, full gateway (also start `scripts/recv_mac.sh gst` on the laptop):

    ./build/gateway LAPTOP_IP

LAPTOP_IP is the laptop's IP address, which you should check. AprilTag detection is only enabled when a laptop IP is given. Run from a terminal, not
from a desktop session(do not run 'startx' on RPi), so the gateway can own the HDMI display.

## Ports and messages

| Port | Direction | Purpose |
| --- | --- | --- |
| UDP 5000 | Pi -> laptop | RTP video |
| UDP 6000 | Pi -> laptop | `HELLO`, `READY r`, `ARMED r`, `TAG r id` |
| UDP 6001 | laptop -> Pi | `ROUND r` |

One round:

1. The Pi sends `HELLO` at startup and once a second. The console learns
   the Pi's address from it.
2. The console sends `ROUND r` once a second until the Pi answers `READY r`.
   A new round id resets the Pi's found tags.
3. The Pi scans only after two consecutive detector passes with no tag in view, so the
   sheet from the previous round cannot unlock the new one. It then sends
   `ARMED r`, repeated once a second.
4. Each newly found tag is sent as `TAG r id`. Every tag found in the round
   is repeated once a second, so one lost UDP packet cannot stall a round.
   The console ignores duplicates and messages for other rounds.

Restarting the console starts a new game; the Pi does not need a restart.

## Testing

1. Confirm the live camera preview appears on HDMI.
2. Start the console and the gateway; the console prints
   "Connected to Raspberry Pi".
3. When asked, point the camera away from all tags until the console prints
   "Detector ready".
4. Hold the tag sheet 30-50 cm from the camera. Each tag found prints a line
   on the Pi (`tag_game: round r tag N detected`) and reveals a clue on the
   laptop.
5. Answer the question; repeat for all ten riddles.

## Performance

The display and encoder keep their DMA-BUF zero-copy video paths.

While a round is scanning, the main thread copies the grayscale Y plane of
every third camera frame (when the detector thread is idle). Nothing is
copied before the console connects, or while a question is being answered.

Detection runs in a separate thread.

The extension therefore adds CPU and memory-copy overhead while scanning.
Any CPU or latency measurements are not expected to be running during a game.
