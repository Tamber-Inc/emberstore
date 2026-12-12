#!/usr/bin/env bash
# Builds and runs Apps/LogBench, which times the whole-file JSON collection,
# the append-only log collection and SQLite at several collection sizes.
#
#   scripts/log-bench.sh [data-directory]
#
# The data directory defaults to build/log-bench-data inside the repo, so the
# files sit on the repo's disk rather than a tmpfs /tmp where a sync is free.
# The filesystem type is printed first so the table says which it was.

set -euo pipefail

repo_root=$(git rev-parse --show-toplevel)
cd "$repo_root"
data_dir=${1:-build/log-bench-data}

cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DEMBERSTORE_BUILD_BENCHMARKS=ON >/dev/null
cmake --build build --config Release --target LogBench -j

mkdir -p "$data_dir"
compiler=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' build/CMakeCache.txt)
echo "data directory: $data_dir"
if stat -f -c %T "$data_dir" >/dev/null 2>&1; then
    echo "filesystem: $(stat -f -c %T "$data_dir")"
else
    echo "filesystem: $(df "$data_dir" | tail -1)"
fi
echo "compiler: $("$compiler" --version | head -1)"
echo "build type: Release"
echo

bench=$(find build -type f -name LogBench -perm -u+x | head -1)
"$bench" "$data_dir"
rm -rf "$data_dir"
