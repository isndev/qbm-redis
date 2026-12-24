#!/usr/bin/env bash
# Build the actual compiled Redis extractor TU and qb ABI object as C++20/23
# archives, then link a separately compiled consumer in all four combinations.
# Before that, compare every function of the parser's headers between the two
# language modes: one name must be one body. That comparison reads ELF symbol
# names and objects only; where the compiler makes none (macOS, Windows) the
# check says so and fails, having compared nothing.
#
# Each rule of the comparison (hold_...) has its controls, which run with it: the
# rule is handed a copy of what this run read, one thing changed in it, and must
# refuse it by name, or take it where the change is a legal one.
set -euo pipefail
export LC_ALL=C # the words objdump prints and the order sort gives are read below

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

# control <refused|taken> <words> <what it is> <rule> <its arguments>: runs a rule over a plant. It must answer 1 and say
# <words>, or answer 0. Any other end -- a program that is not there, a script awk does not read -- is no answer.
controls_answered=0
control() {
    local want="$1" words="$2" what="$3" said status=0
    shift 3
    said="$("$@" 2>&1)" || status=$?
    if [[ "$want" == refused && "$status" == 1 && "$said" == *"$words"* ]] || [[ "$want" == taken && "$status" == 0 ]]; then
        controls_answered=$((controls_answered + 1))
        return 0
    fi
    echo "$0: a control of $1 was to be $want and was not: $what (status $status, said: ${said:0:400})" >&2
    exit 1
}
landed() { # plant, what it was made from, what was planted
    if ! cmp -s "$1" "$2"; then return 0; fi
    echo "$0: a control's plant changed nothing in $2: ${3:-}" >&2
    exit 1
}
says_and_breaks() { echo said; return 2; }
for wrong in "refused said true" "refused said false" "taken said false" "refused said no-such-program" \
    "refused said says_and_breaks" "taken said says_and_breaks"; do
    read -r want words rule <<< "$wrong"
    if (control "$want" "$words" "" "$rule") 2>/dev/null; then
        echo "$0: a control answers for a rule that does not: $wrong" >&2
        exit 1
    fi
done
if (landed "$0" "$0") 2>/dev/null; then
    echo "$0: a plant that changes nothing is taken for one" >&2
    exit 1
fi

# The headers are compiled one way here, the version of qb and the language mode aside: what another macro selects is in
# no object, and would go uncompared without a word. So a conditional is refused, however it is spelled: the reading is the
# preprocessor's, line continuations first, then comments, and no directive in a string. Two are let through: the include
# guard, a header's first directive; and `#if __cplusplus <operator> <number>`, with its #else, on which the two language
# modes disagree -- each of its halves is then in one object. Not inside another one, and with no #elif: a part of it would
# be in neither.
declare -a cplusplus=()
for std in 20 23; do
    cplusplus+=("$("$cxx" -std="c++$std" -dM -E -x c++ /dev/null | sed -n 's/^#define __cplusplus \([0-9]*\)L$/\1/p')")
