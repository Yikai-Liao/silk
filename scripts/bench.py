#!/usr/bin/env python3
"""Run all benchmark rows on the same physical-core affinity mask."""

import argparse
import csv
import hashlib
import math
import os
from pathlib import Path
import platform
import resource
import shlex
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
ROWS = {
    1: ("unipar", "rayon", "tbb", "taskflow", "omp-static", "omp-guided", "go"),
    2: ("unipar", "rayon", "tbb", "taskflow", "omp-static", "omp-guided", "go"),
    3: ("unipar", "rayon", "tbb", "taskflow", "omp-static", "omp-guided", "go"),
    4: ("unipar", "tokio", "asio", "liburing", "go"),
    5: ("unipar", "tokio", "tokio-rayon", "asio", "liburing", "go"),
    6: ("unipar", "fork-pipe"),
    7: ("unipar", "tokio", "asio", "liburing", "go"),
    8: ("unipar", "rayon", "tbb", "taskflow", "omp-static", "omp-guided", "go"),
    9: ("unipar", "tokio", "tokio-rayon", "asio", "go"),
    10: ("unipar", "fork-pipe"),
}
BINARIES = {
    "rayon": "rust/release/unipar-bench-rust",
    "tokio": "rust/release/unipar-bench-rust",
    "tokio-rayon": "rust/release/unipar-bench-rust",
    "go": "bench-go",
}
EXPECTED = {1: 4_488_100_000, 4: 200000, 5: 32768, 6: 254, 7: 50000, 9: 4096, 10: 126}


def physical_affinity():
    available = os.sched_getaffinity(0)
    selected = {}
    topology = subprocess.check_output(["lscpu", "-p=CPU,CORE,SOCKET,ONLINE"], text=True)
    for line in topology.splitlines():
        if line.startswith("#"):
            continue
        cpu, core, socket, online = line.split(",")
        if online == "Y" and int(cpu) in available:
            selected.setdefault((socket, core), cpu)
    if not selected:
        raise RuntimeError("no available physical cores")
    return ",".join(selected.values())


def invoke(affinity, args, log):
    command = ["timeout", "-k", "2s", "30s", "taskset", "-c", affinity, *map(str, args)]
    log.write(f"$ {shlex.join(command)}\n")
    execution = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
    log.write(execution.stdout)
    if execution.stderr:
        log.write(execution.stderr)
    log.write(f"exit {execution.returncode}\n")
    log.flush()
    execution.check_returncode()
    return execution.stdout.strip()


def percentile(values, fraction):
    return sorted(values)[math.ceil(len(values) * fraction) - 1]


def write_summary(directory):
    grouped = {}
    with (directory / "samples.csv").open() as data:
        for row in csv.DictReader(data):
            if row["phase"] == "sample":
                grouped.setdefault((int(row["workload"]), row["engine"]), []).append(row)

    with (directory / "summary.csv").open("w", newline="") as handle:
        output = csv.writer(handle)
        output.writerow(["workload", "engine", "n", "primary_median", "primary_p95",
                         "secondary_median", "secondary_p95", "checksum_min", "checksum_max",
                         "observations_min", "observations_max", "credit_stalls_median", "peak_in_flight_max"])
        for (workload, engine), rows in grouped.items():
            primary = [float(row["primary"]) for row in rows]
            secondary = [float(row["secondary"]) for row in rows]
            check = [int(row["checksum"]) for row in rows]
            observations = [int(row["observations"]) for row in rows]
            stalls = [int(row["credit_stalls"]) for row in rows]
            peak = [int(row["peak_in_flight"]) for row in rows]
            output.writerow([workload, engine, len(rows),
                             statistics.median(primary), percentile(primary, .95),
                             statistics.median(secondary), percentile(secondary, .95),
                             min(check), max(check), min(observations), max(observations),
                             statistics.median(stalls), max(peak)])


def batches(workload, engines, warmups, samples):
    if workload in (6, 10):
        # Keep both crash-isolation baselines alive through warmup and sample
        # phases so an initialized worker pool can actually be measured.
        for engine in engines:
            yield engine, 0, warmups + samples
        return

    batch = 1 if workload == 7 else 5
    for phase_start, length in ((0, warmups), (warmups, samples)):
        for block, offset in enumerate(range(0, length, batch)):
            rotation = block % len(engines)
            ordered = engines[rotation:] + engines[:rotation]
            for engine in ordered:
                yield engine, phase_start + offset, min(batch, length - offset)


