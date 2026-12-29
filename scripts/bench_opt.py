#!/usr/bin/env python3
"""Run `make test STAGE=optimization` and score REIMU cycles vs Rust min."""

from __future__ import annotations

import argparse
import json
import math
import re
import subprocess
import sys
from pathlib import Path

# Canonical order and Rust min baselines from docs/optimization.md §6.2 (units: B = 1e9 cycles).
RUST_MIN_BASELINES: list[tuple[str, float, str]] = [
    ("loop-state-merges", 0.290, "Oz"),
    ("jacobi-stencil", 2.059, "O3"),
    ("merge-sort", 3.936, "O3"),
    ("scalar-optimization", 0.073, "O3"),
    ("integer-mixing", 0.116, "O2"),
    ("graph-bfs", 1.355, "O3"),
    ("matrix-multiply", 1.088, "O2"),
    ("floyd-warshall", 1.070, "Os"),
    ("recursive-heap-tree", 3.286, "O2"),
    ("knapsack", 1.081, "O3"),
    ("prime-sieve", 0.735, "Os"),
    ("large-control-flow", 0.044, "Os"),
    ("live-state-calls", 0.828, "Os"),
]

RUST_MIN_TOTAL = 15_957_650_487
M4_TOTAL = 96_104_224_531
REPORT_RE = re.compile(r"^report:\s*(\S+)\s*$", re.MULTILINE)


