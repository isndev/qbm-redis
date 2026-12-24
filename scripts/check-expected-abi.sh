#!/usr/bin/env bash
# Build the actual compiled Redis extractor TU and qb ABI object as C++20/23
# archives, then link a separately compiled consumer in all four combinations.
# Before that, compare every function of the parser's headers between the two
# language modes: one name must be one body. That comparison reads ELF symbol
# names and objects only; where the compiler makes none (macOS, Windows) the
# check says so and fails, having compared nothing.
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

# A third object a language mode, compared and never linked: every function of the parser's headers that is no template
# is in it, called or not. GCC and Clang each have their option for that, and Clang's holds at -O0 alone. A function
# marked always_inline leaves no code of its own under Clang, so the mark is taken off there.
#
# parser_floor: how many functions the comparison below reads, at least. Measured: 316 under Clang 22 and 381 under
# g++ 14 (which keeps a constructor under two names), on x86-64 as on arm64, and there under asan, tsan and coverage
# too. What the floor lets go is less than the smallest of the parser's four headers holds, some forty: a run that lost
# one header fails. Only a change that takes functions out of the headers may lower it.
case "$("$cxx" -dM -E -x c++ /dev/null)" in
    *__clang__*) emit_all=-femit-all-decls parser_floor=300 ;;
    *) emit_all=-fkeep-inline-functions parser_floor=360 ;;
esac
for std in 20 23; do
    "$cxx" -std="c++$std" -O0 -g "$emit_all" -Dalways_inline=noinline "${extra[@]}" "${defines[@]}" "${includes[@]}" \
        -DQB_EXPECTED_ABI_PARSER_EVERY=1 -c "$module_dir/tests/abi/parser-cross-standard.cpp" \
        -o "$build_dir/parser-every-$std.o"
done

# The links below run whichever weak copy the linker kept, so they prove nothing about a function whose body depends on
# the language mode but whose name does not -- a helper that lost its template discriminator: both modes' objects define
# one symbol, and every caller runs the body of one mode. Each function of qb::redis that the C++20 and the C++23 object
# both define must have one body there: the same instructions calling the same symbols (at -O0, nothing inlined). What
# each object numbers or places itself is not compared: where a target not yet relocated lands (the disassembler's
# <symbol+offset> and # comments), the offset of a reference into a section (a string literal), the number of a local
# symbol or section a build generates (.L___asan_gen_.N under ASan, .rodata..str.N, .LN). The relocations are: the
# symbols a body calls.
#
# What is compared: every function of the parser's headers that is no template, public or private, member or free,
# called or not; and the instances of the function templates, each of which must have one (a template has no code until
# it is instantiated: tests/abi/parser-cross-standard.cpp does it for those the parser itself does not reach).
# What is not: a defaulted member that nothing uses and a consteval function, which have no code; the members of a class
# template that nothing uses; the other instances of a template; data and the layout of a class, but through the
# functions that use them; the module's other headers.
#
# The unit defines two controls that nobody calls, a free function and a member, each with one name and two bodies. The
# comparison must refuse those two and no other, so a compiler that emits less or a disassembler read wrong is a
# failure. It reads ELF objects, through objdump. The plain, asan, tsan and coverage modes are each held so, under
# g++ and clang++.
objdump_bin="${OBJDUMP:-objdump}"
controls=(_ZN2qb5redis6parser20abi_control_functionEv _ZNK2qb5redis6parser10AbiControl6memberEv)

if [[ "$(head -c 4 "$build_dir/parser-every-20.o" | od -An -tx1 | tr -d ' \n')" != 7f454c46 ]]; then
    echo "$cxx makes no ELF object here: the comparison of the parser's functions reads ELF names only (a Mach-O or" \
        "COFF object spells and holds them otherwise), so nothing was compared. Run this check on Linux." >&2
    exit 1
fi

functions_of() { # object -> "symbol<TAB>section<TAB>address" of every function of qb::redis it defines
    "$objdump_bin" -t "$1" | awk '
        substr($0, 18, 7) ~ /F/ {
            name = $NF
            split(substr($0, 26), field, /[ \t]+/)
            address = $1
            sub(/^0+/, "", address)
            if (field[1] != "*UND*" && name ~ /^_ZZ*N[rVKROH]*2qb5redis/) print name "\t" field[1] "\t" address
        }' | sort
}

