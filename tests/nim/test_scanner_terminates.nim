## Every parse ends, and the scanner's zero-width tokens never repeat.
##
## WHY.  The external scanner (src/scanner.c) supplies some tokens without
## consuming input: INDENT, DEDENT, the NEWLINE a statement needs at a closing
## bracket or at a comma that ends a line, and the end of a proc literal's
## same-line body.  A NEWLINE on its own is a valid (empty) statement, so a
## scanner that can supply one again at the same position makes the parser
## accept an unbounded run of empty statements there: the parse never ends,
## memory grows until the process dies, and an editor that links the grammar
## dies with it.  Two rules that re-armed each other did exactly that on
##   echo a,
##     b
##   foo x,
##     y
## A corpus test cannot catch this well: `tree-sitter test` would hang, not
## fail.  This test parses such inputs with a deadline (the runtime's
## progress callback) and fails when a parse does not finish in time.
##
## WHAT.  For each input: the parse finishes within `DeadlineSeconds`, and,
## for the inputs that are valid Nim, the tree has no ERROR or MISSING node.
## Inputs that are not valid Nim (a command continued on a line indented no
## deeper than the command, which the Nim compiler rejects with "invalid
## indentation") only have to finish.  Each input is also parsed a second
## time by the same parser, which must give the same tree: the scanner's
## state must not leak from one parse into the next.
##
## Usage: nim c -r tests/nim/test_scanner_terminates.nim
## `-d:tsnSrcDir=DIR` builds against another grammar's src/ (parser.c and
## scanner.c), e.g. to show that this test fails on a scanner that loops.
##
## NO MOCKS: the real tree-sitter runtime, the real generated parser and the
## real scanner, compiled from this checkout.

import std/[monotimes, os, strutils, times]

const
  repoRoot = currentSourcePath().parentDir().parentDir().parentDir()
  tsnSrcDir {.strdefine.} = repoRoot / "src"
  DeadlineSeconds = 10

{.passL: "-ltree-sitter".}
{.passC: "-I" & tsnSrcDir.}
{.compile(tsnSrcDir / "parser.c", "-I" & tsnSrcDir).}
{.compile(tsnSrcDir / "scanner.c", "-I" & tsnSrcDir).}

type
  TSLanguage {.importc, header: "<tree_sitter/api.h>".} = object
  TSParser {.importc, header: "<tree_sitter/api.h>".} = object
  TSTree {.importc, header: "<tree_sitter/api.h>".} = object
  TSNode {.importc, header: "<tree_sitter/api.h>".} = object
  TSPoint {.importc, header: "<tree_sitter/api.h>".} = object
  TSParseState {.importc, header: "<tree_sitter/api.h>".} = object
  # The two callbacks are declared `pointer`: Nim's `cstring` is `char *`
  # and the runtime's read callback returns `const char *`, which C does not
  # accept as the same function type. The procs below have the C signatures.
  TSInput {.importc, header: "<tree_sitter/api.h>".} = object
    payload: pointer
    read: pointer
    encoding: cint
    decode: pointer
  TSParseOptions {.importc, header: "<tree_sitter/api.h>".} = object
    payload: pointer
    progress_callback: pointer

proc tree_sitter_nim(): ptr TSLanguage {.importc.}
proc ts_parser_new(): ptr TSParser {.importc, header: "<tree_sitter/api.h>".}
proc ts_parser_delete(p: ptr TSParser) {.importc, header: "<tree_sitter/api.h>".}
proc ts_parser_reset(p: ptr TSParser) {.importc, header: "<tree_sitter/api.h>".}
proc ts_parser_set_language(p: ptr TSParser, l: ptr TSLanguage): bool {.importc,
    header: "<tree_sitter/api.h>".}
proc ts_parser_parse_with_options(p: ptr TSParser, old: ptr TSTree, input: TSInput,
    options: TSParseOptions): ptr TSTree {.importc, header: "<tree_sitter/api.h>".}
proc ts_tree_delete(t: ptr TSTree) {.importc, header: "<tree_sitter/api.h>".}
proc ts_tree_root_node(t: ptr TSTree): TSNode {.importc, header: "<tree_sitter/api.h>".}
proc ts_node_has_error(n: TSNode): bool {.importc, header: "<tree_sitter/api.h>".}
proc ts_node_string(n: TSNode): cstring {.importc, header: "<tree_sitter/api.h>".}
proc c_free(p: pointer) {.importc: "free", header: "<stdlib.h>".}

type Source = object
  text: cstring
  len: uint32

var deadline: MonoTime

