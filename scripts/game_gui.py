#!/usr/bin/env python3
"""Pygame console for the ten-riddle AprilTag game.

A windowed replacement for bridge_console.py. It uses the same riddles and
the same protocol: it listens on UDP 6000 for the Pi's HELLO / READY / ARMED /
TAG messages and sends ROUND to the Pi on UDP 6001.

    pip3 install pygame-ce        # or: pip3 install pygame (Python <= 3.13)
    python3 scripts/game_gui.py

Keys: A-D or 1-4 to answer, Enter or Space for the next question,
R to play again at the end, Esc to quit. The mouse works too.
"""
import argparse
import random
import secrets
import socket
import sys
import time

import pygame

from bridge_console import RIDDLES

PI_CONTROL_PORT = 6001
PASS_SCORE = 7
ROUND_RESEND_S = 1.0   # resend ROUND this often until all four tags are found
SILENT_WARN_S = 3.0    # the Pi sends HELLO every second; warn after this long
W, H = 1100, 740
PAD = 40

BG = (244, 245, 248)
CARD = (255, 255, 255)
INK = (22, 26, 34)
MUTE = (104, 112, 124)
LINE = (208, 213, 222)
BLUE, BLUE_BG = (11, 79, 138), (222, 235, 248)
GREEN, GREEN_BG = (22, 128, 70), (221, 242, 229)
RED, RED_BG = (186, 32, 42), (250, 227, 229)
AMBER, AMBER_BG = (150, 96, 0), (252, 240, 214)

WAIT_PI, STARTING, SCANNING, ANSWER, FEEDBACK, DONE = range(6)


class Net:
    """Non-blocking UDP socket: clues in on --port, commands out to 6001."""

    def __init__(self, port):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("0.0.0.0", port))
        self.sock.setblocking(False)

    def poll(self):
        """Yield (fields, sender_ip) for every datagram already queued."""
        while True:
            try:
                raw, addr = self.sock.recvfrom(256)
            except (BlockingIOError, InterruptedError):
                return
            except OSError:  # e.g. ICMP "port unreachable" from an earlier send
                return
            try:
                yield raw.decode("ascii").split(), addr[0]
            except UnicodeError:
                continue

    def send(self, text, ip):
        try:
            self.sock.sendto(text.encode("ascii"), (ip, PI_CONTROL_PORT))
        except OSError:
            pass