bodies_of() { # object, its functions -> "symbol<TAB>line" for every line of every function, under each of its names
    local only=() section
    while IFS= read -r section; do only+=(-j "$section"); done < <(cut -f 2 "$2" | sort -u)
    # Section by section: objdump takes minutes over the whole object.
    "$objdump_bin" -dr --no-show-raw-insn "${only[@]}" "$1" \
        | sed -E -e '/^Disassembly of section /b' -e '/^[0-9a-f]+ <.*>:$/b' \
                 -e 's/^[[:space:]]*[0-9a-f]+:[[:space:]]*//' -e 's,[[:space:]]+(#[[:space:]]|//).*$,,' -e 's/ <[^>]*>$//' \
                 -e 's/(\.[A-Za-z0-9_.]+)[+-]0x[0-9a-f]+/\1/g' -e 's/(\.[A-Za-z_][A-Za-z0-9_]*[._])[0-9]+/\1N/g' \
        | awk -v functions="$2" '
            BEGIN { while ((getline row < functions) > 0) {
                        split(row, f, "\t"); at = f[2] "\t" f[3]; names[at] = names[at] f[1] "\n" } }
            /^Disassembly of section / { section = $4; sub(/:$/, "", section); at = ""; next }
            /^[0-9a-f]+ <.*>:$/ { address = $1; sub(/^0+/, "", address); at = section "\t" address; next }
            /^$/ { at = ""; next }
            at in names { gsub(/\t/, " "); body[at] = body[at] $0 "\n" }
            END { for (at in names) {
                      n = split(names[at], name, "\n"); m = split(body[at], line, "\n")
                      for (i = 1; i < n; i++) {
                          if (m < 2) print name[i] "\tno body read"
                          for (k = 1; k < m; k++) print name[i] "\t" line[k]
                      } } }'
}

