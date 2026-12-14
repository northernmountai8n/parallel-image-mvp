#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_dir="${1:-$project_dir/build}"
mkdir -p "$build_dir"
build_dir="$(cd "$build_dir" && pwd)"
exec > >(tee "$build_dir/verification.log") 2>&1
cd "$project_dir"
uname -a
python3 --version
if command -v cmake >/dev/null 2>&1; then
    cmake -S "$project_dir" -B "$build_dir"
    cmake --build "$build_dir" -j 4
    ctest --test-dir "$build_dir" --output-on-failure -V
else
    g++ --version | head -n 1
    g++ -std=c++17 -Wall -Wextra -Wpedantic -pthread -isystem third_party/cpp-httplib src/*.cpp -o "$build_dir/image_mvp.new"
    mv -f "$build_dir/image_mvp.new" "$build_dir/image_mvp"
    for suite in smoke scheduling storage network extensions preemption research; do
        timeout 90s python3 -B "tests/$suite.py" "$build_dir/image_mvp" "$build_dir/$suite-output"
    done
fi
sha256sum CMakeLists.txt src/*.* web/index.html tests/*.py scripts/*.sh scripts/*.py > "$build_dir/source-manifest.sha256"
printf 'Verified seven suites. Evidence: %s\n' "$build_dir"
