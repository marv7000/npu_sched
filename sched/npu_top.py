#!/usr/bin/env python3
import curses
import json
import os
import time
from collections import deque

STATUS = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    ".npu-cache",
    "npu_status.json",
)
BLOCKS = " ▁▂▃▄▅▆▇█"
STALE_S = 2.0
SAMPLE_S = 1.0
AXIS_WIDTH = 8


def read_status():
    try:
        with open(STATUS) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def draw_graph(scr, y, height, width, title, values, top, unit, attr):
    current = f"{values[-1]:.1f} {unit}" if values else "-"
    scr.addstr(y, 1, title, curses.A_BOLD)
    scr.addstr(y, 2 + len(title), current, attr | curses.A_BOLD)

    inner = width - AXIS_WIDTH - 1
    shown = list(values)[-inner:]
    for level in range(height):
        row = y + 1 + level
        label = f"{top:g}" if level == 0 else ("0" if level == height - 1 else "")
        scr.addstr(row, 0, f"{label:>{AXIS_WIDTH - 2}} ┤", curses.A_DIM)
        bars = ""
        for v in shown:
            eighths = int(v * height * 8 / top) - (height - 1 - level) * 8
            bars += BLOCKS[max(0, min(eighths, 8))]
        scr.addstr(row, AXIS_WIDTH, bars.rjust(inner), attr)


def main(scr):
    # Some terminals can't hide the cursor, which is fine.
    try:
        curses.curs_set(0)
    except curses.error:
        pass
    curses.use_default_colors()
    curses.init_pair(1, curses.COLOR_GREEN, -1)
    curses.init_pair(2, curses.COLOR_CYAN, -1)
    green, cyan = curses.color_pair(1), curses.color_pair(2)

    # The solver only keeps running totals.
    # The change over each second gives the usage and the average latency.
    usage = deque(maxlen=1000)
    latency = deque(maxlen=1000)
    last, last_time = None, time.time()
    key = -1
    while key not in (ord("q"), ord("Q")):
        st = read_status()
        now = time.time()
        live = st is not None and now - st["time"] < STALE_S
        if st is not None and last is not None and st["solves"] >= last["solves"]:
            solves = st["solves"] - last["solves"]
            busy = st["busy_s"] - last["busy_s"]
            usage.append(min(100 * busy / max(now - last_time, 1e-3), 100))
            latency.append(1e3 * busy / solves if solves else 0.0)
        last, last_time = st, now

        scr.erase()
        height, width = scr.getmaxyx()
        graph_height = max((height - 4) // 2 - 1, 1)
        try:
            status = "running" if live else "idle, waiting for solves"
            scr.addstr(0, 1, f"NPU: {status}", curses.A_BOLD if live else curses.A_DIM)
            draw_graph(
                scr, 2, graph_height, width - 1, "NPU usage", usage, 100, "%", green
            )
            # A bit of headroom above the slowest solve keeps the variation visible.
            top_ms = max(round(1.25 * max(latency, default=0)), 1)
            draw_graph(
                scr,
                3 + graph_height + 1,
                graph_height,
                width - 1,
                "Latency",
                latency,
                top_ms,
                "ms",
                cyan,
            )
        except curses.error:
            # The terminal is too small for everything, so it shows what fits.
            pass
        scr.refresh()

        scr.timeout(int(SAMPLE_S * 1000))
        key = scr.getch()


if __name__ == "__main__":
    curses.wrapper(main)