def run_optimization_tests(repo_root: Path, quiet: bool) -> Path:
    cmd = ["make", "test", "STAGE=optimization"]
    if quiet:
        proc = subprocess.run(
            cmd,
            cwd=repo_root,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        output = proc.stdout or ""
        if proc.returncode != 0:
            sys.stdout.write(output)
            sys.exit(proc.returncode)
    else:
        chunks: list[str] = []
        with subprocess.Popen(
            cmd,
            cwd=repo_root,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        ) as proc:
            assert proc.stdout is not None
            for line in proc.stdout:
                sys.stdout.write(line)
                sys.stdout.flush()
                chunks.append(line)
            rc = proc.wait()
        output = "".join(chunks)
        if rc != 0:
            sys.exit(rc)

    match = REPORT_RE.search(output)
    if match:
        report_path = Path(match.group(1))
        if not report_path.is_absolute():
            report_path = repo_root / report_path
        if report_path.is_file():
            return report_path

    candidates = sorted(
        (repo_root / "target" / "tests").glob("run-*/optimization-cycles.json"),
        key=lambda p: p.stat().st_mtime,
    )
    if not candidates:
        print("Error: could not locate optimization-cycles.json", file=sys.stderr)
        sys.exit(1)
    return candidates[-1]


def load_cycles(report_path: Path) -> tuple[dict[str, int], int]:
    data = json.loads(report_path.read_text(encoding="utf-8"))
    per_bench: dict[str, int] = {}
    for run in data["runs"]:
        testcase = run["testcase"]
        prefix = "official:optimization:"
        if prefix not in testcase:
            continue
        name = testcase.split(prefix, 1)[1].split("/", 1)[0]
        per_bench[name] = per_bench.get(name, 0) + int(run["cycles"])

    missing = [name for name, _, _ in RUST_MIN_BASELINES if name not in per_bench]
    if missing:
        print(
            f"Error: missing benchmarks in {report_path}: {', '.join(missing)}",
            file=sys.stderr,
        )
        sys.exit(1)

    total_cycles = int(data.get("total_cycles", sum(per_bench.values())))
    return per_bench, total_cycles


def compute_geomean(cycles: dict[str, int]) -> float:
    scores = [rust_b / (cycles[name] / 1e9) for name, rust_b, _ in RUST_MIN_BASELINES]
    return math.exp(sum(math.log(s) for s in scores) / len(scores))


def print_summary(
    report_path: Path,
    repo_root: Path,
    cycles: dict[str, int],
    total_cycles: int,
    prev_cycles: dict[str, int] | None = None,
    prev_total: int | None = None,
) -> None:
    try:
        shown_report = str(report_path.resolve().relative_to(repo_root))
    except ValueError:
        shown_report = str(report_path)

    header = (
        f"{'Benchmark':<21} {'Mine Cycles':>14} {'Mine(B)':>8} "
        f"{'Rust(B)':>12} {'Score':>8} {'Status':>6}"
    )
    if prev_cycles is not None:
        header += f" {'Delta(M)':>10} {'Delta%':>8}"
    sep = "-" * len(header)

    print()
    print(header)
    print(sep)

    scores: list[float] = []
    beat_count = 0
    for name, rust_b, opt_level in RUST_MIN_BASELINES:
        mine = cycles[name]
        mine_b = mine / 1e9
        score = rust_b / mine_b
        scores.append(score)
        status = "BEAT" if score >= 1.0 else ""
        if score >= 1.0:
            beat_count += 1
        rust_label = f"{rust_b:.3f} ({opt_level})"
        row = (
            f"{name:<21} {mine:>14,} {mine_b:>8.3f} "
            f"{rust_label:>12} {score:>8.4f} {status:>6}"
        )
        if prev_cycles is not None:
            prev = prev_cycles[name]
            delta_m = (mine - prev) / 1e6
            delta_pct = (mine - prev) * 100.0 / prev if prev else 0.0
            row += f" {delta_m:>+10.2f} {delta_pct:>+7.2f}%"
        print(row)

    print(sep)
    geomean = math.exp(sum(math.log(s) for s in scores) / len(scores))
    total_delta_m = (total_cycles - RUST_MIN_TOTAL) / 1e6
    speedup_m4 = M4_TOTAL / total_cycles

    print(
        f"Total Cycles  : {total_cycles:,} ({total_cycles / 1e9:.3f}B) "
        f"vs Rust min {RUST_MIN_TOTAL:,} ({RUST_MIN_TOTAL / 1e9:.3f}B) "
        f"[{total_delta_m:+.1f}M]"
    )
    if prev_cycles is not None and prev_total is not None:
        prev_gm = compute_geomean(prev_cycles)
        d_tot_m = (total_cycles - prev_total) / 1e6
        d_tot_pct = (total_cycles - prev_total) * 100.0 / prev_total if prev_total else 0.0
        print(
            f"Vs Previous   : {d_tot_m:+.2f}M ({d_tot_pct:+.2f}%), "
            f"Geomean {prev_gm:.4f} -> {geomean:.4f} ({geomean - prev_gm:+.4f})"
        )
    print(f"Speedup vs M4 : {speedup_m4:.2f}x (M4 = {M4_TOTAL / 1e9:.3f}B)")
    print(f"Beats Rust    : {beat_count} / {len(RUST_MIN_BASELINES)}")
    print(f"Geometric Mean: {geomean:.4f}")
    print(f"Report        : {shown_report}")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Run make test STAGE=optimization and compute per-case scores and geometric mean."
    )
    parser.add_argument(
        "--report",
        type=Path,
        default=None,
        help="Path to an existing optimization-cycles.json (skip running make test).",
    )
    parser.add_argument(
        "--compare",
        type=Path,
        default=None,
        help="Path to a previous optimization-cycles.json for delta comparison.",
    )
    parser.add_argument(
        "-q",
        "--quiet",
        action="store_true",
        help="Suppress raw make test output unless it fails.",
    )
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    if args.report is not None:
        report_path = args.report if args.report.is_absolute() else (repo_root / args.report)
    else:
        report_path = run_optimization_tests(repo_root, quiet=args.quiet)

    cycles, total_cycles = load_cycles(report_path)
    prev_cycles: dict[str, int] | None = None
    prev_total: int | None = None
    if args.compare is not None:
        compare_path = args.compare if args.compare.is_absolute() else (repo_root / args.compare)
        prev_cycles, prev_total = load_cycles(compare_path)

    print_summary(report_path, repo_root, cycles, total_cycles, prev_cycles, prev_total)


if __name__ == "__main__":
    main()
