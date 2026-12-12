
"""Ten riddle AprilTag bridge game completed :). Pi sends UDP 6000; Pi control listens on 6001."""
import argparse
import random
import secrets
import socket
import time

# Each question has four clues, in tag ID order 0,1,2,3.
# Options are (text, is_correct); the answer letters are shuffled each game.
RIDDLES = [
    {
        "title": "The Bridge at Night",
        "prompt": "Four people cross a bridge with one flashlight. At most two cross at a time; "
                  "a pair takes the slower person's time. Everyone must cross within 17 minutes. "
                  "Which sequence works? (Arrows: -> across, <- back.)",
        "clues": ["Player 1: 1 minute", "Player 2: 2 minutes",
                  "Player 3: 5 minutes", "Player 4: 10 minutes"],
        "options": [
            ("1&2 ->, 1 <-, 3&4 ->, 2 <-, 1&2 -> (17 min)", True),
            ("1&4 ->, 1 <-, 1&3 ->, 1 <-, 1&2 -> (19 min)", False),
            ("1&3 ->, 1 <-, 1&4 ->, 1 <-, 1&2 -> (19 min)", False),
            ("1&3 ->, 1 <-, 2&4 ->, 2 <-, 1&2 -> (20 min)", False),
        ],
        "why": "2 + 1 + 10 + 2 + 2 = 17 minutes."
    },
    {
        "title": "The Two Robots",
        "prompt": "Two identical robots complete four indivisible jobs. Each robot works on "
                  "only one job at a time, but the robots may run simultaneously. "
                  "What is the minimum total finishing time?",
        "clues": ["Job A: 3 minutes", "Job B: 5 minutes",
                  "Job C: 7 minutes", "Job D: 9 minutes"],
        "options": [("10 minutes", False), ("12 minutes", True),
                    ("14 minutes", False), ("17 minutes", False)],
        "why": "Robot 1 does jobs 3+9; robot 2 does 5+7. Both finish in 12 minutes."
    },
    {
        "title": "The Cargo Ferry",
        "prompt": "A ferry can carry at most two crates, with at most 110 kg of cargo. "
                  "It may return empty. Which pairing takes all four crates across "
                  "in exactly two loaded trips?",
        "clues": ["Crate A: 40 kg", "Crate B: 50 kg",
                  "Crate C: 60 kg", "Crate D: 70 kg"],
        "options": [("A+B and C+D", False), ("A+C and B+D", False),
                    ("A+D and B+C", True), ("A+C and B+C", False)],
        "why": "40+70=110 kg and 50+60=110 kg."
    },
    {
        "title": "Make 24",
        "prompt": "Use all four numbers exactly once. You may use +, -, *, / and "
                  "parentheses. Which expression equals 24?",
        "clues": ["Number A: 1", "Number B: 3", "Number C: 4", "Number D: 6"],
        "options": [("(6+4)*(3-1)", False), ("(6-1)*(4+3)", False),
                    ("(6+3)*(4-1)", False), ("6/(1-3/4)", True)],
        "why": "1 - 3/4 = 1/4, so 6 / (1/4) = 24."
    },
    {
        "title": "The Power Outage",
        "prompt": "A backup generator can supply at most 10 amps. Devices cannot be "
                  "partially powered. Which choice runs the most devices safely?",
        "clues": ["Device A: 2 amps", "Device B: 3 amps",
                  "Device C: 5 amps", "Device D: 8 amps"],
        "options": [("A, B, C", True), ("A, B, D", False),
                    ("A, C, D", False), ("B, C, D", False)],
        "why": "2+3+5=10 amps, powering three devices."
    },
    {
        "title": "The Forest Escape",
        "prompt": "A hiker must get from A to D. The only routes are A-B-D and A-C-D. "
                  "What is the faster route?",
        "clues": ["Trail A-B: 4 min", "Trail A-C: 7 min",
                  "Trail B-D: 9 min", "Trail C-D: 3 min"],
        "options": [("A-B-D, 13 minutes", False), ("A-C-D, 10 minutes", True),
                    ("A-B-D, 10 minutes", False), ("A-C-D, 13 minutes", False)],
        "why": "A-C-D takes 7+3=10 minutes; A-B-D takes 4+9=13."
    },
    {
        "title": "The Assembly Line",
        "prompt": "Task 1 finishes first. Tasks 2 and 3 can then run in parallel. "
                  "Task 4 begins only when both finish. What is the shortest total time?",
        "clues": ["Task 1: 3 min", "Task 2: 5 min",
                  "Task 3: 7 min", "Task 4: 4 min"],
        "options": [("12 minutes", False), ("14 minutes", True),
                    ("19 minutes", False), ("21 minutes", False)],
        "why": "3 + max(5,7) + 4 = 14 minutes."
    },
    {
        "title": "The Synchronized Alarms",
        "prompt": "All four alarms ring together at noon and keep ringing at fixed "
                  "intervals. How many minutes until they ALL next ring together?",
        "clues": ["Alarm A: 2 min", "Alarm B: 3 min",
                  "Alarm C: 4 min", "Alarm D: 6 min"],
        "options": [("6 minutes", False), ("10 minutes", False),
                    ("12 minutes", True), ("24 minutes", False)],
        "why": "LCM(2,3,4,6)=12."
    },
    {
        "title": "The Secret Vault",
        "prompt": "The vault code uses each of four distinct prime digits once. "
                  "The smallest digit is first, the largest is second, and the "
                  "remaining digits are in descending order. What is the code?",
        "clues": ["Digit A: 2", "Digit B: 3", "Digit C: 5", "Digit D: 7"],
        "options": [("2753", True), ("2735", False),
                    ("7352", False), ("2573", False)],
        "why": "Smallest 2, largest 7, then 5 and 3 gives 2753."
    },
    {
        "title": "The Mountain Bridge",
        "prompt": "Four hikers need to cross with one lantern. At most two cross at once; "
                  "pairs move at the slower person's pace. The lantern must be "
                  "carried on every trip. What is the minimum total time?",
        "clues": ["Hiker A: 1 min", "Hiker B: 4 min",
                  "Hiker C: 6 min", "Hiker D: 9 min"],
        "options": [("18 minutes", False), ("20 minutes", False),
                    ("21 minutes", True), ("22 minutes", False)],
        "why": "1&9 cross (9), 1 back (1), 1&6 cross (6), 1 back (1), "
               "1&4 cross (4): total 21 minutes."
    },
]


