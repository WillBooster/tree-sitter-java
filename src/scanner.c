#include "tree_sitter/parser.h"

#include "identifierRanges.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum TokenType {
  LINE_COMMENT_BODY,
  LINE_COMMENT_END,
  BLOCK_COMMENT_BODY,
  BLOCK_COMMENT_END,
  JAVA_WHITESPACE,
  STRING_FRAGMENT,
  NON_U_STRING_FRAGMENT,
  MULTILINE_STRING_FRAGMENT,
  NON_U_MULTILINE_STRING_FRAGMENT,
  ERROR_SENTINEL,
  IDENTIFIER,
};

// grammar.js fails unless this lists the grammar's keywords that an identifier could spell, sorted in ASCII order.
static const char *const KEYWORDS[] = {
  "_", "abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class", "const", "continue",
  "default", "do", "double", "else", "enum", "exports", "extends", "false", "final", "finally", "float", "for",
  "goto", "if", "implements", "import", "instanceof", "int", "interface", "long", "module", "native", "new", "null",
  "open", "opens", "package", "permits", "private", "protected", "provides", "public", "record", "requires", "return",
  "sealed", "short", "static", "strictfp", "super", "switch", "synchronized", "this", "throw", "throws", "to",
  "transient", "transitive", "true", "try", "uses", "void", "volatile", "when", "while", "with", "yield",
};

#define KEYWORD_COUNT (sizeof(KEYWORDS) / sizeof(KEYWORDS[0]))
#define MAX_KEYWORD_LENGTH (sizeof("synchronized") - 1)
#define SPELLING_OVERFLOW (MAX_KEYWORD_LENGTH + 1)

// Offsets into KEYWORDS for first byte '_' (0x5f) through 'y' (0x79), plus trailing KEYWORD_COUNT sentinel.
static const uint8_t KEYWORD_FIRST_CHAR_OFFSET[] = {
  0, 1, 1, 3, 6, 12, 15, 19, 24, 25, 25, 31, 31, 31, 32, 33, 36, 38, 44, 44, 47, 54, 62, 63, 65, 68, 68, 69,
};
_Static_assert(sizeof(KEYWORD_FIRST_CHAR_OFFSET) == ('y' - '_') + 2, "KEYWORD_FIRST_CHAR_OFFSET size");

typedef struct {
  bool odd_backslashes;
  bool encoded;
} Translation;

static int hex_value(int32_t character) {
  uint32_t digit = (uint32_t)character - '0';
  if (digit < 10) return (int)digit;
  uint32_t hex = ((uint32_t)character | 32u) - 'a';
  return hex < 6 ? (int)(hex + 10) : -1;
}

// The lookahead is 0 at the end of the input, so only a 0 needs the call of `eof`.
static bool next_character(TSLexer *lexer, Translation *state, int32_t *character) {
  if (lexer->lookahead == 0 && lexer->eof(lexer)) return false;
  *character = lexer->lookahead;
  lexer->advance(lexer, false);
  bool eligible = state->encoded || !state->odd_backslashes;
  if (*character == '\\' && eligible && lexer->lookahead == 'u') {
    do {
      lexer->advance(lexer, false);
    } while (lexer->lookahead == 'u');
    *character = 0;
    for (unsigned i = 0; i < 4; i++) {
      int digit = hex_value(lexer->lookahead);
      if (digit < 0) return false;
      *character = (*character << 4) | digit;
      lexer->advance(lexer, false);
    }
    state->encoded = true;
  } else {
    state->encoded = false;
  }
  state->odd_backslashes = *character == '\\' && !state->odd_backslashes;
  return true;
}

// Combines an encoded surrogate pair into one code point; any other encoded surrogate yields -1, which no token accepts.
static bool next_code_point(TSLexer *lexer, Translation *state, int32_t *character) {
  if (!next_character(lexer, state, character)) return false;
  if (!state->encoded || *character < 0xd800 || *character > 0xdbff) return true;
  int32_t high = *character;
  *character = -1;
  if (lexer->lookahead != '\\') return true;
  int32_t low;
  if (!next_character(lexer, state, &low) || !state->encoded || low < 0xdc00 || low > 0xdfff) return true;
  *character = 0x10000 + ((high - 0xd800) << 10) + (low - 0xdc00);
  return true;
}

