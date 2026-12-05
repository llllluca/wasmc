#!/bin/sh

root=$(cd "$(dirname "$0")/.." && pwd)

usage() {
    cat << EOF
usage: $(basename "$0") BUILD_DIR [CPPCHECK_ARGS... SOURCES...]

Run cppcheck with all checks enabled; exit 1 on any finding. Its incremental
state goes to BUILD_DIR. With no SOURCES, check wasmc's host sources
(src/*.c, main.c, readaot.c, with -Iinclude -Isrc).

  -h, --help  show this help

example: $(basename "$0") build/cppcheck
EOF
}

case $1 in
    -h | --help)
        usage;
        exit 0
        ;;
esac

if [ $# -lt 1 ]; then
    usage >&2
    exit 2
fi
if ! command -v cppcheck > /dev/null; then
    echo "error: cppcheck not found" >&2
    exit 1
fi

build=$1
shift
if [ $# -eq 0 ]; then
    set -- -I"$root/include" -I"$root/src" "$root"/src/*.c "$root/main.c" "$root/readaot.c"
fi

if ! mkdir -p "$build"; then
    exit 1
fi
exec cppcheck --quiet -j"$(nproc)" --std=c17 --check-level=exhaustive --inline-suppr \
    --enable=all --suppress=missingIncludeSystem --suppress=checkersReport \
    --suppress=unusedFunction --error-exitcode=1 \
    --cppcheck-build-dir="$build" "$@"
