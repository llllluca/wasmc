#!/bin/sh

root=$(cd "$(dirname "$0")/.." && pwd)

usage() {
    cat << EOF
usage: $(basename "$0") COV_DIR [SRC_DIR]

Line and function coverage of SRC_DIR (default: src/ of the repository)
over all the spec-test and benchmark modules, compiled with the gcov build
COV_DIR/wasmc (see test-asan.sh). Writes COV_DIR/coverage.info and an
HTML report in COV_DIR/html/index.html.

Needs lcov, genhtml and wast2json (wabt).

  -h, --help  show this help

example: $(basename "$0") build/cov
EOF
}

case $1 in
    -h | --help)
        usage;
        exit 0
        ;;
esac

if [ $# -lt 1 ] || [ $# -gt 2 ]; then
    usage >&2
    exit 2
fi

dir=$1
if [ ! -x "$dir/wasmc" ]; then
    echo "error: $dir/wasmc: not an executable (make coverage?)" >&2
    exit 1
fi
if [ ! -d "${2:-$root/src}" ]; then
    echo "error: ${2:-$root/src}: not a directory" >&2
    exit 1
fi
src=$(cd "${2:-$root/src}" && pwd)
for tool in lcov genhtml; do
    if ! command -v $tool > /dev/null; then
        echo "error: $tool not found" >&2
        exit 1
    fi
done

set -e

rm -rf "$dir/html"
rm -f "$dir"/*.gcda "$dir/coverage.info"
"$(dirname "$0")/test-asan.sh" "$dir"
echo "coverage: lcov -> $dir/coverage.info"
lcov --quiet --capture --directory "$dir" \
    --rc geninfo_unexecuted_blocks=1 \
    --include "$src/*" \
    --output-file "$dir/coverage.info" > /dev/null
genhtml --quiet "$dir/coverage.info" --output-directory "$dir/html" > /dev/null
lcov --list "$dir/coverage.info" 2> /dev/null |
    grep -v -e '^\[' -e '^Message summary' -e 'no messages were reported'
echo "coverage: report in $dir/html/index.html"
