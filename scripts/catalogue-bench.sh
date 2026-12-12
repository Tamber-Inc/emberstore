#!/usr/bin/env bash
# Builds and runs Apps/CatalogueBench for the audio search catalogue benchmark
# (default sizes: 100000, 1000000, 5000000).
#
#   scripts/catalogue-bench.sh [data-directory] [sizes...]
#
# The data directory defaults to build/catalogue-bench-data inside the repo, so
# the files sit on the repo's disk rather than a tmpfs /tmp.

set -euo pipefail

repo_root=$(git rev-parse --show-toplevel)
cd "$repo_root"
data_dir=${1:-build/catalogue-bench-data}
if [ $# -gt 0 ]; then
    shift
fi

cleanup() {
    rm -rf "$data_dir"
}
trap cleanup EXIT

cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DEMBERSTORE_BUILD_BENCHMARKS=ON >/dev/null
cmake --build build --config Release --target CatalogueBench -j

mkdir -p "$data_dir"

os_info=$(uname -srm)
cpu_info="unknown"
if command -v sysctl >/dev/null 2>&1 && sysctl -n machdep.cpu.brand_string >/dev/null 2>&1; then
    cpu_model=$(sysctl -n machdep.cpu.brand_string)
    cpu_cores=$(sysctl -n hw.ncpu 2>/dev/null || echo "?")
    cpu_info="$cpu_model ($cpu_cores cores)"
elif [ -r /proc/cpuinfo ] && grep -qm1 'model name' /proc/cpuinfo; then
    cpu_model=$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')
    cpu_cores=$(nproc 2>/dev/null || echo "?")
    cpu_info="$cpu_model ($cpu_cores cores)"
elif command -v lscpu >/dev/null 2>&1; then
    cpu_model=$(lscpu | awk -F: '/Model name/ {gsub(/^ +/, "", $2); print $2; exit}')
    cpu_cores=$(nproc 2>/dev/null || echo "?")
    cpu_info="${cpu_model:-$(uname -m)} ($cpu_cores cores)"
elif [ -n "${PROCESSOR_IDENTIFIER:-}" ]; then
    cpu_info="$PROCESSOR_IDENTIFIER (${NUMBER_OF_PROCESSORS:-?} cores)"
fi

compiler=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' build/CMakeCache.txt | head -1)
compiler_version="unknown"
if [ -n "$compiler" ]; then
    case "$compiler" in
        *cl.exe|*CL.EXE)
            compiler_version=$("$compiler" 2>&1 | head -1 || true)
            ;;
        *)
            compiler_version=$("$compiler" --version 2>&1 | head -1 || true)
            ;;
    esac
fi

echo "machine: $(hostname 2>/dev/null || echo unknown)"
echo "os: $os_info"
echo "cpu: $cpu_info"
echo "data directory: $data_dir"
if stat -f -c %T "$data_dir" >/dev/null 2>&1; then
    echo "filesystem: $(stat -f -c %T "$data_dir")"
else
    echo "filesystem: $(df "$data_dir" | tail -1)"
fi
echo "compiler: $compiler_version"
echo "build type: Release"
echo

bench=$(find build -type f \( -name CatalogueBench -o -name CatalogueBench.exe \) | head -1)
if [ -z "$bench" ]; then
    echo "catalogue-bench: CatalogueBench binary not found under build/" >&2
    exit 1
fi

if [ $# -gt 0 ]; then
    "$bench" "$data_dir" "$@"
else
    "$bench" "$data_dir"
fi