def local_ip():
    """Best guess at this laptop's LAN address (connect() on UDP sends nothing)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0]
    except OSError:
        return "this laptop's IP"
    finally:
        s.close()


class Game:
    def __init__(self, net):
        self.net = net
        self.pi_ip = None
        self.last_heard = 0.0
        self.buttons = []          # (rect, action) built by draw(), used by clicks
        self.new_game()

    # ------------------------------------------------------------ game flow
    def new_game(self):
        self.order = random.sample(RIDDLES, len(RIDDLES))
        self.session = secrets.randbelow(1_000_000_000) + 1
        self.index = 0
        self.score = 0
        self.results = []          # (title, correct) per question
        self.start = self.end = None
        if self.pi_ip:
            self.start = time.monotonic()
            self.begin_round()
        else:
            self.state = WAIT_PI

    def begin_round(self):
        self.q = self.order[self.index]
        self.round_id = self.session + self.index + 1
        self.options = random.sample(self.q["options"], 4)
        self.seen = set()
        self.ready = False
        self.last_round_send = 0.0
        self.choice = None
        self.state = STARTING

    def choose(self, i):
        if self.state != ANSWER:
            return
        self.choice = i
        correct = self.options[i][1]
        self.score += correct
        self.results.append((self.q["title"], correct))
        self.state = FEEDBACK

    def next_question(self):
        if self.state != FEEDBACK:
            return
        self.index += 1
        if self.index == len(self.order):
            self.end = time.monotonic()
            self.state = DONE
        else:
            self.begin_round()

    # ------------------------------------------------------------ network
    def update(self, now):
        for fields, ip in self.net.poll():
            self.on_message(fields, ip, now)
        # Duplicate ROUNDs are harmless on the Pi. Keep sending while the round
        # is open, so a Pi that restarts mid-round picks the round up again.
        if self.state in (STARTING, SCANNING) and now - self.last_round_send >= ROUND_RESEND_S:
            self.net.send(f"ROUND {self.round_id}\n", self.pi_ip)
            self.last_round_send = now

    def on_message(self, fields, ip, now):
        if fields == ["HELLO"]:
            if self.pi_ip is None:
                self.pi_ip = ip
                self.last_heard = now
                self.start = now
                self.begin_round()
            elif ip == self.pi_ip:
                self.last_heard = now
            return
        if ip != self.pi_ip or self.state == WAIT_PI:
            return
        self.last_heard = now
        if len(fields) == 2 and fields[1] == str(self.round_id):
            if fields[0] == "READY":
                self.ready = True
            elif fields[0] == "ARMED" and self.state == STARTING:
                self.state = SCANNING
        elif len(fields) == 3 and fields[0] == "TAG" and self.state == SCANNING:
            try:
                rnd, tag = int(fields[1]), int(fields[2])
            except ValueError:
                return
            if rnd == self.round_id and 0 <= tag < 4:
                self.seen.add(tag)
                if len(self.seen) == 4:
                    self.state = ANSWER

    # ------------------------------------------------------------ input
    def on_event(self, e):
        if e.type == pygame.KEYDOWN:
            k = e.key
            if self.state == ANSWER:
                for i, keys in enumerate(((pygame.K_a, pygame.K_1), (pygame.K_b, pygame.K_2),
                                          (pygame.K_c, pygame.K_3), (pygame.K_d, pygame.K_4))):
                    if k in keys:
                        self.choose(i)
            elif self.state == FEEDBACK and k in (pygame.K_RETURN, pygame.K_KP_ENTER, pygame.K_SPACE):
                self.next_question()
            elif self.state == DONE and k == pygame.K_r:
                self.new_game()
        elif e.type == pygame.MOUSEBUTTONDOWN and e.button == 1:
            for rect, action in self.buttons:
                if rect.collidepoint(e.pos):
                    action()
                    break

    # ------------------------------------------------------------ drawing
    def draw(self, scr, fonts, now):
        self.buttons = []
        scr.fill(BG)
        self.draw_header(scr, fonts, now)
        if self.state == WAIT_PI:
            self.draw_waiting(scr, fonts)
        elif self.state == DONE:
            self.draw_done(scr, fonts)
        else:
            self.draw_round(scr, fonts)
        self.draw_footer(scr, fonts, now)

    def draw_header(self, scr, f, now):
        pygame.draw.rect(scr, INK, (0, 0, W, 56))
        text(scr, f["h3"], "AprilTag Riddle Challenge", (PAD, 15), BG)
        if self.start is not None:
            secs = int((self.end or now) - self.start)
            q = min(self.index + 1, len(self.order))
            info = f"Question {q}/{len(self.order)}    Score {self.score}    {secs // 60:02d}:{secs % 60:02d}"
            surf = f["body"].render(info, True, BG)
            scr.blit(surf, (W - PAD - surf.get_width(), 17))

    def draw_waiting(self, scr, f):
        y = 210
        y = center(scr, f["h1"], "Waiting for the Raspberry Pi...", y, INK) + 24
        y = center(scr, f["body"], "On the Pi, run the gateway with this laptop's address:", y, MUTE) + 14
        y = center(scr, f["mono"], f"./build/gateway -n {local_ip()}", y, BLUE) + 14
        y = center(scr, f["body"], "(leave out -n to also stream video to this laptop)", y, MUTE) + 14
        center(scr, f["body"], "The game starts as soon as the Pi says HELLO (UDP 6000).", y, MUTE)

    def draw_round(self, scr, f):
        x, w = PAD, W - 2 * PAD
        y = 76
        y = text(scr, f["h2"], self.q["title"], (x, y), INK) + 8
        y = para(scr, f["body"], self.q["prompt"], x, y, w, INK) + 16

        # status banner
        if self.state == STARTING:
            msg = ("Point the camera AWAY from all tags..." if self.ready
                   else "Contacting the Pi...")
            col, bg = AMBER, AMBER_BG
        elif self.state == SCANNING:
            msg = f"Show the four tags to the camera  -  {len(self.seen)}/4 found"
            col, bg = BLUE, BLUE_BG
        elif self.state == ANSWER:
            msg = "All four clues found. Choose one answer (A-D)."
            col, bg = BLUE, BLUE_BG
        else:
            ok = self.options[self.choice][1]
            msg = ("Correct!  " if ok else "Incorrect.  ") + self.q["why"]
            col, bg = (GREEN, GREEN_BG) if ok else (RED, RED_BG)
        lines = wrap(msg, f["bodyb"], w - 32)
        bh = 20 + len(lines) * f["bodyb"].get_linesize()
        pygame.draw.rect(scr, bg, (x, y, w, bh), border_radius=8)
        para(scr, f["bodyb"], msg, x + 16, y + 10, w - 32, col)
        y += bh + 18

        # four clue cards
        gap = 16
        cw = (w - 3 * gap) // 4
        for i in range(4):
            r = pygame.Rect(x + i * (cw + gap), y, cw, 96)
            found = i in self.seen
            pygame.draw.rect(scr, BLUE_BG if found else CARD, r, border_radius=8)
            pygame.draw.rect(scr, BLUE if found else LINE, r, width=2, border_radius=8)
            text(scr, f["small"], f"Tag {i}", (r.x + 12, r.y + 8), MUTE)
            if found:
                para(scr, f["bodyb"], self.q["clues"][i], r.x + 12, r.y + 32, cw - 24, BLUE)
            else:
                text(scr, f["h2"], "?", (r.x + 12, r.y + 30), LINE)
        y += 96 + 22

        # answer options
        if self.state in (ANSWER, FEEDBACK):
            for i, (opt, correct) in enumerate(self.options):
                r = pygame.Rect(x, y, w, 48)
                fill, edge, col = CARD, LINE, INK
                if self.state == FEEDBACK:
                    if correct:
                        fill, edge, col = GREEN_BG, GREEN, GREEN
                    elif i == self.choice:
                        fill, edge, col = RED_BG, RED, RED
                pygame.draw.rect(scr, fill, r, border_radius=8)
                pygame.draw.rect(scr, edge, r, width=2, border_radius=8)
                text(scr, f["bodyb"], "ABCD"[i], (r.x + 16, r.y + 13), col)
                text(scr, f["body"], opt, (r.x + 52, r.y + 13), col)
                if self.state == ANSWER:
                    self.buttons.append((r, lambda i=i: self.choose(i)))
                y += 48 + 10
        if self.state == FEEDBACK:
            last = self.index + 1 == len(self.order)
            self.button(scr, f, "See results  (Enter)" if last else "Next question  (Enter)",
                        W - PAD, H - 92, self.next_question)

    def draw_done(self, scr, f):
        ok = self.score >= PASS_SCORE
        secs = int(self.end - self.start)
        y = 96
        y = center(scr, f["big"], f"{self.score} / {len(self.order)}", y, GREEN if ok else RED) + 4
        y = center(scr, f["h2"], ("PASS" if ok else "FAIL") + f"   -   time {secs // 60:02d}:{secs % 60:02d}",
                   y, INK) + 30
        col_w = (W - 2 * PAD - 24) // 2
        for i, (title, correct) in enumerate(self.results):
            cx = PAD + (i // 5) * (col_w + 24)
            cy = y + (i % 5) * 44
            pygame.draw.circle(scr, GREEN if correct else RED, (cx + 10, cy + 13), 8)
            text(scr, f["body"], f"{i + 1}. {title}", (cx + 30, cy + 2), INK)
            text(scr, f["small"], "right" if correct else "wrong", (cx + col_w - 50, cy + 5),
                 GREEN if correct else RED)
        self.button(scr, f, "Play again  (R)", W // 2 + 110, y + 5 * 44 + 40, self.new_game)

    def draw_footer(self, scr, f, now):
        if self.pi_ip is None:
            msg, col = "Pi: not connected", MUTE
        elif now - self.last_heard > SILENT_WARN_S:
            msg, col = (f"Pi {self.pi_ip}: no message for {int(now - self.last_heard)} s"
                        " - is the gateway still running?"), RED
        else:
            msg, col = f"Pi {self.pi_ip}: connected", GREEN
        text(scr, f["small"], msg + "      Esc to quit", (PAD, H - 30), col)

    def button(self, scr, f, label, right, y, action):
        surf = f["bodyb"].render(label, True, CARD)
        r = pygame.Rect(0, y, surf.get_width() + 40, 46)
        r.right = right
        pygame.draw.rect(scr, BLUE, r, border_radius=8)
        scr.blit(surf, surf.get_rect(center=r.center))
        self.buttons.append((r, action))


# ---------------------------------------------------------------- text helpers
def text(scr, font, s, pos, col):
    """Draw one line; return the y just below it."""
    scr.blit(font.render(s, True, col), pos)
    return pos[1] + font.get_linesize()


def wrap(s, font, width):
    lines, cur = [], ""
    for word in s.split():
        trial = f"{cur} {word}".strip()
        if font.size(trial)[0] <= width or not cur:
            cur = trial
        else:
            lines.append(cur)
            cur = word
    return lines + [cur] if cur else lines


def para(scr, font, s, x, y, width, col):
    """Draw word-wrapped text; return the y just below it."""
    for line in wrap(s, font, width):
        y = text(scr, font, line, (x, y), col)
    return y


def center(scr, font, s, y, col):
    surf = font.render(s, True, col)
    scr.blit(surf, ((W - surf.get_width()) // 2, y))
    return y + font.get_linesize()


def make_fonts():
    face = "helveticaneue,helvetica,arial,dejavusans"
    mono = "menlo,consolas,dejavusansmono"
    return {
        "big": pygame.font.SysFont(face, 96, bold=True),
        "h1": pygame.font.SysFont(face, 40, bold=True),
        "h2": pygame.font.SysFont(face, 30, bold=True),
        "h3": pygame.font.SysFont(face, 24, bold=True),
        "body": pygame.font.SysFont(face, 21),
        "bodyb": pygame.font.SysFont(face, 21, bold=True),
        "small": pygame.font.SysFont(face, 17),
        "mono": pygame.font.SysFont(mono, 22),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=6000,
                        help="laptop UDP port the Pi sends to (default: 6000)")
    args = parser.parse_args()
    try:
        net = Net(args.port)
    except OSError as e:
        sys.exit(f"Cannot listen on UDP {args.port}: {e}. Is bridge_console.py still running?")

    pygame.init()
    pygame.display.set_caption("AprilTag Riddle Challenge")
    scr = pygame.display.set_mode((W, H))
    fonts = make_fonts()
    clock = pygame.time.Clock()
    game = Game(net)
    while True:
        for e in pygame.event.get():
            if e.type == pygame.QUIT or (e.type == pygame.KEYDOWN and e.key == pygame.K_ESCAPE):
                pygame.quit()
                return
            game.on_event(e)
        now = time.monotonic()
        game.update(now)
        game.draw(scr, fonts, now)
        pygame.display.flip()
        clock.tick(30)


if __name__ == "__main__":
    main()
