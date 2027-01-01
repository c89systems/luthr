#!/usr/bin/env python3
"""Capture or replay the Luthr benchmark show in a 200×50 terminal."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import time

from ansi import HEIGHT, METRICS, WIDTH, Screen, dashboard, intro_frame, progress_frame
import logo
import reports
from results import DEMOS, ROOT, capture, load_recording


def intro(screen, steps):
    duration = .36 + sum(step.duration for step in steps)
    started = time.monotonic()
    while True:
        elapsed = time.monotonic() - started
        screen.draw(intro_frame(logo.render(steps, elapsed), min(1, elapsed/duration)))
        if elapsed > duration + .65:
            return True
        keys = screen.input(.035)
        if "q" in keys.lower():
            return False
        if any(c in keys for c in " \n\r"):
            return True


def play(screen, recording, args, extra):
    widths = recording.widths or [1]
    width, metric, page = 0, 0, 0
    views = list(reports.pages(extra))
    showing_reports = False
    started = last_cycle = time.monotonic()
    paused_at = None
    while True:
        now = time.monotonic()
        if args.duration and now - started >= args.duration:
            return
        t = paused_at if paused_at is not None else now
        elapsed = t - last_cycle
        if elapsed > 9 and paused_at is None:
            last_cycle = now
            if showing_reports:
                page = (page+1) % len(views)
            else:
                metric = (metric + 1) % len(METRICS)
                if metric == 0:
                    width = (width+1) % len(widths)
            elapsed = 0
        frame = (reports.view(*views[page], elapsed) if showing_reports else
                 dashboard(recording, widths[width], metric, elapsed, paused_at is not None,
                           int((t-started)/4), bool(views)))
        screen.draw(frame)
        keys = screen.input(.075)
        for key in keys.lower():
            if key == "q":
                return
            if key == " ":
                if paused_at is None:
                    paused_at = time.monotonic()
                else:
                    last_cycle += time.monotonic()-paused_at
                    paused_at = None
            if key == "\t" and views:
                showing_reports = not showing_reports
            elif key in ("h", "l"):
                step = 1 if key == "l" else -1
                if showing_reports:
                    page = (page+step) % len(views)
                else:
                    width = (width+step) % len(widths)
            elif key == "m" and not showing_reports:
                metric = (metric+1) % len(METRICS)
            else:
                continue
            last_cycle = time.monotonic()
            if paused_at is not None:
                paused_at = last_cycle


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--replay", metavar="RECORDING", type=Path)
    source.add_argument("--capture-only", action="store_true", help="measure and save without ANSI output")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build/release")
    parser.add_argument("--output", type=Path, help="directory for new recordings")
    parser.add_argument("--cmake", default="cmake")
    for option in ("luthr", "lua", "upstream", "clock", "library", "reference-library"):
        parser.add_argument(f"--{option}", type=Path)
    parser.add_argument("--target", default="x86_64-linux-gnu")
    parser.add_argument("--config", default="Release")
    parser.add_argument("--samples", type=int, default=int_env("BENCH_SAMPLES", 3))
    parser.add_argument("--warmups", type=int, default=2)
    parser.add_argument("--lua-work-divisor", type=int, default=int_env("BENCH_SHOW_LUA_DIVISOR", 1))
    parser.add_argument("--reports", type=Path, help="also browse saved reports in a benchmarks directory")
    parser.add_argument("--embed-report", type=Path, help="choose the embedding summary.tsv to show")
    parser.add_argument("--no-intro", action="store_true")
    parser.add_argument("--duration", type=float, default=0, help="stop playback after this many seconds")
    parser.add_argument("--frame", choices=("dashboard", "intro"), help="write one 200×50 ANSI frame")
    parser.add_argument("--at", type=float, default=4, help="time in seconds for --frame")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    defaults = {"luthr": build/"luthr", "lua": build/"tests/e2e/benchmark_luthr",
                "upstream": build/"tests/e2e/benchmark_upstream",
                "clock": build/"tests/e2e/compat_fixture.so", "library": build/"libluthr.so.0",
                "reference_library": build/"tests/e2e/libupstream_lua_reference.so",
                "output": build/"benchmarks/show"}
    for key, path in defaults.items():
        setattr(args, key, (getattr(args, key) or path).resolve())
    if args.frame == "dashboard" and args.replay is None:
        parser.error("--frame dashboard requires --replay")
    if args.duration < 0 or args.at < 0 or args.warmups < 0:
        parser.error("duration, frame time and warmup count must be nonnegative")
    return args


def int_env(name, fallback):
    value = os.environ.get(name)
    return int(value) if value else fallback


def success(recording):
    failed = [name for name, spec in recording.info["demos"].items() if spec["status"]]
    if (len(recording.lua) == 38 and not recording.info["lua_status"] and not failed
            and all(not demo.failed for demo in recording.demos.values())):
        return 0
    print("Capture has incomplete results. See the failed series and runner logs in "
          f"{recording.directory}.", file=sys.stderr)
    return 1


def main():
    args = arguments()
    if args.frame:
        if args.frame == "intro":
            frame = intro_frame(logo.render(logo.sequence(), args.at), 1)
        else:
            recording = load_recording(args.replay)
            frame = dashboard(recording, (recording.widths or [1])[0], 0, args.at)
        print("\x1b[0m\n".join(frame.lines()) + "\x1b[0m")
        return 0
    if args.capture_only:
        recording = capture(args, lambda idx, title, path: print(
            f"[{idx+1:02d}/{len(DEMOS)+1:02d}] {title}  {path}", flush=True))
        print(f"Recording: {recording.directory}", flush=True)
        return success(recording)
    recording = load_recording(args.replay) if args.replay is not None else None
    extra = reports.load_reports(args.reports, args.embed_report)
    with Screen() as screen:
        while screen.size().columns < WIDTH or screen.size().lines < HEIGHT:
            screen.draw(progress_frame(0, "", Path(".")))
            if "q" in screen.input(.15).lower():
                return 0
        if not args.no_intro and not intro(screen, logo.sequence()):
            return 0
        if recording is None:
            recording = capture(args, lambda idx, title, path: screen.draw(progress_frame(idx, title, path)))
        play(screen, recording, args, extra)
    print(f"Recording: {recording.directory}")
    return success(recording)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f"benchmark-show: {error}", file=sys.stderr)
        sys.exit(2)
