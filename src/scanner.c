#include <tree_sitter/parser.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum TokenType {
  INDENT,
  DEDENT,
  NEWLINE,
  SOFT_NEWLINE,
  COMMENT,
  // Operator tokens classified by precedence (from Nim's lexer.nim getPrecedence)
  OP0_ARROW,       // -> ~> => and operators ending in [-~=]>
  OP1_ASSIGNMENT,  // operators ending in = (except == != <= >= and ~= ?=)
  OP2_MISC,        // @ : ? operators (default precedence tier)
  OP3_OR,          // or xor (keywords, not scanned here)
  OP4_AND,         // and (keyword, not scanned here)
  OP5_CMP,         // = < > ! operators (comparison tier)
  OP6_RANGE,       // .. operators
  OP7_AMP,         // & operators
  OP8_ADD,         // + - ~ | operators
  OP9_MUL,         // * / % \ operators
  OP10_POW,        // $ ^ operators
  // Zero-width, at the start of a proc literal's same-line body. It records
  // that such a body is open on this line, so that a comma ending the line
  // ends it (`g(proc(): int = a,`): the NEWLINE that ends the body is equally
  // valid after a command's argument (`echo a,` and the rest on the next
  // line), and the parser's valid-token sets do not tell the two apart.
  PROC_INLINE_BODY_START,
};

#define NO_COLUMN 0xFFFF
// The deepest indentation stack the scanner keeps; its length must fit in
// the one byte that serialize writes for it.
#define MAX_INDENTS 255

typedef struct {
  uint16_t indents[MAX_INDENTS];
  uint16_t indent_len;
  uint16_t pending_dedents;
  bool pending_indent;
  bool eof_newline_emitted;
  // True from a DEDENT that a line start queued until the next token. A
  // statement whose last part is an indented suite (`x = proc() =` and its
  // body, `batch proc() =`, `foo(x, proc() =`) still needs the NEWLINE that
  // ends its line, and that NEWLINE was consumed before the suite's body
  // ended; the scanner then supplies it, zero-width, after the DEDENTs.
  bool after_dedent;
  // The column at which the scanner last supplied a zero-width NEWLINE
  // (NO_COLUMN when none since the last line end or the last DEDENT, other
  // than one at the end of the input). Every zero-width NEWLINE below
  // is supplied only when this guard allows it, and sets it: a NEWLINE on
  // its own is a valid (empty) statement, so a rule that could supply one
  // again at the same position would make the parser accept an unbounded
  // run of empty statements there. One field for all the rules, so that
  // no rule can re-arm another.
  uint16_t zw_newline_col;
  // True from a PROC_INLINE_BODY_START until the end of its line, or until
  // a zero-width NEWLINE at a closing bracket or a comma ends the body.
  bool proc_body_open;
} Scanner;

// Check if character is a valid operator character
static bool is_operator_char(int32_t c) {
  switch (c) {
    case '=': case '+': case '-': case '*': case '/':
    case '<': case '>': case '@': case '$': case '~':
    case '&': case '%': case '|': case '!': case '?':
    case '^': case '.': case ':': case '\\':
      return true;
    default:
      return false;
  }
}

static void advance(TSLexer *lexer, bool skip) { lexer->advance(lexer, skip); }
static bool is_newline(int32_t c) { return c == '\n' || c == '\r'; }

static void reset_state(Scanner *s) {
  memset(s, 0, sizeof(*s));
  s->indents[0] = 0;
  s->indent_len = 1;
  s->zw_newline_col = NO_COLUMN;
}

static void consume_newline(TSLexer *lexer) {
  if (lexer->lookahead == '\r') {
    advance(lexer, true);
    if (lexer->lookahead == '\n') advance(lexer, true);
  } else {
    advance(lexer, true);
  }
}

static uint32_t consume_indent(TSLexer *lexer) {
  uint32_t indent = 0;
  while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
    if (lexer->lookahead == '\t') indent += 8;
    else indent += 1;
    advance(lexer, true);
  }
  return indent;
}

static bool scan_line_comment(TSLexer *lexer) {
  while (lexer->lookahead && !is_newline(lexer->lookahead)) {
    advance(lexer, false);
  }
  lexer->mark_end(lexer);
  return true;
}

