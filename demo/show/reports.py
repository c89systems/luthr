"""Optional pages for the project's other saved benchmark reports."""
from dataclasses import dataclass
from datetime import datetime, timezone
import math
from pathlib import Path

from ansi import ALT, CYAN, GREEN, MUTED, PANEL, PINK, TEXT, WIDTH, Canvas, bar, ease, framing, rule, value_label
from results import positive, read_table

REPORTS = (
    ("Host pool", "parallel/summary.csv", "wall_ns", "upstream_wall_ns"),
    ("Scheduler", "scheduler/summary.csv", "wall_ns", "upstream_wall_ns"),
    ("Native modules", "native/summary.csv", "wall_ns", "upstream_wall_ns"),
    ("PSLog", "pslog/summary.csv", "wall_ns", "upstream_wall_ns"),
    ("GC comparison", "gc/summary.csv", "wall_ns", ""),
    ("Scale", "scale/scaling.csv", "wall_ns", ""),
    ("CMS phases", "cms/summary.csv", "execution_wall_ns", ""),
    ("Lua applications", "performance-gate/apps/summary.csv", "wall_ns", "upstream_wall_ns"),
)
DIMENSIONS = ("axis", "workload", "collector", "automatic_gc", "gc", "mode", "build",
              "workers", "slots_requested", "native_requested", "slots", "tasks",
              "iterations", "delay_us", "operation", "readers", "routes", "varied",
              "updates", "metered")


@dataclass(frozen=True)
class Report:
    title: str
    path: Path
    higher_is_better: bool
    rows: list
    modified: str


def parse_value(value):
    try:
        return positive(value)
    except (TypeError, ValueError):
        return None


def report_file(title, path, value, reference="", higher=False):
    separate = []
    grouped = {}
    for row in read_table(path, "\t" if path.suffix == ".tsv" else ","):
        key = tuple((name, row[name]) for name in DIMENSIONS if row.get(name, "") != "")
        actual = parse_value(row.get(value))
        if reference:
            if row.get("runtime") == "upstream":
                continue
            separate.append((key, row.get("runtime") or "luthr", actual,
                             parse_value(row.get(reference))))
        elif "runtime" in row:
            grouped.setdefault(key, {}).setdefault(row["runtime"], []).append(actual)
        else:
            separate.append((key, row.get("build") or row.get("mode") or "luthr", actual, None))
    for key, series in grouped.items():
        upstream = series.get("upstream", [])
        for runtime, values in series.items():
            for i, actual in enumerate(values):
                if runtime == "upstream" and "luthr" in series and len(values) == len(series["luthr"]):
                    continue
                reference_value = (upstream[0] if runtime != "upstream" and
                                   len(upstream) == len(values) == 1 else None)
                separate.append((key, runtime, actual, reference_value))
    date = datetime.fromtimestamp(path.stat().st_mtime, timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    return Report(title, path, higher, separate, date)


def load_reports(root, extra_embed=None):
    if root is None and extra_embed is None:
        return []
    reports = []
    if root is not None:
        for title, relative, value, reference in REPORTS:
            path = root / relative
            if path.is_file():
                report = report_file(title, path, value, reference)
                if report.rows:
                    reports.append(report)
        if extra_embed is None:
            extra_embed = next(iter(sorted((root / "embed").glob("*/summary.tsv"), reverse=True)), None)
    if extra_embed is not None:
        reports.append(report_file("C embedding", extra_embed, "requests_s", higher=True))
    return reports


ROWS = 36


def pages(reports):
    for report in reports:
        for offset in range(0, len(report.rows), ROWS):
            yield report, offset


def view(report, offset, elapsed):
    canvas = Canvas()
    framing(canvas)
    canvas.text(4, 2, " SAVED REPORT ", (7, 12, 24), CYAN, bold=True)
    canvas.text(20, 2, report.title.upper(), bold=True)
    canvas.text(4, 4, str(report.path), MUTED, limit=WIDTH-8)
    canvas.text(4, 5, f"Source file modified {report.modified}   •   Separate recording from the main dashboard", MUTED)
    last = min(len(report.rows), offset+ROWS)
    canvas.text(160, 2, f"CASE  {offset+1:03d}–{last:03d} / {len(report.rows):03d}", GREEN, bold=True)
    rule(canvas, 4, 7, WIDTH-8)
    unit = "/s" if report.higher_is_better else "ms"
    divisor = 1 if report.higher_is_better else 1e6
    canvas.text(5, 9, "WORKLOAD AND RUN CONDITIONS", CYAN, bold=True)
    canvas.text(107, 9, f"RUNTIME     RESULT ({unit})     LUA REFERENCE", CYAN, bold=True)
    canvas.text(156, 9, "SPEEDUP   /   LUA AT CENTER", CYAN, bold=True)
    for i, (dimensions, runtime, value, baseline) in enumerate(report.rows[offset:last]):
        y = 11+i
        canvas.fill(3, y, 194, 1, ALT if i % 2 == 0 else PANEL)
        label = "  ·  ".join(f"{key.replace('_requested','')} {v}" if key not in
                           ("workload", "operation", "collector") else v.replace("_", " ")
                           for key, v in dimensions)
        canvas.text(5, y, label, TEXT, limit=100)
        canvas.text(107, y, "Lua" if runtime == "upstream" else runtime.upper(), MUTED, limit=10)
        canvas.text(119, y, value_label(value, unit, divisor) if value else "—", bold=True)
        if value and baseline:
            canvas.text(135, y, value_label(baseline, unit, divisor), MUTED)
            ratio = value/baseline if report.higher_is_better else baseline/value
            length = min(12, abs(math.log2(ratio)) * 6)
            canvas.text(166, y, "│", TEXT)
            if length:
                color = CYAN if ratio > 1 else PINK
                reveal = ease((elapsed-i*.018)/.9)
                if ratio > 1:
                    bar(canvas, 167, y, 12, length/12, reveal, color)
                else:
                    cells = math.ceil(length * reveal)
                    canvas.fill(166-cells, y, cells, 1, color)
            canvas.text(182, y, f"{ratio:.2f}×", CYAN if ratio >= 1 else PINK, limit=14)
    canvas.text(4, 48, "←/→ Page   TAB Main dashboard   SPACE Pause   Q Quit", bold=True)
    canvas.text(4, 49, "Lua reference follows the source report's runner and CPU budget. Blank comparisons have no matched Lua reference.", MUTED)
    return canvas
