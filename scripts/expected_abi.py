#!/usr/bin/env python3
"""expected_abi.py -- each function the parser's headers define has one body in C++20 and in C++23, under one name.

    expected_abi.py <module directory> <qb directory> <c++ compiler>      started by check-expected-abi.sh, on Linux

The parser is header-only and returns qb::expected, which is one type in C++20 and another in C++23. An object of each
language mode in one program shares every inline function whose name does not tell the modes apart: the linker keeps one
body, and every caller runs it. So a function with one name must have one body, or a name that holds the type.

What there is to compare is asked of a compiler, not read in the text: Clang (READER below, whichever compiler is held)
gives the headers' tokens and its syntax tree. What there is, is then looked for in the objects:

  * the headers: parser.h and each file under parser/, and no other file there is read by the unit. Every token of
    theirs, those of a directive aside, is read by one of the two language modes at least -- what neither reads is in no
    object, whatever left it out. A conditional is the include guard (the first directive, the #define of its name the
    next, its #endif the file's last tokens), or `#if __cplusplus <operator> <number>` with its #else, which the
    compiler itself answers one way in C++20 and the other in C++23; not one inside another, and no #elif. Any other is
    a selection this check compiles one way alone. At the level of the file there is `namespace qb::redis` and nothing
    else;
  * the definitions: each function with a body at a place of these headers, a member, a friend, a lambda's operator and
    a template's instances with it. Each has a symbol in each mode's object -- a template by an instance -- and a body
    that is read there. One of a sort that has no code of its own (consteval) is refused with the rest: nothing compares
    it;
  * the names: a symbol of a definition that one mode's object alone has holds the type (`expected`), or stands at a
    place the other mode does not read. Such a definition no other object can share: the run names each one;
  * the bodies: what both objects define, of qb::redis or of a definition, is there the same instructions calling the
    same symbols (at -O0, nothing inlined). Not compared is what each object numbers or places itself: where a target
    not yet relocated lands (the disassembler's <symbol+offset> and # comments), the offset of a reference into a
    section, the number of a local symbol or section (.L___asan_gen_.N, .rodata..str.N, .LN);
  * elsewhere: a function outside qb::redis that both objects define under one name that does not hold the type calls
    expected in neither.

Three more hold the reading itself, for a reader that lost half of the headers would say all of the above of the rest:
the functions that use expected and the classes that have functions are named here, both ways (EXPECTED_USERS, SCOPES);
the count of the functions compared has a floor, itself held to what is read (FLOOR, MARGIN); and the unit defines four
functions the comparison must refuse, and no other (CONTROLS, BLIND).

Not compared: a defaulted member and what else no header writes a body for, but where both objects have it; the other
instances of a template; data, and the layout of a class, but through the functions that use them, so a class that holds
a qb::expected no function reads passes; the bytes a body loads from a constant; the module's other headers.

Each rule has its controls, which run with it: a small parser with one thing in it goes the whole way, through both
compilers, and must be refused in the words the case gives, or taken.

Exit status: 0 everything as required, 1 something is not, or a control answered otherwise, 2 usage or no tool to read
with, 3 the run did not end.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from typing import NamedTuple

from bounded import bounded

MODES = ("20", "23")
READER = ("QB_EXPECTED_ABI_READER", "LLVM_VERSION")  # a clang++ by its name, or the version of `clang++-<version>`
# How many functions both objects define, at least. Measured: 316 under Clang 22 and 381 under g++ 14 (which keeps a
# constructor under two names), on x86-64 as on arm64, and there under asan, tsan and coverage too. What the floor lets
# go is less than the smallest of the parser's four headers holds, some forty, and MARGIN holds it to that: a floor
# further down than that from what is read is refused too. Only a change that takes functions out of the headers lowers
# it, and the refusal says so (LOWERED).
FLOOR = {"clang": 300, "gcc": 360}
MARGIN = 40
LOWERED = ("lower FLOOR in scripts/expected_abi.py, a number for each compiler, only in a change that takes functions out of "
           "the parser's headers: without one, the reading lost them")
# Every function of the parser that calls, takes or returns qb::expected or qb::unexpected, and every class of the
# parser that has a function of its own: a reading that loses one fails by its name, and so does one that finds another.
EXPECTED_USERS = set("""make_parse_error make_parse_result parse
    RespParser::has_complete_value RespParser::keep_elements RespParser::keep_entries RespParser::parse
    RespParser::parse_all RespParser::parse_array RespParser::parse_attribute RespParser::parse_big_number
    RespParser::parse_boolean RespParser::parse_bulk_error RespParser::parse_bulk_or_aggregate
    RespParser::parse_bulk_string RespParser::parse_child RespParser::parse_double RespParser::parse_integer
    RespParser::parse_map RespParser::parse_null RespParser::parse_owed_payload RespParser::parse_push
    RespParser::parse_set RespParser::parse_simple_error RespParser::parse_simple_string RespParser::parse_value
    RespParser::parse_verbatim_string RespParser::resume_held RespParser::resume_value RespParser::take_failure
    RespParser::try_parse_from_view""".split())
SCOPES = set("""Array Attribute BigNumber Boolean BulkError BulkString CommandBuilder Double InputBuffer Integer Map
    Null ParseError Push RespParser Serializer Set SimpleError SimpleString Value VerbatimString ViewBuffer""".split())
# The unit's own (tests/abi/parser-cross-standard.cpp), which nobody calls. A free function and a member have one name
# and two bodies each; the third has the same instructions in both modes and calls another symbol in each. The fourth,
# outside qb::redis, calls qb::expected under a name that says nothing of it.
CONTROLS = ("_ZN2qb5redis6parser20abi_control_functionEv", "_ZNK2qb5redis6parser10AbiControl6memberEv",
            "_ZN2qb5redis6parser18abi_control_callerEv")
BLIND = "_Z25abi_control_uses_expectedi"

OURS = re.compile(r"_ZZ*N[rVKROH]*2qb5redis")       # a symbol of qb::redis, or of a class inside one of its functions
TYPE = re.compile(r"[0-9](?:un)?expectedI")         # qb::expected and qb::unexpected, as a symbol spells them
FUNCTIONS = {"FunctionDecl", "CXXMethodDecl", "CXXConstructorDecl", "CXXDestructorDecl", "CXXConversionDecl"}
BODIES = {"CompoundStmt", "CXXTryStmt", "CoroutineBodyStmt"}


class Unreadable(Exception):
    pass


class Token(NamedTuple):
    kind: str
    text: str
    first: bool  # on its line, comments aside: a `#` that is, opens a directive
    line: int
    column: int


class Symbol(NamedTuple):
    section: str
    address: int
    size: int
    weak: bool


class Tree(NamedTuple):
    """What is compared: headers, a unit that includes them, how both are compiled, and what is known of them."""
    headers: list[str]
    place: str        # what a header's path begins with: a file there that the unit reads is in `headers`
    unit: str
    flags: list[str]
    floor: int
    users: set[str]
    scopes: set[str]


def run(words: list[str], text: "str | None" = None) -> str:
    done = subprocess.run(words, input=text, capture_output=True, text=True, encoding="utf-8", errors="surrogateescape")
    if done.returncode:
        raise Unreadable(f"{os.path.basename(words[0])} ends with {done.returncode}: {done.stderr.strip()[:600]}")
    return done.stdout if done.stdout or "-dump-" not in " ".join(words) else done.stderr


# ---- the headers ------------------------------------------------------------------------------------------------------
RAW = re.compile(r"^(\w+) '((?:[^']|'(?!\t))*)'\t((?: \[\w+\]| \[UnClean='(?s:.*?)'\](?=\t| \[))*)\tLoc=<[^\n]*?:(\d+):(\d+)>$",
                 re.M)
PLACE = re.compile(r"\tLoc=<([^<>\n]*):(\d+):(\d+)(?: <Spelling=[^\n]*>)?>$", re.M)  # of a macro's, where it is used


def headers_of(module: str) -> list[str]:
    """parser.h and each file under parser/, a link's target too. Anything else there is not passed over."""
    top = os.path.join(module, "src", "qbm", "redis")
    found = [os.path.join(top, "parser.h")]
    for where, below, files in os.walk(os.path.join(top, "parser"), onerror=failed):
        below.sort()
        for name in sorted(files) + [d for d in below if os.path.islink(os.path.join(where, d))]:
            found.append(os.path.join(where, name))
    for path in found:
        if not os.path.isfile(path):
            raise Unreadable(f"{path}: no file, and no link to one")
    return found