static bool scan_block_comment(TSLexer *lexer, bool doc) {
  // Block comment nesting follows Nim's strict rules:
  // - #[ ... ]# only nests with #[ and ]#
  // - ##[ ... ]## only nests with ##[ and ]##
  // They don't mix: ##[ inside #[ doesn't start a nested level
  int nesting = 1;

  while (lexer->lookahead) {
    if (lexer->lookahead == '#') {
      advance(lexer, false);
      if (doc) {
        // Doc comment (##[): only ##[ opens a nested level
        if (lexer->lookahead == '#') {
          advance(lexer, false);
          if (lexer->lookahead == '[') {
            advance(lexer, false);
            nesting++;
          }
        }
      } else {
        // Regular comment (#[): only #[ opens a nested level
        // Must check it's not ##[ (which should be ignored in regular comments)
        if (lexer->lookahead == '[') {
          advance(lexer, false);
          nesting++;
        }
        // Note: if we see ## here, we just continue - it's not a nesting opener
      }
      continue;
    }
    if (lexer->lookahead == ']') {
      advance(lexer, false);
      if (lexer->lookahead == '#') {
        advance(lexer, false);
        if (doc) {
          // Doc comment: only ]## closes a level
          if (lexer->lookahead == '#') {
            advance(lexer, false);
            nesting--;
            if (nesting == 0) {
              lexer->mark_end(lexer);
              return true;
            }
          }
          // ]# alone doesn't close doc comments
        } else {
          // Regular comment: ]# closes a level
          nesting--;
          if (nesting == 0) {
            lexer->mark_end(lexer);
            return true;
          }
        }
        continue;
      }
      continue;
    }
    advance(lexer, false);
  }

  lexer->mark_end(lexer);
  return true;
}

static bool scan_comment(TSLexer *lexer) {
  advance(lexer, false);
  if (lexer->lookahead == '#') {
    advance(lexer, false);
    if (lexer->lookahead == '[') {
      advance(lexer, false);
      return scan_block_comment(lexer, true);
    }
    return scan_line_comment(lexer);
  }
  if (lexer->lookahead == '[') {
    advance(lexer, false);
    return scan_block_comment(lexer, false);
  }
  return scan_line_comment(lexer);
}

// Get precedence based on Nim's lexer.nim getPrecedence function
// Returns the token type for the operator
static int get_operator_precedence(const char *op, int len) {
  if (len == 0) return -1;

  char first = op[0];
  char last = op[len - 1];
  char penultimate = len >= 2 ? op[len - 2] : '\0';

  // Arrow operators: last char is '>' and penultimate is one of '-' '~' '='
  // e.g., ->, ~>, =>, <->, ***=>
  if (last == '>' && (penultimate == '-' || penultimate == '~' || penultimate == '=')) {
    return OP0_ARROW;
  }

  // Assignment operators: end in '=' but NOT if first char is = < > ! ~ ?
  // According to Nim's lexer, operators starting with = < > ! are ALWAYS
  // comparison operators (precedence 5), regardless of length or whether they end in =
  // So ===, !==, <<=, >>= etc. are all comparison operators, not assignment.
  // Operators starting with ~ or ? also keep their first-char precedence.
  if (last == '=' && len >= 2) {
    // Check if first char makes it a comparison operator (not assignment)
    if (first == '=' || first == '<' || first == '>' || first == '!' ||
        first == '~' || first == '?') {
      // These are NOT assignment operators - fall through to first-char classification
    } else {
      return OP1_ASSIGNMENT;
    }
  }

  // Classify by first character (Nim's primary rule)
  switch (first) {
    case '$': case '^':
      return OP10_POW;

    case '*': case '%': case '/': case '\\':
      return OP9_MUL;

    case '+': case '-': case '~': case '|':
      return OP8_ADD;

    case '&':
      return OP7_AMP;

    case '.':
      // Dot operators are always at range/dot tier (OP6)
      // This includes .., ..<, and dot-operators like .+ .* etc.
      return OP6_RANGE;

    case '=': case '<': case '>': case '!':
      return OP5_CMP;

    case '@': case ':': case '?':
      return OP2_MISC;

    default:
      return OP2_MISC;  // Default precedence
  }
}

