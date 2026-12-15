#!/usr/bin/env python3
"""Time the product analytics reads from the materialization and from the sources.

Runs benchmark/semantic_layer/product_analytics.sql in --dir (events, identities and merges in a local DuckLake, the
semantic view and the identity_events_hourly materialization), then the People list in a 30-day range, the per-person
30-day sparklines (and their 30-row total) and the people per Paris day, with semantic_view_materializations on and
off, alternating, with the CLI .timer. Checks that both paths return the same rows and that the materialization is
read only when enabled.
--dir must not contain product_analytics.ducklake.
"""

from __future__ import annotations

import argparse
import os
import re
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SETUP = ROOT / "benchmark" / "semantic_layer" / "product_analytics.sql"
RANGE = "events.\"timestamp\" >= '2026-03-01' AND events.\"timestamp\" < '2026-03-31'"
QUERIES = [
    ("people_list_30_days", "UTC",
     "SELECT * FROM SEMANTIC_VIEW(product_analytics DIMENSIONS identities.uuid, identities.first_event_at, "
     f"identities.last_event_at, identities.visits METRICS events.event_count WHERE {RANGE})"),
    ("sparklines_30_days", "UTC",
     "SELECT * FROM SEMANTIC_VIEW(product_analytics DIMENSIONS identities.uuid, "
     "date_trunc('day', events.\"timestamp\") AS day "
     f"METRICS events.event_count, events.visits WHERE {RANGE})"),
    ("sparkline_total_30_days", "UTC",
     "SELECT * FROM SEMANTIC_VIEW(product_analytics DIMENSIONS date_trunc('day', events.\"timestamp\") AS day "
     f"METRICS events.event_count, events.visits WHERE {RANGE})"),
    ("people_per_paris_day", "Europe/Paris",
     "SELECT * FROM SEMANTIC_VIEW(product_analytics DIMENSIONS metric_time.day METRICS events.people)"),
]
PATHS = ("sources", "materialized")


def script_for(runs: int) -> str:
    lines = [".mode trash"]
    for name, zone, query in QUERIES:
        lines.append(f"SET TimeZone = '{zone}';")
        literal = query.replace("'", "''")
        for path in PATHS:
            lines += [f"SET semantic_view_materializations = {'true' if path == 'materialized' else 'false'};",
                      ".mode csv", f".print RESULT:{name}:{path}", f"{query} ORDER BY ALL;",
                      f".print PLAN:{name}:{path}", f"SELECT sql FROM semantic_view_sql('{literal}');", ".mode trash"]
        for run in range(runs):
            for path in PATHS[run % 2:] + PATHS[:run % 2]:
                lines += [f"SET semantic_view_materializations = {'true' if path == 'materialized' else 'false'};",
                          f".print TIME:{name}:{path}", ".timer on", f"{query};", ".timer off"]
    return "\n".join(lines) + "\n"


def blocks(output: str) -> dict[str, list[str]]:
    result: dict[str, list[str]] = {}
    mark = None
    for line in output.splitlines():
        if re.match(r"^(RESULT|PLAN|TIME):", line):
            mark = line
            result.setdefault(mark, [])
        elif mark:
            result[mark].append(line)
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dir", required=True)
    parser.add_argument("--events", type=int, default=10_000_000)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--duckdb", default=str(ROOT / "build" / "release" / "duckdb"))
    args = parser.parse_args()
    directory = Path(args.dir).resolve()
    if (directory / "product_analytics.ducklake").exists():
        parser.error("--dir already contains product_analytics.ducklake; use a fresh directory")
    directory.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, SV_PA_EVENTS=str(args.events))
    print(f"Generating {args.events:,} events, the materialization and the benchmark...", flush=True)
    script = ".bail on\n" + SETUP.read_text() + script_for(args.runs)
    (directory / "benchmark.sql").write_text(script)
    run = subprocess.run([args.duckdb, "-unsigned", "-no-agent"], input=script, cwd=directory, env=env,
                         capture_output=True, text=True)
    (directory / "benchmark.log").write_text(run.stdout + run.stderr)
    if run.returncode:
        sys.stderr.write((run.stdout + run.stderr)[-5000:])
        raise SystemExit("benchmark failed; see benchmark.log")
    build = re.search(r"Run Time \(s\): real ([0-9.]+)", run.stdout + run.stderr)
    found = blocks(run.stdout + run.stderr)
    print(f"Materialization build: {build.group(1) if build else '?'} s")
    print(f"\nMedian of {args.runs} runs, alternating paths.")
    print(f"{'query':24} {'rows':>8} {'sources ms':>11} {'materialized ms':>16} {'speedup':>8}")
    for name, _, _ in QUERIES:
        if found[f"RESULT:{name}:sources"] != found[f"RESULT:{name}:materialized"]:
            raise SystemExit(f"{name}: results differ")
        used = {path: "__semantic_materializations" in "\n".join(found[f"PLAN:{name}:{path}"]) for path in PATHS}
        if used != {"sources": False, "materialized": True}:
            raise SystemExit(f"{name}: unexpected materialization selection {used}")
        median = {}
        for path in PATHS:
            times = [float(v) for v in re.findall(r"Run Time \(s\): real ([0-9.]+)", "\n".join(found[f"TIME:{name}:{path}"]))]
            if len(times) != args.runs:
                raise SystemExit(f"{name}/{path}: expected {args.runs} samples, got {len(times)}")
            median[path] = statistics.median(times)
        rows = len(found[f"RESULT:{name}:sources"]) - 1
        print(f"{name:24} {rows:8,} {median['sources'] * 1000:11.0f} {median['materialized'] * 1000:16.0f} "
              f"{median['sources'] / median['materialized']:7.1f}x")
    print(f"Identical results. Artifacts: {directory}")


if __name__ == "__main__":
    main()