def failed(error: OSError) -> None:
    raise error


def tokens_of(reader: str, header: str) -> list[Token]:
    """A header's own tokens, nothing left out by a directive and nothing expanded, comments and blanks aside."""
    return tokens_in(run([reader, "-std=c++20", "-fsyntax-only", "-x", "c++", "-Xclang", "-dump-raw-tokens", header]),
                     header)


def tokens_in(said: str, header: str) -> list[Token]:
    out, first, end = [], False, 0
    for match in RAW.finditer(said):
        if said[end:match.start()].strip():
            raise Unreadable(f"{header}: a token not read: {said[end:match.start()].strip()[:80]}")
        end = match.end()
        first = first or "[StartOfLine]" in match.group(3)
        if match.group(1) not in ("comment", "unknown"):
            out.append(Token(match.group(1), match.group(2), first, int(match.group(4)), int(match.group(5))))
            first = False
    if not out or said[end:].strip():
        raise Unreadable(f"{header}: its tokens end before it does: {said[end:].strip()[:80]}")
    return out


def places_read(reader: str, tree: Tree) -> dict[str, list[dict[str, list[tuple]]]]:
    """mode -> header -> the tokens the compiler takes from it, in order, as (line, column, kind of token)."""
    names = {os.path.realpath(h): h for h in tree.headers}
    out = {}
    for mode in MODES:
        said = run([reader, f"-std=c++{mode}", *tree.flags, "-fsyntax-only", "-Xclang", "-dump-tokens", tree.unit])
        read: dict[str, list[tuple]] = {h: [] for h in tree.headers}
        known: dict[str, "str | None"] = {}
        for match in PLACE.finditer(said):
            file, line, column = match.groups()
            if file not in known:
                known[file] = names.get(os.path.realpath(file))
                if known[file] is None and os.path.abspath(file).startswith(tree.place):
                    raise Unreadable(f"{file}: the unit reads it, and it is not among the headers listed here")
            if known[file]:
                start = said.rfind("\n", 0, match.start()) + 1
                read[known[file]].append((int(line), int(column), said[start:said.find(" ", start)]))
        out[mode] = read
    return out


class Directive(NamedTuple):
    name: str
    tokens: list[Token]  # behind the name
    line: int
    at: int              # where its `#` stands among the header's tokens
    end: int             # and what follows it


def directives_of(tokens: list[Token]) -> list[Directive]:
    out, i = [], 0
    while i < len(tokens):
        if tokens[i].kind == "hash" and tokens[i].first:
            end = next((k for k in range(i + 1, len(tokens)) if tokens[k].first), len(tokens))
            words = tokens[i + 1:end]
            out.append(Directive(words[0].text if words else "", words[1:], tokens[i].line, i, end))
            i = end
        else:
            i += 1
    return out


def answers(compiler: str, condition: str) -> list[str]:
    """What each language mode makes of a condition."""
    text = f"#if {condition}\n1\n#else\n0\n#endif\n"
    return [run([compiler, f"-std=c++{mode}", "-E", "-P", "-x", "c++", "-"], text).strip() for mode in MODES]


def hold_headers(tree: Tree, compiler: str, reader: str) -> tuple[list[str], dict]:
    """What is wrong with the headers, and what each mode reads of them."""
    findings = []
    read = places_read(reader, tree)
    for header in tree.headers:
        name = os.path.basename(header)
        tokens = tokens_of(reader, header)
        directives = directives_of(tokens)

        def refuse(d: Directive, why: str) -> None:
            text = " ".join(t.text for t in d.tokens)
            findings.append(f"{name}:{d.line}: #{d.name}{' ' if text else ''}{text}: {why}")

        opened: list[str] = []
        guard = ([d.name for d in directives[:2]] == ["ifndef", "define"] and directives[-1].end == len(tokens)
                 and [t.text for t in directives[0].tokens] == [t.text for t in directives[1].tokens])
        for d in directives:
            if d.name == "endif":
                opened = opened[:-1]
            elif d.name == "else":
                if opened[-1:] != ["mode"]:
                    refuse(d, "the headers are compiled with one side of it alone")
            elif d.name.startswith("elif"):
                refuse(d, "one side of it is in no object")
            elif d.name in ("if", "ifdef", "ifndef"):
                kinds = [t.kind for t in d.tokens]
                opened.append("refused")
                if d is directives[0] and guard:
                    opened[-1] = "guard"
                elif d.name != "if" or [t.text for t in d.tokens[:1]] != ["__cplusplus"] or len(kinds) != 3 or \
                        kinds[1] not in ("less", "greater", "lessequal", "greaterequal", "equalequal", "exclaimequal"):
                    refuse(d, "no comparison of __cplusplus with a number and nothing else")
                elif set(answers(compiler, " ".join(t.text for t in d.tokens))) != {"0", "1"}:
                    refuse(d, "C++20 and C++23 answer alike")
                elif opened[:-1] not in ([], ["guard"]):
                    refuse(d, "inside another")
                else:
                    opened[-1] = "mode"

        covered = {place[:2] for mode in MODES for place in read[mode][header]}
        inside = {i for d in directives for i in range(d.at, d.end)}
        left, depth = [], 0  # depth: in the arguments of a macro, which are one place, the macro's name
        for i, token in enumerate(tokens):
            here = (token.line, token.column) in covered
            if i in inside:
                continue
            if depth:
                depth += (token.kind == "l_paren") - (token.kind == "r_paren")
            elif not here and token.kind == "l_paren" and i and (tokens[i - 1].line, tokens[i - 1].column) in covered:
                depth = 1
            elif not here:
                left.append(token)
        if left:
            findings.append(f"{name}:{left[0].line}: `{' '.join(t.text for t in left[:8])}`: read by neither language "
                            f"mode, so in no object ({len(left)} tokens of this header)")
        for mode in MODES:
            findings += [f"{name}:{line}: C++{mode}: outside namespace qb::redis, which is what is read here"
                         for line in outside(tokens, read[mode][header])[:1]]
    return findings, read