// Scan an operator and classify it
static bool scan_operator(TSLexer *lexer, const bool *valid) {
  if (!is_operator_char(lexer->lookahead)) {
    return false;
  }

  // Don't scan operators that would conflict with other grammar rules
  // These are handled directly in grammar.js:
  // - '=' alone (assignment)
  // - '.' alone (dot access)
  // - ':' alone (type annotation, etc.)
  // - '..' and '..<' (range operators - too common to scan here)

  char op[64];
  int len = 0;
  int32_t first = lexer->lookahead;

  // Collect operator characters
  while (is_operator_char(lexer->lookahead) && len < 63) {
    op[len++] = (char)lexer->lookahead;
    advance(lexer, false);
  }
  op[len] = '\0';

  // Skip single-character operators that are handled in grammar.js
  if (len == 1) {
    switch (first) {
      case '=': case '.': case ':': case '+': case '-':
      case '*': case '/': case '<': case '>': case '&':
      case '@': case '$': case '~': case '^': case '|':
      case '%': case '!': case '?': case '\\':
        return false;
    }
  }

  // Skip '..' and '..<' - these are fundamental and handled in grammar.js
  if (len == 2 && op[0] == '.' && op[1] == '.') {
    return false;
  }
  if (len == 3 && op[0] == '.' && op[1] == '.' && op[2] == '<') {
    return false;
  }

  int prec = get_operator_precedence(op, len);
  if (prec < 0) return false;

  // Check if this token type is valid in current parse context
  if (valid[prec]) {
    lexer->result_symbol = prec;
    lexer->mark_end(lexer);
    return true;
  }

  return false;
}

void *tree_sitter_nim_external_scanner_create(void) {
  Scanner *s = (Scanner *)calloc(1, sizeof(Scanner));
  if (s) reset_state(s);
  return s;
}

void tree_sitter_nim_external_scanner_destroy(void *payload) {
  free(payload);
}

unsigned tree_sitter_nim_external_scanner_serialize(void *payload, char *buffer) {
  Scanner *s = (Scanner *)payload;
  unsigned i = 0;
  buffer[i++] = (char)s->indent_len;
  buffer[i++] = (char)s->pending_dedents;
  buffer[i++] = (char)(s->pending_indent ? 1 : 0);
  buffer[i++] = (char)(s->eof_newline_emitted ? 1 : 0);
  buffer[i++] = (char)(s->after_dedent ? 1 : 0);
  buffer[i++] = (char)(s->zw_newline_col & 0xFF);
  buffer[i++] = (char)(s->zw_newline_col >> 8);
  buffer[i++] = (char)(s->proc_body_open ? 1 : 0);

  for (unsigned j = 0; j < s->indent_len; j++) {
    buffer[i++] = (char)(s->indents[j] & 0xFF);
    buffer[i++] = (char)(s->indents[j] >> 8);
  }
  return i;
}

void tree_sitter_nim_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
  Scanner *s = (Scanner *)payload;
  // The runtime passes no state (length 0) to reset the scanner, at the
  // start of a parse and before any external token was scanned; the state
  // of the last scan must not leak into it.
  // https://tree-sitter.github.io/tree-sitter/creating-parsers/4-external-scanners.html#deserialize
  reset_state(s);
  if (length < 8) return;

  unsigned i = 0;
  s->indent_len = (uint8_t)buffer[i++];
  s->pending_dedents = (uint8_t)buffer[i++];
  s->pending_indent = buffer[i++] != 0;
  s->eof_newline_emitted = buffer[i++] != 0;
  s->after_dedent = buffer[i++] != 0;
  s->zw_newline_col = (uint16_t)(uint8_t)buffer[i++];
  s->zw_newline_col |= (uint16_t)((uint8_t)buffer[i++] << 8);
  s->proc_body_open = buffer[i++] != 0;

  if (s->indent_len == 0) s->indent_len = 1;
  if (s->indent_len > MAX_INDENTS) s->indent_len = MAX_INDENTS;

  for (unsigned j = 0; j < s->indent_len && i + 1 < length; j++) {
    uint16_t lo = (uint8_t)buffer[i++];
    uint16_t hi = (uint8_t)buffer[i++];
    s->indents[j] = lo | (hi << 8);
  }
}

