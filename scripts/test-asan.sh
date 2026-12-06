#!/bin/sh

root=$(cd "$(dirname "$0")/.." && pwd)

usage() {
    cat << EOF
usage: $(basename "$0") DIR

Compile every spec-test module (tests/*.wast, via wast2json into DIR/tests)
and every benchmark module (bench/esp32c3-idf/suites/modules/*/*.wasm) with
DIR/wasmc, usually an ASan + UBSan or a gcov build, in four code modes:
default (RV32IMC), --no-rvc, --stress-regs and --long-branches; then once
more with the static allocator in one buffer of exactly --work-size bytes,
so that ASan sees any access past its end. Fails on a
crash or a sanitizer report, or if a benchmark module does not compile; a
spec-test module that wasmc rejects is fine. The output has the format of
run_tests (make test), in color when stdout is a terminal.

Needs wast2json (wabt).

  -h, --help  show this help

example: $(basename "$0") build/asan
EOF
}

case $1 in
    -h | --help)
        usage;
        exit 0
        ;;
esac

if [ $# -ne 1 ]; then
    usage >&2
    exit 2
fi

dir=$1
err=$dir/err.txt

if [ ! -x "$dir/wasmc" ]; then
    echo "error: $dir/wasmc: not an executable (build it first)" >&2
    exit 1
fi
if ! command -v wast2json > /dev/null; then
    echo "error: wast2json not found" >&2
    exit 1
fi

rm -rf "$dir/tests"
if ! mkdir -p "$dir/tests"; then
    exit 1
fi
for f in "$root"/tests/*.wast; do
    if ! wast2json "$f" -o "$dir/tests/$(basename "$f" .wast).json"; then
        exit 1
    fi
done

bench_dir=$root/bench/esp32c3-idf/suites/modules
wasts=$(ls "$root"/tests/*.wast)
benches=$(ls "$bench_dir"/*/*.wasm 2> /dev/null | LC_ALL=C sort)
n=$(echo $wasts $benches | wc -w)

export ASAN_OPTIONS=exitcode=99
export UBSAN_OPTIONS=exitcode=99:print_stacktrace=1

# The layout of run_tests: "[TAG]" padded to 10 columns, "[ i/n] " and the
# name; the separator line is as wide as the one of run_tests.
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

# failed MESSAGE: a [FAILED] line, then wasmc's stderr (the sanitizer report).
failed() {
    printf "%s[FAILED]%s  %s%s%s\n" "$red" "$reset" "$white" "$1" "$reset"
    cat "$err"
}

# why STATUS: what wasmc's exit status STATUS means.
why() {
    if [ "$1" -eq 99 ]; then
        echo "sanitizer report"
    elif [ "$1" -gt 128 ]; then
        echo "crashed (signal $(($1 - 128)))"
    else
        echo "exit status $1"
    fi
}

# line TAG INDEX NAME: a summary line, "[TAG]" (green, red if TAG is FAIL or
# BAD is set), the "[ i/n]" progress count (blanks for INDEX 0, the TOTAL
# line) and NAME.
line() {
    if [ "$1" = FAIL ] || [ "$bad" -ne 0 ]; then
        color=$red
    else
        color=$green
    fi
    printf "%s[%s]%s%*s" "$color" "$1" "$reset" $((8 - ${#1})) ""
    if [ "$2" -gt 0 ]; then
        printf "[%*d/%d] " "$count_width" "$2" "$n"
    else
        printf "%*s" "$progress_width" ""
    fi
    printf "%s\n" "$3"
}

# run_mode OPTION: compile every module with the wasmc OPTION ("" for the
# default) and print a line per .wast file and per benchmark module, then
# the TOTAL. Returns 1 if a file is not fully passed.
run_mode() {
    opt=$1
    i=0
    bad=0
    bad_files=0

    for w in $wasts; do
        i=$((i + 1))
        name=$(basename "$w" .wast)
        ok=1
        for f in "$dir/tests/$name".*.wasm; do
            if [ ! -e "$f" ]; then
                continue
            fi
            "$dir/wasmc" $opt "$f" -o /dev/null 2> "$err"
            status=$?
            # 0 compiled, 1 rejected (fine: an invalid module), else a failure
            if [ $status -gt 1 ]; then
                failed "$name.wast: $(basename "$f"): $(why $status)"
                ok=0
            fi
        done
        if [ $ok -eq 1 ]; then
            line PASS $i "$name.wast"
        else
            line FAIL $i "$name.wast"
            bad_files=$((bad_files + 1))
        fi
    done

    for f in $benches; do
        i=$((i + 1))
        shown=${f#"$bench_dir"/}
        "$dir/wasmc" $opt "$f" -o /dev/null 2> "$err"
        status=$?
        if [ $status -eq 0 ]; then
            line PASS $i "$shown"
        else
            failed "$shown: $(why $status)"
            line FAIL $i "$shown"
            bad_files=$((bad_files + 1))
        fi
    done
    rm -f "$err"

    printf "%*s\n" $((10 + progress_width + name_width + 21)) "" | tr ' ' -
    bad=$bad_files
    line TOTAL 0 "$n files, $bad_files not fully passed"
    [ $bad_files -eq 0 ]
}

# the buffer of the --work-size run: room for any module here (the largest
# benchmark takes about 128 KiB)
work_size=1048576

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
echo "== again with the static allocator in one buffer (--work-size $work_size) =="
if ! run_mode "--work-size $work_size"; then
    status=1
fi
exit $status