def outside(tokens: list[Token], read: list[tuple]) -> list[int]:
    """The lines on which a token the compiler took stands outside `namespace qb::redis`."""
    text = {(t.line, t.column): t.text for t in tokens}
    lines, spaces, depth, i = [], [], 0, 0
    words = [(line, text.get((line, column), kind), kind) for line, column, kind in read]
    while i < len(words):
        line, word, kind = words[i]
        if depth:
            depth += (kind == "l_brace") - (kind == "r_brace")
        elif kind == "r_brace" and spaces:
            spaces.pop()
        elif kind == "namespace":
            end = next((k for k in range(i, len(words)) if words[k][2] in ("l_brace", "semi", "equal")), len(words) - 1)
            spaces.append("".join(w for _, w, _ in words[i + 1:end]))
            path = "::".join(spaces)
            if words[end][2] != "l_brace" or not (path == "qb" or path == "qb::redis" or path.startswith("qb::redis::")):
                return lines + [line]
            i = end
            if path != "qb":
                spaces.pop()
                depth = 1
        elif kind != "semi":
            return lines + [line]
        i += 1
    return lines


# ---- what they define -------------------------------------------------------------------------------------------------
class Definition(NamedTuple):
    header: str
    line: int
    path: str         # its name, from the parser's namespace on
    names: set[str]   # the symbols it can have: its own, or its instances'


# One expansion may write several functions, even overloads with the same spelling location.
class Site(NamedTuple):
    header: str
    offset: int
    spelling: int
    ordinal: int


def definitions_of(reader: str, tree: Tree, mode: str) -> dict[Site, Definition]:
    """The function written at each site, from the compiler's syntax tree."""
    said = run([reader, f"-std=c++{mode}", *tree.flags, "-fsyntax-only", "-Xclang", "-ast-dump=json", "-Xclang",
                "-ast-dump-filter=redis", tree.unit])
    names = {os.path.realpath(h): h for h in tree.headers}
    found: dict[Site, Definition] = {}
    decoder, at, real = json.JSONDecoder(), 0, {}
    classes: dict[str, tuple[str, ...]] = {}  # a class's id -> its path: a member defined out of line names it so

    def place(where: object) -> "tuple[str, int, int] | None":
        """A place, once the ones before it are read: a file and a line are written where they change."""
        if not isinstance(where, dict):
            return None
        out = None
        for key, value in where.items():
            if key in ("spellingLoc", "expansionLoc"):
                out = place(value) if key == "expansionLoc" else (place(value), out)[1]
            elif key == "file":
                now["file"] = value
            elif key == "line":
                now["line"] = value
        return (now["file"], now["line"], where["offset"]) if "offset" in where else out

    def walk(node: dict, path: tuple[str, ...], owner: str, ordinal: int = 0) -> None:
        here = place(node.get("loc"))
        for end in ("begin", "end"):
            place(node.get("range", {}).get(end))
        kind, inner = node.get("kind", ""), node.get("inner", [])
        name = node.get("name", "")
        if kind in FUNCTIONS and here:
            header = real.setdefault(here[0], names.get(os.path.realpath(here[0])))
            if name.startswith("operator"):
                name = "operator"
            written = not node.get("isImplicit") and any(c.get("kind") in BODIES for c in inner)
            spelled = owner or "::".join((*classes.get(node.get("parentDeclContextId", ""), path), name))
            if header and written:
                site = Site(header, here[2], node["loc"].get("spellingLoc", {}).get("offset", -1), ordinal)
                known = found.setdefault(site, Definition(header, here[1], spelled, set()))
                if node.get("mangledName"):
                    known.names.add(node["mangledName"])
            for child in inner:
                walk(child, path, spelled)
            return
        if kind in ("NamespaceDecl", "CXXRecordDecl", "ClassTemplateSpecializationDecl",
                    "ClassTemplatePartialSpecializationDecl") and name and not owner:
            path = (*classes.get(node.get("parentDeclContextId", ""), path), name)
            classes[node["id"]] = path
        # Count sibling declarations at each expansion, starting afresh in each class instance.
        # The children of a function template include its instances, all at the template's own place.
        counts: dict[int, int] = {}
        for child in inner:
            place_in_expansion = 0
            if kind == "FunctionTemplateDecl":
                place_in_expansion = ordinal
            elif not child.get("isImplicit") and child.get("kind") in FUNCTIONS | {"FunctionTemplateDecl"}:
                expansion = child.get("loc", {}).get("expansionLoc")
                if expansion:
                    offset = expansion["offset"]
                    place_in_expansion = counts.get(offset, 0)
                    counts[offset] = place_in_expansion + 1
            walk(child, path, owner, place_in_expansion)

    while at < len(said):
        if said[at].isspace():
            at += 1
            continue
        node, at = decoder.raw_decode(said, at)
        now = {"file": "", "line": 0}
        walk(node, (), "")
    root = ("redis", "parser")
    return {key: d._replace(path="::".join(d.path.split("::")[2:]) if tuple(d.path.split("::")[:2]) == root else d.path)
            for key, d in found.items()}


# ---- the objects ------------------------------------------------------------------------------------------------------
def symbols_of(objdump: str, path: str) -> dict[str, Symbol]:
    """Each function an object defines."""
    out = {}
    for line in run([objdump, "-t", path]).splitlines():
        match = re.match(r"([0-9a-f]+) (.{7}) (\S+)\t([0-9a-f]+)\s+(?:\.\w+ )?(\S+)$", line)
        if match and "F" in match.group(2) and match.group(3) != "*UND*":
            out[match.group(5)] = Symbol(match.group(3), int(match.group(1), 16), int(match.group(4), 16),
                                         "w" in match.group(2))
    return out


def calls_of(objdump: str, path: str, symbols: dict[str, Symbol]) -> set[str]:
    """The functions of an object whose code names expected in a relocation."""
    at: dict[str, list[int]] = {}
    section = ""
    for line in run([objdump, "-r", path]).splitlines():
        if line.startswith("RELOCATION RECORDS FOR ["):
            section = line[line.index("[") + 1:line.rindex("]")]
        elif TYPE.search(line):
            at.setdefault(section, []).append(int(line.split()[0], 16))
    return {name for name, s in symbols.items()
            if any(s.address <= offset < s.address + max(s.size, 1) for offset in at.get(s.section, ()))}


def bodies_of(objdump: str, path: str, symbols: dict[str, Symbol], wanted: set[str]) -> dict[str, list[str]]:
    """symbol -> the lines of its body, what the object numbers or places itself taken out."""
    at: dict[tuple[str, int], list[str]] = {}
    for name in wanted:
        at.setdefault((symbols[name].section, symbols[name].address), []).append(name)
    sections = sorted({section for section, _ in at})
    out: dict[str, list[str]] = {}
    for start in range(0, len(sections), 400):  # by sections: objdump takes minutes over a whole object
        chosen = [word for section in sections[start:start + 400] for word in ("-j", section)]
        section, body = "", None
        for line in run([objdump, "-dr", "--no-show-raw-insn", *chosen, path]).splitlines():
            if line.startswith("Disassembly of section "):
                section, body = line[len("Disassembly of section "):-1], None
                continue
            opens = re.match(r"([0-9a-f]+) <.*>:$", line)
            if opens:
                body = []
                for name in at.get((section, int(opens.group(1), 16)), ()):
                    out[name] = body
            elif not line:
                body = None
            elif body is not None:
                body.append(compared(line))
    return out


def compared(line: str) -> str:
    """A line of a disassembly less what its object numbers or places itself."""
    line = re.sub(r"^\s*[0-9a-f]+:\s*", "", line)
    line = re.sub(r"\s+(#\s|//).*$", "", line)
    line = re.sub(r" <[^>]*>$", "", line)
    line = re.sub(r"(\.[A-Za-z0-9_.]+)[+-]0x[0-9a-f]+", r"\1", line)
    return " ".join(re.sub(r"(\.[A-Za-z_][A-Za-z0-9_]*[._])[0-9]+", r"\1N", line).split())


