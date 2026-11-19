#!/bin/sh
# Builds and runs the host unit tests for components/data. Needs only a C++17 compiler.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
out="${TMPDIR:-/tmp}/linelink_host_tests"

${CXX:-c++} -std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
    -I "$root/components/data/include" \
    "$root"/components/data/*.cpp \
    "$here/test_main.cpp" \
    -o "$out"

"$out" "$here/fixtures"
