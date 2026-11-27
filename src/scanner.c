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
};

#define NO_COLUMN 0xFFFF

typedef struct {
  uint16_t indents[256];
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
  // The column at which a NEWLINE was last supplied before a closing
  // bracket or a line-ending comma (NO_COLUMN when none since the last
  // DEDENT or line end), so that one NEWLINE is supplied per suite there.
  uint16_t closer_col;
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
  s->indents[0] = 0;
  s->indent_len = 1;
  s->closer_col = NO_COLUMN;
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
  buffer[i++] = (char)(s->closer_col & 0xFF);
  buffer[i++] = (char)(s->closer_col >> 8);

  for (unsigned j = 0; j < s->indent_len; j++) {
    buffer[i++] = (char)(s->indents[j] & 0xFF);
    buffer[i++] = (char)(s->indents[j] >> 8);
  }
  return i;
}

void tree_sitter_nim_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
  Scanner *s = (Scanner *)payload;
  if (length < 7) return;

  unsigned i = 0;
  s->indent_len = (uint8_t)buffer[i++];
  s->pending_dedents = (uint8_t)buffer[i++];
  s->pending_indent = buffer[i++] != 0;
  s->eof_newline_emitted = buffer[i++] != 0;
  s->after_dedent = buffer[i++] != 0;
  s->closer_col = (uint16_t)(uint8_t)buffer[i++];
  s->closer_col |= (uint16_t)((uint8_t)buffer[i++] << 8);

  if (s->indent_len == 0) s->indent_len = 1;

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

  // Emit queued INDENT/DEDENT tokens first
  if (s->pending_indent && valid[INDENT]) {
    s->pending_indent = false;
    lexer->result_symbol = INDENT;
    return true;
  }
  if (s->pending_dedents > 0 && valid[DEDENT]) {
    s->pending_dedents--;
    s->after_dedent = true;
    lexer->result_symbol = DEDENT;
    return true;
  }
  // A statement whose inline suite took the line's NEWLINE
  // (`onCleanup proc() = x` as the last line of a suite) still needs its
  // own NEWLINE before the queued DEDENTs.
  if (s->pending_dedents > 0 && !recovering && valid[NEWLINE] &&
      !valid[DEDENT] && s->closer_col != NO_COLUMN - 1) {
    s->closer_col = NO_COLUMN - 1;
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
      !continues_construct(lexer)) {
    // Zero-width: continues_construct marked the end before it peeked.
    s->after_dedent = false;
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
    if (valid[NEWLINE] && s->closer_col != col) {
      s->closer_col = col;
      lexer->mark_end(lexer);
      lexer->result_symbol = NEWLINE;
      return true;
    }
    if (valid[DEDENT] && s->closer_col == col && s->indent_len > 1) {
      s->indent_len--;
      s->closer_col = NO_COLUMN;
      lexer->mark_end(lexer);
      lexer->result_symbol = DEDENT;
      return true;
    }
  }

  // The same at a comma that ends a line: `f(proc(): T = x,` (NEWLINE only)
  // and `f(proc(v) =` with a body whose last line ends in `,` (NEWLINE, then
  // DEDENTs while the next line is indented less than the suite). A comma
  // inside brackets does not reach here (no NEWLINE is valid there); a
  // command continued after a line-ending comma (`echo a,` and the rest on
  // the next line) would be cut, and is not supported.
  if (!recovering && lexer->lookahead == ',' && (valid[NEWLINE] || valid[DEDENT])) {
    uint16_t col = (uint16_t)lexer->get_column(lexer);
    lexer->mark_end(lexer);
    int next_indent = indent_after_line_end_comma(lexer);
    if (next_indent >= 0 && valid[NEWLINE] && s->closer_col != col) {
      // An inline suite (`proc(): T = x,`) needs only the NEWLINE.
      s->closer_col = col;
      lexer->result_symbol = NEWLINE;
      return true;
    }
    if (next_indent >= 0 && next_indent < s->indents[s->indent_len - 1]) {
      if (valid[DEDENT] && s->closer_col == col) {
        s->indent_len--;
        s->closer_col = NO_COLUMN;
        lexer->result_symbol = DEDENT;
        return true;
      }
    }
    return false;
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
    s->closer_col = NO_COLUMN;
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
          if (s->indent_len < 256) {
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
