#!/usr/bin/env bash
# Build the actual compiled Redis extractor TU and qb ABI object as C++20/23
# archives, then link a separately compiled consumer in all four combinations.
set -euo pipefail

if [[ $# -ne 1 || ! -f "$1/cmake/qbConfig.cmake" ]]; then
    echo "usage: $0 <qb source directory>" >&2
    exit 2
fi

qb_dir="$(cd "$1" && pwd)"
module_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cxx="${CXX:-c++}"
archiver="${AR:-ar}"
build_dir="$(mktemp -d)"
trap 'rm -rf "$build_dir"' EXIT

version_line="$(sed -n 's/^set(QB_FRAMEWORK_VERSION "\([0-9]*\)\.\([0-9]*\)\.\([0-9]*\)")$/\1 \2 \3/p' "$qb_dir/cmake/qbConfig.cmake")"
if [[ -z "$version_line" ]]; then
    echo "could not read QB_FRAMEWORK_VERSION from $qb_dir/cmake/qbConfig.cmake" >&2
    exit 1
fi
read -r major minor patch <<< "$version_line"
defines=("-DQB_VERSION_MAJOR=$major" "-DQB_VERSION_MINOR=$minor" "-DQB_VERSION_PATCH=$patch")
includes=("-I$qb_dir/src" "-I$module_dir/src")
extra=()
case "${QB_EXPECTED_ABI_INSTRUMENT:-}" in
    "") ;;
    asan) extra=(-fsanitize=address,undefined -fno-omit-frame-pointer) ;;
    tsan) extra=(-fsanitize=thread -fno-omit-frame-pointer) ;;
    coverage) extra=(--coverage) ;;
    *) echo "QB_EXPECTED_ABI_INSTRUMENT must be asan, tsan or coverage" >&2; exit 2 ;;
esac

for archive_std in 20 23; do
    "$cxx" -std="c++$archive_std" -O1 -g "${extra[@]}" "${defines[@]}" "${includes[@]}" \
        -c "$module_dir/src/qbm/redis/server_reply.cpp" -o "$build_dir/redis-$archive_std.o"
    "$cxx" -std="c++$archive_std" -O1 -g "${extra[@]}" "${defines[@]}" "${includes[@]}" \
        -c "$qb_dir/src/qb/io/abi.cpp" -o "$build_dir/qb-$archive_std.o"
    "$archiver" rcs "$build_dir/libredis-$archive_std.a" "$build_dir/redis-$archive_std.o"
    "$archiver" rcs "$build_dir/libqb-$archive_std.a" "$build_dir/qb-$archive_std.o"
done

# The parser lives in public headers. Two translation units with different
# language modes must coexist in one binary, regardless of weak-symbol order.
for std in 20 23; do
    for role in main helper; do
        role_define=()
        if [[ "$role" == main ]]; then role_define=(-DQB_EXPECTED_ABI_PARSER_MAIN=1); fi
        "$cxx" -std="c++$std" -O0 -g "${extra[@]}" "${defines[@]}" "${includes[@]}" \
            "${role_define[@]}" -c "$module_dir/tests/abi/parser-cross-standard.cpp" \
            -o "$build_dir/parser-$role-$std.o"
    done
done

