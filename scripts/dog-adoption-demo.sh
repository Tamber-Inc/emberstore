#!/usr/bin/env bash
# Builds and runs Apps/DogAdoption, which runs a day at a dog adoption center
# against an append-only log collection and prints what each event adds to
# dogs.log, then a busy year of random events that makes the log long.
#
#   scripts/dog-adoption-demo.sh [data-directory] [events-in-the-busy-year]
#
# The data directory defaults to build/dog-adoption-data inside the repo. It is
# emptied first, and dogs.log is left in it to look at.

set -euo pipefail

repo_root=$(git rev-parse --show-toplevel)
cd "$repo_root"
data_dir=${1:-build/dog-adoption-data}

cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DEMBERSTORE_BUILD_EXAMPLES=ON >/dev/null
cmake --build build --config Release --target DogAdoption -j >/dev/null

demo=$(find build -type f -name DogAdoption -perm -u+x | head -1)
"$demo" "$data_dir" "${@:2}"
