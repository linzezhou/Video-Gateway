#!/usr/bin/env python3
"""Bridge riddle terminal. Listen for UDP 'TAG id' clues from the Pi."""
import argparse
import socket

TIMES = (1, 2, 5, 10)
OPTIONS = {
    "A": ("1&2 ->, 1 <-, 5&10 ->, 2 <-, 1&2 ->", 17),
    "B": ("1&10 ->, 1 <-, 1&5 ->, 1 <-, 1&2 ->", 19),
    "C": ("1&5 ->, 1 <-, 1&10 ->, 1 <-, 1&2 ->", 19),
    "D": ("1&5 ->, 1 <-, 2&10 ->, 2 <-, 1&2 ->", 20),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=6000)
    args = parser.parse_args()

    seen = set()
    print("\n=== BRIDGE RIDDLE ===", flush=True)
    print("Four people need to cross a bridge with one flashlight.")
    print("At most two cross at once, and they move at the slower person's speed.")
    print("The flashlight must accompany every crossing and return trip.")
    print("Everyone must cross within 17 minutes.\n")
    print("Scan the four AprilTags using the Pi camera.\n", flush=True)

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("0.0.0.0", args.port))
        while len(seen) < 4:
            raw, address = sock.recvfrom(256)
            parts = raw.decode("ascii", errors="ignore").strip().split()
            if len(parts) != 2 or parts[0] != "TAG":
                continue
            try:
                tag_id = int(parts[1])
            except ValueError:
                continue
            if tag_id not in range(4) or tag_id in seen:
                continue
            seen.add(tag_id)
            print(f"Found tag {tag_id}: Player {tag_id+1} takes {TIMES[tag_id]} minute(s). "
                  f"[{len(seen)}/4]", flush=True)

    print("\nAll four clues unlocked!\n")
    print("Which crossing sequence gets everyone across in 17 minutes?")
    for key, (sequence, _) in OPTIONS.items():
        print(f"{key}) {sequence}")
    while True:
        choice = input("\nYour answer (A/B/C/D): ").strip().upper()
        if choice not in OPTIONS:
            print("Choose A, B, C, or D.")
            continue
        if choice == "A":
            print("Correct! 2 + 1 + 10 + 2 + 2 = 17 minutes.")
        else:
            print(f"That route takes {OPTIONS[choice][1]} minutes. Try again.")
            continue
        break


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nStopped.")