def demangled(names: list[str]) -> list[str]:
    """What each symbol names, what a template requires left out: g++ and clang do not spell it alike in a symbol."""
    said = run(["c++filt"], "\n".join(names) + "\n").splitlines()
    return [re.sub(r"\)((?: const)?(?: &&?)?) requires .*$", r")\1", line) for line in said]


# ---- the comparison ---------------------------------------------------------------------------------------------------
class Reading(NamedTuple):
    """One language mode's object, and what the headers define there."""
    symbols: dict[str, Symbol]
    definitions: dict[Site, Definition]  # with the names its object has
    bodies: dict[str, list[str]]
    calls: set[str]


def compiled(tree: Tree, compiler: str, reader: str, objdump: str, emit: str, mode: str, work: str) -> Reading:
    path = os.path.join(work, f"every-{mode}.o")
    # A function marked always_inline leaves no code of its own under Clang, so the mark is taken off, by both its
    # names.
    run([compiler, f"-std=c++{mode}", *tree.flags, "-O0", "-g", emit, "-Dalways_inline=noinline",
         "-D__always_inline__=__noinline__", "-c", tree.unit, "-o", path])
    symbols = symbols_of(objdump, path)
    spelled = list(symbols)
    by_meaning: dict[str, set[str]] = {}
    for name, meaning in zip(spelled, demangled(spelled)):
        by_meaning.setdefault(meaning, set()).add(name)
    definitions = {}
    for key, d in definitions_of(reader, tree, mode).items():
        meanings = demangled(sorted(d.names)) if d.names else []
        there = set().union(*(by_meaning.get(m, set()) for m in meanings))
        definitions[key] = d._replace(names=there)  # a constructor's two names have one meaning
    wanted = {n for n in symbols if OURS.match(n)} | set().union(set(), *(d.names for d in definitions.values()))
    return Reading(symbols, definitions, bodies_of(objdump, path, symbols, wanted), calls_of(objdump, path, symbols))


def where(d: Definition) -> str:
    return f"{os.path.basename(d.header)}:{d.line}: {d.path}"


def apart(readings: dict[str, Reading]) -> list[str]:
    """The definitions one language mode alone reads."""
    a, b = (readings[mode].definitions for mode in MODES)
    return [f"{where(d)}: read by C++{mode} alone, and compared with nothing"
            for mode, here, there in ((MODES[0], a, b), (MODES[1], b, a))
            for key, d in sorted(here.items()) if key not in there]


def compare(tree: Tree, readings: dict[str, Reading]) -> tuple[list[str], int]:
    """(what is wrong, how many functions both objects define)."""
    findings = []
    a, b = (readings[mode] for mode in MODES)
    defined: set[str] = set()
    for mode, here, there in ((MODES[0], a, b), (MODES[1], b, a)):
        for key, d in sorted(here.definitions.items()):
            defined |= d.names
            if not d.names:
                findings.append(f"{where(d)}: no symbol in the C++{mode} object, so nothing compares it (a template needs "
                                f"an instance in the unit)")
            if key in there.definitions:
                findings += [f"{where(d)}: the C++{mode} object alone defines {n}, a name that does not hold the type"
                             for n in sorted(d.names - there.symbols.keys()) if not TYPE.search(n)]
    for mode, here in readings.items():
        findings += [f"C++{mode}: {n}: no body read" for n in sorted(n for n in here.symbols if OURS.match(n) or n in defined)
                     if not here.bodies.get(n)]
        for kind, names, known in (("uses expected", {d.path for d in here.definitions.values()
                                                       if any(TYPE.search(n) or n in here.calls for n in d.names)},
                                    tree.users),
                                   ("has functions", {d.path.split("::")[0] for d in here.definitions.values()
                                                      if "::" in d.path}, tree.scopes)):
            listed = "EXPECTED_USERS" if kind == "uses expected" else "SCOPES"
            findings += [f"C++{mode}: {name} {kind} and is not named in {listed}" for name in sorted(names - known)]
            findings += [f"C++{mode}: {name} is named in {listed} ({kind}) and is not read so" for name in sorted(known - names)]

    both = a.symbols.keys() & b.symbols.keys()
    ours = {n for n in both if OURS.match(n) or n in defined}
    for name in sorted(ours - set(CONTROLS)):
        if a.bodies.get(name) != b.bodies.get(name):
            findings.append(f"one name, two bodies (C++20, C++23): {name}")
    for name in CONTROLS:
        if name not in ours or a.bodies.get(name) == b.bodies.get(name):
            findings.append(f"the control {name} has two bodies and was not told so: the compiler left out a function that "
                            f"nobody calls, or this check no longer reads a body")
    plain = [[line for line in r.bodies.get(CONTROLS[-1], ()) if not line.startswith("R_")] for r in (a, b)]
    if plain[0] != plain[1]:
        findings.append(f"the bodies of {CONTROLS[-1]} differ by more than the symbol they call: it is no control of that")
    blind = {n for n in both - ours if n in a.calls | b.calls and a.symbols[n].weak}
    findings += [f"calls expected, under one name in both language modes: {n}" for n in sorted(blind - {BLIND})]
    if BLIND not in blind:
        findings.append(f"{BLIND}, a control, calls expected outside qb::redis under one name, and was not found: nothing "
                        f"is known of the others")
    shared = sum(not re.search(r"[0-9](?:abi_control_|AbiControl)", n) for n in ours)
    if shared < tree.floor:
        findings.append(f"{shared} functions of the parser are defined by both language modes' objects, at least "
                        f"{tree.floor} expected; {LOWERED}")
    elif shared > tree.floor + MARGIN:
        findings.append(f"{shared} functions of the parser are defined by both language modes' objects, and the floor of "
                        f"{tree.floor} would let more than {MARGIN} of them go: raise FLOOR in "
                        f"scripts/expected_abi.py")
    return findings, shared


def told(findings: list[str]) -> list[str]:
    """What a refusal prints of its findings: the first forty, and the floor's wherever it stands."""
    return findings[:40] + [finding for finding in findings[40:] if LOWERED in finding]


def whole(tree: Tree, compiler: str, reader: str, objdump: str, emit: str) -> tuple[list[str], int, int, list[str]]:
    """(what is wrong, functions compared, definitions both modes read, those one does), from headers to bodies."""
    findings, _ = hold_headers(tree, compiler, reader)
    with tempfile.TemporaryDirectory(prefix="qb-expected-abi-") as work:
        with ThreadPoolExecutor(2) as pool:
            readings = dict(zip(MODES, pool.map(lambda mode: compiled(tree, compiler, reader, objdump, emit, mode, work),
                                                MODES)))
    more, shared = compare(tree, readings)
    both = readings[MODES[0]].definitions.keys() & readings[MODES[1]].definitions.keys()
    return findings + more, shared, len(both), apart(readings)


