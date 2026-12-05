#!/bin/sh

usage() {
    cat << EOF
usage: $(basename "$0") [CC]

Check that CC exists and targets the riscv32 soft-float ABI (-mabi=ilp32).
CC defaults to \$RV32_CC, then to riscv32-unknown-linux-gnu-gcc.

  -h, --help  show this help
EOF
}

case $1 in
    -h | --help)
        usage;
        exit 0
        ;;
esac

if [ $# -gt 1 ]; then
    usage >&2
    exit 2
fi

cc=${1:-${RV32_CC:-riscv32-unknown-linux-gnu-gcc}}

if ! command -v "$cc" > /dev/null; then
    echo "error: RV32_CC=$cc not found; set RV32_CC to a" \
         "riscv32 Linux GCC for -mabi=ilp32" >&2
    exit 1
fi
if ! "$cc" -dM -E - < /dev/null | grep -q __riscv_float_abi_soft; then
    echo "error: RV32_CC=$cc does not target the soft-float" \
         "ABI (-mabi=ilp32); set RV32_CC to one that does" >&2
    exit 1
fi