proc pastDeadline(state: ptr TSParseState): bool {.cdecl.} =
  ## Returning true cancels the parse; ts_parser_parse_with_options then
  ## returns nil.
  getMonoTime() > deadline

proc readSource(payload: pointer, byteIndex: uint32, position: TSPoint,
                bytesRead: ptr uint32): cstring {.cdecl.} =
  let src = cast[ptr Source](payload)
  if byteIndex >= src.len:
    bytesRead[] = 0
    return cstring("")
  bytesRead[] = src.len - byteIndex
  cast[cstring](cast[uint](src.text) + byteIndex.uint)

type Outcome = object
  finished: bool
  hasError: bool
  tree: string

proc parseWithDeadline(p: ptr TSParser, text: string): Outcome =
  var src = Source(text: text.cstring, len: text.len.uint32)
  let input = TSInput(payload: addr src, read: cast[pointer](readSource),
                      encoding: 0, decode: nil)
  let options = TSParseOptions(payload: nil,
                               progress_callback: cast[pointer](pastDeadline))
  deadline = getMonoTime() + initDuration(seconds = DeadlineSeconds)
  let tree = ts_parser_parse_with_options(p, nil, input, options)
  if tree == nil:
    # A cancelled parse leaves the parser mid-parse; start the next afresh.
    ts_parser_reset(p)
    return Outcome(finished: false)
  let root = ts_tree_root_node(tree)
  let s = ts_node_string(root)
  result = Outcome(finished: true, hasError: ts_node_has_error(root), tree: $s)
  c_free(s)
  ts_tree_delete(tree)

proc repeated(s: string, n: int): string =
  for _ in 1 .. n: result.add s

let validInputs = [
  # The input that looped: two commands continued after a line-ending comma.
  "echo a,\n  b\nfoo x,\n  y\n",
  "echo a,\n  b\nfoo x,\n  y",
  "echo a,  # note\n  b\nfoo x,  # note\n  y\n",
  "echo a,\n  b\n",
  "echo a,\n  b",
  repeated("echo a,\n  b\n", 200),
  "proc f() =\n  echo a,\n    b\n  foo x,\n    y\n  z()\n",
  "proc f() =\n  if c:\n    echo a,\n      b\n    foo x,\n      y\n  z()\n",
  # The forms the zero-width tokens exist for, next to such commands.
  "g(proc(): int = a,\n  proc(v: int) =\n    discard,\n  b)\necho a,\n  b\n",
  "proc f() =\n  g(proc() =\n    echo a,\n      b)\n  foo x,\n    y\n",
  "proc f() =\n  foo x, proc() = y,\n    z\n  w()\n",
  "proc f() =\n  batch proc() =\n    echo a,\n      b\n  foo x,\n    y\n",
  "let s = [1,\n  2]\necho a,\n  b\n",
]

let invalidInputs = [
  # Rejected by the Nim compiler ("invalid indentation"); must still end.
  "echo a,\nb\nfoo x,\ny\n",
  "proc f() =\n  echo a,\nb\n  foo x,\ny\n",
  repeated("echo a,\n", 200),
  repeated("foo x,\n  ", 100),
  repeated("g(proc() =\n  echo a,\n", 50),
  repeated("f(a,\n", 100) & repeated(")", 100),
  repeated("  )\n,\n", 100),
  repeated(" ", 1000) & "echo a,\n" & repeated("(", 300) & "\n,",
]

var failures = 0
let parser = ts_parser_new()
doAssert ts_parser_set_language(parser, tree_sitter_nim()), "cannot load the Nim grammar"

proc check(text: string, mustBeClean: bool) =
  let label = text.replace("\n", "\\n")
  let shown = if label.len > 70: label[0 ..< 70] & "..." else: label
  let first = parseWithDeadline(parser, text)
  if not first.finished:
    inc failures
    echo "FAIL (no end within ", DeadlineSeconds, " s): ", shown
    return
  if mustBeClean and first.hasError:
    inc failures
    echo "FAIL (ERROR node): ", shown
    echo "  ", first.tree
    return
  let second = parseWithDeadline(parser, text)
  if not second.finished or second.tree != first.tree:
    inc failures
    echo "FAIL (second parse differs): ", shown
    return
  echo "ok: ", shown

for text in validInputs: check(text, mustBeClean = true)
for text in invalidInputs: check(text, mustBeClean = false)
ts_parser_delete(parser)

if failures > 0:
  echo failures, " of ", validInputs.len + invalidInputs.len, " inputs failed"
  quit(1)
echo "all ", validInputs.len + invalidInputs.len, " inputs ended",
  " (", validInputs.len, " without an error)"