def run(args):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    affinity = args.cpus or physical_affinity()
    threads = int(subprocess.check_output(["taskset", "-c", affinity, "nproc"], text=True))
    directory = args.out.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    workloads = args.workloads or list(ROWS)
    with (directory / "host.txt").open("w") as metadata:
        print(f"Platform: {platform.platform()}\nAffinity: {affinity}\nWorkers: {threads}", file=metadata)
        if (ROOT / ".git").exists():
            revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
            print(f"Git revision: {revision}", file=metadata)
        for command in (["date", "-Iseconds"], ["lscpu"], ["g++", "--version"], ["rustc", "--version"],
                        ["go", "version"], ["pkg-config", "--modversion", "tbb", "liburing", "libhwy"]):
            print(shlex.join(command), file=metadata)
            print(subprocess.check_output(command, text=True), file=metadata)
        for name in ("bench-cpp", "bench-go", "rust/release/unipar-bench-rust"):
            binary = args.build / name
            print(f"{hashlib.sha256(binary.read_bytes()).hexdigest()}  {name}", file=metadata)
        governor = Path(f"/sys/devices/system/cpu/cpu{affinity.split(',')[0]}/cpufreq/scaling_governor")
        if governor.exists():
            print(f"CPU governor: {governor.read_text().strip()}", file=metadata)
    with (directory / "run.log").open("w") as log, (directory / "samples.csv").open("w", newline="") as raw:
        writer = csv.writer(raw)
        writer.writerow(["workload", "engine", "phase", "index", "primary", "secondary", "checksum", "observations",
                         "credit_stalls", "peak_in_flight"])
        verified = {}
        for workload in workloads:
            engines = tuple(engine for engine in ROWS[workload] if not args.engines or engine in args.engines)
            if not engines:
                continue
            calibration = 0
            if workload == 5:
                calibration = args.splitmix_rounds or int(
                    invoke(affinity.split(",")[0], [args.build / "bench-cpp", "calibrate"], log))
                print(f"W5 calibration: {calibration} SplitMix64 iterations", flush=True)
                (directory / "calibration.txt").write_text(f"{calibration}\n")
                log.write(f"W5 iterations {calibration}\n")
            for engine, start, count in batches(workload, engines, args.warmups, args.samples):
                executable = args.build / BINARIES.get(engine, "bench-cpp")
                raw_rows = invoke(affinity, [executable, workload, engine, threads, count, calibration], log)
                samples = raw_rows.splitlines()
                if len(samples) != count:
                    raise RuntimeError(f"{engine} W{workload} emitted {len(samples)} rows, expected {count}")
                for offset, sample in enumerate(samples, start):
                    a, b, checksum, observations, stalls, peak = sample.split(",")
                    if not all(math.isfinite(float(value)) for value in (a, b)) or float(a) < 0:
                        raise RuntimeError(f"invalid measured values: {sample}")
                    checksum, observations, stalls, peak = map(int, (checksum, observations, stalls, peak))
                    if workload in EXPECTED and checksum != EXPECTED[workload]:
                        raise RuntimeError(f"invalid completion count: {sample}")
                    if workload == 2 and not 3145725 <= checksum <= 3145729:
                        raise RuntimeError(f"invalid W2 dot product: {sample}")
                    if workload in (1, 3, 8) and verified.setdefault(workload, checksum) != checksum:
                        raise RuntimeError(f"cross-language checksum mismatch on W{workload}: {sample}")
                    fixed_observations = {4: checksum, 7: checksum, 8: 128, 10: 8}
                    if ((workload in fixed_observations and observations != fixed_observations[workload]) or
                            (workload == 5 and not 0 < observations <= 8 * 128) or
                            (workload == 9 and (not 0 < observations <= 8 * 64 or observations % 8))):
                        raise RuntimeError(f"missing or invalid observations: {sample}")
                    if workload == 10 and not (0 <= stalls <= 6 and 0 < peak <= 2):
                        raise RuntimeError(f"invalid pipeline credits: {sample}")
                    phase = "warmup" if offset < args.warmups else "sample"
                    index = offset + 1 if phase == "warmup" else offset - args.warmups + 1
                    writer.writerow([workload, engine, phase, index, a, b, checksum, observations, stalls, peak])
                raw.flush()
                if start + count == args.warmups + args.samples:
                    print(f"W{workload} {engine:12} {args.warmups} warmups, {args.samples} samples", flush=True)
            write_summary(directory)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build")
    parser.add_argument("--out", type=Path, default=ROOT / "artifacts" / "benchmarks")
    parser.add_argument("--cpus", help="Comma-separated logical CPUs, one per physical core")
    parser.add_argument("--warmups", type=int, default=5)
    parser.add_argument("--samples", type=int, default=20)
    parser.add_argument("--splitmix-rounds", type=int, help="Reuse a previous W5 calibration for an A/B run")
    parser.add_argument("--workloads", type=int, choices=ROWS, nargs="+")
    parser.add_argument("--engines", nargs="+")
    options = parser.parse_args()
    options.build = options.build.resolve()
    if options.splitmix_rounds is not None and options.splitmix_rounds < 1:
        sys.exit("splitmix-rounds must be positive")
    if options.warmups < 1 or options.samples < 1:
        sys.exit("warmups and samples must both be positive")
    run(options)