# The link below runs whichever weak copy the linker kept, so it proves nothing about a member whose body depends on
# the language mode but whose name does not -- a helper that lost its template discriminator: both modes' objects
# define one symbol, and every caller runs the body of one mode. Each member of RespParser that the C++20 and the C++23
# object of a role both define must have one body there: the same instructions calling the same symbols (at -O0,
# nothing inlined). What each object numbers or places itself is not compared: where a target not yet relocated lands
# (the disassembler's <symbol+offset> and # comments), the offset of a reference into a section (a string literal),
# the number of a local symbol or section a build generates (.L___asan_gen_.N under ASan, .rodata..str.N, .LN). The
# relocations are: the symbols a body calls. The count of members compared is printed and must not be zero, or the
# check compared nothing; the plain, asan, tsan and coverage modes are each held so, under g++ and clang++.
objdump_bin="${OBJDUMP:-objdump}"
member_bodies() { # object -> "symbol<TAB>line" for every line of every member of RespParser it defines
    "$objdump_bin" -dr --no-show-raw-insn "$1" \
        | sed -E -e 's/^[[:space:]]*[0-9a-f]+:[[:space:]]*//' -e 's/[[:space:]]+#.*$//' -e 's/ <[^>]*>$//' \
                 -e 's/(\.[A-Za-z0-9_.]+)[+-]0x[0-9a-f]+/\1/g' -e 's/(\.[A-Za-z_][A-Za-z0-9_]*[._])[0-9]+/\1N/g' \
        | awk '/^[0-9a-f]+ <.*>:$/ { name = $2; sub(/^</, "", name); sub(/>:$/, "", name)
                                      member = name ~ /^_ZNK?2qb5redis6parser10RespParser/; next }
               /^$/ { member = 0; next }
               member { gsub(/\t/, " "); print name "\t" $0 }'
}
shared_members=0
for role in main helper; do
    member_bodies "$build_dir/parser-$role-20.o" > "$build_dir/members-$role-20.txt"
    member_bodies "$build_dir/parser-$role-23.o" > "$build_dir/members-$role-23.txt"
    verdict="$(awk -F '\t' 'FNR == NR { a[$1] = a[$1] "\n" $2; next } { b[$1] = b[$1] "\n" $2 }
                            END { for (s in a) if (s in b) { n++; if (a[s] != b[s]) print "two bodies " s }
                                  print "shared " n + 0 }' \
                   "$build_dir/members-$role-20.txt" "$build_dir/members-$role-23.txt")"
    if grep -q '^two bodies ' <<< "$verdict"; then
        grep '^two bodies ' <<< "$verdict" | sed 's/^two bodies /one name, two bodies (C++20, C++23): /' >&2
        echo "each such member of RespParser needs a template discriminator" >&2
        exit 1
    fi
    shared_members=$((shared_members + $(sed -n 's/^shared //p' <<< "$verdict")))
done
if [[ "$shared_members" -eq 0 ]]; then
    echo "no member of RespParser is defined by both language modes' objects: the check compared nothing" >&2
    exit 1
fi
echo "parser members one name in both language modes: $shared_members, each one body"

for main_std in 20 23; do
    for helper_std in 20 23; do
        for order in main-first helper-first; do
            binary="$build_dir/parser-$main_std-$helper_std-$order"
            if [[ "$order" == main-first ]]; then
                objects=("$build_dir/parser-main-$main_std.o" "$build_dir/parser-helper-$helper_std.o")
            else
                objects=("$build_dir/parser-helper-$helper_std.o" "$build_dir/parser-main-$main_std.o")
            fi
            "$cxx" -std="c++$main_std" "${extra[@]}" "${objects[@]}" "$build_dir/libqb-20.a" -o "$binary"
            echo "parser main C++$main_std + helper C++$helper_std ($order)"
            "$binary"
        done
    done
done

for archive_std in 20 23; do
    for consumer_std in 20 23; do
        binary="$build_dir/consumer-$consumer_std-archive-$archive_std"
        "$cxx" -std="c++$consumer_std" -O1 -g "${extra[@]}" "${defines[@]}" "${includes[@]}" \
            "$module_dir/tests/abi/expected-cross-standard.cpp" \
            "$build_dir/libredis-$archive_std.a" "$build_dir/libqb-$archive_std.a" -o "$binary"
        echo "archive C++$archive_std -> consumer C++$consumer_std"
        output="$("$binary")"
        echo "$output"
        expected_selector=0
        if [[ "$consumer_std" == 23 ]]; then expected_selector=1; fi
        if [[ "${QB_EXPECTED_ABI_REQUIRE_SPLIT:-0}" == 1 && "$output" != *"selector=$expected_selector"* ]]; then
            echo "expected C++$consumer_std to select expected implementation $expected_selector" >&2
            exit 1
        fi
    done
done
