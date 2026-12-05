#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
umask 022
ulimit -c 0
mkdir -p build/gates
sources=(src/slab.cpp src/simd.cpp src/poller.cpp src/scheduler.cpp src/process.cpp)
common=(-std=c++20 -pthread -Iinclude -Isrc tests/test_all.cpp "${sources[@]}")
cross_headers=(-Ibuild/hwy-bookworm)
[[ -d build/hwy-bookworm/hwy ]] || cross_headers=()
for gate in "${@:-1}"; do
    printf '\nGate %s\n' "$gate"
    set -x
    case "$gate" in
        1)
            g++-12 "${common[@]}" -O3 -march=native -Wall -Wextra -Werror -o build/gates/01-native
            timeout -k 2s 30s ./build/gates/01-native 1
            timeout -k 2s 30s ./build/gates/01-native 8
            ;;
        2)
            clang++-16 "${common[@]}" -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -o build/gates/02-asan
            export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1
            export UBSAN_OPTIONS=halt_on_error=1
            timeout -k 2s 30s ./build/gates/02-asan 1
            timeout -k 2s 30s ./build/gates/02-asan 8
            ;;
        3)
            clang++-16 "${common[@]}" -O2 -g -no-pie -fsanitize=thread -o build/gates/03-tsan
            export TSAN_OPTIONS=halt_on_error=1
            timeout -k 2s 30s ./build/gates/03-tsan 1
            timeout -k 2s 30s ./build/gates/03-tsan 8
            ;;
        4)
            aarch64-linux-gnu-g++-12 "${common[@]}" "${cross_headers[@]}" -O2 -static -o build/gates/04-aarch64
            UNIPAR_WORKER_LAUNCHER=qemu-aarch64 timeout -k 2s 30s qemu-aarch64 ./build/gates/04-aarch64 1
            ;;
        5)
            riscv64-linux-gnu-g++-12 "${common[@]}" "${cross_headers[@]}" -O2 -static -o build/gates/05-riscv64
            UNIPAR_WORKER_LAUNCHER=qemu-riscv64 timeout -k 2s 30s qemu-riscv64 ./build/gates/05-riscv64 1
            ;;
        6)
            x86_64-w64-mingw32-g++-posix "${common[@]}" "${cross_headers[@]}" -O2 -Wall -Wextra -Werror -static \
                -o build/gates/06-windows.exe -lws2_32 -lpsapi -lsynchronization
            file build/gates/06-windows.exe
            ;;
        *) printf 'Unknown gate %s\n' "$gate"; exit 2 ;;
    esac
    { set +x; } 2>/dev/null
done
