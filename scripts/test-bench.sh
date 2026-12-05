#!/bin/sh

root=$(cd "$(dirname "$0")/.." && pwd)

usage() {
    cat << EOF
usage: $(basename "$0") WASMC IWASM OUT_DIR

Run every benchmark module (bench/esp32c3-idf/suites/modules/*/*.wasm) on
riscv32 under qemu-riscv32, four times: compiled by WASMC into OUT_DIR as
RV32IMC code (the default), RV32IM (--no-rvc), allocating from very few
registers (--stress-regs) and with the long branch forms everywhere
(--long-branches), and run by the riscv32 IWASM. Each result must equal that
of IWASM's interpreter on the .wasm (and, for Embench, pass its own
verification). The output has the format of run_tests (make test), in color
when stdout is a terminal.

Environment:
  BENCH_TIMEOUT  seconds per run (default 600)

Needs qemu-riscv32 and timeout.

  -h, --help  show this help

example: $(basename "$0") build/wasmc build/iwasm-rv32/iwasm build/bench
EOF
}

case $1 in -h | --help) usage; exit 0 ;; esac
if [ $# -ne 3 ]; then
    usage >&2
    exit 2
fi

wasmc=$1
iwasm_bin=$2
out=$3
timeout=${BENCH_TIMEOUT:-600}

if [ ! -x "$wasmc" ]; then
    echo "error: $wasmc: not an executable (make all?)" >&2
    exit 1
fi
if [ ! -x "$iwasm_bin" ]; then
    echo "error: $iwasm_bin: not an executable (make iwasm?)" >&2
    exit 1
fi
for tool in qemu-riscv32 timeout; do
    if ! command -v $tool > /dev/null; then
        echo "error: $tool not found" >&2
        exit 1
    fi
done
case $timeout in '' | *[!0-9]*)
    echo "error: BENCH_TIMEOUT=$timeout: not a number of seconds" >&2; exit 2 ;;
esac

modules_dir=$root/bench/esp32c3-idf/suites/modules
modules=$(ls "$modules_dir"/*/*.wasm 2> /dev/null | LC_ALL=C sort)
if [ -z "$modules" ]; then
    echo "error: no benchmark modules in $modules_dir" >&2
    exit 1
fi
if ! mkdir -p "$out"; then
    exit 1
fi

iwasm="qemu-riscv32 $iwasm_bin --stack-size=262144"
err=$out/err.txt
n=$(echo "$modules" | wc -w)

# The layout of run_tests: "[TAG]" padded to 10 columns, "[ i/n] ", the
# name padded to 30 columns, then the counts.
name_width=30
count_width=${#n}
progress_width=$((2 * count_width + 4))

# Colors as in run_tests, only on a terminal.
if [ -t 1 ]; then
    red=$(printf '\033[31m')
    green=$(printf '\033[32m')
    white=$(printf '\033[37m')
    reset=$(printf '\033[0m')
else
    red=""
    green=""
    white=""
    reset=""
fi
if [ -t 2 ]; then
    err_red=$(printf '\033[31m')
    err_white=$(printf '\033[37m')
    err_reset=$(printf '\033[0m')
else
    err_red=""
    err_white=""
    err_reset=""
fi

# report FAILED|ERROR MESSAGE: a failure of wasmc's code (on stdout) or of
# the benchmark or the interpreter (on stderr).
report() {
    if [ "$1" = ERROR ]; then
        printf "%s[%s]%s%*s%s%s%s\n" "$err_red" "$1" "$err_reset" \
            $((8 - ${#1})) "" "$err_white" "$2" "$err_reset" >&2
    else
        printf "%s[%s]%s%*s%s%s%s\n" "$red" "$1" "$reset" \
            $((8 - ${#1})) "" "$white" "$2" "$reset"
    fi
}

# line TAG INDEX NAME: the start of a summary line, "[TAG]", the "[ i/n]"
# progress count (blanks for INDEX 0, the TOTAL line) and NAME, padded.
line() {
    printf "%s[%s]%s%*s" "$color" "$1" "$reset" $((8 - ${#1})) ""
    if [ "$2" -gt 0 ]; then
        printf "[%*d/%d] " "$count_width" "$2" "$n"
    else
        printf "%*s" "$progress_width" ""
    fi
    printf "%-*s " "$name_width" "$3"
}

# result INDEX NAME RESULT BAD: the line of a module, with what it returned,
# or what went wrong when BAD is 1 (in red).
result() {
    if [ "$4" -ne 0 ]; then
        color=$red
        line FAIL "$1" "$2"
        printf "%s%s%s\n" "$red" "$3" "$reset"
    else
        color=$green
        line PASS "$1" "$2"
        printf "%s\n" "$3"
    fi
}

# total PASSED FAILED ERRORS: the TOTAL line of a pass.
total() {
    if [ "$2" -ne 0 ] || [ "$3" -ne 0 ]; then
        color=$red
    else
        color=$green
    fi
    line TOTAL 0 "$n files, $bad_files not fully passed"
    printf "%6d checks passed" "$1"
    if [ "$2" -ne 0 ]; then
        printf ", %s%d failed%s" "$red" "$2" "$reset"
    fi
    if [ "$3" -ne 0 ]; then
        if [ "$3" -eq 1 ]; then
            printf ", %s%d error%s" "$red" "$3" "$reset"
        else
            printf ", %s%d errors%s" "$red" "$3" "$reset"
        fi
    fi
    printf "\n"
}

# run_mode OPTION: compile and run every module with the wasmc OPTION ("" for
# the default) and print the results; one check per module. The interpreter's
# reference result is computed once, in the first pass, into OUT_DIR/NAME.ref.
# Returns 1 if a module is not fully passed.
run_mode() {
    opt=$1
    i=0
    bad_files=0
    t_passed=0
    t_failed=0
    t_errors=0
    for f in $modules; do
        i=$((i + 1))
        name=$(basename "$f" .wasm)
        shown=${f#"$modules_dir"/}
        passed=0
        failed=0
        errors=0

        if [ ! -e "$out/$name.ref" ]; then
            timeout "$timeout" $iwasm --interp -f __main_void "$f" 2>&1 |
                tail -n 1 > "$out/$name.ref"
        fi
        ref=$(cat "$out/$name.ref")

        aot="$out/$name$opt.aot"
        case $ref in
        *:i32) ;;
        *)
            ref=""
            ;;
        esac
        if [ -z "$ref" ]; then
            report ERROR "$shown: the interpreter failed: $(cat "$out/$name.ref")"
            errors=1
            res="interpreter failed"
        elif [ "${shown%%/*}" = embench ] && [ "${ref#0xbad}" != "$ref" ]; then
            report ERROR "$shown: verify_benchmark() failed in the interpreter ($ref)"
            errors=1
            res="verify_benchmark() failed"
        elif ! "$wasmc" $opt -o "$aot" "$f" 2> "$err"; then
            report FAILED "$shown: compilation failed: $(head -n 1 "$err")"
            failed=1
            res="compilation failed"
        else
            got=$(timeout "$timeout" $iwasm -f __main_void "$aot" 2>&1 | tail -n 1)
            if [ "$got" = "$ref" ]; then
                passed=1
                res=$got
            else
                report FAILED "$shown: returned $got, the interpreter $ref"
                failed=1
                res=$got
            fi
        fi

        if [ $failed -ne 0 ] || [ $errors -ne 0 ]; then
            result $i "$shown" "$res" 1
            bad_files=$((bad_files + 1))
        else
            result $i "$shown" "$res" 0
        fi
        t_passed=$((t_passed + passed))
        t_failed=$((t_failed + failed))
        t_errors=$((t_errors + errors))
    done
    rm -f "$err"

    printf "%*s\n" $((10 + progress_width + name_width + 21)) "" | tr ' ' -
    total $t_passed $t_failed $t_errors
    [ $bad_files -eq 0 ]
}

# Fresh references: a module may have changed since the last run.
for f in $modules; do
    rm -f "$out/$(basename "$f" .wasm).ref"
done

status=0
if ! run_mode ""; then
    status=1
fi
echo "== again without compressed instructions (--no-rvc) =="
if ! run_mode --no-rvc; then
    status=1
fi
echo "== again allocating from very few registers (--stress-regs) =="
if ! run_mode --stress-regs; then
    status=1
fi
echo "== again with the long branch forms everywhere (--long-branches) =="
if ! run_mode --long-branches; then
    status=1
fi
exit $status
