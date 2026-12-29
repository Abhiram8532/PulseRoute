#!/usr/bin/env bash
# Compare two Release libraries with exactly the same Linux benchmark driver.
set -euo pipefail
cd "$(dirname "$0")/.."
base=44bb7e9e2b6e9d9932dcc33e3578e23acbf1c812
mkdir -p build
out=$(mktemp -d "$PWD/build/profile.XXXXXX")
echo "Profile directory $out"
mkdir "$out/source"
git archive "$base" | tar -x -C "$out/source"
export CXX="${CXX:-g++}"
build_driver() {
  local src=$1 name=$2
  cmake -S "$src" -B "$out/$name-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DPULSEROUTE_BUILD_TESTS=OFF -DPULSEROUTE_BUILD_TOOLS=OFF -DBUILD_SHARED_LIBS=OFF
  cmake --build "$out/$name-build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}"
  "$CXX" -std=c++20 -O3 -DNDEBUG -Wall -Wextra -I"$src/include" \
    benchmarks/performance.cpp "$out/$name-build/libpulseroute.a" \
    -Wl,--wrap=_Znwm,--wrap=sendto,--wrap=recvfrom,--wrap=sendmmsg,--wrap=recvmmsg \
    -o "$out/$name"
}
build_driver "$out/source" before
build_driver . after
python3 benchmarks/performance.py "$out" "$@"