# ---- the controls -----------------------------------------------------------------------------------------------------
SMALL_HEADER = """#ifndef QBM_REDIS_PARSER_H
#define QBM_REDIS_PARSER_H
namespace qb::redis::parser {
inline int one() { return 1; }
struct Two {
    int held;
    explicit Two(int n) : held(n) {}
    int two() const { return held; }
};
template <class Abi = expected<int>> Abi make(int n) { return Abi(n); }
@
} // namespace qb::redis::parser
#endif // QBM_REDIS_PARSER_H
"""
SMALL_UNIT = """#if __cplusplus > 202002L
namespace own { template <class T> struct expected { T held; explicit expected(T t) : held(t) {} bool has_value() const { return true; } }; }
namespace qb::redis { using own::expected; }
namespace qb { template <class T> struct unexpected { T held; }; }
#else
namespace qb { template <class T> struct expected { T held; explicit expected(T t) : held(t) {} bool has_value() const { return true; } };
template <class T> struct unexpected { T held; }; }
#endif
#include "@"
inline bool abi_control_uses_expected(int n) { return qb::redis::parser::make<>(n).has_value(); }
namespace qb::redis::parser {
inline int abi_control_function() { return __cplusplus > 202002L ? 23 : 20; }
inline int abi_control_called_in_20() { return 1; }
inline int abi_control_called_in_23() { return 1; }
inline int abi_control_caller() {
#if __cplusplus > 202002L
    return abi_control_called_in_23();
#else
    return abi_control_called_in_20();
#endif
}
struct AbiControl { int member() const { return __cplusplus > 202002L ? 23 : 20; } };
}
"""
BODY = "inline int chosen() { return 3; }\n"
MODE = "#if __cplusplus > 202002L\n"
TWO = "return __cplusplus > 202002L ? 23 : 20;"
NEITHER = "read by neither language mode"
NO_CODE = "no symbol in the C++20 object"
# (what the header has besides, what the unit has besides, the words of the refusal or "" where it is taken)
CASES: list[tuple[str, str, str]] = [
    ("", "", ""),
    # A selection by anything but the language mode: neither mode's object has it, or this check compiles one side of
    # it.
    *((f"{spelled}\n{BODY}#endif", "", "small.h:11: #if") for spelled in (
        "#ifdef QB_HAS_SSL", "#ifndef NDEBUG", "#if QB_HAS_SSL", "#if defined QB_HAS_SSL", "  #  if defined(QB_HAS_SSL)",
        "#if __cplusplus >= 202002L && defined(QB_HAS_SSL)", "#if __cplusplus > 202002L && !defined(QB_HAS_SSL)", "#if __cplusplus > QB_HAS_SSL", "#if !(__cplusplus > 202002L)",
        "#if __cplusplus", "#if __cplusplus > 202302L", "#if __cplusplus >= 202002L", "#ifdef __cplusplus",
        "#ifndef QBM_REDIS_PARSER_OTHER_H", "#if __has_include(<openssl/ssl.h>)", "/**/ #ifdef QB_HAS_SSL",
        "/* a */ /* b */#ifdef QB_HAS_SSL", "#/**/ifdef QB_HAS_SSL", "#ifdef/**/QB_HAS_SSL", "#ifdef /* a\n*/ QB_HAS_SSL",
        "#\\\nifdef QB_HAS_SSL", "#if\\\ndef QB_HAS_SSL", "#if __cplusplus > 202002L \\\n && defined(QB_HAS_SSL)",
        "%:ifdef QB_HAS_SSL", "%\\\n:ifdef QB_HAS_SSL", "\f#ifdef QB_HAS_SSL")),
    *((f"{spelled}\n{BODY}#endif", "", "#ifdef QB_HAS_SSL: no comparison") for spelled in (
        "/* a\n*/ #ifdef QB_HAS_SSL", "\\\n#ifdef QB_HAS_SSL", "/\\\n**/ #ifdef QB_HAS_SSL",
        "inline const char *a = \"/*\"; // \"\n#ifdef QB_HAS_SSL",
        "inline const char *a = R\"x(/* \" )\" )x\";\n#ifdef QB_HAS_SSL", "inline const char *a = R\"(\n/* )\";\n#ifdef QB_HAS_SSL",
        "inline char a = '\"', b = '\\'';\n#ifdef QB_HAS_SSL", "inline int a = 1'000;\n#ifdef QB_HAS_SSL // '")),
    *((f"{MODE}{spelled}\n{BODY}#endif", "", words) for spelled, words in (
        ("#elif defined(QB_HAS_SSL)", "#elif defined ( QB_HAS_SSL ): one side"), ("#elifdef QB_HAS_SSL", "#elifdef"),
        ("#elifndef QB_HAS_SSL", "#elifndef"), ("#elif __cplusplus <= 202002L", "#elif __cplusplus <= 202002L: one side"),
        (f"{MODE}#endif", "inside another"), ("#else\n#ifdef QB_HAS_SSL\n#endif", "#ifdef QB_HAS_SSL: no comparison"))),
    ("} // namespace\n#else\nnamespace qb::redis::parser {", "", "#else: the headers are compiled with one side of it alone"),
    (f"#if __cplusplus >= 0202302L\ninline int f() {{ return 1; }}\n#else\ninline int f() {{ return 2; }}\n#endif", "",
     "C++20 and C++23 answer alike"),
    (f"#if __cplusplus >= 0202302L\ninline int f() {{ return 1; }}\n#else\ninline int f() {{ return 2; }}\n#endif", "", NEITHER),
    ("#if 0\ninline int f() { return 1; }\n#endif", "", NEITHER),
    *((f"{spelled}\n{BODY}", "", "") for spelled in (
        f"{MODE}#else\n#endif", "#if /* a */ __cplusplus<=202002L // b\n#endif", "#if __cplusplus >= 202302UL\n#endif",
        "#if __cplusplus >= 0x31560\n#endif", "/* a\n#ifdef QB_HAS_SSL\n#endif */", "// a \\\n#ifdef QB_HAS_SSL",
        "inline const char *a = R\"x(\n#ifdef QB_HAS_SSL\n)x\";", f"{MODE}#endif\n#if __cplusplus < 202300L\n#endif",
        "inline const char *a = \"\\\"\"; /* b\n#ifdef QB_HAS_SSL\n#endif */",
        "inline int a = 1'0, b = 2; /*'\n#ifdef QB_HAS_SSL\n#endif */", "inline const char *a = \"\\\n#ifdef QB_HAS_SSL\";",
        "#define QB_A(x, y) (x + y)\ninline int sum(int n) { return QB_A(n,\n    (n + 1)) + QB_A(1, 2); }\n#undef QB_A",
        "#pragma GCC diagnostic push\n#pragma GCC diagnostic pop")),
    (f"{MODE}inline expected<int> f() {{ return expected<int>(1); }}\n#else\ninline int g() {{ return 2; }}\n#endif", "",
     "f uses expected and is not named"),
    (f"{MODE}inline int g() {{ return 3; }}\n#else\ninline int g() {{ return 2; }}\n#endif", "", "one name, two bodies"),
    (f"{MODE}inline int g() {{ return 3; }}\n#else\ninline int h() {{ return 2; }}\n#endif", "", ""),
    ("} // namespace\nextern \"C\" inline int outside() { return 3; }\nnamespace qb::redis::parser {", "", "outside namespace"),
    ("} // namespace\ntemplate <class T> int outside(T) { return 3; }\nnamespace qb::redis::parser {", "", "outside namespace"),
    ("} // namespace\nnamespace qb::other { inline int f() { return 3; } }\nnamespace qb::redis::parser {", "",
     "outside namespace"),
    ("} // namespace\nnamespace qb { namespace redis { inline int f() { return 3; } } }\nnamespace qb::redis::parser {", "",
     "redis has functions and is not named in SCOPES"),
    ("} // namespace\nnamespace qb { namespace redis::parser { inline int f() { return 3; } } }\nnamespace qb::redis::parser {",
     "", ""),
    # A definition that no object has, or that has two bodies.
    (f"inline int f() {{ {TWO} }}", "", "one name, two bodies"),
    (f"struct Three {{ int f() {{ {TWO} }} }};", "", "one name, two bodies"),
    (f"extern \"C\" inline int f() {{ {TWO} }}", "", "one name, two bodies (C++20, C++23): f"),
    (f"__attribute__((always_inline)) inline int f() {{ {TWO} }}", "", "one name, two bodies"),
    (f"__attribute__((__always_inline__)) inline int f() {{ {TWO} }}", "", "one name, two bodies"),
    (f"[[gnu::always_inline]] inline int f() {{ {TWO} }}", "", "one name, two bodies"),
    (f"inline int f() {{ auto g = [] {{ {TWO} }}; return g(); }}", "", "one name, two bodies"),
    (f"struct Three {{ friend int f(Three) {{ {TWO} }} }};", "", "one name, two bodies"),
    ("consteval int f() { return 3; }", "", NO_CODE),
    ("#define PAIR inline int f() { return 1; } template<class T> int missing(T) { return __cplusplus; }\nPAIR",
     "", f"small.h:12: missing: {NO_CODE}"),
    ("#define PAIR inline int f() { return 1; } template<class T> int f(T) { return 2; }\nPAIR",
     "", f"small.h:12: f: {NO_CODE}"),
    ("#define PAIR inline int f() { return 1; } template<class T> int f(T) { return 2; }\nPAIR",
     "int used() { return qb::redis::parser::f(1); }", ""),
    # Even the spelling locations coincide when the outer macro uses the same replacement twice.
    ("#define FN(P) template<class T> int f(P) { return 1; }\n#define PAIR FN(T) FN(T*)\nPAIR",
     "int used() { return qb::redis::parser::f(1); }", f"small.h:13: f: {NO_CODE}"),
    ("#define FN(P) template<class T> int f(P) { return 1; }\n#define PAIR FN(T) FN(T*)\nPAIR",
     "int used() { int n = 1; return qb::redis::parser::f(n) + qb::redis::parser::f(&n); }", ""),
    ("template <class T> int never(T) { return 3; }", "", f"small.h:11: never: {NO_CODE}"),
    ("inline int f() { auto g = [](auto a) { return a; }; (void) g; return 3; }", "", f"f: {NO_CODE}"),
    ("template <class T> requires (sizeof(T) > 1) [[nodiscard]] int never(T) noexcept(false) { return 3; }", "", NO_CODE),
    ("inline int never(int (*)(int), auto) { return 3; }", "", f"never: {NO_CODE}"),
    ("template <class T> bool operator<<(Two const &, T) { return true; }", "", f"operator: {NO_CODE}"),
    ("template <class T> struct Three { T f() { return T(); } };", "", f"Three::f: {NO_CODE}"),
    ("template <class T> int never(T) { return 3; }\ntemplate <class T> int never(T *) { return 3; }",
     "int used() { return qb::redis::parser::never(1); }", f"never: {NO_CODE}"),
    (f"template <class T> int once(T) {{ {TWO} }}", "int used() { return qb::redis::parser::once(1); }", "one name, two bodies"),
    ("template <class T> requires (sizeof(T) > 1) int once(T) { return 3; }",
     "int used() { return qb::redis::parser::once(1); }", ""),
    ("template <class T> struct Three { T f() { return T(); } };",
     "int used() { return qb::redis::parser::Three<int>().f(); }", "Three has functions and is not named in SCOPES"),
    ("template <class T> struct A { T data; };", "", ""),
    ("template <class T> int never(T);\ntemplate <> inline int never<int>(int) { return 3; }", "", ""),
    ("template <class T> int never(T) = delete;", "", ""),
    ("template <class T> inline constexpr bool always = true;\ntemplate <class T> using alias = T;\n"
     "template <class T> concept any = true;", "", ""),
    ("inline const char *text = R\"(a\" template <class T> int never(T) { return 3; } )\";", "", ""),
    ("inline int sum(int n) { auto add = [](auto a) { return a; }; return add(n); }", "", ""),
    # What uses expected, and by which name.
    ("inline int f() { return expected<int>(3).held; }", "", "f uses expected and is not named in EXPECTED_USERS"),
    ("struct Three { int f() { return 3; } };", "", "Three has functions and is not named in SCOPES"),
    ("struct Three { int f(); };\ninline int Three::f() { return 3; }", "", "Three has functions and is not named in SCOPES"),
    ("template <class U = unexpected<int>> U refuse(int n) { return U{n}; }",
     "int used() { return qb::redis::parser::refuse<>(1).held; }", "refuse uses expected and is not named in EXPECTED_USERS"),
    ("", "inline int quick(int n) { return qb::redis::parser::one() + n; }\nint used() { return quick(1); }", ""),
    ("", "inline int quick(int n) { return qb::redis::parser::make<>(n).has_value(); }",
     "calls expected, under one name in both language modes: _Z5quicki"),
    ("", f"inline int quick(int n) {{\n{MODE}    return n;\n#else\n    return qb::redis::parser::make<>(n).has_value();\n#endif\n}}",
     "calls expected, under one name in both language modes: _Z5quicki"),
    ("", "static int quick(int n) { return qb::redis::parser::make<>(n).has_value(); }\nint used() { return quick(1); }", ""),
    ("", f"{MODE}inline int quick(int n) {{ return qb::redis::parser::make<>(n).has_value(); }}\n#endif", ""),
]


