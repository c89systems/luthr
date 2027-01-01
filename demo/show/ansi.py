"""Fixed-size truecolor terminal canvas and animated benchmark views."""
import math
import os
import select
import signal
import sys
import termios
import time
import tty

from results import COLLECTORS, DEMOS, LANGUAGES, LUA_WORK

WIDTH, HEIGHT = 200, 50
BG = (7, 12, 24)
PANEL = (13, 23, 40)
ALT = (16, 29, 49)
TRACK = (27, 44, 66)
DIVIDER = (40, 62, 86)
TEXT = (226, 239, 251)
MUTED = (140, 166, 192)
CYAN = (66, 236, 255)
GREEN = (83, 242, 174)
ORANGE = (255, 168, 91)
PINK = (255, 118, 166)
INK = (6, 25, 38)
COLORS = dict(zip(LANGUAGES, (CYAN, GREEN, ORANGE, (193, 148, 255), PINK)))
LABELS = dict(zip(LANGUAGES, ("LUTHR", "GO", "RUST", ".NET", "PYTHON")))
METRICS = (
    ("wall", "TIMED WALL", "ms", False, 1e6),
    ("cpu", "PROCESS CPU", "ms", False, 1e6),
    ("throughput", "THROUGHPUT", "/s", True, 1),
    ("rss", "PEAK RSS", "MiB", False, 1024),
    ("p99", "ROUND P99", "ms", False, 1e6),
)
TITLE = "LUTHR  /  BENCHMARKS"


def sgr(fg, bg, bold):
    return f"\x1b[{1 if bold else 22};38;2;{fg[0]};{fg[1]};{fg[2]};48;2;{bg[0]};{bg[1]};{bg[2]}m"