// Whether the next word continues the construct a DEDENT just closed a suite
// of (`elif`, `else`, `of`, `except`, `finally`, `do`): no NEWLINE goes
// between them. Peeks without moving the token end (the caller marked it).
static bool continues_construct(TSLexer *lexer) {
  static const char *words[] = {"elif", "else", "of", "except", "finally", "do"};
  char w[10];
  int n = 0;
  lexer->mark_end(lexer);
  while (n < 9 && ((lexer->lookahead >= 'a' && lexer->lookahead <= 'z') ||
                   (lexer->lookahead >= 'A' && lexer->lookahead <= 'Z') ||
                   (lexer->lookahead >= '0' && lexer->lookahead <= '9') ||
                   lexer->lookahead == '_')) {
    w[n++] = (char)lexer->lookahead;
    advance(lexer, false);
  }
  w[n] = '\0';
  for (unsigned k = 0; k < sizeof(words) / sizeof(words[0]); k++) {
    if (strcmp(w, words[k]) == 0) return true;
  }
  return false;
}

// At a `,`: the indentation of the next non-blank line when the comma is the
// last token of its line (a comment may follow), else -1. Advances the lexer;
// the caller marked the token end before.
static int indent_after_line_end_comma(TSLexer *lexer) {
  advance(lexer, false);
  while (lexer->lookahead == ' ' || lexer->lookahead == '\t') advance(lexer, false);
  if (lexer->lookahead == '#') {
    while (lexer->lookahead != 0 && !is_newline(lexer->lookahead)) advance(lexer, false);
  }
  if (!is_newline(lexer->lookahead)) return -1;
  for (;;) {
    while (is_newline(lexer->lookahead)) advance(lexer, false);
    int n = 0;
    while (lexer->lookahead == ' ') { n++; advance(lexer, false); }
    if (lexer->lookahead == 0) return 0;
    if (!is_newline(lexer->lookahead)) return n;
  }
}

// At `{` of a line's first token: whether the line is `{. ... .}` followed by
// `=` (a routine header's pragma and body start). Advances the lexer; the
// NEWLINE token's end is already marked.
static bool pragma_then_equals(TSLexer *lexer) {
  advance(lexer, false);
  if (lexer->lookahead != '.') return false;
  advance(lexer, false);
  int32_t prev = 0;
  while (lexer->lookahead != 0 && !is_newline(lexer->lookahead)) {
    if (prev == '.' && lexer->lookahead == '}') {
      advance(lexer, false);
      while (lexer->lookahead == ' ' || lexer->lookahead == '\t') advance(lexer, false);
      if (lexer->lookahead != '=') return false;
      advance(lexer, false);
      return lexer->lookahead != '=';
    }
    prev = lexer->lookahead;
    advance(lexer, false);
  }
  return false;
}

