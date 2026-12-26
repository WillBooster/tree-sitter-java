#include "tree_sitter/parser.h"

#include "identifierRanges.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum TokenType {
  LINE_COMMENT,
  BLOCK_COMMENT,
  STRING_FRAGMENT,
  MULTILINE_STRING_FRAGMENT,
  RECOVERY_WHITESPACE,
  ERROR_SENTINEL,
  IDENTIFIER,
};

#define MAX_KEYWORD_LENGTH (sizeof("synchronized") - 1)

static int hex_value(int32_t character) {
  uint32_t digit = (uint32_t)character - '0';
  if (digit < 10) return (int)digit;
  uint32_t hex = ((uint32_t)character | 32u) - 'a';
  return hex < 6 ? (int)(hex + 10) : -1;
}

// Reads a Unicode escape at a backslash and returns its UTF-16 code unit, or -1 if it is malformed.
static int32_t scan_unicode_escape(TSLexer *lexer) {
  lexer->advance(lexer, false);
  if (lexer->lookahead != 'u') return -1;
  do {
    lexer->advance(lexer, false);
  } while (lexer->lookahead == 'u');
  int32_t unit = 0;
  for (unsigned i = 0; i < 4; i++) {
    int digit = hex_value(lexer->lookahead);
    if (digit < 0) return -1;
    unit = (unit << 4) | digit;
    lexer->advance(lexer, false);
  }
  return unit;
}

// Combines an escaped surrogate pair into one code point. A malformed escape or an unpaired high surrogate yields -1; an
// unpaired low surrogate is returned as is, since no identifier contains it.
static int32_t scan_escaped_code_point(TSLexer *lexer) {
  int32_t high = scan_unicode_escape(lexer);
  if (high < 0xd800 || high > 0xdbff) return high;
  if (lexer->lookahead != '\\') return -1;
  int32_t low = scan_unicode_escape(lexer);
  if (low < 0xdc00 || low > 0xdfff) return -1;
  return 0x10000 + ((high - 0xd800) << 10) + (low - 0xdc00);
}

static bool whitespace(int32_t character) {
  return character == ' ' || character == '\t' || character == '\f' || character == '\r' || character == '\n';
}

static bool ascii_identifier_start(int32_t character) {
  return (((uint32_t)character | 32u) - 'a') < 26 || character == '_' || character == '$';
}

static bool ascii_identifier_part(int32_t character) {
  return ascii_identifier_start(character) || ((uint32_t)character - '0') < 10;
}

// Returns the class of a character that is not ASCII.
static unsigned identifier_class(int32_t character) {
  unsigned block = sizeof(IDENTIFIER_BLOCKS) / sizeof(IDENTIFIER_BLOCKS[0]) - 1;
  while (character < IDENTIFIER_BLOCKS[block].first) block--;
  const uint8_t *run = &IDENTIFIER_RUNS[IDENTIFIER_BLOCKS[block].offset];
  uint32_t end = (uint32_t)IDENTIFIER_BLOCKS[block].first;
  unsigned class = IDENTIFIER_OTHER;
  for (;;) {
    uint32_t value = 0;
    unsigned shift = 0;
    do {
      value |= (*run & 0x7fu) << shift;
      shift += 7;
    } while (*run++ & 0x80u);
    end += value >> 1;
    if ((uint32_t)character < end) return class;
    class = (class + 1 + (value & 1)) % IDENTIFIER_CLASS_COUNT;
  }
}

static bool identifier_start(int32_t character) {
  if (character < 0x80) return ascii_identifier_start(character);
  return identifier_class(character) == IDENTIFIER_START;
}

static bool ascii_ignorable(int32_t character) {
  return character <= 8 || (character >= 0x0e && character <= 0x1b) || character == 0x7f;
}

static bool identifier_part(int32_t character) {
  if (character < 0) return false;
  if (character < 0x80) return ascii_identifier_part(character) || ascii_ignorable(character);
  return identifier_class(character) != IDENTIFIER_OTHER;
}