def listen(sock, expected=None, timeout=0.7):
    """Receive a UDP control/clue message, or return (None,None) on timeout."""
    sock.settimeout(timeout)
    try:
        raw, addr = sock.recvfrom(256)
    except socket.timeout:
        return None, None
    try:
        parts = raw.decode("ascii").strip().split()
    except UnicodeError:
        return None, None
    if expected and (not parts or parts[0] not in expected):
        return None, addr
    return parts, addr


def start_round(sock, pi_ip, round_id):
    """Retry ROUND until Pi acknowledges and the camera is clear of tags."""
    payload = f"ROUND {round_id}\n".encode("ascii")
    ready = False
    last_send = 0.0
    print("\nPoint camera AWAY from all AprilTags until scanning is armed.", flush=True)
    while True:
        now = time.monotonic()
        if not ready and now - last_send >= 1.0:
            sock.sendto(payload, (pi_ip, 6001))
            last_send = now
        parts, addr = listen(sock)
        if not parts or addr[0] != pi_ip:
            continue
        if len(parts) == 2 and parts[1] == str(round_id):
            if parts[0] == "READY":
                ready = True
            elif parts[0] == "ARMED":
                print("Detector ready. Point the camera at the four-tag sheet!", flush=True)
                return


def ask_question(question, sock, pi_ip, round_id, index):
    print(f"\n{'=' * 60}\nQUESTION {index}/10 — {question['title']}\n{'=' * 60}")
    print(question["prompt"])
    for i in range(4):
        print(f"  Tag {i}: [hidden]")
    start_round(sock, pi_ip, round_id)
    seen = set()
    while len(seen) < 4:
        parts, addr = listen(sock)
        if not parts or addr[0] != pi_ip or len(parts) != 3 or parts[0] != "TAG":
            continue
        try:
            r, tag = int(parts[1]), int(parts[2])
        except ValueError:
            continue
        if r != round_id or tag not in range(4) or tag in seen:
            continue
        seen.add(tag)
        print(f"  [{len(seen)}/4] Tag {tag} -> {question['clues'][tag]}", flush=True)

    print("\nAll four clues found! Choose ONE answer:")
    options = list(question["options"])
    random.shuffle(options)
    for letter, (option, _) in zip("ABCD", options):
        print(f"  {letter}) {option}")
    while True:
        answer = input("Your answer (A/B/C/D): ").strip().upper()
        if answer in "ABCD" and len(answer) == 1:
            break
        print("Please type A, B, C, or D.")
    correct = options["ABCD".index(answer)][1]
    print(("CORRECT! " if correct else "INCORRECT. ") + question["why"])
    return correct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=6000,
                        help="Laptop clue UDP port (default: 6000)")
    args = parser.parse_args()
    order = list(RIDDLES)
    random.shuffle(order)
    session = secrets.randbelow(1_000_000_000) + 1
    score = 0

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("0.0.0.0", args.port))
        print("=== TEN-RIDDLE APRILTAG CHALLENGE ===")
        print("Reuse the SAME four tag36h11 tags (IDs 0,1,2,3) each round.")
        print("Pass = 7/10. Each riddle appears once, in random order.")
        print("Start the Pi gateway with the laptop's IP; waiting for Pi HELLO...", flush=True)
        pi_ip = None
        while pi_ip is None:
            parts, addr = listen(sock)
            if parts == ["HELLO"]:
                pi_ip = addr[0]
                print(f"Connected to Raspberry Pi at {pi_ip}", flush=True)
        start = time.monotonic()
        for i, question in enumerate(order, 1):
            score += int(ask_question(question, sock, pi_ip, session + i, i))
        elapsed = time.monotonic() - start

    minutes, seconds = divmod(int(elapsed), 60)
    print("\n" + "=" * 60)
    print("FINAL RESULTS")
    print(f"Score: {score}/10 — {'PASS' if score >= 7 else 'FAIL'}")
    print(f"Time: {minutes:02d}:{seconds:02d} (mm:ss)")
    print("=" * 60)


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError):
        print("\nGame stopped.")