static bool whitespace(int32_t character) {
  return character == ' ' || character == '\t' || character == '\f' || character == '\r' || character == '\n';
}

static bool ascii_identifier_start(int32_t character) {
  return (((uint32_t)character | 32u) - 'a') < 26 || character == '_' || character == '$';
}

static bool ascii_identifier_part(int32_t character) {
  return (((uint32_t)character | 32u) - 'a') < 26 || ((uint32_t)character - '0') < 10 || character == '_' ||
         character == '$';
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

static bool scan_whitespace(TSLexer *lexer, Translation *state) {
  int32_t character;
  do {
    while (whitespace(lexer->lookahead)) {
      lexer->advance(lexer, false);
      state->encoded = false;
      state->odd_backslashes = false;
    }
    lexer->mark_end(lexer);
  } while (next_character(lexer, state, &character) && whitespace(character));
  lexer->result_symbol = JAVA_WHITESPACE;
  return true;
}

// Reads the characters before which a comment body cannot end, which exclude the start of a line terminator or a `/`,
// raw or encoded, and the end of the input, and returns the last one, or `previous` if it reads none.
static int32_t skip_comment_characters(TSLexer *lexer, Translation *state, int32_t previous) {
  for (;;) {
    int32_t next = lexer->lookahead;
    if (next == '\\' || next == '\r' || next == '\n' || next == '/' || next == 0) return previous;
    lexer->advance(lexer, false);
    state->encoded = false;
    state->odd_backslashes = false;
    previous = next;
  }
}

static bool scan_comment_body(TSLexer *lexer, Translation *state, bool line) {
  int32_t character = 0;
  lexer->result_symbol = line ? LINE_COMMENT_BODY : BLOCK_COMMENT_BODY;
  for (;;) {
    int32_t previous = skip_comment_characters(lexer, state, character);
    lexer->mark_end(lexer);
    if (!next_character(lexer, state, &character)) return true;
    if (line ? (character == '\r' || character == '\n') : (previous == '*' && character == '/')) return true;
  }
}

typedef struct {
  char text[MAX_KEYWORD_LENGTH];
  unsigned length;
} Spelling;

static void spell_ascii(Spelling *spelling, int32_t character) {
  if (spelling->length < MAX_KEYWORD_LENGTH) {
    spelling->text[spelling->length++] = (char)character;
  } else {
    spelling->length = SPELLING_OVERFLOW;
  }
}

// Adds a character of an identifier to the spelling that a keyword comparison sees. No keyword contains an ignorable
// character, and `compare_keyword` relies on the spelling holding no NUL, which one would otherwise put there.
static void spell(Spelling *spelling, int32_t character) {
  if (spelling->length > MAX_KEYWORD_LENGTH) return;
  if (character >= 0 && character < 0x80 && !ascii_ignorable(character)) {
    spell_ascii(spelling, character);
  } else {
    spelling->length = SPELLING_OVERFLOW;
  }
}

static int compare_keyword(const char *keyword, const Spelling *spelling) {
  for (unsigned i = 1; i < spelling->length; i++) {
    int order = (unsigned char)keyword[i] - (unsigned char)spelling->text[i];
    if (order != 0) return order;
  }
  return (unsigned char)keyword[spelling->length];
}

static bool is_keyword(const Spelling *spelling) {
  if (spelling->length == 0 || spelling->length > MAX_KEYWORD_LENGTH) return false;
  unsigned bucket = (unsigned)(unsigned char)spelling->text[0] - '_';
  if (bucket > ('y' - '_')) return false;
  unsigned low = KEYWORD_FIRST_CHAR_OFFSET[bucket];
  unsigned high = KEYWORD_FIRST_CHAR_OFFSET[bucket + 1];
  while (low < high) {
    unsigned middle = (low + high) / 2;
    int order = compare_keyword(KEYWORDS[middle], spelling);
    if (order == 0) return true;
    if (order < 0) low = middle + 1;
    else high = middle;
  }
  return false;
}

// Reads the next character of an identifier, or marks the end of the identifier before it and returns false;
// `character` is then the character that ends it, if it could be read.
static bool next_identifier_part(TSLexer *lexer, Translation *state, int32_t *character) {
  bool escaped = lexer->lookahead == '\\';
  if (escaped) {
    lexer->mark_end(lexer);
    if (!next_code_point(lexer, state, character)) return false;
  } else {
    *character = lexer->lookahead;
  }
  bool part = identifier_part(*character) && (escaped || *character != 0 || !lexer->eof(lexer));
  if (!escaped) {
    if (part) {
      lexer->advance(lexer, false);
    } else {
      lexer->mark_end(lexer);
    }
  }
  return part;
}

static void scan_ascii_identifier_run(TSLexer *lexer, Spelling *spelling) {
  if (spelling->length > MAX_KEYWORD_LENGTH) {
    while (ascii_identifier_part(lexer->lookahead)) lexer->advance(lexer, false);
    return;
  }
  while (ascii_identifier_part(lexer->lookahead)) {
    spell_ascii(spelling, lexer->lookahead);
    lexer->advance(lexer, false);
  }
}

// Reads an identifier, but leaves a word that may be a keyword, including the `non` of `non-sealed`, to the generated
// lexer, which knows where each keyword is valid. Keywords spelled with a Unicode escape or an ignorable character are
// unsupported: the generated lexer reads neither, so it may split such a word at the escape.
static bool scan_identifier(TSLexer *lexer, Translation *state, int32_t character) {
  Spelling spelling;
  spelling.length = character < '_' ? SPELLING_OVERFLOW : 0;
  for (;;) {
    spell(&spelling, character);
    scan_ascii_identifier_run(lexer, &spelling);
    if (!next_identifier_part(lexer, state, &character)) break;
  }
  lexer->result_symbol = IDENTIFIER;
  return !(is_keyword(&spelling) ||
           (character == '-' && spelling.length == 3 && spelling.text[0] == 'n' && spelling.text[1] == 'o' &&
            spelling.text[2] == 'n'));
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

// Reads the content of a string literal up to its next quote or backslash; `non_u` refuses a leading `u`. Before a line
// terminator, raw or encoded, it yields an empty ERROR_SENTINEL, which no rule accepts, so that the parser detects the
// unterminated literal there; otherwise, the fallback lexing of error recovery would read the line terminator as
// whitespace, which is valid between any two tokens, and continue the literal on the next line.
static bool scan_string_fragment(TSLexer *lexer, bool non_u) {
  if (lexer->lookahead == '\\' || lexer->lookahead == '\r' || lexer->lookahead == '\n') {
    Translation state = {false, false};
    int32_t character;
    lexer->result_symbol = ERROR_SENTINEL;
    lexer->mark_end(lexer);
    return next_character(lexer, &state, &character) && (character == '\r' || character == '\n');
  }
  if (non_u && lexer->lookahead == 'u') return false;
  lexer->result_symbol = non_u ? NON_U_STRING_FRAGMENT : STRING_FRAGMENT;
  return scan_fragment_characters(lexer, false);
}

// Reads one quote, raw or encoded as `\u0022`.
static bool scan_quote(TSLexer *lexer) {
  if (lexer->lookahead == '"') {
    lexer->advance(lexer, false);
    return true;
  }
  if (lexer->lookahead != '\\') return false;
  lexer->advance(lexer, false);
  if (lexer->lookahead != 'u') return false;
  do {
    lexer->advance(lexer, false);
  } while (lexer->lookahead == 'u');
  for (const char *digit = "0022"; *digit; digit++) {
    if (lexer->lookahead != *digit) return false;
    lexer->advance(lexer, false);
  }
  return true;
}

// Reads the content of a text block up to its next quote or backslash; `non_u` refuses a leading `u`. One or two leading
// quotes, raw or encoded, belong to the fragment, but three close the text block and are left to the generated lexer.
static bool scan_multiline_string_fragment(TSLexer *lexer, bool non_u) {
  lexer->result_symbol = non_u ? NON_U_MULTILINE_STRING_FRAGMENT : MULTILINE_STRING_FRAGMENT;
  if (lexer->lookahead != '"' && lexer->lookahead != '\\') {
    if (non_u && lexer->lookahead == 'u') return false;
    return scan_fragment_characters(lexer, true);
  }
  if (!scan_quote(lexer)) return false;
  lexer->mark_end(lexer);
  if (lexer->lookahead == '"' || lexer->lookahead == '\\') {
    if (!scan_quote(lexer)) return true;
    lexer->mark_end(lexer);
    if (lexer->lookahead == '"' || lexer->lookahead == '\\') {
      return !scan_quote(lexer);
    }
  }
  scan_fragment_characters(lexer, true);
  return true;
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

static bool scan_comment_end(TSLexer *lexer, const bool *valid_symbols) {
  lexer->result_symbol = valid_symbols[LINE_COMMENT_END] ? LINE_COMMENT_END : BLOCK_COMMENT_END;
  if (valid_symbols[LINE_COMMENT_END]) lexer->mark_end(lexer);
  if (valid_symbols[LINE_COMMENT_END] && lexer->eof(lexer)) return true;
  Translation state = {false, false};
  int32_t character;
  if (!next_character(lexer, &state, &character)) return false;
  if (valid_symbols[LINE_COMMENT_END]) return character == '\r' || character == '\n';
  return character == '/';
}

// Reads Java whitespace, an identifier, or, outside error recovery, a comment body.
static bool scan_token(TSLexer *lexer, const bool *valid_symbols, bool recovery) {
  Translation state = {false, false};
  int32_t character = lexer->lookahead;
  // An ASCII character other than a backslash needs no decoding, and only the ones checked here start a token below.
  if (ascii_identifier_start(character)) {
    lexer->advance(lexer, false);
    return scan_identifier(lexer, &state, character);
  }
  if (character < 0x80 && character != '\\' && character != '/' && character != 0x1a && !whitespace(character)) {
    return false;
  }
  if (!next_code_point(lexer, &state, &character)) return false;
  if (valid_symbols[JAVA_WHITESPACE] && (whitespace(character) || (character == 0x1a && lexer->eof(lexer)))) return scan_whitespace(lexer, &state);
  // A word that is no keyword stays one token where no identifier is valid either, so that the generated lexer does
  // not read a keyword from its start (e.g. `extends` from `extendsα`).
  if (identifier_start(character)) return scan_identifier(lexer, &state, character);
  if (recovery || character != '/' || !next_character(lexer, &state, &character)) return false;
  bool line = character == '/' && valid_symbols[LINE_COMMENT_BODY];
  if (!line && !(character == '*' && valid_symbols[BLOCK_COMMENT_BODY])) return false;
  return scan_comment_body(lexer, &state, line);
}

bool tree_sitter_java_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
  (void)payload;
  // Error recovery makes every external symbol valid, including ERROR_SENTINEL, which no rule accepts. There, reading a
  // string fragment would swallow ordinary code, such as a closing brace, and a comment end could not tell a line
  // comment from a block comment. Raw whitespace stays a token there, which lets recovery resume in any state after
  // skipping an unrecognized character.
  if (valid_symbols[ERROR_SENTINEL]) return scan_token(lexer, valid_symbols, true);
  if (valid_symbols[STRING_FRAGMENT] || valid_symbols[NON_U_STRING_FRAGMENT]) {
    return scan_string_fragment(lexer, !valid_symbols[STRING_FRAGMENT]);
  }
  if (valid_symbols[MULTILINE_STRING_FRAGMENT] || valid_symbols[NON_U_MULTILINE_STRING_FRAGMENT]) {
    return scan_multiline_string_fragment(lexer, !valid_symbols[MULTILINE_STRING_FRAGMENT]);
  }
  if (valid_symbols[LINE_COMMENT_END] || valid_symbols[BLOCK_COMMENT_END]) return scan_comment_end(lexer, valid_symbols);
  if (valid_symbols[JAVA_WHITESPACE]) {
    // Raw whitespace becomes the padding of the next token, which places a missing token that error recovery inserts
    // right after the preceding token instead of on the line of the next one.
    while (whitespace(lexer->lookahead)) lexer->advance(lexer, true);
  }
  return scan_token(lexer, valid_symbols, false);
}