// Reads a comment, which the end of the input also ends. The generated lexer cannot read it, because the runtime reports
// bytes that are not UTF-8 as an error in every token except those of this scanner, and comments of older sources contain
// ISO-8859-1.
static bool skip_comment(TSLexer *lexer) {
  lexer->advance(lexer, false);
  if (lexer->lookahead == '/') {
    lexer->result_symbol = LINE_COMMENT;
    while (lexer->lookahead != '\n' && lexer->lookahead != '\r' && !(lexer->lookahead == 0 && lexer->eof(lexer))) {
      lexer->advance(lexer, false);
    }
  } else if (lexer->lookahead == '*') {
    lexer->result_symbol = BLOCK_COMMENT;
    lexer->advance(lexer, false);
    lexer->scan_block_comment(lexer, 0);
  } else {
    return false;
  }
  return true;
}

static void skip_whitespace_and_comments(TSLexer *lexer) {
  do {
    while (whitespace(lexer->lookahead)) lexer->advance(lexer, false);
  } while (lexer->lookahead == '/' && skip_comment(lexer));
}

static bool starts_word(TSLexer *lexer) {
  return lexer->lookahead == '\\' || identifier_start(lexer->lookahead);
}

// Tells whether an operand follows `yield`. At the start of a statement, the only place where the keyword is valid, a
// variable of that name is followed by an assignment, an update, a selector, or a colon instead.
static bool precedes_yield_operand(TSLexer *lexer) {
  int32_t character = lexer->lookahead;
  if (starts_word(lexer) || character == '"' || character == '\'' || character == '!' || character == '~' ||
      character == '(' || ((uint32_t)character - '0') < 10) {
    return true;
  }
  if (character != '.' && character != '+' && character != '-') return false;
  lexer->advance(lexer, false);
  if (character == '.') return ((uint32_t)lexer->lookahead - '0') < 10;
  if (lexer->lookahead != character) return lexer->lookahead != '=';
  lexer->advance(lexer, false);
  skip_whitespace_and_comments(lexer);
  return starts_word(lexer) || lexer->lookahead == '(';
}

// Reads the operator `instanceof`, the only word that can follow an operand.
static bool scan_instanceof(TSLexer *lexer) {
  for (const char *expected = "instanceof"; *expected; expected++) {
    if (lexer->lookahead != *expected) return false;
    lexer->advance(lexer, false);
  }
  return !identifier_part(lexer->lookahead);
}

// Tells from the text after a word whether it is a contextual keyword or an identifier of the same spelling. The caller
// has marked the end of the word, so the runtime does not include the text read here in the token.
static bool is_identifier_in_context(TSLexer *lexer, const char *spelling) {
  if (strcmp(spelling, "yield") == 0) {
    skip_whitespace_and_comments(lexer);
    return !precedes_yield_operand(lexer);
  }
  if (strcmp(spelling, "module") == 0 || strcmp(spelling, "open") == 0 || strcmp(spelling, "record") == 0 ||
      strcmp(spelling, "sealed") == 0) {
    skip_whitespace_and_comments(lexer);
    return (lexer->lookahead != '@' && !starts_word(lexer)) || scan_instanceof(lexer);
  }
  return false;
}

static bool has_identifier_part(TSLexer *lexer) {
  return identifier_part(lexer->lookahead) && (lexer->lookahead != 0 || !lexer->eof(lexer));
}

static bool advance_identifier_part(TSLexer *lexer) {
  if (lexer->lookahead == '\\') return identifier_part(scan_escaped_code_point(lexer));
  if (!has_identifier_part(lexer)) return false;
  lexer->advance(lexer, false);
  return true;
}

static bool scan_possible_keyword(TSLexer *lexer, char *spelling) {
  unsigned length = 0;
  while (length < MAX_KEYWORD_LENGTH &&
         ((lexer->lookahead >= 'a' && lexer->lookahead <= 'z') || lexer->lookahead == '_')) {
    spelling[length++] = (char)lexer->lookahead;
    lexer->advance(lexer, false);
  }
  spelling[length] = '\0';
  return length && lexer->lookahead != '\\' && !has_identifier_part(lexer);
}