done
hold_headers() { # headers
    awk -v mode20="${cplusplus[0]}" -v mode23="${cplusplus[1]}" '
        function add(text) { # to the logical line, which `at` says where it starts
            if (line !~ /[^ \t\r\v\f]/ && text ~ /[^ \t\r\v\f]/) at = from
            line = line text
        }
        function says(mode, operator, number) {
            return operator == ">" ? mode > number : operator == ">=" ? mode >= number : operator == "<" ? mode < number \
                : operator == "<=" ? mode <= number : operator == "==" ? mode == number : mode != number
        }
        function refuse(why) { print file ":" at ": " line ": " why; bad = 1 }
        function directive(    name, part) { # the logical line, whole
            gsub(/[ \t\r\v\f]+/, " ", line)
            if (line !~ /^ ?(#|%:)/) return
            sub(/^ ?(#|%:) ?/, "#", line)
            sub(/ $/, "", line)
            name = line
            sub(/^#/, "", name)
            sub(/[^A-Za-z0-9_].*$/, "", name)
            directives++
            if (name == "endif") { if (depth > 0) depth--; return }
            if (name == "else") {
                if (kind[depth] != "mode") refuse("the headers are compiled with one side of it alone")
                return
            }
            if (name ~ /^elif/) { refuse("one side of it is in no object"); return }
            if (name !~ /^if(n?def)?$/) return
            kind[++depth] = "refused"
            if (directives == 1 && line ~ /^#ifndef QBM_REDIS_PARSER(_[A-Z]+)?_H$/) { kind[depth] = "guard"; return }
            if (line !~ /^#if ?__cplusplus ?([<>]=?|[=!]=) ?[0-9]+[Ll]?$/) {
                refuse("no comparison of __cplusplus with a number and nothing else")
                return
            }
            split(line, part, /[<>=!]+/)
            match(line, /[<>=!]+/)
            if (says(mode20 + 0, substr(line, RSTART, RLENGTH), part[2] + 0) == \
                says(mode23 + 0, substr(line, RSTART, RLENGTH), part[2] + 0))
                refuse("C++20 and C++23 answer alike, " mode20 " and " mode23)
            else if (depth > 1 && kind[depth - 1] != "guard") refuse("inside another")
            else kind[depth] = "mode"
        }
        function whole() { directive(); line = "" }
        function start() { file = FILENAME; line = held = inside = ""; depth = directives = from = 0 }
        FNR == 1 { if (file != "") whole(); start(); files++ }
        {
            text = $0
            if (inside == "raw") { # its end is looked for as it stands: nothing in it is a continuation or a comment
                if (!(i = index(text, closing))) next
                text = substr(text, i + length(closing))
                inside = ""
            }
            if (held == "") from = FNR
            if (text ~ /\\[ \t\r\v\f]*$/) { sub(/\\[ \t\r\v\f]*$/, "", text); held = held text; if (held == "") held = " "; next }
            text = held text
            held = ""
            while (text != "") {
                if (inside == "comment") {
                    if (!(i = index(text, "*/"))) break
                    text = substr(text, i + 2)
                    add(" ")
                    inside = ""
                    continue
                }
                if (!match(text, /\/\*|\/\/|"|\047/)) { add(text); break }
                add(substr(text, 1, RSTART - 1))
                opens = substr(text, RSTART, 2)
                text = substr(text, RSTART)
                if (opens == "//") break
                if (opens == "/*") { inside = "comment"; text = substr(text, 3); continue }
                quote = substr(opens, 1, 1)
                text = substr(text, 2)
                if (quote == "\"" && line ~ /(^|[^A-Za-z0-9_])(u8|u|U|L)?R$/ && match(text, /^[^ ()\\\t]*\(/)) {
                    closing = ")" substr(text, 1, RLENGTH - 1) "\""
                    text = substr(text, RLENGTH + 1)
                    add("0")
                    if (i = index(text, closing)) { text = substr(text, i + length(closing)); continue }
                    inside = "raw"
                    break
                }
                if (quote == "\047" && line ~ /(^|[^A-Za-z0-9_])[0-9][A-Za-z0-9_.\047]*$/) { add(quote); continue } # 1 000
                if (quote == "\"" ? match(text, /^([^"\\]|\\.)*"/) : match(text, /^([^\047\\]|\\.)*\047/)) {
                    add("0")
                    text = substr(text, RLENGTH + 1)
                    continue
                }
                add(text) # not closed on its line: no literal, and the compiler reads it to its end the same
                break
            }
            if (inside == "") whole()
        }
        END { if (file != "") whole(); exit files < 1 ? 2 : bad }' "$@"
}
hold_every_header() {
    local headers=()
    while IFS= read -r -d '' header; do headers+=("$header"); done \
        < <(find "$1/src/qbm/redis/parser.h" "$1/src/qbm/redis/parser" -type f -print0)
    hold_headers "${headers[@]}"
}
if ! hold_every_header "$module_dir" >&2; then
    echo "a conditional in the parser's headers: this check compiles them one way, with none of qb's feature macros, and" \
        "what the line leaves out is not compared. Keep the selection out of these headers, or compile the compared" \
        "objects once each way in $0 and let the line through there" >&2
    exit 1
fi

header="$module_dir/src/qbm/redis/parser/buffer.h"
planted="$build_dir/planted.h"
plant_header() { # text: into a copy of a header of the parser's, before the #endif of its guard
    { sed '$d' "$header"; printf '%s\n' "$1"; tail -n 1 "$header"; } > "$planted"
    landed "$planted" "$header"
}
body=$'inline int\nchosen() {\n    return 3;\n}\n'
for spelled in '#ifdef QB_HAS_SSL' '#ifndef NDEBUG' '#if QB_HAS_SSL' '#if defined QB_HAS_SSL' '  #  if defined(QB_HAS_SSL)' \
    '#if __cplusplus >= 202002L && defined(QB_HAS_SSL)' '#if defined(QB_HAS_SSL) && __cplusplus > 202002L' \
    '#if __cplusplus > QB_HAS_SSL' '#if !(__cplusplus > 202002L)' '#if __cplusplus' \
    '#if __cplusplus > 202302L' '#if __cplusplus >= 202002L' '#ifdef __cplusplus' \
    '#ifndef QBM_REDIS_PARSER_OTHER_H' '#if __has_include(<openssl/ssl.h>)' \
    '/**/ #ifdef QB_HAS_SSL' '/* a */ /* b */#ifdef QB_HAS_SSL' $'/* a\n*/ #ifdef QB_HAS_SSL' '#/**/ifdef QB_HAS_SSL' \
    '#ifdef/**/QB_HAS_SSL' $'#ifdef /* a\n*/ QB_HAS_SSL' $'#\\\nifdef QB_HAS_SSL' $'#if\\\ndef QB_HAS_SSL' \
    $'\\\n#ifdef QB_HAS_SSL' $'#if\\  \ndef QB_HAS_SSL' $'#if __cplusplus > 202002L \\\n && defined(QB_HAS_SSL)' \
    $'#\\ \nifdef QB_HAS_SSL' $'#if __cplusplus > 202002L /* a\n*/ && defined(QB_HAS_SSL)' \
    $'/\\\n**/ #ifdef QB_HAS_SSL' '%:ifdef QB_HAS_SSL' $'%\\\n:ifdef QB_HAS_SSL' $'\f#ifdef QB_HAS_SSL' \
    $'inline const char *a = "/*"; // "\n#ifdef QB_HAS_SSL' $'inline const char *a = R"x(/* " )" )x";\n#ifdef QB_HAS_SSL' \
    $'inline const char *a = R"(\n/* )";\n#ifdef QB_HAS_SSL' $'inline char a = \'"\', b = \'\\\'\';\n#ifdef QB_HAS_SSL' \
    $'inline int a = 1\'000;\n#ifdef QB_HAS_SSL // \''; do
    plant_header "$spelled"$'\n'"$body#endif"
    control refused "planted.h:" "a conditional in a header: $spelled" hold_headers "$planted"
done
for spelled in '#elif defined(QB_HAS_SSL)' '#elifdef QB_HAS_SSL' '#elifndef QB_HAS_SSL' '#elif __cplusplus <= 202002L' \
    $'#if __cplusplus > 202002L\n#endif' $'#else\n#ifdef QB_HAS_SSL\n#endif'; do
    plant_header $'#if __cplusplus > 202002L\n'"$spelled"$'\n'"$body#endif"
    control refused "planted.h:" "in a conditional on the language mode: $spelled" hold_headers "$planted"
done
plant_header "#else"
control refused "#else: the headers are compiled with one side of it alone" "an #else of the include guard" \
    hold_headers "$planted"
{ printf '#ifdef QB_HAS_SSL\n#endif\n'; cat "$header"; } > "$planted"
control refused "planted.h:1: #ifdef QB_HAS_SSL" "a conditional before the include guard" hold_headers "$planted"
control refused "planted.h:1: #ifdef QB_HAS_SSL" "the same in the second of three headers" \
    hold_headers "$header" "$planted" "$header"
for spelled in $'#if __cplusplus > 202002L\n#else\n#endif' $'#if /* a */ __cplusplus<=202002L // b\n#endif' \
    $'/* a\n#ifdef QB_HAS_SSL\n#endif */' $'// a \\\n#ifdef QB_HAS_SSL' $'inline const char *a = R"x(\n#ifdef QB_HAS_SSL\n)x";' \
    $'#if __cplusplus > 202002L\n#endif\n#if __cplusplus < 202300L\n#endif' \
    $'inline const char *a = "\\""; /* b\n#ifdef QB_HAS_SSL\n#endif */' \
    $'inline int a = \'"\', b = \'\\\'"\'; /* c\n#ifdef QB_HAS_SSL\n#endif */' \
    $'inline int a = 1\'0, b = 2; /*\'\n#ifdef QB_HAS_SSL\n#endif */' \
    $'inline const char *a = "\\\n#ifdef QB_HAS_SSL";' $'#define QB_A(x) #x\n#undef QB_A' $'#pragma once\n#include <vector>'; do
    plant_header "$spelled"$'\n'"$body"
    control taken "" "no conditional on another macro: $spelled" hold_headers "$planted"
done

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
#
# A count says nothing of WHICH functions were read, so the ones that matter are named, and each list is held both
# ways, in each language mode's object: a name that is not read fails, and so does one read that is not named here.
# - expected_users: every function of the parser that calls, takes or returns qb::expected or qb::unexpected -- the two
#   language modes hold two types under these, which is what this check is for;
# - parser_scopes: every class of the parser that has a function of its own, and its namespace `detail`: a reading that
#   loses a class whole fails by its name, however many functions the others hold.
expected_users=(detail::error_without_message make_parse_error make_parse_result parse RespParser::has_complete_value
    RespParser::keep_elements RespParser::keep_entries RespParser::parse RespParser::parse_all RespParser::parse_array
    RespParser::parse_attribute RespParser::parse_big_number RespParser::parse_boolean RespParser::parse_bulk_error
    RespParser::parse_bulk_or_aggregate RespParser::parse_bulk_string RespParser::parse_child RespParser::parse_double
    RespParser::parse_integer RespParser::parse_map RespParser::parse_null RespParser::parse_owed_payload
    RespParser::parse_push RespParser::parse_set RespParser::parse_simple_error RespParser::parse_simple_string
    RespParser::parse_value RespParser::parse_verbatim_string RespParser::resume_held RespParser::resume_value
    RespParser::take_failure RespParser::try_parse_from_view)
parser_scopes=(Array Attribute BigNumber Boolean BulkError BulkString CommandBuilder Double InputBuffer Integer Map Null
    ParseError Push RespParser Serializer Set SimpleError SimpleString Value VerbatimString ViewBuffer detail)
case "$("$cxx" -dM -E -x c++ /dev/null)" in
    *__clang__*) emit_all=-femit-all-decls parser_floor=300 ;;
    *) emit_all=-fkeep-inline-functions parser_floor=360 ;;
esac
for std in 20 23; do
    "$cxx" -std="c++$std" -O0 -g "$emit_all" -Dalways_inline=noinline "${extra[@]}" "${defines[@]}" "${includes[@]}" \
        -DQB_EXPECTED_ABI_PARSER_EVERY=1 -c "$module_dir/tests/abi/parser-cross-standard.cpp" \
        -o "$build_dir/parser-every-$std.o"
    "$cxx" -std="c++$std" -E "${defines[@]}" "${includes[@]}" "$module_dir/tests/abi/parser-cross-standard.cpp" \
        > "$build_dir/preprocessed-$std.txt"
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
# What is compared: every function of qb::redis in the parser's headers that is no template, public or private, member
# or free, called or not; and the instances of the function templates, each of which must have one (a template has no
# code until it is instantiated: tests/abi/parser-cross-standard.cpp does it for those the parser itself does not
# reach). A function of another namespace -- a std::hash of a type of the parser's -- is not compared; it is refused when
# it calls qb::expected or qb::unexpected and both modes give it one name (see mode_blind_of).
# What is not: a defaulted member that nothing uses and a consteval function, which have no code; the members of a class
# template that nothing uses; the other instances of a template; data and the layout of a class -- its members, its size,
# its table of virtual functions --, but through the functions that use them, so a class that holds a qb::expected no
# function here reads passes; the bytes a body loads from a constant, a string's text or a floating-point number; the
# module's other headers.
#
# The unit defines four controls that nobody calls. A free function and a member have one name and two bodies each; a
# third function has the same instructions in both modes and calls another symbol in each. The comparison must refuse those
# three and no other, so a compiler that emits less, or a disassembler read wrong or without the symbols it names, is a
# failure. A function outside qb::redis calls qb::expected under a name that says nothing of it: mode_blind_of must find
# that one and no other. It reads ELF objects, through objdump. The plain, asan, tsan and coverage modes are each held
# so, under g++ and clang++.
objdump_bin="${OBJDUMP:-objdump}"
controls=(_ZN2qb5redis6parser20abi_control_functionEv _ZNK2qb5redis6parser10AbiControl6memberEv
    _ZN2qb5redis6parser18abi_control_callerEv)
blind_control=_Z25abi_control_uses_expectedi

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

mode_blind_of() { # object -> each inline function, of any namespace, that calls qb::expected or qb::unexpected: each
                  # stands in a section of its own, named after it. One whose name holds the type has another name in the
                  # other mode's object, so hold_blind tells the two kinds apart by the names alone
    "$objdump_bin" -r "$1" | awk '
        /^RELOCATION RECORDS FOR / { name = $4; sub(/^\[/, "", name); sub(/\]:$/, "", name)
                                     if (!sub(/^\.text\.(unlikely\.|hot\.|startup\.)?_Z/, "_Z", name)) name = ""; next }
        name != "" && /[0-9](un)?expectedI/ { print name; name = "" }' | sort -u
}

named_in() { # functions, bodies -> "use<TAB>Class::function" of every function of the parser whose name or body holds
             # qb::expected or qb::unexpected, and "scope<TAB>Class" of every class of the parser with a function there
    cat "$1" "$2" | awk -F '\t' '
        $1 !~ /^_ZZ*N[rVKROH]*2qb5redis6parser/ { next }
        {
            rest = $1
            sub(/^_ZZ*N[rVKROH]*2qb5redis6parser/, "", rest)
            path = scope = ""
            for (parts = 0; match(rest, /^[0-9]+/); parts++) {
                size = substr(rest, 1, RLENGTH) + 0
                path = path (parts ? "::" : "") substr(rest, RLENGTH + 1, size)
                if (!parts) scope = path
                rest = substr(rest, RLENGTH + size + 1)
            }
            if (rest ~ /^[a-z][A-Za-z]/) path = path (parts ? "::" : "") "operator"
            if ($0 ~ /[0-9](un)?expectedI/) print "use\t" path
            if (parts && scope != "AbiControl" && (parts > 1 || rest !~ /^[EIB]/)) print "scope\t" scope
        }' | sort -u
}

# The function templates the parser's headers define, read in the preprocessed text (no comment, one language mode), a
# "header<TAB>name" line for each: `template <...>` or a parameter declared `auto`. An operator's name is `operator`. A
# variable template has no code and is left out. What it cannot name is printed with its text, and has no instance.
templates_of() { # preprocessed text
    awk -v headers="$module_dir/src/" -v operators="operator[ \t]*[^A-Za-z0-9_ \t(][^A-Za-z0-9_(]*" '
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
            function unnamed(s) { # what is said of a text no name is read in
                gsub(/[ \t]+/, " ", s)
                return "<not read: `" substr(s, 1, 90) "`>"
            }
            function template_name(s,    name, all) { # of the definition that opens s, "" for none
                all = s
                if (s ~ /^[ \t]*(using|concept|template)[^A-Za-z0-9_]/) return ""
                if (s ~ /^[ \t]*(class|struct|union)[^A-Za-z0-9_]/) {
                    if (match(s, /[;{]/) && substr(s, RSTART, 1) == ";") return ""
                    s = substr(s, 1, RSTART - 1)
                    sub(/[^:]:[^:].*$/, "", s)
                    sub(/[ \t]final[ \t]*$/, "", s)
                    return name_before(s)
                }
                name = match(s, /[;{(]/) ? substr(s, 1, RSTART - 1) : s
                if (name ~ operators "$" || s ~ "^[^;{(]*operator[ \t]*\\([ \t]*\\)") {
                    sub(/^[^;{(]*operator[ \t]*\([ \t]*\)/, "operator", s)
                    s = past(substr(s, index(s, "(")), "(", ")")
                    while (match(s, /[;{(]/) && substr(s, RSTART, 1) == "(") s = past(substr(s, RSTART), "(", ")")
                    return substr(s, RSTART, 1) == ";" ? "" : "operator"
                }
                if (name ~ /=/ || substr(s, RSTART, 1) == "{") return "" # a variable and its value
                while (match(s, /[;{(]/)) {
                    if (substr(s, RSTART, 1) == ";") return ""
                    if (substr(s, RSTART, 1) == "{") break
                    name = name_before(substr(s, 1, RSTART - 1))
                    s = past(substr(s, RSTART), "(", ")")
                    if (name !~ /^(__attribute__|__declspec|alignas|decltype|explicit|noexcept|requires)$/) {
                        while (match(s, /[;{(]/) && substr(s, RSTART, 1) == "(") s = past(substr(s, RSTART), "(", ")")
                        return substr(s, RSTART, 1) == ";" ? "" : (name == "" ? unnamed(all) : name)
                    }
                }
                return unnamed(all)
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
                          if (name !~ /^(for|if|while|switch|decltype)$/) print header "\t" (name == "" ? unnamed(part[i - 1] "(" part[i]) : name)
                      }
                  } }' "$1" | sort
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
                if (rest ~ /^[a-z][a-zA-Z]I/) { print scope "::" name "\toperator"; next }
            }
        }' "$1" | sort -u
}

# A definition needs an instance of its own: at least as many scopes hold an instance of a name as definitions carry it,
# so two templates of one name in one scope, which cannot be told apart here, are refused. An instance of a name that was
# not read in the headers is a reading that misses templates.
hold_templates() { # language mode, templates, instances, bodies
    awk -F '\t' -v std="$1" '
        pass == 1 { defined[$2]++; where[$2] = where[$2] " " $1; next }
        pass == 2 { seen[$2]++; next }
        $2 == "no body read" { print "C++" std ": " $1 ": no body read"; bad = 1 }
        END { for (name in defined) if (seen[name] < defined[name]) { bad = 1
                  print "C++" std ": " defined[name] " template(s) named " name ", in" where[name] ", instances in " \
                        seen[name] + 0 " scope(s): the unit must instantiate each, and each needs a name of its own in its scope" }
              for (name in seen) if (!(name in defined)) { bad = 1
                  print "C++" std ": " name " has an instance, and no template of that name was read in the headers" }
              exit bad }' pass=1 "$2" pass=2 "$3" pass=3 "$4"
}

{ printf 'use\t%s\n' "${expected_users[@]}"; printf 'scope\t%s\n' "${parser_scopes[@]}"; } > "$build_dir/named.txt"
hold_named() { # language mode, functions, bodies
    named_in "$2" "$3" | awk -F '\t' -v std="$1" '
        pass == 1 { wanted[$0]; next }
        { read_there[$0] }
        END { for (row in wanted) if (!(row in read_there)) { split(row, f, "\t"); bad = 1
                  print "C++" std ": " (f[1] == "use" ? f[2] " uses expected (expected_users)" \
                      : "class or namespace " f[2] " (parser_scopes)") ", and no such function is among those read" }
              for (row in read_there) if (!(row in wanted)) { split(row, f, "\t"); bad = 1
                  print "C++" std ": " f[2] (f[1] == "use" ? " uses expected and is not named in expected_users" \
                      : " has functions and is not named in parser_scopes") }
              exit bad }' pass=1 "$build_dir/named.txt" pass=2 -
}

hold_blind() { # what mode_blind_of reads in the C++20 object, in the C++23 object
    awk -v control="$blind_control" '
        pass == 1 { there[$0]; next }
        !($0 in there) { next }
        $0 == control { found = 1; next }
        { print "calls expected, under one name in both language modes: " $0; bad = 1 }
        END { if (!found) print control ", a control, calls expected outside qb::redis under one name, and was not found:" \
                                " nothing is known of the others"
              exit bad || !found }' pass=1 "$1" pass=2 "$2"
}

# Each function both objects define has one body there, but the controls, which have two; the third's are alike once the
# symbols they call are taken off. Prints how many functions it compared, the controls and what they call aside.
hold_bodies() { # C++20 bodies, C++23 bodies, floor
    awk -F '\t' -v floor="$3" -v controls="${controls[*]}" '
        pass == 1 { a[$1] = a[$1] "\n" $2; if ($2 !~ /^R_/) x[$1] = x[$1] "\n" $2; next }
        { b[$1] = b[$1] "\n" $2; if ($2 !~ /^R_/) y[$1] = y[$1] "\n" $2 }
        END { n = split(controls, control, " ")
              for (i = 1; i <= n; i++) {
                  is_control[control[i]]
                  if (!(control[i] in a) || !(control[i] in b) || a[control[i]] == b[control[i]]) { bad = 1
                      print "the control " control[i] " has two bodies and was not told so: the compiler left out a function that" \
                            " nobody calls, or this check no longer reads a body" }
              }
              if (x[control[n]] != y[control[n]]) { bad = 1
                  print "the bodies of " control[n] " differ by more than the symbol they call: it is no control of that" }
              for (s in a) if ((s in b) && !(s in is_control)) {
                  if (s !~ /[0-9]abi_control_/) shared++
                  if (a[s] != b[s]) { print "one name, two bodies (C++20, C++23): " s; bad = 1 }
              }
              if (!bad && shared < floor) { bad = 1
                  print shared + 0 " function(s) of the parser\047s headers are defined by both language modes\047 objects, at" \
                        " least " floor " expected" }
              if (!bad) print shared
              exit bad }' pass=1 "$1" pass=2 "$2"
}

at() { printf '%s/%s' "$build_dir" "$1"; }
for std in 20 23; do
    functions_of "$build_dir/parser-every-$std.o" > "$(at "functions-$std.txt")"
    if [[ ! -s "$(at "functions-$std.txt")" ]]; then
        echo "the C++$std object defines no function of qb::redis that this check reads: it compared nothing" >&2
        exit 1
    fi
    bodies_of "$build_dir/parser-every-$std.o" "$(at "functions-$std.txt")" > "$(at "bodies-$std.txt")"
    templates_of "$(at "preprocessed-$std.txt")" > "$(at "templates-$std.txt")"
    instances_of "$(at "functions-$std.txt")" > "$(at "instances-$std.txt")"
    mode_blind_of "$build_dir/parser-every-$std.o" > "$(at "blind-$std.txt")"
    if ! hold_named "$std" "$(at "functions-$std.txt")" "$(at "bodies-$std.txt")" >&2; then
        echo "the functions this check exists for are named in $0, both ways: one that is named and not read is not" \
            "compared; one that is new is added there, one that left the headers is taken out" >&2
        exit 1
    fi
    if ! hold_templates "$std" "$(at "templates-$std.txt")" "$(at "instances-$std.txt")" "$(at "bodies-$std.txt")" >&2; then
        echo "what tests/abi/parser-cross-standard.cpp leaves without a body in the C++$std object is not compared" >&2
        exit 1
    fi
done
if ! hold_blind "$(at blind-20.txt)" "$(at blind-23.txt)" >&2; then
    echo "each such function has two bodies under one name: it needs a template discriminator" >&2
    exit 1
fi
if ! shared="$(hold_bodies "$(at bodies-20.txt)" "$(at bodies-23.txt)" "$parser_floor")"; then
    printf '%s\n' "$shared" >&2
    echo "under $cxx $emit_all. A function with one name and two bodies needs a template discriminator. The floor is" \
        "parser_floor in $0; only a change that takes functions out of the headers lowers it, to the count of that change" >&2
    exit 1
fi

# The controls of the four rules above, on what this run read: a copy of it, one thing changed.
without() { # expression, file, copy: the file but the rows whose symbol the expression matches
    awk -F '\t' -v lost="$1" '$1 !~ lost' "$2" > "$(at "$3")"
    landed "$(at "$3")" "$2"
}
with() { # row, file, copy: the file and a row more
    { cat "$2"; printf '%s\n' "$1"; } > "$(at "$3")"
    landed "$(at "$3")" "$2"
}
named_without() { # expression, words
    without "$1" "$(at functions-23.txt)" planted-functions.txt
    without "$1" "$(at bodies-23.txt)" planted-bodies.txt
    control refused "$2" "a reading that loses $1" hold_named 23 "$(at planted-functions.txt)" "$(at planted-bodies.txt)"
}
named_without 'RespParser12take_failure' 'RespParser::take_failure uses expected (expected_users), and no such function'
named_without 'parser3Map' 'class or namespace Map (parser_scopes), and no such function'
new=_ZN2qb5redis6parser10quick_lookEi
with "$new"$'\t.text\t0' "$(at functions-23.txt)" planted-functions.txt
with "$new"$'\tR_X86_64_PLT32 _ZNK2qb8expectedIiE9has_valueEv' "$(at bodies-23.txt)" planted-bodies.txt
control refused "quick_look uses expected and is not named in expected_users" "a new function that uses expected" \
    hold_named 23 "$(at planted-functions.txt)" "$(at planted-bodies.txt)"
control taken "" "a new function that does not" hold_named 23 "$(at planted-functions.txt)" "$(at bodies-23.txt)"
with $'_ZN2qb5redis6parser5Tally3addEv\t.text\t0' "$(at functions-23.txt)" planted-functions.txt
control refused "Tally has functions and is not named in parser_scopes" "a new class" \
    hold_named 23 "$(at planted-functions.txt)" "$(at bodies-23.txt)"

plant_template() { # text, the header it stands in: read as the headers are, beside what this run read of them
    printf '# 1 "%s"\n%s\n' "${2:-$module_dir/src/qbm/redis/parser/parser.h}" "$1" > "$(at planted-text.txt)"
    { cat "$(at templates-23.txt)"; templates_of "$(at planted-text.txt)"; } > "$(at planted-templates.txt)"
}
held_templates=(hold_templates 23 "$(at planted-templates.txt)" "$(at instances-23.txt)" "$(at bodies-23.txt)")
while IFS='|' read -r words text; do
    plant_template "$text"
    landed "$(at planted-templates.txt)" "$(at templates-23.txt)" "$text"
    control refused "$words" "a template with no instance: $text" "${held_templates[@]}"
done <<'PLANTS'
1 template(s) named never, in qbm/redis/parser/parser.h, instances in 0 scope(s)|  template <class T> int never(T) { return 3; }
1 template(s) named never,|  template <class T> requires (sizeof(T) > 1) [[nodiscard]] int never(T) noexcept(false) { return 3; }
1 template(s) named never,|  inline int never(auto a) { return 3; }
1 template(s) named Answer,|  template <class T> struct Answer final : Base<T> { T held; };
1 template(s) named operator,|  template <class T> bool operator<<(Null const &, T) { return true; }
1 template(s) named operator,|  template <class T> int operator()(T) const { return 3; }
<not read: ` inline bool operator|  inline bool operator%(Null const &, auto) { return true; }
2 template(s) named serialize_command,|  template <class T> int serialize_command(T *) { return 3; }
PLANTS
while IFS= read -r text; do
    plant_template "$text"
    control taken "" "no template that needs an instance: $text" "${held_templates[@]}"
done <<'PLANTS'
  template <class T> int never(T);
  template <> int never<int>(int) { return 3; }
  template <class T> inline constexpr bool always = true;
  template <class T> inline const std::string text_v{"a"};
  template <class T> using alias = Array<T>;
  template <class T> concept always = true;
  template <class T> struct Answer;
  inline const char *text() { return "template <class T> int never(T) { return 3; }"; }
  inline int sum(int n) { auto add = [](auto a) { return a; }; return add(n); }
PLANTS
plant_template '  template <class T> int never(T) { return 3; }' /usr/include/other.h
control taken "" "a template of another header" "${held_templates[@]}"
with $'::parser\tother' "$(at instances-23.txt)" planted-instances.txt
control refused "other has an instance, and no template of that name was read" "a template the reading misses" \
    hold_templates 23 "$(at templates-23.txt)" "$(at planted-instances.txt)" "$(at bodies-23.txt)"
with "$new"$'\tno body read' "$(at bodies-23.txt)" planted-bodies.txt
control refused "$new: no body read" "a function whose body is not read" \
    hold_templates 23 "$(at templates-23.txt)" "$(at instances-23.txt)" "$(at planted-bodies.txt)"

with _Z10quick_looki "$(at blind-20.txt)" planted-blind-20.txt
with _Z10quick_looki "$(at blind-23.txt)" planted-blind-23.txt
control refused "both language modes: _Z10quick_looki" "a function of another namespace that calls expected" \
    hold_blind "$(at planted-blind-20.txt)" "$(at planted-blind-23.txt)"
control taken "" "one the C++23 object alone defines" hold_blind "$(at blind-20.txt)" "$(at planted-blind-23.txt)"
without "$blind_control" "$(at blind-23.txt)" planted-blind-23.txt
control refused "$blind_control, a control" "a reading that does not find the control" \
    hold_blind "$(at blind-20.txt)" "$(at planted-blind-23.txt)"

# One function of the parser's, given another last line in the C++23 object; then as many functions lost there as leave
# the floor, and one more.
one="$(awk -F '\t' 'FNR == NR { there[$1]; next }
                    ($1 in there) && $1 !~ /abi_control|AbiControl/ && (one == "" || $1 < one) { one = $1 }
                    END { print one }' "$(at bodies-20.txt)" "$(at bodies-23.txt)")"
with "$one"$'\tret' "$(at bodies-23.txt)" planted-bodies.txt
control refused "one name, two bodies (C++20, C++23): $one" "a function with two bodies" \
    hold_bodies "$(at bodies-20.txt)" "$(at planted-bodies.txt)" "$parser_floor"
lose() { # how many
    awk -F '\t' -v lost="$1" 'FNR == NR { there[$1]; next }
        ($1 in there) && $1 !~ /abi_control|AbiControl/ && !($1 in seen) { seen[$1] = ++n }
        !(($1 in seen) && seen[$1] <= lost)' "$(at bodies-20.txt)" "$(at bodies-23.txt)" > "$(at planted-bodies.txt)"
    landed "$(at planted-bodies.txt)" "$(at bodies-23.txt)"
}
lose $((shared - parser_floor + 1))
control refused "$((parser_floor - 1)) function(s) of the parser's headers" "one function fewer than the floor" \
    hold_bodies "$(at bodies-20.txt)" "$(at planted-bodies.txt)" "$parser_floor"
lose $((shared - parser_floor))
control taken "" "as many functions as the floor" \
    hold_bodies "$(at bodies-20.txt)" "$(at planted-bodies.txt)" "$parser_floor"
for name in "${controls[@]}"; do
    without "^$name\$" "$(at bodies-23.txt)" planted-bodies.txt
    control refused "the control $name has two bodies and was not told so" "a control not read in the C++23 object" \
        hold_bodies "$(at bodies-20.txt)" "$(at planted-bodies.txt)" "$parser_floor"
    without "^$name\$" "$(at bodies-20.txt)" planted-bodies.txt
    control refused "the control $name has two bodies and was not told so" "a control not read in the C++20 object" \
        hold_bodies "$(at planted-bodies.txt)" "$(at bodies-23.txt)" "$parser_floor"
done
awk -F '\t' '$2 !~ /^R_/' "$(at bodies-20.txt)" > "$(at planted-20.txt)"
awk -F '\t' '$2 !~ /^R_/' "$(at bodies-23.txt)" > "$(at planted-23.txt)"
landed "$(at planted-23.txt)" "$(at bodies-23.txt)"
control refused "the control ${controls[2]} has two bodies and was not told so" "bodies read without the symbols they call" \
    hold_bodies "$(at planted-20.txt)" "$(at planted-23.txt)" "$parser_floor"
with "${controls[2]}"$'\tret' "$(at bodies-23.txt)" planted-bodies.txt
control refused "differ by more than the symbol they call" "a third control that differs by an instruction" \
    hold_bodies "$(at bodies-20.txt)" "$(at planted-bodies.txt)" "$parser_floor"

echo "parser functions one name in both language modes: $shared (at least $parser_floor), each one body (every function of" \
    "qb::redis that is no template, and an instance of each of $(wc -l < "$(at templates-23.txt)" | tr -d ' ') function" \
    "templates; not the bytes of a constant, nor a class's layout); the ${#expected_users[@]} functions that use expected" \
    "are read in each, under names that tell the modes apart; $controls_answered controls answered as planted"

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
