#!/usr/bin/env python3
"""Compare handwritten SQL, semantic source queries, and semantic materialized queries on product analytics data.

Runs benchmark/product_analytics/setup.sql in --dir (events, identities and identity merges in a local DuckLake, a
semantic view and its identity_events_hourly materialization), then every query of
benchmark/product_analytics/queries.sql three ways: the handwritten SQL, the semantic query from the sources
(semantic_view_materializations off), and from the materialization. Checks that the three return the same rows and
that only the last reads the materialization, then reports medians of alternating warm runs. --dir must not contain
product_analytics.ducklake; the generated script and the raw CLI output are saved there.
"""

from __future__ import annotations

import argparse
import os
import re
import statistics
import subprocess
import sys
from pathlib import Path

from bench_semantic_layer import as_rows

ROOT = Path(__file__).resolve().parent.parent
BENCH_DIR = ROOT / "benchmark" / "product_analytics"
PATHS = ("handwritten", "sources", "materialized")


def parse_queries(path: Path = BENCH_DIR / "queries.sql") -> list[tuple[str, list[str], str, str]]:
    """(name, statements to run first, semantic, handwritten) of each query; `-- same as: <name>` reuses another's."""
    queries: dict[str, tuple[str, list[str], str, str]] = {}
    for block in re.split(r"^-- name: ", path.read_text(), flags=re.M)[1:]:
        name, rest = block.split("\n", 1)
        name = name.strip()
        settings = re.findall(r"^-- set: (.+)$", rest, flags=re.M)
        same = re.search(r"^-- same as: (\S+)$", rest, flags=re.M)
        if same:
            _, _, semantic, handwritten = queries[same.group(1)]
        else:
            semantic = rest.split("-- semantic\n", 1)[1].split("-- handwritten\n", 1)[0].strip()
            handwritten = rest.split("-- handwritten\n", 1)[1].strip()
        queries[name] = (name, settings, semantic, handwritten)
    return list(queries.values())


def script_for(runs: int) -> str:
    lines = [".bail on", (BENCH_DIR / "setup.sql").read_text(), ".mode trash",
             "SET VARIABLE stored_rows = (SELECT sum(estimated_size) FROM duckdb_tables() "
             "WHERE schema_name = '__semantic_materializations' AND table_name LIKE 'product_analytics__%');",
             ".mode csv", ".print STAT:stored_rows", "SELECT getvariable('stored_rows');", ".mode trash"]
    for name, settings, semantic, handwritten in parse_queries():
        lines += ["SET TimeZone = 'UTC';"] + [f"{setting};" for setting in settings]
        for path in PATHS:
            query = handwritten if path == "handwritten" else semantic
            lines += [f"SET semantic_view_materializations = {'true' if path == 'materialized' else 'false'};",
                      ".mode csv", f".print RESULT:{name}:{path}", f"{query};",
                      f".print PLAN:{name}:{path}", f"EXPLAIN {query};", ".mode trash"]
        for run in range(runs):
            # Rotate path order to balance cache effects. The correctness reads above warm all three paths.
            offset = run % len(PATHS)
            for path in PATHS[offset:] + PATHS[:offset]:
                query = handwritten if path == "handwritten" else semantic
                lines += [f"SET semantic_view_materializations = {'true' if path == 'materialized' else 'false'};",
                          f".print TIME:{name}:{path}", ".timer on", f"{query};", ".timer off"]
    return "\n".join(lines) + "\n"


def parse_blocks(output: str) -> dict[str, list[str]]:
    blocks: dict[str, list[str]] = {}
    mark = None
    for line in output.splitlines():
        if re.match(r"^(RESULT|PLAN|TIME|STAT):", line):
            mark = line
            blocks.setdefault(mark, [])
        elif mark:
            blocks[mark].append(line)
    return blocks


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", required=True)
    parser.add_argument("--events", type=int, default=10_000_000)
    parser.add_argument("--days", type=int, default=90)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--duckdb", default=str(ROOT / "build" / "release" / "duckdb"))
    args = parser.parse_args()
    if args.events < 1 or args.days < 1 or args.runs < 1:
        parser.error("--events, --days and --runs must be positive")
    output_dir = Path(args.dir).resolve()
    if (output_dir / "product_analytics.ducklake").exists():
        parser.error("--dir already contains product_analytics.ducklake; use a fresh directory")
    output_dir.mkdir(parents=True, exist_ok=True)
    script = script_for(args.runs)
    (output_dir / "benchmark.sql").write_text(script)
    queries = parse_queries()
    print(f"Generating {args.events:,} events over {args.days} days and benchmarking {len(queries)} queries...",
          flush=True)
    env = dict(os.environ, SV_PA_EVENTS=str(args.events), SV_PA_DAYS=str(args.days))
    with (output_dir / "benchmark.log").open("w") as log:
        # -no-agent: without it, the CLI prints a row estimate before each result
        result = subprocess.run([args.duckdb, "-unsigned", "-no-agent"], input=script, cwd=output_dir, env=env,
                                stdout=log, stderr=subprocess.STDOUT, text=True)
    output = (output_dir / "benchmark.log").read_text()
    if result.returncode:
        sys.stderr.write(output[-5000:])
        raise SystemExit("DuckDB failed; see benchmark.log")
    build = re.search(r"Run Time \(s\): real ([0-9.]+)", output)
    blocks = parse_blocks(output)
    stored = int(float(blocks["STAT:stored_rows"][1]))
    print(f"Materialization: {stored:,} rows, built in {build.group(1) if build else '?'} s")
    print(f"\nMedian of {args.runs} warm runs; timings include semantic binding and freshness checks.")
    print(f"{'query':28} {'rows':>6} {'handwritten ms':>15} {'sources ms':>11} {'materialized ms':>16} {'speedup':>8}")
    for name, _, _, _ in queries:
        rows = {path: as_rows("\n".join(blocks[f"RESULT:{name}:{path}"])) for path in PATHS}
        if rows["handwritten"] != rows["sources"] or rows["sources"] != rows["materialized"]:
            raise SystemExit(f"{name}: query results differ; see benchmark.log")
        used = {path: "__semantic_materializations" in "\n".join(blocks[f"PLAN:{name}:{path}"]) for path in PATHS}
        if used != {path: path == "materialized" for path in PATHS}:
            raise SystemExit(f"{name}: unexpected materialization selection {used}")
        ms = {}
        for path in PATHS:
            times = [float(value) for value in re.findall(
                r"Run Time \(s\): real ([0-9.]+)", "\n".join(blocks[f"TIME:{name}:{path}"]))]
            if len(times) != args.runs:
                raise SystemExit(f"{name}/{path}: expected {args.runs} samples, got {len(times)}")
            ms[path] = statistics.median(times) * 1000
        print(f"{name:28} {len(rows['handwritten']):6,} {ms['handwritten']:15.0f} {ms['sources']:11.0f} "
              f"{ms['materialized']:16.0f} {ms['handwritten'] / ms['materialized']:7.1f}x")
    print(f"All results identical. Artifacts: {output_dir}")


if __name__ == "__main__":
    main()