class Canvas:
    def __init__(self):
        self.rows = [[(" ", TEXT, BG, False)] * WIDTH for _ in range(HEIGHT)]

    def fill(self, x, y, width, height, bg):
        cells = [(" ", TEXT, bg, False)] * width
        for row in self.rows[y:y+height]:
            row[x:x+width] = cells

    def text(self, x, y, value, fg=TEXT, bg=None, bold=False, limit=None):
        value = "".join(c if c.isprintable() else " " for c in value)
        if limit is not None:
            value = value[:limit]
        row = self.rows[y]
        for offset, char in enumerate(value[:WIDTH-x], x):
            row[offset] = (char, fg, row[offset][2] if bg is None else bg, bold)

    def center(self, y, value, **style):
        self.text((WIDTH-len(value))//2, y, value, **style)

    def pixels(self, pixels):
        for y in range(HEIGHT):
            row = self.rows[y]
            for x in range(WIDTH):
                top = pixels[2*y*WIDTH+x]
                bottom = pixels[(2*y+1)*WIDTH+x]
                if top is not None or bottom is not None:
                    row[x] = ("▀", top or row[x][2], bottom or row[x][2], False)

    def lines(self):
        for row in self.rows:
            colors, parts = None, []
            for char, fg, bg, bold in row:
                if char == " " and colors is not None:
                    fg, _, bold = colors
                if colors != (fg, bg, bold):
                    colors = (fg, bg, bold)
                    parts.append(sgr(*colors))
                parts.append(char)
            yield "".join(parts)


class Screen:
    def __init__(self):
        if not sys.stdout.isatty() or not sys.stdin.isatty():
            raise ValueError("use a terminal for playback, or pass --capture-only or --frame")
        self.output = sys.stdout
        self.fd = sys.stdin.fileno()
        self.previous = None
        self.sent_lines = ()
        self.keys = ""

    def __enter__(self):
        self.saved = termios.tcgetattr(self.fd)
        self.old_term = signal.signal(signal.SIGTERM, self.interrupt)
        tty.setcbreak(self.fd)
        self.send("\x1b[?1049h\x1b[?25l\x1b[?7l")
        return self

    def __exit__(self, *_):
        self.send("\x1b[0m\x1b[?7h\x1b[?25h\x1b[?1049l")
        termios.tcsetattr(self.fd, termios.TCSADRAIN, self.saved)
        signal.signal(signal.SIGTERM, self.old_term)

    @staticmethod
    def interrupt(*_):
        raise KeyboardInterrupt

    def send(self, value):
        self.output.write(value)
        self.output.flush()

    def size(self):
        return os.get_terminal_size(self.output.fileno())

    def draw(self, canvas):
        cols, rows = self.size()
        if cols < WIDTH or rows < HEIGHT:
            if self.previous != (cols, rows):
                self.send(f"\x1b[0m\x1b[2J\x1b[H"
                          f"Resize to at least 200 columns × 50 rows ({cols} × {rows} now)."
                          "\x1b[2;1HPress Q to quit.")
                self.previous = (cols, rows)
            return
        left, top = (cols-WIDTH)//2 + 1, (rows-HEIGHT)//2 + 1
        output = []
        if self.previous != (cols, rows):
            output.append(sgr(TEXT, BG, False) + "\x1b[2J")
            self.sent_lines = ()
        self.previous = (cols, rows)
        lines = tuple(canvas.lines())
        output.extend(f"\x1b[{top+i};{left}H{line}" for i, line in enumerate(lines)
                      if i >= len(self.sent_lines) or line != self.sent_lines[i])
        self.sent_lines = lines
        if output:
            self.send("".join(output))

    def input(self, timeout):
        if select.select([self.fd], [], [], timeout)[0]:
            data = os.read(self.fd, 256)
            if not data:
                return "q"
            self.keys += data.decode("ascii", errors="ignore")
        if self.keys and len(self.keys) <= 2 and "\x1b[".startswith(self.keys):
            return ""
        keys, self.keys = self.keys, ""
        return keys.replace("\x1b[D", "h").replace("\x1b[C", "l")


def lerp(a, b, t):
    return tuple(int(x+(y-x)*t) for x, y in zip(a, b))


def ease(time):
    x = max(0, min(1, time))
    return 1 - (1-x)**3


def bar(canvas, x, y, width, fraction, progress, color):
    canvas.fill(x, y, width, 1, TRACK)
    cells = min(width, math.ceil(width * fraction * progress))
    for pos in range(cells):
        canvas.fill(x+pos, y, 1, 1, lerp(color, INK, 0.60*(1-pos/max(1, cells-1))))
    if cells:
        canvas.fill(x+cells-1, y, 1, 1, color)


def rule(canvas, x, y, width):
    canvas.text(x, y, "━"*width, DIVIDER)


def framing(canvas):
    for x in range(WIDTH):
        color = lerp((20, 90, 182), CYAN, x/100) if x < 100 else lerp(CYAN, (139, 86, 251), (x-100)/100)
        canvas.fill(x, 0, 1, 1, color)
    canvas.fill(0, 48, WIDTH, 2, PANEL)


def intro_frame(pixels, progress):
    canvas = Canvas()
    framing(canvas)
    for y in range(3, 47, 2):
        for x in range(3, WIDTH-3, 4):
            canvas.text(x, y, "·", DIVIDER)
    for x, y in ((4, 4), (177, 4), (4, 43), (177, 43)):
        rule(canvas, x, y, 18)
    canvas.pixels(pixels)
    canvas.text(5, 6, "LUTHR", CYAN, bold=True)
    canvas.text(5, 8, "PERFORMANCE", TEXT, bold=True)
    rule(canvas, 5, 10, 29)
    canvas.text(5, 12, "Upstream Lua 5.5.1", MUTED)
    for y, runtime in enumerate(LANGUAGES, 14):
        canvas.text(5, y, LABELS[runtime], COLORS[runtime], bold=True)
    caption = "ENTER / SPACE  Skip intro      Q  Quit"
    canvas.center(48, caption, fg=MUTED)
    bar(canvas, 72, 45, 56, 1, progress, CYAN)
    return canvas


def progress_frame(current, title, path):
    canvas = Canvas()
    framing(canvas)
    canvas.center(15, TITLE, fg=CYAN, bold=True)
    canvas.center(19, f"CAPTURING    {current+1:02d} / {len(DEMOS)+1:02d}", fg=MUTED)
    canvas.center(23, title, bold=True)
    bar(canvas, 48, 27, 104, (current+1)/(len(DEMOS)+1), 1, CYAN)
    canvas.text(4, 46, str(path), MUTED, limit=WIDTH-8)
    canvas.center(48, "Verified benchmark runners   /   Ctrl-C to stop", fg=MUTED)
    return canvas


def value_label(value, unit, divisor):
    value /= divisor
    if unit == "/s":
        return f"{value/1e6:.2f}M" if value >= 1e6 else f"{value/1000:.2f}k" if value >= 1000 else f"{value:.0f}"
    return f"{value:,.1f}" if value >= 100 else f"{value:.2f}" if value >= 1 else f"{value:.3f}"


def lua_cell(canvas, x, y, upstream, luthr, progress):
    half = 9
    canvas.fill(x, y, 2*half+1, 1, TRACK)
    if upstream is not None and luthr is not None:
        ratio = upstream/luthr
        length = min(half, math.ceil(half*abs(math.log2(ratio))/2 * progress))
        if length and ratio < 1:
            canvas.fill(x+half-length, y, length, 1, PINK)
        elif length:
            canvas.fill(x+half+1, y, length, 1, CYAN)
        color = CYAN if ratio > 1 else PINK if ratio < 1 else MUTED
        label = f"{ratio:.2f}×"
    else:
        color, label = MUTED, "—"
    canvas.text(x+half, y, "│", TEXT, TRACK)
    canvas.text(x+20, y, label.rjust(7), color, bold=True)


def header(canvas, recording, width, metric, paused):
    framing(canvas)
    info = recording.info
    canvas.text(4, 2, " LUTHR ", INK, CYAN, bold=True)
    canvas.text(13, 2, "BENCHMARKS", TEXT, bold=True)
    revision = info["revision"] + (" + local edits" if info.get("dirty_worktree") else "")
    target = f"{info['target']} {info.get('config', '')}".strip()
    canvas.text(4, 4, f"{revision}  •  {target}  •  {info['created_utc']}", MUTED, limit=87)
    canvas.text(95, 2, f"{len(recording.lua):02d} / 38  LUA LANES",
                CYAN, bold=True)
    shown = [recording.demos.get((name, width)) for name in DEMOS]
    passed = sum(len(demo.runs) for demo in shown if demo)
    attempted = passed + sum(len(demo.failed) for demo in shown if demo)
    if paused:
        status, color = "PLAYBACK PAUSED", ORANGE
    elif len(recording.lua) != 38 or passed != attempted:
        status, color = "PARTIAL RECORDING", ORANGE
    else:
        status, color = "VERIFIED PLAYBACK", GREEN
    canvas.text(4, 6, status, color, bold=True)
    canvas.text(123, 2, f"{passed:02d} / {attempted:02d}  LANGUAGE SERIES", CYAN, bold=True)
    canvas.text(165, 2, f"CPU BUDGET  {width:02d}", GREEN, bold=True)
    canvas.text(95, 4, "Timed inputs and raw samples from the normal runners", MUTED)
    canvas.text(95, 6, f"UPSTREAM LUA 5.5.1   /   {metric}", TEXT, bold=True)
    rule(canvas, 4, 7, WIDTH-8)


def dashboard(recording, width, metric, elapsed, paused=False, focus=0, extra=False):
    mode, title, unit, higher, divisor = METRICS[metric]
    canvas = Canvas()
    header(canvas, recording, width, title, paused)
    canvas.fill(3, 8, 87, 39, PANEL)
    canvas.fill(92, 8, 105, 39, PANEL)
    lua_mode = "cpu" if mode == "cpu" else "wall"
    canvas.text(5, 8, "LUTHR vs LUA   /   1 CPU   /   " +
                ("CPU SPEEDUP" if lua_mode == "cpu" else "WALL SPEEDUP"), CYAN, bold=True)
    canvas.text(94, 8, f"CONCURRENCY DEMOS   /   MEDIAN {title} ({unit})", CYAN, bold=True)
    canvas.text(32, 9, "INCREMENTAL", MUTED, bold=True)
    canvas.text(60, 9, "GENERATIONAL", MUTED, bold=True)
    for index, runtime in enumerate(LANGUAGES):
        canvas.text(113+index*16, 9, LABELS[runtime], COLORS[runtime], bold=True)
    for index, workload in enumerate(LUA_WORK):
        y = 10 + 2*index
        canvas.fill(3, y, 87, 1, ALT if index % 2 == 0 else PANEL)
        canvas.text(5, y, workload.replace("_", " "), bold=index % 2 == 0)
        reveal = ease((elapsed - .04*index) / .95)
        for column, collector in enumerate(COLLECTORS):
            pair = recording.lua.get((workload, collector), ())
            values = [getattr(row, lua_mode) for row in pair] or [None, None]
            lua_cell(canvas, 32+28*column, y, *values, reveal)
    focus %= len(DEMOS)
    for index, name in enumerate(DEMOS):
        y = 10 + 3*index
        demo = recording.demos.get((name, width))
        background = TRACK if index == focus else ALT if index % 2 == 0 else PANEL
        canvas.fill(92, y, 105, 2, background)
        canvas.text(94, y, name.replace("_", " "), CYAN if index == focus else TEXT, bold=True)
        if not demo:
            continue
        reveal = ease((elapsed - .065*index) / 1.15)
        available = [getattr(row, mode) for row in demo.runs.values()]
        available = [v for v in available if v is not None and v > 0]
        best = (max(available) if higher else min(available)) if available else None
        for column, runtime in enumerate(LANGUAGES):
            x = 113+16*column
            row = demo.runs.get(runtime)
            value = getattr(row, mode) if row else None
            if value is not None:
                if value > 0 and best:
                    bar(canvas, x, y, 13, value/best if higher else best/value,
                        reveal, COLORS[runtime])
                canvas.text(x, y+1, value_label(value, unit, divisor), COLORS[runtime],
                            bold=value == best, limit=14)
            elif runtime in demo.failed:
                canvas.text(x, y+1, "FAILED", PINK)
            else:
                canvas.text(x, y+1, "—", MUTED)
    demo = recording.demos.get((DEMOS[focus], width))
    if demo:
        canvas.text(94, 44, DEMOS[focus].replace("_", " ").upper(), CYAN, bold=True)
        canvas.text(94, 45, demo.inputs, TEXT, limit=100)
        canvas.text(94, 46, f"CPU mask {demo.cpus}   •   {demo.samples} runs per language   •   "
                    f"{demo.unit} for throughput", MUTED, limit=100)
    canvas.text(5, 47, "Left of │ slower    Right faster    Log₂ scale, capped at 0.25×–4×", MUTED)
    canvas.text(94, 47, "Bar length relative to best in row   •   Python uses one event loop", MUTED)
    canvas.text(4, 48, "←/→ CPU budget   M Metric   SPACE Pause   Q Quit", TEXT, bold=True)
    if extra:
        canvas.text(94, 48, "TAB Saved reports", TEXT, bold=True)
    canvas.text(4, 49, f"Lua: {recording.info['lua_samples']} runs per lane, "
                f"CPU {recording.info['lua_cpu']}, work divisor {recording.info['lua_work_divisor']}", MUTED)
    context = ("CPU/RSS includes setup and warmup" if mode in ("cpu", "rss") else
               "Round p99 shown only with ≥100 rounds per run" if mode == "p99" else
               "Throughput uses each workload’s own units" if mode == "throughput" else
               "Lower wall time is faster for the same verified work")
    canvas.text(94, 49, context, MUTED)
    if recording.info.get("dotnet_roll_forward"):
        canvas.text(164, 48, f".NET roll-forward {recording.info['dotnet_roll_forward']}",
                    MUTED, limit=33)
    return canvas