# The function templates the parser's headers define, read in the preprocessed text (no comment, one language mode), a
# "header<TAB>name" line for each: `template <...>` or a parameter declared `auto`. What it cannot name is printed as it
# stands, and has no instance.
templates_of() { # language mode
    "$cxx" -std="c++$1" -E "${defines[@]}" "${includes[@]}" "$module_dir/tests/abi/parser-cross-standard.cpp" \
        | awk -v headers="$module_dir/src/" -v unnamed="<not read: an operator or a variable>" '
            function past(s, opening, closing,    i, c, depth) { # what follows the group that opens s
                for (i = 1; i <= length(s); i++) {
                    c = substr(s, i, 1)
                    if (c == opening) depth++
                    else if (c == closing && --depth == 0) return substr(s, i + 1)
                }
                return ""
            }
            function name_before(s,    i) { # the identifier that ends s
                sub(/[ \t]+$/, "", s)
                for (i = length(s); i > 0 && substr(s, i, 1) ~ /[A-Za-z0-9_]/; i--) continue
                return substr(s, i + 1)
            }
            function template_name(s,    name) { # of the definition that opens s, "" for none
                if (s ~ /^[ \t]*(using|concept|template)[^A-Za-z0-9_]/) return ""
                if (s ~ /^[ \t]*(class|struct|union)[^A-Za-z0-9_]/) {
                    if (match(s, /[;{]/) && substr(s, RSTART, 1) == ";") return ""
                    s = substr(s, 1, RSTART - 1)
                    sub(/[^:]:[^:].*$/, "", s)
                    sub(/[ \t]final[ \t]*$/, "", s)
                    return name_before(s)
                }
                while (match(s, /[;{(]/)) {
                    if (substr(s, RSTART, 1) == ";") return ""
                    if (substr(s, RSTART, 1) == "{") break
                    name = name_before(substr(s, 1, RSTART - 1))
                    s = past(substr(s, RSTART), "(", ")")
                    if (name !~ /^(__attribute__|__declspec|alignas|decltype|explicit|noexcept|requires)$/) {
                        while (match(s, /[;{(]/) && substr(s, RSTART, 1) == "(") s = past(substr(s, RSTART), "(", ")")
                        return substr(s, RSTART, 1) == ";" ? "" : (name == "" ? unnamed : name)
                    }
                }
                return unnamed
            }
            /^# [0-9]+ "/ { header = $0; sub(/^[^"]*"/, "", header); sub(/".*$/, "", header)
                            reading = index(header, headers) == 1; header = substr(header, length(headers) + 1); next }
            reading { while (match($0, /"([^"\\]|\\.)*"|\047([^\047\\]|\\.)\047/))
                          $0 = substr($0, 1, RSTART - 1) " 0 " substr($0, RSTART + RLENGTH)
                      text[header] = text[header] " " $0 }
            END { for (header in text) {
                      rest = text[header]
                      while (match(rest, /[^A-Za-z0-9_]template[ \t]*</)) {
                          rest = substr(rest, RSTART + RLENGTH - 1)
                          whole = rest ~ /^<[ \t]*>/
                          rest = past(rest, "<", ">")
                          if (!whole && (name = template_name(rest)) != "") print header "\t" name
                      }
                      parts = split(text[header], part, "(")
                      for (i = 2; i <= parts; i++) {
                          inside = part[i]
                          sub(/\).*$/, "", inside)
                          if (inside !~ /(^|[^A-Za-z0-9_])auto([^A-Za-z0-9_]|$)/ || part[i - 1] ~ /\][ \t]*$/) continue
                          name = name_before(part[i - 1])
                          if (name !~ /^(for|if|while|switch|decltype)$/) print header "\t" (name == "" ? unnamed : name)
                      }
                  } }' | sort
}

instances_of() { # functions -> "scope<TAB>name" of every function template, or class template, with an instance there
    awk -F '\t' '
        /^_ZN/ {
            rest = $1
            sub(/^_ZN[rVKROH]*/, "", rest)
            scope = name = ""
            while (match(rest, /^[0-9]+/)) {
                scope = scope "::" name
                size = substr(rest, 1, RLENGTH) + 0
                name = substr(rest, RLENGTH + 1, size)
                rest = substr(rest, RLENGTH + size + 1)
                if (rest ~ /^(C[1-9])?I/) { print scope "\t" name; next }
            }
        }' "$1" | sort -u
}

for std in 20 23; do
    functions_of "$build_dir/parser-every-$std.o" > "$build_dir/functions-$std.txt"
    if [[ ! -s "$build_dir/functions-$std.txt" ]]; then
        echo "the C++$std object defines no function of qb::redis that this check reads: it compared nothing" >&2
        exit 1
    fi
    bodies_of "$build_dir/parser-every-$std.o" "$build_dir/functions-$std.txt" > "$build_dir/bodies-$std.txt"
    templates_of "$std" > "$build_dir/templates-$std.txt"
    instances_of "$build_dir/functions-$std.txt" > "$build_dir/instances-$std.txt"
    # A definition needs an instance of its own: at least as many scopes hold an instance of a name as definitions carry
    # it, so two templates of one name in one scope, which cannot be told apart here, are refused. An instance of a name
    # that was not read in the headers is a reading that misses templates.
    unread="$(awk -F '\t' -v std="$std" '
        pass == 1 { defined[$2]++; where[$2] = where[$2] " " $1; next }
        { seen[$2]++ }
        END { for (name in defined) if (seen[name] < defined[name])
                  print "C++" std ": " defined[name] " template(s) named " name ", in" where[name] ", instances in " \
                        seen[name] + 0 " scope(s): the unit must instantiate each, and each needs a name of its own in its scope"
              for (name in seen) if (!(name in defined))
                  print "C++" std ": " name " has an instance, and no template of that name was read in the headers" }' \
        pass=1 "$build_dir/templates-$std.txt" pass=2 "$build_dir/instances-$std.txt" | sort)"
    if grep 'no body read$' "$build_dir/bodies-$std.txt" >&2 || [[ -n "$unread" ]]; then
        [[ -z "$unread" ]] || printf '%s\n' "$unread" >&2
        echo "what tests/abi/parser-cross-standard.cpp leaves without a body in the C++$std object is not compared" >&2
        exit 1
    fi
done
verdict="$(awk -F '\t' 'pass == 1 { a[$1] = a[$1] "\n" $2; next } { b[$1] = b[$1] "\n" $2 }
                        END { for (s in a) if (s in b) { n++; if (a[s] != b[s]) print "two bodies " s }
                              print "shared " n + 0 }' \
               pass=1 "$build_dir/bodies-20.txt" pass=2 "$build_dir/bodies-23.txt")"
for control in "${controls[@]}"; do
    if ! grep -qxF "two bodies $control" <<< "$verdict"; then
        echo "the control $control has two bodies and was not told so: $cxx $emit_all leaves out a function that nobody" \
            "calls, or this check no longer reads a body" >&2
        exit 1
    fi
    verdict="$(grep -vxF "two bodies $control" <<< "$verdict")"
done
if grep -q '^two bodies ' <<< "$verdict"; then
    grep '^two bodies ' <<< "$verdict" | sed 's/^two bodies /one name, two bodies (C++20, C++23): /' | sort >&2
    echo "each such function of the parser's headers needs a template discriminator" >&2
    exit 1
fi
shared=$(($(sed -n 's/^shared //p' <<< "$verdict") - ${#controls[@]}))
if [[ "$shared" -lt "$parser_floor" ]]; then
    echo "$shared function(s) of the parser's headers are defined by both language modes' objects, at least $parser_floor" \
        "expected under $cxx: the check no longer compares what it did" >&2
    exit 1
fi
echo "parser functions one name in both language modes: $shared (at least $parser_floor), each one body (every function" \
    "that is no template, and an instance of each of $(wc -l < "$build_dir/templates-23.txt" | tr -d ' ') function templates)"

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