def controls(compiler: str, reader: str, objdump: str, emit: str) -> tuple[list[str], int]:
    """(the controls that answered otherwise than they were to, how many there are)."""
    if CASES[0] != ("", "", ""):
        return ["the first case is not the small parser as it is"], 0
    with tempfile.TemporaryDirectory(prefix="qb-expected-abi-") as work:
        def small(name: str, header: str, unit: str, floor: int = 0, users: "set[str] | None" = None) -> Tree:
            where = os.path.join(work, name)
            os.makedirs(where)
            with open(os.path.join(where, "small.h"), "w", encoding="utf-8", newline="") as fh:
                fh.write(header)
            with open(os.path.join(where, "unit.cpp"), "w", encoding="utf-8", newline="") as fh:
                fh.write(unit)
            with open(os.path.join(where, "small-2.h"), "w", encoding="utf-8") as fh:
                fh.write("namespace qb::redis::parser { inline int beside() { return 3; } }\n")
            return Tree([os.path.join(where, "small.h")], os.path.join(where, "small"), os.path.join(where, "unit.cpp"),
                        ["-DQB_SMALL"], floor,
                        {"make"} if users is None else users, {"Two"})

        def answered(label: str, tree: Tree, words: str, change: object = None) -> str:
            try:
                headers, _ = hold_headers(tree, compiler, reader)
                where = os.path.dirname(tree.unit)
                readings = {mode: compiled(tree, compiler, reader, objdump, emit, mode, where) for mode in MODES}
                if callable(change):
                    before = repr(readings)
                    readings = change(readings)
                    if repr(readings) == before:
                        return f"{label}: the change landed nowhere"
                said = headers + compare(tree, readings)[0]
            except Unreadable as why:
                said = [f"UNREADABLE, {why}"]
            if (any(words in line for line in said)) if words else not said:
                return ""
            return f"{label}: wanted {f'`{words}`' if words else 'nothing said'}, and it said: {' | '.join(said)[:600]}"

        def case(entry: tuple[int, tuple[str, str, str]]) -> str:
            number, (header, unit, words) = entry
            text = SMALL_HEADER.replace("@", header)
            return answered(repr((header, unit)[not header])[:160],
                            small(f"case-{number}", text, SMALL_UNIT.replace("@", "small.h") + unit + "\n"), words)

        text, unit = SMALL_HEADER.replace("@", ""), SMALL_UNIT.replace("@", "small.h")

        def on(mode: str, **what: object) -> object:
            def change(readings: dict[str, Reading]) -> dict[str, Reading]:
                r = readings[mode]
                return {**readings, mode: r._replace(**{k: f(getattr(r, k)) for k, f in what.items()})}
            return change

        def without(*names: str) -> object:
            return lambda held: {k: v for k, v in held.items() if k not in names}

        one, two = "_ZN2qb5redis6parser3oneEv", "_ZNK2qb5redis6parser3Two3twoEv"
        new = "_ZN2qb5redis6parser3Two3newEv"
        there = Symbol(".text", 4096, 4, True)
        renamed = lambda held: {k: v._replace(names={new}) if v.path == "Two::two" else v for k, v in held.items()}
        bom = "\ufeff"
        tree = small("floor", text, unit)
        readings = {m: compiled(tree, compiler, reader, objdump, emit, m, os.path.dirname(tree.unit)) for m in MODES}
        shared = compare(tree, readings)[1]
        rest = [  # (label, header, unit, floor, users, words, what is changed in what was read)
            ("a byte-order mark before a conditional", bom + "#ifdef QB_HAS_SSL\n#endif\n" + text, unit, 0, None,
             "small.h:1: #ifdef QB_HAS_SSL", None),
            ("a byte-order mark before the guard", bom + text, unit, 0, None, "", None),
            ("a conditional before the include guard", "#ifdef QB_HAS_SSL\n#endif\n" + text, unit, 0, None,
             "small.h:1: #ifdef QB_HAS_SSL", None),
            ("a first #ifndef with no #define of its own", text.replace("#define QBM_REDIS_PARSER_H\n", ""), unit, 0, None,
             "small.h:1: #ifndef QBM_REDIS_PARSER_H", None),
            ("a first #ifndef, and the #define of another name", text.replace("#define QBM_REDIS_PARSER_H", "#define QB_ONE"),
             unit, 0, None, "small.h:1: #ifndef QBM_REDIS_PARSER_H", None),
            ("a first #ifndef, and an #undef of its name", text.replace("#define QBM_REDIS_PARSER_H", "#undef QBM_REDIS_PARSER_H"),
             unit, 0, None, "small.h:1: #ifndef QBM_REDIS_PARSER_H", None),
            ("a guard that ends before the file does", text + "namespace qb::redis {}\n", unit, 0, None,
             "small.h:1: #ifndef QBM_REDIS_PARSER_H", None),
            ("a header no unit includes", text, unit.replace('#include "small.h"',
             "namespace qb::redis::parser { template <class Abi = expected<int>> Abi make(int n) { return Abi(n); } }"), 0, None,
             NEITHER, None),
            ("a header the unit reads and the list has not", text, '#include "small-2.h"\n' + unit, 0, None,
             "small-2.h: the unit reads it, and it is not among the headers", None),
            ("as many functions as the floor", text, unit, shared, None, "", None),
            ("one fewer than the floor", text, unit, shared + 1, None,
             f"at least {shared + 1} expected; lower FLOOR in scripts/expected_abi.py, a number for each compiler, only in a "
             f"change that takes functions out of the parser's headers", None),
            ("a function that uses expected, no longer read so", text, unit, 0, {"make", "gone"},
             "gone is named in EXPECTED_USERS (uses expected) and is not read so", None),
            ("a definition with no symbol in one object", text, unit, 0, None, "one: no symbol in the C++23 object",
             on("23", definitions=lambda held: {k: v._replace(names=set()) if v.path == "one" else v for k, v in held.items()})),
            ("a function whose body has no line", text, unit, 0, None, f"C++20: {two}: no body read", on("20", bodies=without(two))),
            ("a method that one object alone has", text, unit, 0, None, f"the C++20 object alone defines {new}",
             on("20", definitions=renamed, symbols=lambda held: {**held, new: there}, bodies=lambda held: {**held, new: ["ret"]})),
            ("a symbol of the parser with no body, in one object", text, unit, 0, None, f"C++20: {new}: no body read",
             on("20", symbols=lambda held: {**held, new: there})),
            ("a class of which one function is left", text, unit, 0, None, "Two is named in SCOPES",
             on("23", definitions=lambda held: {k: v for k, v in held.items() if not v.path.startswith("Two::")})),
            ("another last line", text, unit, 0, None, f"one name, two bodies (C++20, C++23): {one}",
             on("23", bodies=lambda held: {**held, one: held[one] + ["ret"]})),
            *((f"the control {name} not read", text, unit, 0, None, f"the control {name} has two bodies and was not told so",
               on(mode, symbols=without(name), bodies=without(name))) for name in CONTROLS for mode in MODES),
            ("bodies read without the symbols they call", text, unit, 0, None,
             f"the control {CONTROLS[-1]} has two bodies and was not told so",
             lambda held: {m: r._replace(bodies={k: [x for x in v if not x.startswith("R_")] for k, v in r.bodies.items()})
                           for m, r in held.items()}),
            ("the third control, an instruction more", text, unit, 0, None, "differ by more than the symbol they call",
             on("23", bodies=lambda held: {**held, CONTROLS[-1]: held[CONTROLS[-1]] + ["ret"]})),
            ("the fourth control not found", text, unit, 0, None, f"{BLIND}, a control",
             lambda held: {m: r._replace(calls=r.calls - {BLIND}) for m, r in held.items()}),
        ]
        more = [(f"rest-{n}", *entry) for n, entry in enumerate(rest)]
        asked = len(CASES) + len(rest) + 1
        with ThreadPoolExecutor(os.cpu_count() or 4) as pool:
            wrong = list(pool.map(case, enumerate(CASES)))
            wrong += list(pool.map(lambda e: answered(e[1], small(e[0], e[2], e[3], e[4], e[5]), e[6], e[7]), more))
        for label, link, target, words in (("a linked header", "parser/b.h", "../far.h", ""),
                                           ("a link to nothing", "parser/b.h", "../no.h", "parser/b.h: no file"),
                                           ("a linked directory", "parser/more", "../../redis", "parser/more: no file"),
                                           ("no parser.h", "", "", "parser.h: no file"),
                                           ("no directory parser", "parser.h", "far.h", "parser")):
            top = os.path.join(work, label, "src", "qbm", "redis")
            os.makedirs(os.path.join(top, "parser", "below"))
            files = ["parser.h", "far.h", "parser/a.h", "parser/below/c.h"]
            if label == "no directory parser":
                shutil.rmtree(os.path.join(top, "parser"))
                files = ["far.h"]
            for name in files[label == "no parser.h":]:
                open(os.path.join(top, name), "w", encoding="utf-8").close()
            if link:
                os.symlink(target, os.path.join(top, link))
            try:
                said = "" if len(headers_of(os.path.join(work, label))) == 4 else "a header not listed"
            except (Unreadable, OSError) as why:
                said = str(why)
            asked += 1
            if (words not in said) if words else said:
                wrong.append(f"{label}: wanted `{words}`, and it said: {said}")
        call, mov = "  4:\tcall 9 <_Z1fv+0x9>", "  4:\tlea 0x0(%rip),%rdi        # b <_Z1fv+0xb>"
        for one_line, other, alike in (
                (call, "  5c:\tcall 9 <_Z1gv+0x19>", True), (call, "  4:\tcall 8 <_Z1fv+0x9>", False),
                (mov, "  9:\tlea 0x0(%rip),%rdi        # 10 <_Z1gv+0x10>", True), (mov, mov.replace("rdi", "rsi"), False),
                ("  4:\tadrp x0, 0 <_Z1fv>\t// 12", "  4:\tadrp x0, 0 <_Z1gv>\t// 14", True),
                (" 5: R_X86_64_PC32\t.rodata+0x1c", " 5: R_X86_64_PC32\t.rodata-0x4", True),
                (" 5: R_X86_64_PC32\t.L___asan_gen_.12", " 5: R_X86_64_PC32\t.L___asan_gen_.7", True),
                (" 5: R_X86_64_PC32\t.LC12", " 5: R_X86_64_PC32\t.rodata", False),
                (" 5: R_X86_64_PLT32\t_Z1fv-0x4", " 5: R_X86_64_PLT32\t_Z1gv-0x4", False),
                (" 5: R_X86_64_PC32\tdata+0x4", " 5: R_X86_64_PC32\tdata+0x8", False)):
            asked += 1
            if (compared(one_line) == compared(other)) != alike:
                wrong.append(f"{one_line!r} and {other!r}: wanted {'alike' if alike else 'told apart'}")
        whole_text = run([reader, "-std=c++20", "-fsyntax-only", "-x", "c++", "-Xclang", "-dump-raw-tokens",
                          tree.headers[0]])
        half = whole_text[:whole_text.rindex("\t\tLoc=<")]
        for label, said, words in (("the tokens as said", whole_text, ""), ("none", "", "its tokens end before it does"),
                                   ("tokens that stop half way", half, "its tokens end before it does"),
                                   ("a token of another form", whole_text.replace("raw_identifier 'one'", "'one'", 1),
                                    "a token not read: 'one'")):
            try:
                answer = "" if tokens_in(said, "small.h") else "none"
            except Unreadable as why:
                answer = str(why)
            asked += 1
            if (words not in answer) if words else answer:
                wrong.append(f"{label}: wanted `{words}`, and it said: {answer}")
        own = "inline int own() { return 1; }\n#endif"
        for label, more, words in (
                ("read by both", "", []),
                ("one mode's own", MODE + own, ["small.h:12: own: read by C++23 alone, and compared with nothing"]),
                ("the other's", f"{MODE}#else\n{own}",
                 ["small.h:13: own: read by C++20 alone, and compared with nothing"])):
            asked += 1
            findings, _, _, said = whole(small(label, SMALL_HEADER.replace("@", more), unit), compiler, reader, objdump,
                                         emit)
            if findings or said != words:
                wrong.append(f"a function {label}: wanted {words}, and it said: {said} {findings}")
        high = small("margin", text, unit)
        if compare(high._replace(floor=shared - MARGIN - 1), readings)[0][-1:] != [
                f"{shared} functions of the parser are defined by both language modes' objects, and the floor of "
                f"{shared - MARGIN - 1} would let more than {MARGIN} of them go: raise FLOOR in scripts/expected_abi.py"]:
            wrong.append("a floor far under what is read: not refused")
        short = compare(high._replace(floor=shared + 1), readings)[0]
        asked += 1
        if len(short) != 1 or told(["another"] * 50 + short + ["another"]) != ["another"] * 40 + short:
            wrong.append(f"too few functions behind forty other findings: not told: {short}")
        return [w for w in wrong if w], asked


