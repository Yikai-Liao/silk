#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/deps
taskflow=build/deps/taskflow-3.10.0
if [[ ! -d "$taskflow/taskflow" ]]; then
    curl -fsSL https://codeload.github.com/taskflow/taskflow/tar.gz/refs/tags/v3.10.0 | tar -xz -C build/deps
fi
sources=(src/slab.cpp src/simd.cpp src/poller.cpp src/scheduler.cpp src/process.cpp)
"${CXX:-g++}" -std=c++20 -O3 -march=native -DNDEBUG -fopenmp -pthread \
    -Iinclude -Isrc -I"$taskflow" benchmarks/cpp/bench.cpp benchmarks/cpp/scenarios.cpp "${sources[@]}" \
    -o build/bench-cpp -ltbb -luring
RUSTFLAGS="-C target-cpu=native" CARGO_TARGET_DIR="$PWD/build/rust" \
    cargo build --locked --release --manifest-path benchmarks/rust/Cargo.toml
(cd benchmarks/go && go build -trimpath -ldflags="-s -w" -o ../../build/bench-go .)
