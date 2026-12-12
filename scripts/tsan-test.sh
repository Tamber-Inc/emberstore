#!/usr/bin/env bash
# Configures and runs the test suite under ThreadSanitizer in a temporary
# build directory, removing the default build-tsan directory on exit when this
# script created it.
#
#   scripts/tsan-test.sh [build-directory]

set -euo pipefail

repo_root=$(git rev-parse --show-toplevel)
cd "$repo_root"

build_dir=${1:-build-tsan}
should_cleanup=false
if [ $# -eq 0 ] && [ ! -e "$build_dir" ]; then
    should_cleanup=true
fi

cleanup() {
    if [ "$should_cleanup" = true ]; then
        rm -rf "$build_dir"
    fi
}
trap cleanup EXIT

cmake -B "$build_dir" -S . \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_FLAGS="-fsanitize=thread" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"

cmake --build "$build_dir" --config RelWithDebInfo --target EmberstoreTests FileWatcherTests -j
# Exclude the 1M-row perf guard whose timing bounds are calibrated for un-instrumented Release builds.
ctest --test-dir "$build_dir" --build-config RelWithDebInfo --output-on-failure -E "1M random rows"
