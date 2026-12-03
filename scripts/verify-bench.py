#!/usr/bin/env python3
"""Reconcile a full benchmark run with its stdout and recompute statistics."""

import argparse
import csv
import math
from pathlib import Path
import shlex
import statistics

from bench import BINARIES, ROWS


METRICS = ("primary", "secondary", "checksum", "observations", "credit_stalls", "peak_in_flight")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def logged_samples(directory):
    active = None
    executions = 0
    count = 0
    calibration = int((directory / "calibration.txt").read_text())
    affinities = [line.removeprefix("Affinity: ") for line in (directory / "host.txt").read_text().splitlines()
                  if line.startswith("Affinity: ")]
    require(len(affinities) == 1, "expected one recorded affinity")
    affinity = affinities[0]
    for line in (directory / "run.log").read_text().splitlines():
        if line.startswith("$ "):
            require(active is None, "previous command has no exit status")
            command = shlex.split(line[2:])
            require(command[:6] == ["timeout", "-k", "2s", "30s", "taskset", "-c"], line)
            count = 0
            if command[-1] == "calibrate":
                require(command[6] == affinity.split(",")[0], "calibration core differs from the recorded mask")
                active = ("calibrate", calibration)
                continue
            mask, executable, workload, engine, workers, repetitions, rounds = command[6:]
            require(mask == affinity and len(set(mask.split(","))) == int(workers), line)
            require(executable.endswith("/" + BINARIES.get(engine, "bench-cpp")), line)
            require(int(rounds) == (calibration if workload == "5" else 0), line)
            active = (workload, engine, int(repetitions))
            executions += 1
        elif line.startswith("exit "):
            require(active is not None and line == "exit 0", line)
            require(count == (1 if active[0] == "calibrate" else active[2]), active)
            active = None
        elif active and active[0] == "calibrate":
            require(int(line) == active[1], line)
            count += 1
        elif active:
            columns = tuple(line.split(","))
            require(len(columns) == len(METRICS), line)
            count += 1
            yield (*active[:2], *columns)
        else:
            require(line == f"W5 iterations {calibration}", line)
    require(active is None and executions > 0, "incomplete run")


def tables(directory):
    with (directory / "samples.csv").open() as source:
        samples = list(csv.DictReader(source))
    observed = [(row["workload"], row["engine"], *(row[key] for key in METRICS)) for row in samples]
    require(observed == list(logged_samples(directory)), "sample CSV differs from guarded process stdout")
    grouped = {}
    for row in samples:
        grouped.setdefault((row["workload"], row["engine"]), []).append(row)
    with (directory / "summary.csv").open() as source:
        summaries = list(csv.DictReader(source))
    expected = {(str(workload), engine) for workload, engines in ROWS.items() for engine in engines}
    require(set(grouped) == expected and len(summaries) == len(expected), "missing framework or workload")
    for summary in summaries:
        key = (summary["workload"], summary["engine"])
        rows = grouped.pop(key)
        phases = [(row["phase"], int(row["index"])) for row in rows]
        require(phases == [("warmup", i) for i in range(1, 6)] + [("sample", i) for i in range(1, 21)], key)
        official = rows[5:]
        stats = {"n": len(official)}
        for metric in METRICS[:2]:
            values = sorted(float(row[metric]) for row in official)
            stats[f"{metric}_median"] = statistics.median(values)
            stats[f"{metric}_p95"] = values[math.ceil(.95 * len(values)) - 1]
        for metric in METRICS[2:4]:
            values = [int(row[metric]) for row in official]
            stats[f"{metric}_min"] = min(values)
            stats[f"{metric}_max"] = max(values)
        stats["credit_stalls_median"] = statistics.median(int(row["credit_stalls"]) for row in official)
        stats["peak_in_flight_max"] = max(int(row["peak_in_flight"]) for row in official)
        for metric, value in stats.items():
            require(type(value)(summary[metric]) == value, f"{key} {metric} {value}")
    print(f"PASS: {len(expected)} framework/workload pairs, {len(samples)} rows match guarded stdout.")
    print(f"PASS: {len(expected) * 20} formal samples and {len(expected) * 5} warmups.")
    print("PASS: All summary medians, nearest-rank P95s, check and observation ranges, and credit metrics match.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    tables(parser.parse_args().directory)
