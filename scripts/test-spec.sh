#!/bin/sh

root=$(cd "$(dirname "$0")/.." && pwd)

usage() {
    cat << EOF
usage: $(basename "$0") RUN_TESTS OUT_DIR

Convert the spec tests (tests/*.wast) to JSON in OUT_DIR, then run them with
the riscv32 RUN_TESTS binary under qemu-riscv32 in four code modes: default
(RV32IMC), --no-rvc, --stress-regs and --long-branches; then once more with
the static allocator in one buffer (--work-size), checking also that a
buffer too small for a module runs out of memory cleanly.

Needs wast2json (wabt) and qemu-riscv32.

  -h, --help  show this help

example: $(basename "$0") build/rv32/run_tests build/tests
EOF
}

case $1 in
    -h | --help)
        usage;
        exit 0
        ;;
esac

if [ ! $# -eq 2 ]; then
    usage >&2;
    exit 2;
fi

run_tests=$1
out=$2

if [ ! -x "$run_tests" ]; then
    echo "error: $run_tests: not an executable (make test builds it)" >&2;
    exit 1;
fi

for tool in wast2json qemu-riscv32; do
    if ! command -v $tool > /dev/null; then
        echo "error: $tool not found" >&2
        exit 1
    fi
done

# the buffer of the --work-size run: room for any spec-test module
work_size=1048576

set -e

mkdir -p "$out"
for f in "$root"/tests/*.wast; do
    wast2json "$f" -o "$out/$(basename "$f" .wast).json"
done

qemu-riscv32 "$run_tests" "$out"/*.json
echo "== again without compressed instructions (--no-rvc) =="
qemu-riscv32 "$run_tests" --no-rvc "$out"/*.json
echo "== again allocating from very few registers (--stress-regs) =="
qemu-riscv32 "$run_tests" --stress-regs "$out"/*.json
echo "== again with the long branch forms everywhere (--long-branches) =="
qemu-riscv32 "$run_tests" --long-branches "$out"/*.json
echo "== again with the static allocator in one buffer (--work-size $work_size) =="
qemu-riscv32 "$run_tests" --work-size $work_size "$out"/*.json