def reader_for(compiler: str) -> str:
    """A Clang that says what the headers hold: the one named, the compiler itself, or the version the lane names."""
    name, version = (os.environ.get(v, "") for v in READER)
    for word in filter(None, (name, compiler, version and f"clang++-{version}", "clang++")):
        path = shutil.which(word)
        if path and "__clang__" in run([path, "-dM", "-E", "-x", "c++", os.devnull]):
            return path
    raise Unreadable(f"no clang++ to read the headers with: name one in {READER[0]}")


def main(argv: list[str]) -> int:
    if len(argv) < 4:
        print(__doc__, file=sys.stderr)
        return 2
    module, qb, compiler, flags = os.path.abspath(argv[1]), os.path.abspath(argv[2]), argv[3], argv[4:]
    objdump = os.environ.get("OBJDUMP", "objdump")
    try:
        with tempfile.TemporaryDirectory(prefix="qb-expected-abi-") as work:
            probe = os.path.join(work, "probe.o")
            run([compiler, "-c", "-x", "c++", os.devnull, "-o", probe])
            with open(probe, "rb") as fh:
                if fh.read(4) != b"\x7fELF":
                    print(f"{compiler} makes no ELF object here: the comparison of the parser's functions reads ELF names "
                          f"only (a Mach-O or COFF object spells and holds them otherwise), so nothing was compared. Run "
                          f"this check on Linux.", file=sys.stderr)
                    return 1
        kind = "clang" if "__clang__" in run([compiler, "-dM", "-E", "-x", "c++", os.devnull]) else "gcc"
        # Every function that is no template is in the object, called or not: each compiler has its option for that, and
        # Clang's holds at -O0 alone.
        emit = "-femit-all-decls" if kind == "clang" else "-fkeep-inline-functions"
        reader = reader_for(compiler)
        tree = Tree(headers_of(module), os.path.join(module, "src", "qbm", "redis", "parser"),
                    os.path.join(module, "tests", "abi", "parser-cross-standard.cpp"),
                    [*flags, f"-I{qb}/src", f"-I{module}/src", "-DQB_EXPECTED_ABI_PARSER_EVERY=1"], FLOOR[kind],
                    EXPECTED_USERS, SCOPES)
        findings, shared, defined, alone = whole(tree, compiler, reader, objdump, emit)
        for finding in told(findings):
            print(finding, file=sys.stderr)
        if findings:
            print(f"{len(findings)} in all, under {compiler} {emit}. A function with one name and two bodies needs a "
                  f"template discriminator; a selection in these headers is kept out of them; what has no object is given "
                  f"an instance in tests/abi/parser-cross-standard.cpp", file=sys.stderr)
            return 1
        wrong, asked = controls(compiler, reader, objdump, emit)
    except (Unreadable, OSError) as why:
        print(f"expected_abi: UNREADABLE, {why}", file=sys.stderr)
        return 2
    for line in alone:
        print(line)
    for line in wrong:
        print(f"a control answered otherwise: {line}", file=sys.stderr)
    if wrong:
        return 1
    print(f"parser functions one name in both language modes: {shared} (at least {FLOOR[kind]}), each one body; the "
          f"{defined} functions its {len(tree.headers)} headers write a body for are in each object (read by "
          f"{os.path.basename(reader)}), {len(alone)} more in one alone; the {len(EXPECTED_USERS)} functions that use "
          f"expected are read in each, under names that tell the modes apart; {asked} controls answered as planted")
    return 0


if __name__ == "__main__":
    sys.exit(bounded(lambda: main(sys.argv), 270))