// Only the generated lexer knows which keywords are active. A Unicode suffix can turn a keyword
// prefix into an identifier, so the scanner must check the whole word before deferring to it.
static bool scan_word(TSLexer *lexer) {
  if (lexer->lookahead == '\\') {
    if (!identifier_start(scan_escaped_code_point(lexer))) return false;
  } else {
    if (!identifier_start(lexer->lookahead)) return false;
    char spelling[MAX_KEYWORD_LENGTH + 1];
    if (scan_possible_keyword(lexer, spelling)) {
      lexer->mark_end(lexer);
      if (!is_identifier_in_context(lexer, spelling)) return false;
      lexer->result_symbol = IDENTIFIER;
      return true;
    }
  }
  do {
    while (ascii_identifier_part(lexer->lookahead)) lexer->advance(lexer, false);
    lexer->mark_end(lexer);
  } while (advance_identifier_part(lexer));
  lexer->result_symbol = IDENTIFIER;
  return true;
}

// Reads the characters of a fragment, which excludes quotes, backslashes, and, outside text blocks, line terminators,
// and marks its end.
static bool scan_fragment_characters(TSLexer *lexer, bool multiline) {
  bool read = false;
  for (;;) {
    int32_t character = lexer->lookahead;
    if ((character == 0 && lexer->eof(lexer)) || character == '"' || character == '\\' ||
        (!multiline && (character == '\r' || character == '\n'))) {
      break;
    }
    lexer->advance(lexer, false);
    read = true;
  }
  lexer->mark_end(lexer);
  return read;
}

// Reads the content of a string literal up to its next quote or backslash. Before a line terminator, it yields an empty
// ERROR_SENTINEL, which no rule accepts, so that the parser detects the unterminated literal there; otherwise, the
// fallback lexing of error recovery would read the line terminator as whitespace, which is valid between any two tokens,
// and continue the literal on the next line.
static bool scan_string_fragment(TSLexer *lexer) {
  if (lexer->lookahead == '\r' || lexer->lookahead == '\n') {
    lexer->result_symbol = ERROR_SENTINEL;
    return true;
  }
  lexer->result_symbol = STRING_FRAGMENT;
  return scan_fragment_characters(lexer, false);
}

// Reads the content of a text block up to its next quote or backslash. One or two leading quotes belong to the fragment,
// but three close the text block and are left to the generated lexer.
static bool scan_multiline_string_fragment(TSLexer *lexer) {
  lexer->result_symbol = MULTILINE_STRING_FRAGMENT;
  unsigned quotes = 0;
  while (lexer->lookahead == '"') {
    if (++quotes == 3) return false;
    lexer->advance(lexer, false);
  }
  return scan_fragment_characters(lexer, true) || quotes > 0;
}

void *tree_sitter_java_external_scanner_create(void) { return NULL; }
void tree_sitter_java_external_scanner_destroy(void *payload) { (void)payload; }
unsigned tree_sitter_java_external_scanner_serialize(void *payload, char *buffer) {
  (void)payload;
  (void)buffer;
  return 0;
}
void tree_sitter_java_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
  (void)payload;
  (void)buffer;
  (void)length;
}

bool tree_sitter_java_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
  (void)payload;
  // Error recovery makes every external symbol valid. A string fragment would then swallow the rest of the input, whereas
  // whitespace as a token lets the parser resume in any state after it skips an unrecognized character.
  if (valid_symbols[ERROR_SENTINEL]) {
    if (whitespace(lexer->lookahead)) {
      do {
        lexer->advance(lexer, false);
      } while (whitespace(lexer->lookahead));
      lexer->mark_end(lexer);
      lexer->result_symbol = RECOVERY_WHITESPACE;
      return true;
    }
  } else {
    if (valid_symbols[STRING_FRAGMENT]) return scan_string_fragment(lexer);
    if (valid_symbols[MULTILINE_STRING_FRAGMENT]) return scan_multiline_string_fragment(lexer);
    while (whitespace(lexer->lookahead)) lexer->advance(lexer, true);
  }
  if (lexer->lookahead != '/') return scan_word(lexer);
  if (!skip_comment(lexer)) return false;
  lexer->mark_end(lexer);
  return true;
}