bool tree_sitter_nim_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid) {
  Scanner *s = (Scanner *)payload;
  // During error recovery the parser accepts every external token; the
  // zero-width tokens below are then not supplied.
  bool recovering = valid[INDENT] && valid[DEDENT] && valid[NEWLINE] &&
                    valid[OP0_ARROW] && valid[OP10_POW];

  // A deeper line that opens no suite (a routine header's pragma on a line
  // of its own, `proc p(h: int)` and then `{.importjs: "...".}`): the parser
  // takes no INDENT at its first token, so the indentation that the line
  // start pushed comes off the stack again. Kept, it would queue a DEDENT
  // at the next line at the outer column that no suite takes, and the rule
  // below that supplies a NEWLINE before queued DEDENTs would fire inside
  // the statements after it. INDENT is valid only right after a NEWLINE, so
  // the first token of the line is where the parser decides.
  if (s->pending_indent && !valid[INDENT] && !recovering) {
    s->pending_indent = false;
    if (s->indent_len > 1) s->indent_len--;
  }

  // Emit queued INDENT/DEDENT tokens first
  if (s->pending_indent && valid[INDENT]) {
    s->pending_indent = false;
    lexer->result_symbol = INDENT;
    return true;
  }
  if (s->pending_dedents > 0 && valid[DEDENT]) {
    s->pending_dedents--;
    s->after_dedent = true;
    s->zw_newline_col = NO_COLUMN;
    lexer->result_symbol = DEDENT;
    return true;
  }
  // A statement whose inline suite took the line's NEWLINE
  // (`onCleanup proc() = x` as the last line of a suite) still needs its
  // own NEWLINE before the queued DEDENTs.
  // Once per line (or per DEDENT), not once per column: a later token of the
  // same line needs none.
  if (s->pending_dedents > 0 && !recovering && valid[NEWLINE] &&
      !valid[DEDENT] && s->zw_newline_col == NO_COLUMN) {
    s->zw_newline_col = (uint16_t)lexer->get_column(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = NEWLINE;
    return true;
  }
  // A line that ends inside a statement's suite: the statement needs its
  // NEWLINE before the next DEDENT, or after the last one, unless the next
  // word continues the construct (`else:` after `if`, `of`, `except`, ...).
  // The state survives tokens the internal lexer scans (`else` of `else:`),
  // so the NEWLINE is supplied only at the line's first token: where the
  // column is the indentation the DEDENTs returned to. Not at the end of the
  // input, where the statement reading of a trailing `try:` would gain an
  // expression reading.
  // Only where no DEDENT can follow: there the statement list goes on, and
  // a NEWLINE would only open a second reading of the line (a `try:` as an
  // expression, the next type of a type section as a new statement).
  if (s->after_dedent && !recovering && valid[NEWLINE] && !valid[DEDENT] &&
      lexer->lookahead != 0 && !is_newline(lexer->lookahead) &&
      lexer->get_column(lexer) == s->indents[s->indent_len - 1] &&
      s->zw_newline_col != lexer->get_column(lexer) &&
      !continues_construct(lexer)) {
    // Zero-width: continues_construct marked the end before it peeked.
    s->after_dedent = false;
    s->zw_newline_col = s->indents[s->indent_len - 1];
    lexer->result_symbol = NEWLINE;
    return true;
  }
  s->after_dedent = false;

  // A suite that ends at a closing bracket on its last line:
  // `untrack(proc(): bool = x)` and `f(proc() =` with the body's last line
  // ending in `)`. The statement before the bracket needs its NEWLINE, and
  // an indented suite its DEDENT; both are supplied zero-width, in turn,
  // while the parser accepts them.
  if (!recovering && (lexer->lookahead == ')' || lexer->lookahead == ']' ||
                      lexer->lookahead == '}')) {
    uint16_t col = (uint16_t)lexer->get_column(lexer);
    if (valid[NEWLINE] && s->zw_newline_col != col) {
      s->zw_newline_col = col;
      s->proc_body_open = false;
      lexer->mark_end(lexer);
      lexer->result_symbol = NEWLINE;
      return true;
    }
    if (valid[DEDENT] && s->zw_newline_col == col && s->indent_len > 1) {
      s->indent_len--;
      s->zw_newline_col = NO_COLUMN;
      lexer->mark_end(lexer);
      lexer->result_symbol = DEDENT;
      return true;
    }
  }

  // The same at a comma that ends a line. A proc literal's same-line body
  // (`g(proc(): int = a,`) ends there: its statement gets the NEWLINE. An
  // indented suite (`f(proc(v) =` and a body whose last line ends in `,`)
  // ends there when the next line is indented less than the suite: its last
  // statement gets its NEWLINE, then the suite its DEDENT, while the next
  // line is indented less than the suite then current. Otherwise the comma
  // continues the statement (`echo a,` with the rest on the next line, which
  // Nim requires to be indented deeper than the statement) and nothing is
  // supplied. A comma inside brackets and outside a suite does not reach
  // here: no NEWLINE is valid there. A same-line suite of a statement
  // (`if c: echo a,`) does not end at the comma either.
  if (!recovering && lexer->lookahead == ',' && (valid[NEWLINE] || valid[DEDENT])) {
    uint16_t col = (uint16_t)lexer->get_column(lexer);
    lexer->mark_end(lexer);
    int next_indent = indent_after_line_end_comma(lexer);
    if (next_indent < 0) return false;
    bool suite_ends = next_indent < s->indents[s->indent_len - 1];
    if (valid[NEWLINE] && s->zw_newline_col != col &&
        (s->proc_body_open || suite_ends)) {
      s->zw_newline_col = col;
      s->proc_body_open = false;
      lexer->result_symbol = NEWLINE;
      return true;
    }
    if (suite_ends && valid[DEDENT] && s->zw_newline_col == col && s->indent_len > 1) {
      s->indent_len--;
      s->zw_newline_col = NO_COLUMN;
      lexer->result_symbol = DEDENT;
      return true;
    }
    return false;
  }

  // At the first token of a proc literal's same-line body (the parser
  // accepts the marker only there). Zero-width; the blanks before it are
  // skipped. A comment or the end of the line or input means no same-line
  // body: fall through to the rules below.
  if (valid[PROC_INLINE_BODY_START] && !recovering) {
    while (lexer->lookahead == ' ' || lexer->lookahead == '\t') advance(lexer, true);
    if (lexer->lookahead != 0 && lexer->lookahead != '#' && !is_newline(lexer->lookahead)) {
      lexer->mark_end(lexer);
      s->proc_body_open = true;
      lexer->result_symbol = PROC_INLINE_BODY_START;
      return true;
    }
  }

  // Comments
  if (valid[COMMENT] && lexer->lookahead == '#') {
    lexer->result_symbol = COMMENT;
    return scan_comment(lexer);
  }

  // EOF handling
  if (lexer->lookahead == 0) {
    if (valid[NEWLINE] && !s->eof_newline_emitted) {
      s->eof_newline_emitted = true;
      while (s->indent_len > 1) {
        s->indent_len--;
        s->pending_dedents++;
      }
      lexer->result_symbol = NEWLINE;
      return true;
    }
    if (valid[DEDENT] && s->pending_dedents > 0) {
      s->pending_dedents--;
      s->after_dedent = true;
      lexer->result_symbol = DEDENT;
      return true;
    }
    if (valid[DEDENT] && s->indent_len > 1) {
      s->indent_len--;
      s->after_dedent = true;
      lexer->result_symbol = DEDENT;
      return true;
    }
    return false;
  }

  // Newline handling
  if (is_newline(lexer->lookahead)) {
    s->zw_newline_col = NO_COLUMN;
    s->proc_body_open = false;
    consume_newline(lexer);
    lexer->mark_end(lexer);

    uint32_t indent = consume_indent(lexer);
    int32_t next = lexer->lookahead;
    bool hard_newline = valid[NEWLINE];

    // A routine header continued by its pragma on a deeper line
    // (`proc f(...): T` and then `{.discardable.} =`) is one line. A pragma
    // statement (`{.emit: ...}`) is not followed by `=` and stays a line.
    if (hard_newline && !recovering && next == '{' &&
        indent > s->indents[s->indent_len - 1] && pragma_then_equals(lexer)) {
      hard_newline = false;
    }

    if (hard_newline) {
      bool blank = is_newline(next) || next == 0;
      bool comment_only = (next == '#');
      uint32_t current = s->indents[s->indent_len - 1];

      if (!blank && !comment_only) {
        if (indent > current) {
          if (s->indent_len < MAX_INDENTS) {
            s->indents[s->indent_len++] = (uint16_t)indent;
            s->pending_indent = true;
          }
        } else if (indent < current) {
          while (s->indent_len > 1 && indent < s->indents[s->indent_len - 1]) {
            s->indent_len--;
            s->pending_dedents++;
          }
        }
      }
    }

    // The next line's first token may need a NEWLINE of its own: when the
    // NEWLINE just scanned ended an inline suite (`result = proc(): V = x`)
    // rather than the statement around it.
    if (hard_newline) s->after_dedent = true;
    lexer->result_symbol = hard_newline ? NEWLINE : SOFT_NEWLINE;
    return true;
  }

  // Try to scan operators
  // Check if any operator token types are valid
  bool any_op_valid = valid[OP0_ARROW] || valid[OP1_ASSIGNMENT] ||
                      valid[OP2_MISC] || valid[OP5_CMP] ||
                      valid[OP6_RANGE] || valid[OP7_AMP] ||
                      valid[OP8_ADD] || valid[OP9_MUL] || valid[OP10_POW];

  if (any_op_valid && is_operator_char(lexer->lookahead)) {
    return scan_operator(lexer, valid);
  }

  return false;
}
