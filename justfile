# emberstore dev command runner. Plain cmake/ctest — no wrapper CLI.
# Release is the tested configuration: the perf guards are calibrated for it.

set windows-shell := ["cmd.exe", "/c"]

# Show the recipe list by default.
default:
    @just --list

[doc('Configure + build (Release, warnings as errors); extra args go to the cmake configure')]
build *cmake_args:
    cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON {{cmake_args}}
    cmake --build build --config Release -j

[doc('Build + run the test suite')]
test: build
    ctest --test-dir build -C Release --output-on-failure

# The perf guard is excluded: its timing bounds only mean something
# un-instrumented, and ASan always trips them.
[doc('Build + run the tests under AddressSanitizer')]
test-asan:
    cmake -B build-asan -S . -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEMBERSTORE_ASAN=ON
    cmake --build build-asan --config RelWithDebInfo -j
    ctest --test-dir build-asan -C RelWithDebInfo --output-on-failure -E "1M random rows"

# Extra args go to cmake: `just tidy -DEACP_BUILD_GRAPHICS=OFF` on a Linux box without eacp's graphics libraries.
[doc("Build everything, then run clang-tidy (eacp's checks) over emberstore's sources; fails on any finding")]
[unix]
tidy *cmake_args: (build cmake_args)
    scripts/tidy.sh build

[doc('clang-format check (no changes written)')]
[unix]
lint:
    git ls-files '*.h' '*.cpp' '*.mm' | xargs clang-format --dry-run --Werror

alias fmt := format

[doc('clang-format all sources in place')]
[unix]
format:
    git ls-files '*.h' '*.cpp' '*.mm' | xargs clang-format -i

[doc('Build and run the log storage benchmark; the data directory defaults to build/log-bench-data')]
[unix]
bench-log *data_dir:
    scripts/log-bench.sh {{data_dir}}

[doc('Build and run the 5M-item audio search catalogue benchmark; optional args: [data_dir] [sizes...]')]
[unix]
bench-catalogue *args:
    scripts/catalogue-bench.sh {{args}}

[doc('Build and run the 5M-item audio search catalogue benchmark; optional args: [data_dir] [sizes...]')]
[windows]
bench-catalogue *args:
    bash scripts/catalogue-bench.sh {{args}}

[doc('Build and run the test suite under ThreadSanitizer')]
[unix]
tsan *build_dir:
    scripts/tsan-test.sh {{build_dir}}

[doc('Build and run the dog adoption demo of the append-only log; leaves dogs.log in build/dog-adoption-data by default; a second argument sets how many events the busy year has')]
[unix]
demo-dogs *data_dir_and_event_count:
    scripts/dog-adoption-demo.sh {{data_dir_and_event_count}}
