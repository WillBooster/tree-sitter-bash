#include "tree_sitter/array.h"
#include "tree_sitter/parser.h"

#include <string.h>
#include <wctype.h>

// Must match the order of `externals` in grammar.js.
enum TokenType {
    HEREDOC_START,
    HEREDOC_BODY_START,
    HEREDOC_CONTENT,
    HEREDOC_END,
    HEREDOC_ARROW,
    HEREDOC_ARROW_DASH,
    CONCAT,
    FILE_DESCRIPTOR,
    VARIABLE_NAME,
    BARE_DOLLAR,
    EMPTY_VALUE,
    REGEX,
    STRING_CONTENT,
    BACKTICK_OPEN,
    BACKTICK_CLOSE,
    NEWLINE,
    SUBSTITUTION_START,
    SUBSTITUTION_END,
    BRACE_SUBSTITUTION_END,
    BRACKET_SUBSTITUTION_END,
    EXTGLOB_PREFIX,
    LINE_CONTINUATION,
    BRACE_SUBSTITUTION_START,
    BRACKET_SUBSTITUTION_START,
    REGEX_START,
    REGEX_CONCAT,
    CLOSER_LINE_RAW_STRING_START,
    CLOSER_LINE_ANSI_C_STRING_START,
    CLOSER_LINE_RAW_STRING_CONTENT,
    CLOSER_LINE_ANSI_C_STRING_CONTENT,
    JOINED_COMMENT,
    BACKTICK_COMMENT,
    BACKTICK_COMMENT_BOUNDARY,
    ERROR_RECOVERY,
    COMMAND_SUBSTITUTION_START,
    ARITHMETIC_SUBSTITUTION_START,
    ARITHMETIC_CACHE_RESET,
    TIMING_KEYWORD,
    TIMING_OPTION,
    TIMING_TERMINATOR,
    BACKQUOTE_ESCAPE,
    REDIRECT_DESTINATION_START,
    LOOP_DO,
    LOOP_IN,
    LOOP_VARIABLE,
    LOOP_BRACE,
    LOOP_FOR,
    LOOP_SELECT,
    LOOP_HEADER_START,
    ASSIGNMENT_OPERATOR,
    APPEND_ASSIGNMENT_OPERATOR,
    DEFERRED_LOOP_FOR,
    DEFERRED_LOOP_SELECT,
    DEFERRED_LOOP_IN,
    DEFERRED_LOOP_DO,
    DEFERRED_LOOP_VARIABLE,
    DEFERRED_ASSIGNMENT_OPERATOR,
    DEFERRED_APPEND_ASSIGNMENT_OPERATOR,
    DEFERRED_LOOP_TAIL,
    DEFERRED_OPERATOR_TAIL,
    DEFERRED_ASSIGNMENT_NAME,
    DEFERRED_NAME_TAIL,
    BRACKETED_WORD_PREFIX,
    DEFERRED_BRACKETED_WORD_PREFIX,
};

enum { COMMAND_CLOSER_PENDING = 1, ARITHMETIC_DISTANCE = 0x80, ARITHMETIC_DISTANCE_MASK = 0x7f };

typedef Array(int32_t) CodePoints;

// A heredoc whose `<<` operator has been read. Its body starts at the next newline that ends a line
// (not one inside a string) at the substitution depth where the operator appeared, after the bodies
// of heredocs opened earlier at that depth: bash reads a substitution, including the bodies of the
// heredocs inside it, before the body of a heredoc whose operator precedes it on the same line.
typedef struct {
    bool is_raw;
    bool allows_indent;
    bool started;
    // Queued on the same line as a heredoc whose body ended at a line holding the substitution's `)`:
    // bash then reads this body right after that line, wherever the line ends.
    bool deferred;
    uint16_t depth;
    uint16_t delimiter_length;
    uint32_t delimiter_offset;
} Heredoc;

typedef struct {
    Array(Heredoc) heredocs;
    CodePoints heredoc_delimiters;
    // Inside backquotes an unescaped backquote always closes the substitution, so the depth decides
    // whether a backquote opens or closes one.
    uint8_t backtick_depth;
    // The backquotes opened inside double quotes, where bash also removes the backslash before `"`.
    bool backtick_in_string;
    // Internal tokens do not persist scanner state, so suppress concatenation only at the column immediately
    // after a removed escape that follows whitespace, not after the expansion it introduces.
    uint32_t separate_escape_column;
    Array(uint8_t) closers;
    // The regex group depth when each open substitution started, restored when it ends.
    Array(uint16_t) closer_regex_depths;
    // How many closers were open when the backquotes opened; the ones after them are nested inside.
    uint16_t backtick_closers;
    // A heredoc body ended before the end of its line (at a `${ list; }` closer, or at a delimiter
    // followed by more code); the newline that ended the command's line began the body, so a
    // terminator is still owed before what follows.
    bool terminator_owed;
    // The last token of this scanner was a line continuation that ended a line; nothing concatenates at
    // the start of the next one.
    bool after_line_break;
    // The rest of a line that ended a heredoc body at the substitution's `)` is being read: bash reads it
    // with its line continuations removed, even inside single quotes and comments.
    bool joined_line;
    // A line continuation was split before its newline, where a deferred body started; its newline is still
    // to be read, at the end of a word (`in_word`, of a regex if `in_regex`) or between words.
    bool split_continuation;
    bool split_continuation_in_word;
    bool split_continuation_in_regex;
    // A quoted string on a line that ended a body at the substitution's `)` has just opened; its first text
    // token may be empty, so that it always has one and joining them gives its value.
    bool closer_line_string_opened;
    // The last token of this scanner was heredoc text that ended at the start of a line, where the next token
    // of the body starts, avoiding a backward column scan on each content check.
    bool heredoc_line_start;
    // A deferred body after the line that ended a body at the substitution's `)` ends at a line holding a `)`
    // too, so a terminator is owed after that `)`: the number of closers open up to and including it, or 0.
    uint16_t terminator_owed_closers;
    // The number of unclosed parentheses in the regex being read, which hold blanks and metacharacters.
    uint16_t regex_depth;
    uint16_t backtick_regex_depth;
} Scanner;

static inline uint16_t current_depth(Scanner *scanner) {
    return scanner->backtick_depth + scanner->closers.size;
}

static inline uint8_t substitution_closer(uint8_t closer) {
    return closer == COMMAND_CLOSER_PENDING || (closer & ARITHMETIC_DISTANCE) ? ')' : closer;
}

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

static inline bool at_eof(const TSLexer *lexer) { return lexer->lookahead == 0 && lexer->eof(lexer); }

static inline bool is_metacharacter(int32_t c) {
    return c == '|' || c == '&' || c == ';' || c == '(' || c == ')' || c == '<' || c == '>';
}

// Like bash, only a space and a tab are blanks; every other whitespace character, CR included, is part
// of a word.
static inline bool is_blank(int32_t c) { return c == ' ' || c == '\t'; }

static inline bool is_separator(int32_t c) { return is_blank(c) || c == '\n'; }

static inline bool is_ascii_digit(int32_t c) { return (uint32_t)(c - '0') < 10; }

static inline bool is_ascii_lower(int32_t c) { return (uint32_t)(c - 'a') < 26; }

static inline bool is_ascii_alpha(int32_t c) { return ((uint32_t)(c | 0x20) - 'a') < 26; }

static inline bool is_name_start(int32_t c) {
    return (uint32_t)c < 0x80 ? is_ascii_alpha(c) || c == '_' : c >= 0x80 && iswalpha(c);
}

static inline bool is_name_char(int32_t c) {
    return (uint32_t)c < 0x80 ? is_ascii_alpha(c) || is_ascii_digit(c) || c == '_' : c >= 0x80 && iswalnum(c);
}

// Whether `$` followed by `c` begins an expansion inside double quotes or a heredoc body.
static inline bool starts_quoted_expansion(int32_t c) {
    return is_name_start(c) || is_ascii_digit(c) || c == '{' || c == '(' || c == '[' || c == '*' || c == '@' ||
           c == '#' || c == '?' || c == '$' || c == '!' || c == '-';
}

typedef enum { RUN_LEAVES_NEXT, RUN_ESCAPES_NEXT, RUN_REMOVES_LAST } BackslashRun;

// What a run of backslashes does to the character after it. Bash reads the text of backquotes with the
// backslash before `$`, a backquote, or a backslash removed (and before `"` where the backquotes are inside
// double quotes), and then parses what is left. So inside backquotes a run before `$` (or such a `"`) is
// halved and loses its last odd backslash: `\$` leaves the `$` unescaped (RUN_REMOVES_LAST), and `\\$`
// escapes it. Before other non-newline characters, each backslash pair loses one backslash before parsing.
static BackslashRun classify_backslash_run(Scanner *scanner, uint32_t count, int32_t next) {
    // Delimiter backquotes use source parity; line continuations have separate scanner state.
    bool backquoted = scanner->backtick_depth > 0 && next != '`' && next != '\n';
    bool removable = backquoted && (next == '$' || (next == '"' && scanner->backtick_in_string));
    if (removable && count % 4 == 1) {
        return RUN_REMOVES_LAST;
    }
    uint32_t left = backquoted ? (count + !removable) / 2 : count;
    return left % 2 == 1 ? RUN_ESCAPES_NEXT : RUN_LEAVES_NEXT;
}

// Mark only a backslash that may be removed by backquote processing. An entire surviving
// continuation can then be replayed after a rewritten word ends.
static uint32_t read_backslash_run(TSLexer *lexer, uint32_t count, uint32_t carried, bool mark) {
    while (lexer->lookahead == '\\') {
        if (mark && (2 * carried + count) % 4 == 0) lexer->mark_end(lexer);
        advance(lexer);
        count++;
    }
    return count;
}

typedef struct {
    BackslashRun run;
    uint32_t count;
    bool joined;
    bool empty;
    bool deferred_continuation;
} BackquotedBackslashes;

static bool awaits_deferred_body(Scanner *scanner);

// Bash removes source continuations while reading backquotes, then the resulting command text can
// contain another continuation. A remaining backslash can instead escape the next physical line's first character.
// code-gauge-allow functionCognitiveComplexity -- Keep source escape removal and carried continuation state together.
static BackquotedBackslashes read_backquoted_run(Scanner *scanner, TSLexer *lexer, uint32_t count, bool join_lines, bool mark) {
    count = read_backslash_run(lexer, count, 0, mark);
    BackquotedBackslashes result = {.run = classify_backslash_run(scanner, count, lexer->lookahead), .count = count};
    if (scanner->backtick_depth == 0 || lexer->lookahead != '\n') {
        return result;
    }
    uint32_t carried = 0;
    bool literal = false;
    while (lexer->lookahead == '\n') {
        carried += count / 2;
        bool removed = count % 2 != 0;
        if (!removed && (!join_lines || carried % 2 == 0)) {
            // Source escape removal precedes the inner command's deferred heredoc boundary.
            result.deferred_continuation = !join_lines && carried % 2 != 0;
            result.run = result.deferred_continuation ? RUN_ESCAPES_NEXT : RUN_LEAVES_NEXT;
            result.count = count;
            result.empty = !literal && carried <= 1;
            return result;
        }
        if (!removed) {
            literal |= carried > 1;
            carried = 0;
        }
        advance(lexer);
        if (mark && (join_lines || carried == 0)) lexer->mark_end(lexer);
        result.joined = true;
        count = read_backslash_run(lexer, 0, carried, mark);
    }
    // Each retained slash represents a source pair for the shared classifier.
    result.run = classify_backslash_run(scanner, 2 * carried + count, lexer->lookahead);
    bool removable = lexer->lookahead == '$' || (lexer->lookahead == '"' && scanner->backtick_in_string);
    carried += (count + !removable) / 2;
    result.count = count;
    result.empty = !literal && carried == 0;
    return result;
}

typedef enum {
    TEXT_GOES_ON,
    TEXT_ENDS,
    TEXT_ENDS_AT_RUN,
    TEXT_UNREADABLE,
    TEXT_CONTINUED,
    TEXT_CONTINUED_END,
    TEXT_DEFERRED_CONTINUATION,
    TEXT_WORD_BEFORE_DEFERRED_CONTINUATION,
} BackquotedRun;

// After a backslash that bash removes inside backquotes, which is a token of its own.
static bool finish_backquote_escape(TSLexer *lexer, const bool *valid_symbols) {
    lexer->mark_end(lexer);
    lexer->result_symbol = BACKQUOTE_ESCAPE;
    return valid_symbols[BACKQUOTE_ESCAPE];
}

static bool backquote_run_rewrites_word(BackquotedBackslashes result) {
    return result.joined || (result.run == RUN_LEAVES_NEXT && result.count % 2 != 0) ||
           (result.run == RUN_ESCAPES_NEXT && result.count % 2 == 0);
}

// Reads a run of backslashes in a word after the `count` already read, and the character it escapes. The word
// ends at the backslash that bash removes: at the run, or after the backslashes before that one, where the end is
// marked.
// code-gauge-allow functionCognitiveComplexity -- Token kinds share the same escape-run classification and mark.
static BackquotedRun read_word_backslashes(Scanner *scanner, TSLexer *lexer, uint32_t count, bool *rewritten) {
    BackquotedBackslashes result = read_backquoted_run(scanner, lexer, count,
                                                       scanner->joined_line || !awaits_deferred_body(scanner), true);
    *rewritten |= backquote_run_rewrites_word(result);
    if (result.deferred_continuation) {
        return result.empty ? TEXT_DEFERRED_CONTINUATION : TEXT_WORD_BEFORE_DEFERRED_CONTINUATION;
    }
    count = result.count;
    BackslashRun run = result.run;
    if (result.joined && result.empty) {
        return run == RUN_REMOVES_LAST ? TEXT_CONTINUED_END : TEXT_CONTINUED;
    }
    if (run == RUN_REMOVES_LAST) {
        return count == 1 && !result.joined ? TEXT_ENDS_AT_RUN : TEXT_ENDS;
    }
    if (run == RUN_ESCAPES_NEXT) {
        // A backslash-newline continues the line; the word token handles that.
        if (at_eof(lexer) || lexer->lookahead == '\n') {
            return TEXT_UNREADABLE;
        }
        advance(lexer);
    }
    return TEXT_GOES_ON;
}

// Like read_word_backslashes for double-quoted text, in which a newline that starts a deferred body is not escaped;
// the text ends at the run only where it would be empty.
static BackquotedRun read_string_backslashes(Scanner *scanner, TSLexer *lexer, bool line_breaks, bool did_advance) {
    BackquotedBackslashes result = read_backquoted_run(scanner, lexer, 0, !line_breaks, true);
    BackslashRun run = result.run;
    if (run == RUN_REMOVES_LAST) {
        return result.count == 1 && !result.joined && !did_advance ? TEXT_ENDS_AT_RUN : TEXT_ENDS;
    }
    if (run == RUN_ESCAPES_NEXT && !at_eof(lexer) && !(line_breaks && lexer->lookahead == '\n')) {
        advance(lexer);
    }
    return TEXT_GOES_ON;
}

// Code points are serialized as zigzag varints, one byte for code points below 64 and two for the
// rest of ASCII; every int32 round-trips, including the negative value the lexer reports for invalid
// UTF-8.
static unsigned varint_length(int32_t c) {
    uint32_t value = ((uint32_t)c << 1) ^ (uint32_t)(c >> 31);
    unsigned length = 1;
    while (value >= 0x80) {
        value >>= 7;
        length++;
    }
    return length;
}

static unsigned encode_varint(int32_t c, char *out) {
    uint32_t value = ((uint32_t)c << 1) ^ (uint32_t)(c >> 31);
    unsigned length = 0;
    while (value >= 0x80) {
        out[length++] = (char)(0x80 | (value & 0x7F));
        value >>= 7;
    }
    out[length++] = (char)value;
    return length;
}

// Returns 0 when the input ends before the varint does.
static unsigned decode_varint(const char *in, unsigned available, int32_t *c) {
    uint32_t value = 0;
    for (unsigned i = 0; i < available && i < 5; i++) {
        value |= (uint32_t)((unsigned char)in[i] & 0x7F) << (7 * i);
        if (((unsigned char)in[i] & 0x80) == 0) {
            *c = (int32_t)((value >> 1) ^ (0u - (value & 1)));
            return i + 1;
        }
    }
    return 0;
}

// Serialized layout: empty (0 bytes) when every field is at its reset value; otherwise the boolean flags byte, a
// section mask byte, and the active sections in bit order: backquote saved depths (two uint16s), separate-escape
// column (uint32), closer count owing a terminator (uint16), regex depth (uint16), open substitutions (uint16 count,
// one byte each, then saved regex depths as uint16), and heredocs (uint8 count, then flags, uint16 depth, uint16
// delimiter length, and varint code points). `SCANNER_HEADER_SIZE + 1` bounds the fixed overhead when all sections
// are active so `serialized_size` never underestimates a later non-allocating state change.
enum {
    SECTION_BACKTICK = 1 << 0,
    SECTION_BACKTICK_IN_STRING = 1 << 1,
    SECTION_SEPARATE_ESCAPE = 1 << 2,
    SECTION_OWED_CLOSERS = 1 << 3,
    SECTION_REGEX_DEPTH = 1 << 4,
    SECTION_CLOSERS = 1 << 5,
    SECTION_HEREDOCS = 1 << 6,
};
#define SCANNER_HEADER_SIZE (2 + sizeof(uint32_t) + 5 * sizeof(uint16_t))
#define CLOSER_SIZE (1 + sizeof(uint16_t))
#define HEREDOC_HEADER_SIZE (3 + 2 * sizeof(uint16_t))

static inline const int32_t *heredoc_delimiter(const Scanner *scanner, const Heredoc *heredoc) {
    return heredoc->delimiter_length ? scanner->heredoc_delimiters.contents + heredoc->delimiter_offset : NULL;
}

static unsigned serialized_size(Scanner *scanner) {
    unsigned size = SCANNER_HEADER_SIZE + CLOSER_SIZE * scanner->closers.size + 1;
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        const int32_t *delimiter = heredoc_delimiter(scanner, heredoc);
        size += HEREDOC_HEADER_SIZE;
        for (uint16_t j = 0; j < heredoc->delimiter_length; j++) {
            size += varint_length(delimiter[j]);
        }
    }
    return size;
}

static void scanner_reset(Scanner *scanner) {
    array_clear(&scanner->heredocs);
    array_clear(&scanner->heredoc_delimiters);
    scanner->backtick_depth = 0;
    scanner->backtick_in_string = false;
    scanner->separate_escape_column = 0;
    array_clear(&scanner->closers);
    array_clear(&scanner->closer_regex_depths);
    scanner->backtick_closers = 0;
    scanner->terminator_owed = false;
    scanner->after_line_break = false;
    scanner->joined_line = false;
    scanner->split_continuation = false;
    scanner->split_continuation_in_word = false;
    scanner->split_continuation_in_regex = false;
    scanner->closer_line_string_opened = false;
    scanner->heredoc_line_start = false;
    scanner->terminator_owed_closers = 0;
    scanner->regex_depth = 0;
    scanner->backtick_regex_depth = 0;
}

// The body being read: the most deeply nested started heredoc.
static int32_t active_heredoc_index(Scanner *scanner) {
    int32_t active = -1;
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        if (heredoc->started && (active < 0 || heredoc->depth >= array_get(&scanner->heredocs, active)->depth)) {
            active = (int32_t)i;
        }
    }
    return active;
}

// The next body to start: the first deferred heredoc, or else the first unstarted heredoc opened at the
// current substitution depth.
static int32_t next_heredoc_index(Scanner *scanner) {
    uint16_t depth = current_depth(scanner);
    int32_t next = -1;
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        if (heredoc->started) {
            continue;
        }
        if (heredoc->deferred) {
            return (int32_t)i;
        }
        if (next < 0 && heredoc->depth == depth) {
            next = (int32_t)i;
        }
    }
    return next;
}

// An entry without a delimiter belongs to an operator whose delimiter was rejected.
static inline bool is_rejected(const Heredoc *heredoc) { return heredoc->delimiter_length == 0 && !heredoc->is_raw; }

static void remove_heredoc(Scanner *scanner, uint32_t index);

// Drops the unstarted heredocs at the current depth, which were all queued on the line just ended.
static void drop_unstarted_heredocs_at_depth(Scanner *scanner) {
    uint16_t depth = current_depth(scanner);
    for (uint32_t i = scanner->heredocs.size; i > 0; i--) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i - 1);
        if (!heredoc->started && !heredoc->deferred && heredoc->depth == depth) {
            remove_heredoc(scanner, i - 1);
        }
    }
}

// Like bash, drop the heredocs of a substitution that closes before their bodies started.
static void discard_unstarted_heredocs(Scanner *scanner) {
    uint16_t depth = current_depth(scanner);
    for (uint32_t i = scanner->heredocs.size; i > 0; i--) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i - 1);
        if (!heredoc->started && !heredoc->deferred && heredoc->depth > depth) {
            remove_heredoc(scanner, i - 1);
        }
    }
}

static void remove_heredoc(Scanner *scanner, uint32_t index) {
    array_erase(&scanner->heredocs, index);
    if (scanner->heredocs.size == 0) {
        array_clear(&scanner->heredoc_delimiters);
    }
}

typedef enum { LINE_CONTINUES_BODY, LINE_ENDS_BODY, LINE_ENDS_AT_CLOSER } LineEnd;

static bool deferred_body_ends_at_closer_line(Scanner *scanner, TSLexer *lexer);
static void skip_closer_line_remainder(const Scanner *scanner, TSLexer *lexer);
static LineEnd scan_deferred_body(const Scanner *scanner, TSLexer *lexer, const Heredoc *heredoc);
static LineEnd scan_deferred_body_line(const Scanner *scanner, TSLexer *lexer, const Heredoc *heredoc);
static uint32_t match_deferred_delimiter_prefix(const Scanner *scanner, TSLexer *lexer, const Heredoc *heredoc);

// Ends a body at a line that holds the substitution's `)`. Like bash, the bodies still queued on the line
// that began this one are then read right after that line, and the rest of the line is read without its
// line continuations unless the delimiter was quoted. If one of those bodies also ends at a line holding a `)`,
// bash reads the rest of that line before the rest of this one, which then runs as a separate command, so a
// terminator is owed after the `)`.
static void end_heredoc_at_closer_line(Scanner *scanner, TSLexer *lexer, uint32_t index) {
    Heredoc *ended = array_get(&scanner->heredocs, index);
    scanner->joined_line = !ended->is_raw;
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        if (!heredoc->started && heredoc->depth == ended->depth) {
            heredoc->deferred = true;
        }
    }
    // The deferred bodies are read after the `)`, in the enclosing substitution.
    bool in_parenthesized = scanner->closers.size > 1 &&
                            substitution_closer(*array_get(&scanner->closers, scanner->closers.size - 2)) == ')';
    scanner->terminator_owed_closers =
        in_parenthesized && deferred_body_ends_at_closer_line(scanner, lexer) ? (uint16_t)scanner->closers.size : 0;
    remove_heredoc(scanner, index);
}

// Looks from the rest of the line that ended a body at the substitution's `)` through the deferred bodies after
// it, and reports whether one of them ends at a line holding a `)`.
static bool deferred_body_ends_at_closer_line(Scanner *scanner, TSLexer *lexer) {
    skip_closer_line_remainder(scanner, lexer);
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        if (!heredoc->deferred || heredoc->started) {
            continue;
        }
        LineEnd end = scan_deferred_body(scanner, lexer, heredoc);
        if (end == LINE_ENDS_AT_CLOSER) return true;
        if (end == LINE_CONTINUES_BODY) return false;
    }
    return false;
}

static void skip_closer_line_remainder(const Scanner *scanner, TSLexer *lexer) {
    while (!at_eof(lexer) && lexer->lookahead != '\n') {
        bool backslash = lexer->lookahead == '\\';
        advance(lexer);
        if (backslash && scanner->joined_line && lexer->lookahead == '\n') {
            advance(lexer);
        }
    }
}

static LineEnd scan_deferred_body(const Scanner *scanner, TSLexer *lexer, const Heredoc *heredoc) {
    while (!at_eof(lexer)) {
        advance(lexer);
        LineEnd end = scan_deferred_body_line(scanner, lexer, heredoc);
        if (end != LINE_CONTINUES_BODY) return end;
    }
    return LINE_CONTINUES_BODY;
}

// Reads a line of a deferred body in a substitution up to its newline, and reports whether, as in
// `scan_heredoc_content`, it is the delimiter line or a line starting with the delimiter and holding a `)`.
static LineEnd scan_deferred_body_line(const Scanner *scanner, TSLexer *lexer, const Heredoc *heredoc) {
    bool prefix = match_deferred_delimiter_prefix(scanner, lexer, heredoc) == heredoc->delimiter_length;
    if (prefix && (lexer->lookahead == '\n' || at_eof(lexer))) {
        return LINE_ENDS_BODY;
    }
    bool closer = false;
    while (!at_eof(lexer) && lexer->lookahead != '\n') {
        closer = closer || lexer->lookahead == ')';
        bool backslash = lexer->lookahead == '\\' && !heredoc->is_raw;
        advance(lexer);
        if (backslash && !at_eof(lexer)) {
            closer = closer || (prefix && lexer->lookahead == ')');
            advance(lexer);
        }
    }
    return prefix && closer && heredoc->delimiter_length > 0 ? LINE_ENDS_AT_CLOSER : LINE_CONTINUES_BODY;
}

static uint32_t match_deferred_delimiter_prefix(const Scanner *scanner, TSLexer *lexer, const Heredoc *heredoc) {
    const int32_t *delimiter = heredoc_delimiter(scanner, heredoc);
    uint32_t matched = 0;
    for (;;) {
        if (matched == 0 && heredoc->allows_indent && lexer->lookahead == '\t') {
            advance(lexer);
        } else if (lexer->lookahead == '\\' && !heredoc->is_raw) {
            advance(lexer);
            if (lexer->lookahead != '\n') {
                break;
            }
            advance(lexer);
        } else if (matched < heredoc->delimiter_length && !at_eof(lexer) && lexer->lookahead != '\n' &&
                   lexer->lookahead == delimiter[matched]) {
            advance(lexer);
            matched++;
        } else {
            break;
        }
    }
    return matched;
}

// Whether a deferred body waits for the end of the line that ended a body at the substitution's `)`. That
// line ends at its first newline even after a backslash or inside quotes, unless it is joined.
static bool awaits_deferred_body(Scanner *scanner) {
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        if (heredoc->deferred && !heredoc->started) {
            return true;
        }
    }
    return false;
}

enum {
    ANSI_SINGLE_QUOTE = 0x80,
    AMBIGUOUS_PAREN = 0x100,
    WORD_PAREN = 0x200,
    CONDITIONAL_CONTEXT = 0x400,
    REGEX_OPERAND = 0x800,
    REGEX_STARTED = 0x1000,
    WORD_END_PAREN = 0x2000,
    COMMAND_CONTEXT = 0x4000,
    ASSIGNMENT_WORD = 0x8000,
};

typedef struct {
    uint16_t delimiter;
    bool substitution;
    bool command;
    bool reserved_word_disabled;
    bool assignment_subscript;
    uint32_t arithmetic_command;
    uint32_t compact_position;
    uint32_t quote_substitution;
    uint32_t shell_quote;
} SubstitutionProbeFrame;

typedef struct {
    uint32_t start;
    uint32_t end;
    uint32_t printed_end;
    bool raw_heredoc;
    bool ansi_quote;
} SubstitutionProbeSpan;

typedef Array(SubstitutionProbeSpan) SubstitutionProbeSpans;

typedef struct {
    TSLexer *lexer;
    CodePoints buffered;
    uint32_t position;
    uint32_t limit;
    uint8_t bounded_delimiter;
    Array(uint32_t) arithmetic_commands;
    uint32_t arithmetic_command_index;
    SubstitutionProbeSpans command_comments;
    uint32_t command_comment_index;
    SubstitutionProbeSpans normalized_spans;
    uint32_t normalized_span_index;
    SubstitutionProbeSpans heredoc_bodies;
    uint32_t heredoc_body_index;
    SubstitutionProbeSpans quote_substitutions;
    uint32_t quote_substitution_index;
    SubstitutionProbeSpans shell_quotes;
    uint32_t shell_quote_index;
    bool has_ansi_quotes;
} SubstitutionProbeInput;

typedef struct {
    bool complete;
    bool quoted_end;
    bool arithmetic;
    bool reconcile;
    bool unmatched_assignment;
    bool case_pattern;
    uint8_t safe_distance;
} SubstitutionProbeResult;

static inline int32_t probe_lookahead(SubstitutionProbeInput *input) {
    if (input->bounded_delimiter && input->limit && input->position >= input->limit) return 0;
    return input->position < input->buffered.size ? *array_get(&input->buffered, input->position) : input->lexer->lookahead;
}

static inline bool probe_eof(SubstitutionProbeInput *input) {
    return (input->limit > 0 && input->position >= input->limit) ||
           (input->position == input->buffered.size && at_eof(input->lexer));
}

static inline void probe_advance(SubstitutionProbeInput *input) {
    if (input->bounded_delimiter && input->limit && input->position >= input->limit) return;
    if (input->position == input->buffered.size) {
        array_push(&input->buffered, input->lexer->lookahead);
        advance(input->lexer);
    }
    input->position++;
}

typedef struct {
    CodePoints delimiter;
    uint32_t depth;
    uint32_t compact_depth;
    uint32_t compact_position;
    bool allows_indent;
    bool started;
    bool has_delimiter;
    bool is_raw;
    uint32_t span_index;
    uint32_t body_span_index;
    uint32_t arithmetic_command;
    uint32_t next;
} SubstitutionProbeHeredoc;

typedef struct {
    uint32_t first;
    uint32_t last;
} SubstitutionProbeHeredocQueue;

typedef struct {
    uint32_t depth;
    bool awaiting_in;
    bool selector_seen;
    bool pattern;
} SubstitutionProbeCase;

static bool probe_word_is(SubstitutionProbeInput *input, uint32_t start, uint32_t end, const char *word);

static bool probe_word_boundary(SubstitutionProbeInput *input);
static bool probe_function_header(SubstitutionProbeInput *input);
static bool probe_header_word(SubstitutionProbeInput *input);
static bool probe_command_keyword(SubstitutionProbeInput *input, uint32_t start, uint32_t end);
static bool is_extglob_operator(int32_t c);
static bool probe_assignment_word(SubstitutionProbeInput *input, uint32_t start, uint32_t end);
static void probe_horizontal_space(SubstitutionProbeInput *input);
static SubstitutionProbeHeredoc probe_heredoc_delimiter(SubstitutionProbeInput *input, uint32_t depth);
static bool probe_heredoc_end(SubstitutionProbeInput *input, SubstitutionProbeHeredoc *heredoc);
static void push_ansi_c_escape(TSLexer *lexer, CodePoints *out, bool literal_invalid_unicode);
static void probe_ansi_c_escape(SubstitutionProbeInput *input, CodePoints *out);

static uint32_t record_shell_quote(SubstitutionProbeInput *input, uint32_t start, bool ansi_quote) {
    if (input->bounded_delimiter != ')') return 0;
    input->has_ansi_quotes |= ansi_quote;
    array_push(&input->shell_quotes, ((SubstitutionProbeSpan){.start = start, .ansi_quote = ansi_quote}));
    return input->shell_quotes.size;
}

static SubstitutionProbeResult probe_substitution(SubstitutionProbeInput *input, bool comments, bool recover_assignment, bool recover_case) {
    SubstitutionProbeResult result = {.arithmetic = true, .safe_distance = ARITHMETIC_DISTANCE_MASK};
    Array(SubstitutionProbeFrame) delimiters = array_new();
    uint16_t root_delimiter = input->bounded_delimiter ? input->bounded_delimiter : ')';
    if (input->bounded_delimiter == ')') root_delimiter |= COMMAND_CONTEXT;
    array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = root_delimiter}));
    uint32_t depth = 0;
    uint32_t command_depth = 0;
    Array(SubstitutionProbeHeredoc) heredocs = array_new();
    Array(SubstitutionProbeHeredocQueue) heredoc_queues = array_new();
    uint32_t active = UINT32_MAX;
    Array(SubstitutionProbeCase) cases = array_new();
    bool command_start = true;
    uint8_t timing_option = 0;
    bool coproc_name = false;
    bool line_start = false;
    bool word_start = true;
    while (!probe_eof(input)) {
        SubstitutionProbeFrame frame = *array_back(&delimiters);
        uint8_t delimiter = frame.delimiter & ~AMBIGUOUS_PAREN;
        int32_t c = probe_lookahead(input);
        bool quoted = delimiter == '\'' || delimiter == '"' || delimiter == '`' || delimiter == ANSI_SINGLE_QUOTE;
        bool body = active != UINT32_MAX;
        uint32_t body_end = input->position;
        if (comments && line_start && body && probe_heredoc_end(input, array_get(&heredocs, active))) {
            SubstitutionProbeSpan *span = array_get(&input->heredoc_bodies, array_get(&heredocs, active)->body_span_index);
            span->end = body_end;
            span->printed_end = input->position;
            for (uint32_t i = body_end; i < input->position; i++) {
                int32_t text = *array_get(&input->buffered, i);
                result.reconcile = result.reconcile || text == '(' || text == ')' || text == '\'' ||
                                     text == '"' || text == '`' || text == '$' || text == '\\';
            }
            SubstitutionProbeHeredoc *ended = array_get(&heredocs, active);
            array_get(&heredoc_queues, ended->depth)->first = ended->next;
            ended->started = false;
            active = UINT32_MAX;
            line_start = false;
            continue;
        }
        line_start = false;
        bool raw_body = body && array_get(&heredocs, active)->is_raw;
        if (comments && body) {
            while (!probe_eof(input) && probe_lookahead(input) != '\n') {
                int32_t text = probe_lookahead(input);
                result.reconcile = result.reconcile || text == '(' || text == ')' || text == '\'' ||
                                 text == '"' || text == '`' || text == '$';
                probe_advance(input);
                if (text == '\\' && !raw_body && !probe_eof(input)) {
                    probe_advance(input);
                }
            }
            if (probe_lookahead(input) == '\n') {
                probe_advance(input);
                line_start = true;
            }
            continue;
        }
        bool skipped_span = false;
        if (!comments) {
            body = false;
            while (input->normalized_span_index < input->normalized_spans.size) {
                SubstitutionProbeSpan *span = array_get(&input->normalized_spans, input->normalized_span_index);
                if (span->end <= input->position) {
                    input->normalized_span_index++;
                    continue;
                }
                if (!quoted && span->start == input->position) {
                    input->position = span->end;
                    word_start = false;
                    skipped_span = true;
                }
                break;
            }
            while (input->heredoc_body_index < input->heredoc_bodies.size) {
                SubstitutionProbeSpan *span = array_get(&input->heredoc_bodies, input->heredoc_body_index);
                if (span->end <= input->position) {
                    input->heredoc_body_index++;
                    continue;
                }
                body = input->position >= span->start;
                break;
            }
        }
        if (skipped_span) {
            continue;
        }
        if (!comments && !body) {
            while (input->command_comment_index < input->command_comments.size &&
                   array_get(&input->command_comments, input->command_comment_index)->end <= input->position) {
                input->command_comment_index++;
            }
            if (input->command_comment_index < input->command_comments.size &&
                array_get(&input->command_comments, input->command_comment_index)->start == input->position) {
                input->position = array_get(&input->command_comments, input->command_comment_index)->end;
                result.reconcile = true;
                continue;
            }
        }
        if (comments && !body && !quoted && delimiter == ')' && !(frame.delimiter & (WORD_PAREN | REGEX_OPERAND)) &&
            c == '#' && word_start) {
            uint32_t start = input->position;
            while (!probe_eof(input) && probe_lookahead(input) != '\n') {
                int32_t text = probe_lookahead(input);
                result.reconcile = result.reconcile || text == '(' || text == ')' || text == '\'' ||
                                 text == '"' || text == '\\' || text == '`' || text == '$';
                probe_advance(input);
            }
            if (comments && (frame.delimiter & COMMAND_CONTEXT)) {
                array_push(&input->command_comments, ((SubstitutionProbeSpan){.start = start, .end = input->position}));
            }
            continue;
        }
        SubstitutionProbeCase *current_case = cases.size ? array_back(&cases) : NULL;
        bool case_owner = current_case && current_case->depth == delimiters.size;
        if (comments && !quoted && word_start && case_owner && current_case->awaiting_in &&
            !is_name_start(c) && !is_separator(c) && !is_metacharacter(c) && c != '\\') {
            current_case->selector_seen = true;
        }
        if (comments && !quoted && !body && word_start && command_start && coproc_name) {
            uint32_t start = input->position;
            if (probe_header_word(input) && !probe_command_keyword(input, start, input->position)) {
                coproc_name = false;
                command_start = true;
                word_start = false;
                continue;
            }
            input->position = start;
        }
        if (comments && !quoted && !body && word_start && command_start && !frame.reserved_word_disabled &&
            (frame.delimiter & COMMAND_CONTEXT) && !(frame.delimiter & (WORD_PAREN | REGEX_OPERAND | CONDITIONAL_CONTEXT)) &&
            !(case_owner && (current_case->awaiting_in || current_case->pattern)) && probe_function_header(input)) {
            command_start = word_start = true;
            timing_option = 0;
            coproc_name = false;
            continue;
        }
        if (c == '\\' && delimiter != '\'') {
            probe_advance(input);
            if (probe_lookahead(input) != '\n') {
                if (comments && !quoted && word_start && case_owner && current_case->awaiting_in) {
                    current_case->selector_seen = true;
                }
                word_start = command_start = false;
                if (frame.delimiter & REGEX_OPERAND) {
                    array_back(&delimiters)->delimiter |= REGEX_STARTED;
                }
            }
            if (!probe_eof(input)) {
                probe_advance(input);
            }
            continue;
        }
        if (frame.delimiter & REGEX_OPERAND) {
            if (is_blank(c) || c == '\n') {
                if (frame.delimiter & REGEX_STARTED) {
                    array_back(&delimiters)->delimiter &= ~(REGEX_OPERAND | REGEX_STARTED);
                    frame = *array_back(&delimiters);
                }
            } else {
                array_back(&delimiters)->delimiter |= REGEX_STARTED;
            }
        }
        if (comments && !quoted && case_owner && current_case->pattern && c == ')' && delimiter == ')') {
            result.reconcile = true;
            result.case_pattern = true;
            result.safe_distance = 0;
            probe_advance(input);
            current_case->pattern = false;
            array_back(&delimiters)->reserved_word_disabled = false;
            word_start = command_start = true;
            continue;
        }
        if (comments && !quoted && case_owner && !current_case->awaiting_in && !current_case->pattern && c == ';') {
            probe_advance(input);
            if (probe_lookahead(input) == ';' || probe_lookahead(input) == '&') {
                probe_advance(input);
                if (probe_lookahead(input) == '&') {
                    probe_advance(input);
                }
                current_case->pattern = true;
            }
            array_back(&delimiters)->reserved_word_disabled = false;
            word_start = command_start = true;
            continue;
        }
        if (comments && delimiter == ']' && frame.assignment_subscript && (c == '(' || c == ')')) {
            result.reconcile = true;
        }
        if ((delimiter != ANSI_SINGLE_QUOTE && c == delimiter) ||
            (delimiter == ANSI_SINGLE_QUOTE && c == '\'')) {
            probe_advance(input);
            array_pop(&delimiters);
            if (comments && delimiter == ']' && (frame.delimiter & ASSIGNMENT_WORD) && delimiters.size &&
                (array_back(&delimiters)->delimiter & COMMAND_CONTEXT)) {
                uint32_t position = input->position;
                if (probe_lookahead(input) == '+') {
                    probe_advance(input);
                }
                if (probe_lookahead(input) == '=') {
                    array_back(&delimiters)->delimiter |= ASSIGNMENT_WORD;
                    array_back(&delimiters)->reserved_word_disabled = true;
                }
                input->position = position;
            }
            if (comments && frame.quote_substitution) {
                array_get(&input->quote_substitutions, frame.quote_substitution - 1)->end = input->position;
            }
            if (frame.shell_quote) array_get(&input->shell_quotes, frame.shell_quote - 1)->end = input->position;
            word_start = delimiter == ')' && !frame.substitution &&
                         !(frame.delimiter & (AMBIGUOUS_PAREN | WORD_PAREN | WORD_END_PAREN));
            if (input->bounded_delimiter && delimiters.size == 0) {
                result.complete = true;
                break;
            }
            bool unjoined_escape = false;
            if (delimiters.size == 0 || (frame.delimiter & AMBIGUOUS_PAREN)) {
                while (probe_lookahead(input) == '\\') {
                    probe_advance(input);
                    if (probe_lookahead(input) != '\n') {
                        unjoined_escape = true;
                        break;
                    }
                    probe_advance(input);
                }
            }
            bool double_close = !unjoined_escape && probe_lookahead(input) == ')';
            if (frame.arithmetic_command && !double_close) {
                *array_get(&input->arithmetic_commands, frame.arithmetic_command - 1) = 0;
            }
            if (delimiters.size == 0) {
                result.arithmetic = double_close;
                result.complete = true;
                break;
            }
            if ((frame.delimiter & AMBIGUOUS_PAREN) && !double_close && depth <= result.safe_distance) {
                result.safe_distance = depth - 1;
            }
            if (frame.command) {
                command_start = false;
                while (cases.size && array_back(&cases)->depth > delimiters.size) {
                    array_pop(&cases);
                }
                if (command_depth < heredoc_queues.size) {
                    array_get(&heredoc_queues, command_depth)->first = UINT32_MAX;
                }
                command_depth--;
            }
            if (frame.substitution) {
                depth--;
            }
            continue;
        }
        if (delimiter == '\'' || delimiter == ANSI_SINGLE_QUOTE || delimiter == '`') {
            probe_advance(input);
            continue;
        }
        bool command_position = command_start && !(case_owner && current_case->pattern);
        if (comments && !quoted && word_start && command_position && (frame.delimiter & COMMAND_CONTEXT) &&
            !(frame.delimiter & (AMBIGUOUS_PAREN | CONDITIONAL_CONTEXT | WORD_PAREN | REGEX_OPERAND)) &&
            c >= '0' && c <= '9') {
            uint32_t position = input->position;
            while (probe_lookahead(input) >= '0' && probe_lookahead(input) <= '9') {
                probe_advance(input);
            }
            if (probe_lookahead(input) == '<' || probe_lookahead(input) == '>') {
                continue;
            }
            input->position = position;
        }
        if (comments && !quoted && word_start && (frame.delimiter & COMMAND_CONTEXT) &&
            !(frame.delimiter & (CONDITIONAL_CONTEXT | WORD_PAREN | REGEX_OPERAND)) && is_name_start(c)) {
            uint32_t start = input->position;
            for (;;) {
                if (is_name_char(probe_lookahead(input))) {
                    probe_advance(input);
                } else if (probe_lookahead(input) == '\\') {
                    uint32_t position = input->position;
                    probe_advance(input);
                    if (probe_lookahead(input) != '\n') {
                        input->position = position;
                        break;
                    }
                    probe_advance(input);
                } else {
                    break;
                }
            }
            uint32_t end = input->position;
            if (!recover_assignment && command_position && probe_lookahead(input) == '[') {
                probe_advance(input);
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ']' | ASSIGNMENT_WORD, .assignment_subscript = true}));
                array_back(&delimiters)->reserved_word_disabled = true;
                command_start = word_start = false;
                continue;
            }
            if (command_position) {
                uint32_t position = input->position;
                if (probe_lookahead(input) == '+') {
                    probe_advance(input);
                }
                if (probe_lookahead(input) == '=') {
                    array_back(&delimiters)->delimiter |= ASSIGNMENT_WORD;
                    array_back(&delimiters)->reserved_word_disabled = true;
                }
                input->position = position;
            }
            bool keyword = probe_word_boundary(input);
            bool keyword_position = command_position && !array_back(&delimiters)->reserved_word_disabled;
            if (case_owner && current_case->awaiting_in && !current_case->selector_seen) {
                current_case->selector_seen = true;
                command_start = false;
            } else if (keyword && case_owner && current_case->awaiting_in && probe_word_is(input, start, end, "in")) {
                current_case->awaiting_in = false;
                current_case->pattern = true;
                command_start = true;
            } else if (!recover_case && keyword && keyword_position && probe_word_is(input, start, end, "case")) {
                array_push(&cases, ((SubstitutionProbeCase){.depth = delimiters.size, .awaiting_in = true}));
                command_start = coproc_name = false;
                timing_option = 0;
            } else if (keyword && case_owner && command_start && !frame.reserved_word_disabled && probe_word_is(input, start, end, "esac")) {
                array_pop(&cases);
                command_start = false;
            } else if (keyword && command_position && coproc_name) {
                coproc_name = false;
                command_start = true;
            } else {
                command_start = keyword && keyword_position &&
                    (probe_word_is(input, start, end, "if") || probe_word_is(input, start, end, "then") ||
                     probe_word_is(input, start, end, "else") || probe_word_is(input, start, end, "elif") ||
                     probe_word_is(input, start, end, "while") || probe_word_is(input, start, end, "until") ||
                     probe_word_is(input, start, end, "do") || probe_word_is(input, start, end, "time") ||
                     probe_word_is(input, start, end, "coproc"));
                timing_option = command_start && probe_word_is(input, start, end, "time") ? 1 : 0;
                coproc_name = command_start && probe_word_is(input, start, end, "coproc");
            }
            word_start = false;
            continue;
        }
        if (comments && !quoted && command_position && timing_option && word_start && c == '-') {
            probe_advance(input);
            while (probe_lookahead(input) == '\\') {
                uint32_t position = input->position;
                probe_advance(input);
                if (probe_lookahead(input) != '\n') {
                    input->position = position;
                    break;
                }
                probe_advance(input);
            }
            bool posix_option = timing_option == 1 && probe_lookahead(input) == 'p';
            bool end_options = probe_lookahead(input) == '-';
            if (posix_option || end_options) {
                probe_advance(input);
                command_start = probe_word_boundary(input);
            } else {
                command_start = false;
            }
            timing_option = command_start && posix_option ? 2 : 0;
            word_start = false;
            continue;
        }
        if (c == '$') {
            word_start = command_start = coproc_name = false;
            timing_option = 0;
            probe_advance(input);
            if (probe_lookahead(input) == '(') {
                if (!comments && quoted) {
                    while (input->quote_substitution_index < input->quote_substitutions.size &&
                           array_get(&input->quote_substitutions, input->quote_substitution_index)->start < input->position - 1) {
                        input->quote_substitution_index++;
                    }
                    if (input->quote_substitution_index < input->quote_substitutions.size) {
                        SubstitutionProbeSpan span = *array_get(&input->quote_substitutions, input->quote_substitution_index);
                        if (span.start == input->position - 1 && span.end) {
                            input->position = span.end;
                            continue;
                        }
                    }
                }
                uint32_t quote_substitution = 0;
                if (comments) {
                    array_push(&input->quote_substitutions, ((SubstitutionProbeSpan){.start = input->position - 1}));
                    quote_substitution = input->quote_substitutions.size;
                }
                word_start = true;
                depth++;
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ')', .substitution = true, .quote_substitution = quote_substitution}));
                probe_advance(input);
                if (probe_lookahead(input) == '(') {
                    array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ')' | AMBIGUOUS_PAREN}));
                    probe_advance(input);
                } else {
                    command_depth++;
                    command_start = true;
                    array_back(&delimiters)->delimiter |= COMMAND_CONTEXT;
                    array_back(&delimiters)->command = true;
                }
            } else if ((comments && (probe_lookahead(input) == '{' || probe_lookahead(input) == '[')) ||
                       (quoted && probe_lookahead(input) == '{')) {
                uint8_t next = probe_lookahead(input) == '{' ? '}' : ']';
                probe_advance(input);
                bool substitution = next == ']' || is_blank(probe_lookahead(input)) ||
                                    probe_lookahead(input) == '\n' || probe_lookahead(input) == '|';
                if (substitution) {
                    depth++;
                }
                uint32_t quote_substitution = 0;
                if (input->bounded_delimiter && next == '}') {
                    array_push(&input->quote_substitutions, ((SubstitutionProbeSpan){.start = input->position - 2}));
                    quote_substitution = input->quote_substitutions.size;
                }
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = next, .substitution = substitution, .quote_substitution = quote_substitution}));
            } else if (!quoted && probe_lookahead(input) == '\'') {
                uint8_t quote = !comments && body ? '\'' : ANSI_SINGLE_QUOTE;
                uint32_t shell_quote = record_shell_quote(input, input->position - 1, quote == ANSI_SINGLE_QUOTE);
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = quote, .shell_quote = shell_quote}));
                probe_advance(input);
            }
            continue;
        }
        if (comments && !quoted && delimiter == ']' && c == '[') {
            array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ']', .assignment_subscript = frame.assignment_subscript}));
            probe_advance(input);
            continue;
        }
        if (!quoted && word_start && command_start && !frame.reserved_word_disabled && c == '[') {
            probe_advance(input);
            if (probe_lookahead(input) == '[') {
                probe_advance(input);
                word_start = probe_word_boundary(input);
                if (word_start) {
                    array_back(&delimiters)->delimiter |= CONDITIONAL_CONTEXT;
                }
            } else {
                word_start = command_start = false;
            }
            continue;
        }
        if (!quoted && (frame.delimiter & CONDITIONAL_CONTEXT) && word_start && c == '=') {
            probe_advance(input);
            if (probe_lookahead(input) == '~') {
                probe_advance(input);
                if (probe_word_boundary(input)) {
                    array_back(&delimiters)->delimiter |= REGEX_OPERAND;
                }
            }
            word_start = false;
            continue;
        }
        if (!quoted && (frame.delimiter & CONDITIONAL_CONTEXT) && word_start && c == ']') {
            probe_advance(input);
            if (probe_lookahead(input) == ']') {
                probe_advance(input);
                if (probe_word_boundary(input)) {
                    array_back(&delimiters)->delimiter &= ~(CONDITIONAL_CONTEXT | REGEX_OPERAND | REGEX_STARTED);
                }
            }
            word_start = false;
            continue;
        }
        if (comments && !quoted && case_owner && current_case->pattern && word_start && c == '(') {
            array_push(&input->normalized_spans, ((SubstitutionProbeSpan){.start = input->position, .end = input->position + 1}));
            probe_advance(input);
            word_start = false;
            continue;
        }
        if (!quoted && (c == '?' || c == '*' || c == '+' || c == '@' || c == '!')) {
            probe_advance(input);
            if (probe_lookahead(input) == '(') {
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ')' | WORD_PAREN}));
                probe_advance(input);
            }
            command_start = command_start && c == '!' && probe_word_boundary(input);
            word_start = false;
            continue;
        }
        if (!quoted && delimiter == ')' && !(frame.delimiter & (WORD_PAREN | REGEX_OPERAND)) &&
            (c == '<' || c == '>')) {
            probe_advance(input);
            if (comments && !recover_assignment && !body && (frame.delimiter & COMMAND_CONTEXT) && c == '<' && probe_lookahead(input) == '<' &&
                !(frame.delimiter & (AMBIGUOUS_PAREN | CONDITIONAL_CONTEXT))) {
                uint32_t header_start = input->position - 1;
                probe_advance(input);
                if (probe_lookahead(input) == '<') {
                    probe_advance(input);
                } else {
                    SubstitutionProbeHeredoc heredoc = probe_heredoc_delimiter(input, command_depth);
                    if (heredoc.has_delimiter) {
                        heredoc.span_index = input->normalized_spans.size;
                        array_push(&input->normalized_spans, ((SubstitutionProbeSpan){.start = header_start, .end = input->position}));
                        for (uint32_t i = delimiters.size; i > 0; i--) {
                            SubstitutionProbeFrame owner = *array_get(&delimiters, i - 1);
                            if (owner.compact_position) {
                                heredoc.compact_depth = i - 1;
                                heredoc.compact_position = owner.compact_position;
                                heredoc.arithmetic_command = owner.arithmetic_command;
                                break;
                            }
                            if (owner.command) {
                                break;
                            }
                        }
                        while (heredoc_queues.size <= command_depth) {
                            array_push(&heredoc_queues, ((SubstitutionProbeHeredocQueue){.first = UINT32_MAX, .last = UINT32_MAX}));
                        }
                        SubstitutionProbeHeredocQueue *queue = array_get(&heredoc_queues, command_depth);
                        if (queue->first == UINT32_MAX) {
                            queue->first = heredocs.size;
                        } else {
                            array_get(&heredocs, queue->last)->next = heredocs.size;
                        }
                        queue->last = heredocs.size;
                        heredoc.next = UINT32_MAX;
                        array_push(&heredocs, heredoc);
                    } else {
                        array_delete(&heredoc.delimiter);
                    }
                }
                word_start = false;
                continue;
            }
            if (comments && command_position && (frame.delimiter & COMMAND_CONTEXT) &&
                !(frame.delimiter & (AMBIGUOUS_PAREN | CONDITIONAL_CONTEXT))) {
                array_back(&delimiters)->delimiter |= ASSIGNMENT_WORD;
                array_back(&delimiters)->reserved_word_disabled = true;
                command_start = false;
            }
            if (probe_lookahead(input) == '(') {
                if (comments && case_owner && current_case->awaiting_in) {
                    current_case->selector_seen = true;
                }
                bool command = (frame.delimiter & COMMAND_CONTEXT) != 0;
                command_depth += command;
                command_start = command;
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ')' | WORD_END_PAREN | (frame.delimiter & COMMAND_CONTEXT), .command = command}));
                probe_advance(input);
            }
            word_start = true;
            continue;
        }
        if ((c == '`' && (comments || quoted)) || (!quoted && (c == '\'' || c == '"'))) {
            uint32_t shell_quote = record_shell_quote(input, input->position, false);
            array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = c, .shell_quote = shell_quote}));
        } else if (!quoted && c == '(' && delimiter == ')') {
            uint16_t role = frame.delimiter & (WORD_PAREN | REGEX_OPERAND) ? WORD_PAREN : frame.delimiter & CONDITIONAL_CONTEXT;
            uint16_t context = frame.delimiter & COMMAND_CONTEXT;
            probe_advance(input);
            array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ')' | role | context}));
            if (context && !(frame.delimiter & (WORD_PAREN | REGEX_OPERAND | CONDITIONAL_CONTEXT)) &&
                probe_lookahead(input) == '(') {
                uint32_t command = 0;
                bool arithmetic = false;
                if (comments) {
                    array_push(&input->arithmetic_commands, input->position);
                    command = input->arithmetic_commands.size;
                } else {
                    while (input->arithmetic_command_index < input->arithmetic_commands.size &&
                           *array_get(&input->arithmetic_commands, input->arithmetic_command_index) < input->position) {
                        input->arithmetic_command_index++;
                    }
                    arithmetic = input->arithmetic_command_index < input->arithmetic_commands.size &&
                                 *array_get(&input->arithmetic_commands, input->arithmetic_command_index) == input->position;
                }
                array_push(&delimiters, ((SubstitutionProbeFrame){.delimiter = ')' | role | (arithmetic ? 0 : context), .arithmetic_command = command, .compact_position = !arithmetic ? input->position : 0}));
                probe_advance(input);
            }
            word_start = true;
            continue;
        }
        if (c == '\n') {
            line_start = true;
            if (!quoted && !body && command_depth < heredoc_queues.size) {
                SubstitutionProbeHeredocQueue *queue = array_get(&heredoc_queues, command_depth);
                while (queue->first != UINT32_MAX) {
                    SubstitutionProbeHeredoc *heredoc = array_get(&heredocs, queue->first);
                    if ((heredoc->arithmetic_command &&
                         *array_get(&input->arithmetic_commands, heredoc->arithmetic_command - 1) != 0) ||
                        (heredoc->compact_position && heredoc->compact_depth < delimiters.size &&
                         array_get(&delimiters, heredoc->compact_depth)->compact_position == heredoc->compact_position)) {
                        array_get(&input->normalized_spans, heredoc->span_index)->end =
                            array_get(&input->normalized_spans, heredoc->span_index)->start;
                        queue->first = heredoc->next;
                        continue;
                    }
                    active = queue->first;
                    heredoc->started = true;
                    heredoc->body_span_index = input->heredoc_bodies.size;
                    array_push(&input->heredoc_bodies, ((SubstitutionProbeSpan){.start = input->position + 1, .raw_heredoc = heredoc->is_raw}));
                    break;
                }
            }
        }
        bool brace_group = false;
        if (!quoted && c == '{' && word_start && command_start && !frame.reserved_word_disabled) {
            uint32_t position = input->position;
            probe_advance(input);
            brace_group = probe_word_boundary(input);
            input->position = position;
        }
        if (comments && delimiter == ')' && (frame.delimiter & ASSIGNMENT_WORD)) {
            command_start = true;
            if (is_blank(c) || c == '\n' || is_metacharacter(c)) {
                array_back(&delimiters)->delimiter &= ~ASSIGNMENT_WORD;
            }
        }
        if (!quoted && (c == '\n' || c == ';' || c == '&' || c == '|' || brace_group)) {
            array_back(&delimiters)->reserved_word_disabled = false;
            command_start = true;
            timing_option = 0;
            coproc_name = false;
        } else if (!quoted && !is_blank(c) && c != '(' && !(frame.delimiter & ASSIGNMENT_WORD)) {
            command_start = false;
        }
        word_start = is_blank(c) || c == '\n' || is_metacharacter(c);
        probe_advance(input);
    }
    for (uint32_t i = 0; i < heredocs.size; i++) {
        SubstitutionProbeHeredoc *heredoc = array_get(&heredocs, i);
        if (comments && heredoc->started) {
            SubstitutionProbeSpan *span = array_get(&input->heredoc_bodies, heredoc->body_span_index);
            span->end = span->printed_end = input->position;
        }
        array_delete(&heredoc->delimiter);
    }
    array_delete(&heredocs);
    array_delete(&heredoc_queues);
    array_delete(&cases);
    if (!comments && delimiters.size > 1) {
        uint8_t delimiter = array_get(&delimiters, 1)->delimiter;
        result.quoted_end = delimiter == '\'' || delimiter == '"';
        for (uint32_t i = 2; result.quoted_end && i < delimiters.size; i++) {
            result.quoted_end = array_get(&delimiters, i)->delimiter == '`';
        }
    }
    if (comments && !recover_assignment && !result.complete) {
        for (uint32_t i = 0; i < delimiters.size; i++) {
            SubstitutionProbeFrame pending = *array_get(&delimiters, i);
            if ((pending.delimiter & 0xff) == ']' && (pending.delimiter & ASSIGNMENT_WORD)) {
                result.unmatched_assignment = true;
                break;
            }
        }
    }
    array_delete(&delimiters);
    return result;
}

static bool probe_function_header(SubstitutionProbeInput *input) {
    uint32_t position = input->position;
    bool function_keyword = false;
    for (;;) {
        uint32_t start = input->position;
        bool word = probe_header_word(input);
        uint32_t end = input->position;
        if (!word || (!function_keyword && probe_assignment_word(input, start, end))) break;
        probe_horizontal_space(input);
        if (!function_keyword && probe_word_is(input, start, end, "function")) {
            if (input->position == end) break;
            function_keyword = true;
            continue;
        }
        if (!function_keyword && probe_command_keyword(input, start, end)) break;
        if (probe_lookahead(input) != '(') {
            if (function_keyword) return true;
            break;
        }
        uint32_t opening = input->position;
        probe_advance(input);
        probe_horizontal_space(input);
        if (probe_lookahead(input) != ')') {
            if (function_keyword) {
                input->position = opening;
                return true;
            }
            break;
        }
        probe_advance(input);
        return true;
    }
    input->position = position;
    return false;
}

static bool probe_header_word(SubstitutionProbeInput *input) {
    uint32_t start = input->position;
    bool word = false;
    while (!probe_eof(input)) {
        int32_t c = probe_lookahead(input);
        if (is_extglob_operator(c)) {
            word = true;
            probe_advance(input);
            if (probe_lookahead(input) == '(') {
                uint32_t depth = 1;
                probe_advance(input);
                while (depth && !probe_eof(input)) {
                    int32_t pattern = probe_lookahead(input);
                    probe_advance(input);
                    if (pattern == '\\') {
                        if (!probe_eof(input)) probe_advance(input);
                    } else if (pattern == '(') {
                        depth++;
                    } else if (pattern == ')') {
                        depth--;
                    } else if (pattern == '\'' || pattern == '"' || pattern == '$' || pattern == '`') {
                        input->position = start;
                        return false;
                    }
                }
                if (depth) {
                    input->position = start;
                    return false;
                }
            }
        } else if (c == '\\') {
            probe_advance(input);
            if (probe_eof(input)) break;
            word = word || probe_lookahead(input) != '\n';
            probe_advance(input);
        } else {
            if (is_separator(c) || is_metacharacter(c) || c == '\'' || c == '"' || c == '$' || c == '`' || (!word && c == '#')) break;
            word = true;
            probe_advance(input);
        }
    }
    return word;
}

static bool probe_command_keyword(SubstitutionProbeInput *input, uint32_t start, uint32_t end) {
    static const char *keywords[] = {"function", "if", "then", "else", "elif", "fi", "case", "esac", "for", "select", "while", "until", "do", "done", "in", "time", "coproc", "!", "{", "}"};
    for (unsigned i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        if (probe_word_is(input, start, end, keywords[i])) return true;
    }
    return false;
}

static bool probe_assignment_word(SubstitutionProbeInput *input, uint32_t start, uint32_t end) {
    bool name = false;
    bool key_closed = false;
    bool append = false;
    uint32_t brackets = 0;
    for (uint32_t i = start; i < end; i++) {
        int32_t c = *array_get(&input->buffered, i);
        if (c == '\\' && i + 1 < end) {
            i++;
            int32_t next = *array_get(&input->buffered, i);
            if (next == '\n' || brackets) continue;
            return false;
        }
        if (brackets) {
            if (c == '[') brackets++;
            if (c == ']' && --brackets == 0) key_closed = true;
        } else if (!name) {
            if (!is_name_start(c)) return false;
            name = true;
        } else if (c == '=') {
            return true;
        } else if (append) {
            return false;
        } else if (c == '+') {
            append = true;
        } else if (key_closed) {
            return false;
        } else if (c == '[') {
            brackets = 1;
        } else if (!is_name_char(c)) {
            return false;
        }
    }
    return false;
}

static void probe_horizontal_space(SubstitutionProbeInput *input) {
    for (;;) {
        if (is_blank(probe_lookahead(input))) {
            probe_advance(input);
        } else if (probe_lookahead(input) == '\\') {
            uint32_t position = input->position;
            probe_advance(input);
            if (probe_lookahead(input) != '\n') {
                input->position = position;
                return;
            }
            probe_advance(input);
        } else {
            return;
        }
    }
}

static SubstitutionProbeHeredoc probe_heredoc_delimiter(SubstitutionProbeInput *input, uint32_t depth) {
    SubstitutionProbeHeredoc heredoc = {.delimiter = array_new(), .depth = depth};
    if (probe_lookahead(input) == '-') {
        heredoc.allows_indent = true;
        probe_advance(input);
    }
    while (is_blank(probe_lookahead(input))) {
        probe_advance(input);
    }
    int32_t quote = 0;
    bool ansi_c = false;
    while (!probe_eof(input)) {
        int32_t c = probe_lookahead(input);
        if (!quote && (is_separator(c) || is_metacharacter(c))) {
            break;
        }
        probe_advance(input);
        if (c == quote) {
            quote = 0;
        } else if (!quote && c == '$' && (probe_lookahead(input) == '\'' || probe_lookahead(input) == '"')) {
            quote = probe_lookahead(input);
            ansi_c = quote == '\'';
            heredoc.has_delimiter = true;
            heredoc.is_raw = true;
            probe_advance(input);
        } else if (!quote && (c == '\'' || c == '"')) {
            quote = c;
            ansi_c = false;
            heredoc.has_delimiter = true;
            heredoc.is_raw = true;
        } else if (ansi_c && quote && c == '\\') {
            probe_ansi_c_escape(input, &heredoc.delimiter);
        } else if (c == '\\' && quote != '\'') {
            if (probe_eof(input)) {
                break;
            }
            int32_t next = probe_lookahead(input);
            if (!quote || next == '$' || next == '`' || next == '"' || next == '\\' || next == '\n') {
                probe_advance(input);
                if (next != '\n') {
                    array_push(&heredoc.delimiter, next);
                    heredoc.has_delimiter = true;
                    heredoc.is_raw = true;
                }
            } else {
                array_push(&heredoc.delimiter, c);
            }
        } else {
            array_push(&heredoc.delimiter, c);
            heredoc.has_delimiter = true;
            heredoc.is_raw = heredoc.is_raw || c == '`';
        }
    }
    return heredoc;
}

static bool probe_heredoc_end(SubstitutionProbeInput *input, SubstitutionProbeHeredoc *heredoc) {
    uint32_t position = input->position;
    uint32_t matched = 0;
    while (!probe_eof(input)) {
        if (matched == 0 && heredoc->allows_indent && probe_lookahead(input) == '\t') {
            probe_advance(input);
        } else if (!heredoc->is_raw && probe_lookahead(input) == '\\') {
            probe_advance(input);
            if (probe_lookahead(input) != '\n') {
                break;
            }
            probe_advance(input);
        } else if (matched < heredoc->delimiter.size &&
                   probe_lookahead(input) == *array_get(&heredoc->delimiter, matched)) {
            matched++;
            probe_advance(input);
        } else {
            break;
        }
    }
    uint32_t delimiter_end = input->position;
    bool end = matched == heredoc->delimiter.size && (probe_eof(input) || probe_lookahead(input) == '\n');
    if (!end && matched == heredoc->delimiter.size) {
        while (!probe_eof(input) && probe_lookahead(input) != '\n' && probe_lookahead(input) != ')') {
            bool backslash = !heredoc->is_raw && probe_lookahead(input) == '\\';
            probe_advance(input);
            if (backslash && !probe_eof(input) && probe_lookahead(input) != ')') {
                probe_advance(input);
            }
        }
        end = probe_lookahead(input) == ')';
    }
    input->position = end ? delimiter_end : position;
    return end;
}

typedef struct {
    TSLexer lexer;
    SubstitutionProbeInput *input;
} SubstitutionProbeLexer;

static void advance_probe_escape(TSLexer *lexer, bool skip);
static bool probe_escape_eof(const TSLexer *lexer);

static void probe_ansi_c_escape(SubstitutionProbeInput *input, CodePoints *out) {
    SubstitutionProbeLexer cursor = {
        .lexer = {
            .lookahead = probe_eof(input) ? 0 : probe_lookahead(input),
            .advance = advance_probe_escape,
            .eof = probe_escape_eof,
        },
        .input = input,
    };
    push_ansi_c_escape(&cursor.lexer, out, false);
}

static void advance_probe_escape(TSLexer *lexer, bool skip) {
    (void)skip;
    SubstitutionProbeInput *input = ((SubstitutionProbeLexer *)lexer)->input;
    probe_advance(input);
    lexer->lookahead = probe_eof(input) ? 0 : probe_lookahead(input);
}

static bool probe_escape_eof(const TSLexer *lexer) {
    return probe_eof(((const SubstitutionProbeLexer *)lexer)->input);
}

static bool probe_word_is(SubstitutionProbeInput *input, uint32_t start, uint32_t end, const char *word) {
    uint32_t matched = 0;
    for (uint32_t i = start; i < end; i++) {
        int32_t c = *array_get(&input->buffered, i);
        if (c == '\\' && i + 1 < end && *array_get(&input->buffered, i + 1) == '\n') {
            i++;
            continue;
        }
        if (word[matched] == '\0' || c != (unsigned char)word[matched++]) {
            return false;
        }
    }
    return word[matched] == '\0';
}

static bool probe_word_boundary(SubstitutionProbeInput *input) {
    uint32_t position = input->position;
    while (probe_lookahead(input) == '\\') {
        probe_advance(input);
        if (probe_lookahead(input) != '\n') {
            input->position = position;
            return false;
        }
        probe_advance(input);
    }
    bool boundary = probe_eof(input) || is_separator(probe_lookahead(input)) || is_metacharacter(probe_lookahead(input));
    input->position = position;
    return boundary;
}

static void delete_substitution_probe(SubstitutionProbeInput *input) {
    array_delete(&input->shell_quotes);
    array_delete(&input->quote_substitutions);
    array_delete(&input->heredoc_bodies);
    array_delete(&input->normalized_spans);
    array_delete(&input->command_comments);
    array_delete(&input->arithmetic_commands);
    array_delete(&input->buffered);
}

static bool scan_substitution_start_after_dollar(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->lookahead != '(' || serialized_size(scanner) + CLOSER_SIZE > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
        return false;
    }
    advance(lexer);
    bool arithmetic = lexer->lookahead == '(';
    uint8_t parent = scanner->closers.size > 0 ? *array_back(&scanner->closers) : 0;
    bool inside_parent = scanner->backtick_depth == 0 || scanner->closers.size > scanner->backtick_closers;
    bool inherited = arithmetic && inside_parent && (parent & ARITHMETIC_DISTANCE) &&
                     (parent & ARITHMETIC_DISTANCE_MASK) > 0;
    uint8_t safe_distance = inherited ? (parent & ARITHMETIC_DISTANCE_MASK) - 1 : ARITHMETIC_DISTANCE_MASK;
    if (arithmetic && !inherited) {
        SubstitutionProbeInput input = {.lexer = lexer, .buffered = array_new(), .arithmetic_commands = array_new(), .command_comments = array_new(), .normalized_spans = array_new(), .heredoc_bodies = array_new(), .quote_substitutions = array_new()};
        probe_advance(&input);
        SubstitutionProbeResult result = probe_substitution(&input, true, false, false);
        bool recover_case = result.case_pattern && !result.complete;
        if (result.case_pattern && result.complete && !result.arithmetic) {
            uint32_t position = input.position;
            for (;;) {
                probe_horizontal_space(&input);
                if (probe_lookahead(&input) == '\n') {
                    probe_advance(&input);
                    continue;
                }
                if (probe_lookahead(&input) != '#') break;
                while (!probe_eof(&input) && probe_lookahead(&input) != '\n') {
                    probe_advance(&input);
                }
            }
            recover_case = probe_eof(&input);
            input.position = position;
        }
        if (result.unmatched_assignment || recover_case) {
            input.position = 1;
            array_clear(&input.arithmetic_commands);
            array_clear(&input.command_comments);
            array_clear(&input.normalized_spans);
            array_clear(&input.heredoc_bodies);
            array_clear(&input.quote_substitutions);
            result = probe_substitution(&input, true, result.unmatched_assignment, recover_case);
        }
        arithmetic = result.arithmetic;
        safe_distance = result.safe_distance;
        if (result.complete && result.reconcile) {
            uint32_t end = input.position;
            input.limit = result.arithmetic ? end : 0;
            input.position = 1;
            SubstitutionProbeResult raw = probe_substitution(&input, false, false, false);
            if (!result.arithmetic && !raw.complete) {
                arithmetic = true;
                safe_distance = 0;
            } else if ((!raw.complete && !raw.quoted_end) || !raw.arithmetic || (result.arithmetic && input.position < end)) {
                arithmetic = false;
            }
        }
        delete_substitution_probe(&input);
    }
    if (arithmetic && valid_symbols[ARITHMETIC_SUBSTITUTION_START]) {
        array_push(&scanner->closers, ARITHMETIC_DISTANCE | safe_distance);
        array_push(&scanner->closer_regex_depths, scanner->regex_depth);
        lexer->result_symbol = ARITHMETIC_SUBSTITUTION_START;
        return true;
    }
    if (valid_symbols[COMMAND_SUBSTITUTION_START]) {
        array_push(&scanner->closers, COMMAND_CLOSER_PENDING);
        array_push(&scanner->closer_regex_depths, scanner->regex_depth);
        lexer->result_symbol = COMMAND_SUBSTITUTION_START;
        return true;
    }
    return false;
}

// Heredoc bodies: the body starts at the newline ending the header line and ends with the delimiter
// line (or at the end of input, as bash does with a warning). An unquoted body stops before each
// expansion so that the parser can read it.
static bool scan_heredoc_content(Scanner *scanner, TSLexer *lexer, uint32_t index, bool at_line_start, const bool *valid_symbols) {
    Heredoc *heredoc = array_get(&scanner->heredocs, index);
    const int32_t *delimiter = heredoc_delimiter(scanner, heredoc);
    // Bash reads a deferred body from the input after its line, never from the text of backquotes that the
    // line opened, so a backquote in it is literal.
    bool in_backquotes = scanner->backtick_depth > 0 && !heredoc->deferred;
    bool did_advance = false;

    for (;;) {
        if (at_line_start) {
            at_line_start = false;
            lexer->mark_end(lexer);
            // Like bash, compare the delimiter with the line after joining backslash-newlines and
            // then stripping the leading tabs of `<<-`.
            bool consumed = false;
            bool escaped = false;
            uint32_t matched = 0;
            // Inside `$( )`, `<( )`, and `>( )`, bash also ends the body at a line that merely starts with
            // the delimiter when a `)` follows anywhere on that line, and reads the rest of the line as
            // code. Such a line ends the content token before it and the end token after the delimiter.
            // Where the backquotes are innermost, bash fixes their extent before it reads the body, so
            // the rule is off.
            uint16_t outside_backquotes = in_backquotes ? scanner->backtick_closers : 0;
            bool in_parenthesized =
                scanner->closers.size > outside_backquotes && substitution_closer(*array_back(&scanner->closers)) == ')';
            bool prefix_marked = false;
            int32_t escaped_after_prefix = 0;
            // At the end of input the lookahead is 0, which a delimiter holding NUL would otherwise match.
            // Bash compares one line at a time, so a delimiter holding a newline (`<<"E` + newline +
            // `OF"`) never matches.
            for (;;) {
                if (matched == 0 && heredoc->allows_indent && lexer->lookahead == '\t') {
                    advance(lexer);
                    consumed = true;
                } else if (lexer->lookahead == '\\' && !heredoc->is_raw) {
                    advance(lexer);
                    consumed = true;
                    if (lexer->lookahead != '\n') {
                        // An escape rather than a line continuation: the escaped character is content.
                        if (!at_eof(lexer)) {
                            if (prefix_marked) {
                                escaped_after_prefix = lexer->lookahead;
                            }
                            advance(lexer);
                        }
                        escaped = true;
                        break;
                    }
                    advance(lexer);
                } else if (matched < heredoc->delimiter_length && !at_eof(lexer) && lexer->lookahead != '\n' &&
                           lexer->lookahead == delimiter[matched]) {
                    advance(lexer);
                    matched++;
                    if (matched == heredoc->delimiter_length && in_parenthesized) {
                        if (did_advance) {
                            scanner->heredoc_line_start = true;
                            lexer->result_symbol = HEREDOC_CONTENT;
                            return true;
                        }
                        lexer->mark_end(lexer);
                        prefix_marked = true;
                    }
                } else {
                    break;
                }
            }
            // Inside a substitution, bash also ends the body at a delimiter directly followed by the
            // innermost substitution's closer (`)` or `}`) or a closing backquote.
            bool ends_line = lexer->lookahead == '\n' || at_eof(lexer) ||
                             (scanner->closers.size > 0 && lexer->lookahead == substitution_closer(*array_back(&scanner->closers))) ||
                             (lexer->lookahead == '`' && in_backquotes);
            if (!escaped && matched == heredoc->delimiter_length && ends_line) {
                if (did_advance) {
                    scanner->heredoc_line_start = true;
                    lexer->result_symbol = HEREDOC_CONTENT;
                    return true;
                }
                lexer->mark_end(lexer);
                // An empty delimiter ends the body at the start of an empty line.
                scanner->heredoc_line_start = !consumed && matched == 0;
                lexer->result_symbol = HEREDOC_END;
                scanner->terminator_owed = lexer->lookahead == '}';
                if (in_parenthesized && lexer->lookahead == ')') {
                    end_heredoc_at_closer_line(scanner, lexer, index);
                } else {
                    remove_heredoc(scanner, index);
                }
                return true;
            }
            if (prefix_marked) {
                // The line is read after joining its backslash-newlines, as for the delimiter; any other
                // escaped character is kept with its backslash, so a newline after it ends the line.
                while (!at_eof(lexer) && lexer->lookahead != '\n' && lexer->lookahead != ')') {
                    bool backslash = lexer->lookahead == '\\' && !heredoc->is_raw;
                    advance(lexer);
                    if (backslash && !at_eof(lexer) && lexer->lookahead != ')') {
                        advance(lexer);
                    }
                }
                if (escaped_after_prefix == ')' || lexer->lookahead == ')') {
                    lexer->result_symbol = HEREDOC_END;
                    scanner->terminator_owed = true;
                    end_heredoc_at_closer_line(scanner, lexer, index);
                } else {
                    lexer->result_symbol = HEREDOC_CONTENT;
                }
                return true;
            }
            // The characters read while trying the delimiter are content; an empty attempt must not
            // count, or a zero-width content token would repeat forever.
            did_advance = did_advance || consumed || matched > 0;
            continue;
        }

        if (at_eof(lexer)) {
            lexer->mark_end(lexer);
            lexer->result_symbol = did_advance ? HEREDOC_CONTENT : HEREDOC_END;
            if (!did_advance) {
                remove_heredoc(scanner, index);
            }
            return true;
        }

        switch (lexer->lookahead) {
            case '\n':
                advance(lexer);
                did_advance = true;
                at_line_start = true;
                scanner->joined_line = false;
                break;
            case '\\':
                advance(lexer);
                did_advance = true;
                // Inside backquotes a backslash also hides a backquote from a quoted body's end.
                if (!at_eof(lexer) &&
                    (!heredoc->is_raw || (in_backquotes && lexer->lookahead == '`'))) {
                    // A backslash-newline joins lines before the delimiter comparison, while a
                    // backslash-CR escapes only the CR, so the LF after it still ends the line.
                    advance(lexer);
                }
                break;
            case '`':
                // Bash ends backquotes at the first unescaped backquote, even inside a heredoc body,
                // and ends the body there.
                if (in_backquotes) {
                    lexer->mark_end(lexer);
                    lexer->result_symbol = did_advance ? HEREDOC_CONTENT : HEREDOC_END;
                    if (!did_advance) {
                        remove_heredoc(scanner, index);
                    }
                    return true;
                }
                if (!heredoc->is_raw && scanner->backtick_depth == 0) {
                    lexer->mark_end(lexer);
                    lexer->result_symbol = HEREDOC_CONTENT;
                    return did_advance;
                }
                advance(lexer);
                did_advance = true;
                break;
            case '$':
                if (!heredoc->is_raw) {
                    lexer->mark_end(lexer);
                    advance(lexer);
                    if (starts_quoted_expansion(lexer->lookahead)) {
                        if (!did_advance) {
                            if (lexer->lookahead == '(' &&
                                (valid_symbols[COMMAND_SUBSTITUTION_START] || valid_symbols[ARITHMETIC_SUBSTITUTION_START]) &&
                                scan_substitution_start_after_dollar(scanner, lexer, valid_symbols)) {
                                return true;
                            }
                            return false;
                        }
                        lexer->result_symbol = HEREDOC_CONTENT;
                        return true;
                    }
                    did_advance = true;
                    break;
                }
                advance(lexer);
                did_advance = true;
                break;
            default:
                advance(lexer);
                did_advance = true;
                break;
        }
    }
}

static inline int32_t hex_value(int32_t c) {
    return is_ascii_digit(c) ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
}

static int32_t read_number(TSLexer *lexer, int32_t base, int max_digits, bool *has_digits) {
    uint32_t value = 0;
    int digits = 0;
    while (digits < max_digits) {
        int32_t digit = hex_value(lexer->lookahead);
        if (digit < 0 || digit >= base) {
            break;
        }
        value = value * base + digit;
        advance(lexer);
        digits++;
    }
    *has_digits = digits > 0;
    return (int32_t)value;
}

static void push_ansi_c_escape(TSLexer *lexer, CodePoints *out, bool literal_invalid_unicode) {
    int32_t c = lexer->lookahead;
    int32_t value = -1;
    switch (c) {
        case 'a': value = 7; break;
        case 'b': value = 8; break;
        case 'e':
        case 'E': value = 27; break;
        case 'f': value = 12; break;
        case 'n': value = '\n'; break;
        case 'r': value = '\r'; break;
        case 't': value = '\t'; break;
        case 'v': value = 11; break;
        case '\\':
        case '\'':
        case '"':
        case '?': value = c; break;
        default: break;
    }
    if (value >= 0) {
        advance(lexer);
        array_push(out, value);
        return;
    }
    if (c >= '0' && c <= '7') {
        bool has_digits;
        array_push(out, (uint8_t)read_number(lexer, 8, 3, &has_digits));
        return;
    }
    int max_digits = c == 'x' ? 2 : c == 'u' ? 4 : c == 'U' ? 8 : 0;
    if (max_digits > 0) {
        advance(lexer);
        bool has_digits;
        value = read_number(lexer, 16, max_digits, &has_digits);
        if (!has_digits || (literal_invalid_unicode && value < 0)) {
            array_push(out, '\\');
            array_push(out, c);
        } else if (value >= 0) {
            array_push(out, value);
        }
        return;
    }
    if (c == 'c') {
        advance(lexer);
        if (!at_eof(lexer)) {
            array_push(out, lexer->lookahead & 0x1F);
            advance(lexer);
        }
        return;
    }
    array_push(out, '\\');
}

static void scan_quoted_heredoc_delimiter(Scanner *scanner, TSLexer *lexer, int32_t *quote, bool ansi_c);
static bool scan_unquoted_heredoc_delimiter(Scanner *scanner, TSLexer *lexer, Heredoc *heredoc, int32_t *quote,
                                            bool *ansi_c);
static bool reject_heredoc_start(Scanner *scanner, Heredoc *heredoc, uint32_t offset);

static bool scan_heredoc_start(Scanner *scanner, TSLexer *lexer) {
    Heredoc *heredoc = array_back(&scanner->heredocs);
    if (heredoc->delimiter_offset + heredoc->delimiter_length == scanner->heredoc_delimiters.size) {
        scanner->heredoc_delimiters.size = heredoc->delimiter_offset;
    }
    uint32_t offset = scanner->heredoc_delimiters.size;
    heredoc->delimiter_offset = offset;
    heredoc->delimiter_length = 0;
    heredoc->is_raw = false;

    while (is_blank(lexer->lookahead)) {
        skip(lexer);
    }

    int32_t quote = 0;
    bool ansi_c = false;
    while (!at_eof(lexer)) {
        if (quote) {
            scan_quoted_heredoc_delimiter(scanner, lexer, &quote, ansi_c);
        } else if (!scan_unquoted_heredoc_delimiter(scanner, lexer, heredoc, &quote, &ansi_c)) {
            break;
        }
        if (scanner->heredoc_delimiters.size - offset > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
            return reject_heredoc_start(scanner, heredoc, offset);
        }
    }

    heredoc->delimiter_length = (uint16_t)(scanner->heredoc_delimiters.size - offset);
    // A heredoc whose state cannot be serialized in full is rejected, so the parse shows an error
    // rather than comparing against a partial delimiter.
    if ((heredoc->delimiter_length == 0 && !heredoc->is_raw) ||
        serialized_size(scanner) > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
        return reject_heredoc_start(scanner, heredoc, offset);
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = HEREDOC_START;
    return true;
}

static bool reject_heredoc_start(Scanner *scanner, Heredoc *heredoc, uint32_t offset) {
    scanner->heredoc_delimiters.size = offset;
    heredoc->delimiter_length = 0;
    heredoc->is_raw = false;
    return false;
}

static void scan_quoted_heredoc_delimiter(Scanner *scanner, TSLexer *lexer, int32_t *quote, bool ansi_c) {
    int32_t c = lexer->lookahead;
    advance(lexer);
    if (c == *quote) {
        *quote = 0;
        return;
    }
    if (c == '\\' && (scanner->joined_line || *quote == '"') && lexer->lookahead == '\n') {
        advance(lexer);
        return;
    }
    if (scanner->joined_line && *quote == '\'' && !ansi_c && c == '\\' && lexer->lookahead != '\'' && !at_eof(lexer)) {
        // The character after a backslash is kept as it is, so it cannot begin a line continuation.
        array_push(&scanner->heredoc_delimiters, c);
        c = lexer->lookahead;
        advance(lexer);
    } else if (ansi_c && c == '\\') {
        if (!at_eof(lexer)) {
            push_ansi_c_escape(lexer, &scanner->heredoc_delimiters, true);
        }
        return;
    } else if (*quote == '"' && c == '\\' &&
               (lexer->lookahead == '$' || lexer->lookahead == '`' || lexer->lookahead == '"' ||
                lexer->lookahead == '\\')) {
        c = lexer->lookahead;
        advance(lexer);
    }
    array_push(&scanner->heredoc_delimiters, c);
}

static bool scan_unquoted_heredoc_delimiter(Scanner *scanner, TSLexer *lexer, Heredoc *heredoc, int32_t *quote,
                                            bool *ansi_c) {
    int32_t c = lexer->lookahead;
    // Inside backquotes an unquoted backquote closes the substitution; at top level it is part of
    // the word (`<<EO`true`F`).
    if (is_separator(c) || is_metacharacter(c) || (c == '`' && scanner->backtick_depth > 0)) {
        return false;
    }
    advance(lexer);
    if (c == '$' && (lexer->lookahead == '\'' || lexer->lookahead == '"')) {
        // `$'...'` and `$"..."` are quoting constructs, so their `$` is not part of the word.
        *quote = lexer->lookahead;
        *ansi_c = *quote == '\'';
        advance(lexer);
        heredoc->is_raw = true;
    } else if (c == '\'' || c == '"') {
        *quote = c;
        *ansi_c = false;
        heredoc->is_raw = true;
    } else if (c == '\\') {
        // A backslash-newline only continues the line; any other backslash quotes the delimiter.
        if (lexer->lookahead == '\n') {
            advance(lexer);
        } else if (!at_eof(lexer)) {
            heredoc->is_raw = true;
            array_push(&scanner->heredoc_delimiters, lexer->lookahead);
            advance(lexer);
        }
    } else {
        // Bash counts a backquote in the delimiter word as quoting, so the body stays literal.
        if (c == '`') {
            heredoc->is_raw = true;
        }
        array_push(&scanner->heredoc_delimiters, c);
    }
    return true;
}

// Scans `<<` or `<<-` after its first `<` has been read.
static bool scan_heredoc_arrow_after_first(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->lookahead != '<') {
        return false;
    }
    advance(lexer);
    bool allows_indent = false;
    if (lexer->lookahead == '<') {
        return false;
    }
    if (lexer->lookahead == '-' && valid_symbols[HEREDOC_ARROW_DASH]) {
        advance(lexer);
        allows_indent = true;
    } else if (!valid_symbols[HEREDOC_ARROW]) {
        return false;
    }
    if (scanner->heredocs.size >= UINT8_MAX ||
        serialized_size(scanner) + HEREDOC_HEADER_SIZE > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
        return false;
    }
    lexer->mark_end(lexer);
    Heredoc heredoc = {
        .is_raw = false,
        .allows_indent = allows_indent,
        .started = false,
        .depth = current_depth(scanner),
    };
    array_push(&scanner->heredocs, heredoc);
    lexer->result_symbol = allows_indent ? HEREDOC_ARROW_DASH : HEREDOC_ARROW;
    return true;
}

static bool scan_heredoc_arrow(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    advance(lexer);
    return scan_heredoc_arrow_after_first(scanner, lexer, valid_symbols);
}

// The literal text of the right side of `=~`, which, like bash, reads `(` and `|` as regex characters
// and a parenthesized group, blanks and metacharacters included, as part of the word up to its matching
// `)`. Quotes and expansions are separate parts, so the group depth is kept for the text after them.
static bool scan_regex(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    uint32_t depth = scanner->regex_depth;
    if (depth == 0) {
        while (is_blank(lexer->lookahead)) {
            skip(lexer);
        }
    }
    bool did_advance = false;
    for (;;) {
        lexer->mark_end(lexer);
        if (at_eof(lexer)) {
            break;
        }
        int32_t c = lexer->lookahead;
        if (c == '\'' || c == '"' || c == '`' ||
            (depth == 0 && (is_separator(c) || c == '&' || c == ';' || c == ')'))) {
            break;
        }
        // A deferred body starts at the newline that ends the line, even inside a group.
        if (c == '\n' && awaits_deferred_body(scanner)) {
            break;
        }
        advance(lexer);
        if (c == '\\' && lexer->lookahead == '\n' && !scanner->joined_line && awaits_deferred_body(scanner)) {
            // The newline ends the line, after which a deferred body starts; a concatenation splits it.
            break;
        }
        if (c == '$' || c == '<' || c == '>') {
            int32_t next = lexer->lookahead;
            bool starts_part = c == '$' ? starts_quoted_expansion(next) || next == '\'' || next == '"' : next == '(';
            if (starts_part || (c != '$' && depth == 0)) {
                if (!did_advance && c == '$' && lexer->lookahead == '(' &&
                    (valid_symbols[COMMAND_SUBSTITUTION_START] || valid_symbols[ARITHMETIC_SUBSTITUTION_START]) &&
                    scan_substitution_start_after_dollar(scanner, lexer, valid_symbols)) {
                    return true;
                }
                break;
            }
        } else if (c == '\\') {
            if (!at_eof(lexer)) {
                advance(lexer);
            }
        } else if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
        } else if (c == '\n') {
            scanner->joined_line = false;
        }
        did_advance = true;
    }
    if (!did_advance || depth > UINT16_MAX) {
        return false;
    }
    scanner->regex_depth = (uint16_t)depth;
    lexer->result_symbol = REGEX;
    return true;
}

typedef enum { STRING_CONTINUE, STRING_STOP, STRING_EMIT } StringStep;

static StringStep step_string_special(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool line_breaks,
                                      bool *did_advance);
static StringStep step_string_backslash(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool line_breaks,
                                        bool *did_advance);
static StringStep step_string_dollar(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool *did_advance);

static bool scan_string_content(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    bool line_breaks = !scanner->joined_line && awaits_deferred_body(scanner);
    bool did_advance = false;
    for (;;) {
        int32_t c = lexer->lookahead;
        if (at_eof(lexer) || c == '"' || c == '`') {
            break;
        }
        if (c == '\n' || c == '\\' || c == '$') {
            StringStep step = step_string_special(scanner, lexer, valid_symbols, line_breaks, &did_advance);
            if (step != STRING_CONTINUE) {
                return step == STRING_EMIT;
            }
            continue;
        }
        advance(lexer);
        did_advance = true;
    }
    if (did_advance) {
        lexer->mark_end(lexer);
    }
    lexer->result_symbol = STRING_CONTENT;
    return did_advance;
}

static StringStep step_string_special(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool line_breaks,
                                      bool *did_advance) {
    int32_t c = lexer->lookahead;
    if (c == '\\') {
        return step_string_backslash(scanner, lexer, valid_symbols, line_breaks, did_advance);
    }
    if (c == '$') {
        return step_string_dollar(scanner, lexer, valid_symbols, did_advance);
    }
    if (scanner->joined_line || line_breaks) {
        // A deferred body starts right before the newline that ends the line.
        if (*did_advance) {
            lexer->mark_end(lexer);
            lexer->result_symbol = STRING_CONTENT;
            return STRING_EMIT;
        }
        scanner->joined_line = false;
    }
    advance(lexer);
    *did_advance = true;
    return STRING_CONTINUE;
}

static StringStep step_string_backslash(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool line_breaks,
                                        bool *did_advance) {
    BackquotedRun run = read_string_backslashes(scanner, lexer, line_breaks, *did_advance);
    if (run == TEXT_ENDS_AT_RUN) {
        return finish_backquote_escape(lexer, valid_symbols) ? STRING_EMIT : STRING_STOP;
    }
    *did_advance = true;
    if (run == TEXT_ENDS) {
        lexer->result_symbol = STRING_CONTENT;
        return STRING_EMIT;
    }
    return STRING_CONTINUE;
}

static StringStep step_string_dollar(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool *did_advance) {
    lexer->mark_end(lexer);
    advance(lexer);
    if (!starts_quoted_expansion(lexer->lookahead)) {
        *did_advance = true;
        return STRING_CONTINUE;
    }
    if (!*did_advance && lexer->lookahead == '(' &&
        (valid_symbols[COMMAND_SUBSTITUTION_START] || valid_symbols[ARITHMETIC_SUBSTITUTION_START]) &&
        scan_substitution_start_after_dollar(scanner, lexer, valid_symbols)) {
        return STRING_EMIT;
    }
    if (*did_advance) {
        lexer->result_symbol = STRING_CONTENT;
        return STRING_EMIT;
    }
    return STRING_STOP;
}

static inline bool is_word_break(int32_t c) {
    return is_separator(c) || is_metacharacter(c) || c == '"' || c == '\'' || c == '`' || c == '$' || c == '\\';
}

// Whether `c` ends a word; `(` and `|` are regex characters in the right side of `=~`.
static inline bool ends_word(int32_t c, bool regex) {
    return is_separator(c) || (is_metacharacter(c) && !(regex && (c == '(' || c == '|')));
}

static inline bool is_extglob_operator(int32_t c) { return c == '?' || c == '*' || c == '+' || c == '@' || c == '!'; }

typedef enum { GROUP_LITERAL, GROUP_STRUCTURED, GROUP_UNSUPPORTED } GroupKind;

// From the `(` of an extglob group, reads to its matching `)`: a group holding quotes or expansions
// is parsed as `extglob_pattern`, while the word token keeps literal ones.
// The nesting depth up to which grammar.js's word token lexes a literal group (`extglobGroup(…, 3)`);
// a deeper group is parsed as `extglob_pattern`.
#define EXTGLOB_LITERAL_DEPTH 3

static GroupKind scan_extglob_escape(TSLexer *lexer);

static GroupKind scan_extglob_group(TSLexer *lexer) {
    uint32_t depth = 0;
    while (!at_eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '$' || c == '`' || c == '\'' || c == '"') {
            return GROUP_STRUCTURED;
        }
        advance(lexer);
        if (c == '\\') {
            GroupKind escaped = scan_extglob_escape(lexer);
            if (escaped != GROUP_LITERAL) {
                return escaped;
            }
        } else if (c == '(') {
            if (++depth > EXTGLOB_LITERAL_DEPTH) {
                return GROUP_STRUCTURED;
            }
        } else if (c == ')' && --depth == 0) {
            return GROUP_LITERAL;
        }
    }
    return GROUP_UNSUPPORTED;
}

static GroupKind scan_extglob_escape(TSLexer *lexer) {
    // The word token's literal groups cannot hold a line continuation.
    if (at_eof(lexer)) {
        return GROUP_UNSUPPORTED;
    }
    if (lexer->lookahead == '\n') {
        return GROUP_STRUCTURED;
    }
    advance(lexer);
    return GROUP_LITERAL;
}

static bool continue_word(Scanner *scanner, TSLexer *lexer, bool consumed, bool rewritten);
static GroupKind scan_word_extglob_operator(TSLexer *lexer);
static bool word_backslash_continues(BackquotedRun run);
static bool finish_word_backslash_prefix(TSLexer *lexer, BackquotedRun run, bool consumed, bool rewritten);

// The literal text of a word up to a structured extglob group (`foo` in `foo@($x)`), which the
// word token's longest match would otherwise run into.
static bool continue_extglob_prefix(Scanner *scanner, TSLexer *lexer, bool consumed) {
    return continue_word(scanner, lexer, consumed, false);
}

// Also, inside backquotes, the literal text of a word up to a backslash that bash removes before `$` or `"`,
// or the whole word where the backquotes make its backslashes escape a character that the word token reads as
// unescaped (`rewritten`).
static bool continue_word(Scanner *scanner, TSLexer *lexer, bool consumed, bool rewritten) {
    while (!at_eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (is_extglob_operator(c)) {
            GroupKind kind = scan_word_extglob_operator(lexer);
            if (kind != GROUP_LITERAL) {
                lexer->result_symbol = EXTGLOB_PREFIX;
                return kind == GROUP_STRUCTURED && consumed;
            }
        } else if (c == '\\') {
            BackquotedRun run = read_word_backslashes(scanner, lexer, 0, &rewritten);
            if (!word_backslash_continues(run)) {
                return finish_word_backslash_prefix(lexer, run, consumed, rewritten);
            }
        } else if (is_word_break(c)) {
            break;
        } else {
            advance(lexer);
        }
        consumed = true;
    }
    if (!rewritten) {
        return false;
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = EXTGLOB_PREFIX;
    return true;
}

static GroupKind scan_word_extglob_operator(TSLexer *lexer) {
    lexer->mark_end(lexer);
    advance(lexer);
    return lexer->lookahead == '(' ? scan_extglob_group(lexer) : GROUP_LITERAL;
}

static bool word_backslash_continues(BackquotedRun run) {
    return run == TEXT_GOES_ON || run == TEXT_CONTINUED;
}

static bool finish_word_backslash_prefix(TSLexer *lexer, BackquotedRun run, bool consumed, bool rewritten) {
    lexer->result_symbol = EXTGLOB_PREFIX;
    return run == TEXT_ENDS || run == TEXT_CONTINUED_END || (run == TEXT_ENDS_AT_RUN && consumed) ||
           (run == TEXT_DEFERRED_CONTINUATION && consumed && rewritten) ||
           run == TEXT_WORD_BEFORE_DEFERRED_CONTINUATION;
}

// A leading `#` starts a comment except in an assignment value (`A=#@($x)`).
static bool scan_extglob_prefix(Scanner *scanner, TSLexer *lexer, bool in_value) {
    return (lexer->lookahead != '#' || in_value) && continue_extglob_prefix(scanner, lexer, false);
}

// Skips a quoted span from its opening quote through its closing one.
static void skip_quoted(TSLexer *lexer) {
    int32_t quote = lexer->lookahead;
    advance(lexer);
    while (!at_eof(lexer) && lexer->lookahead != quote) {
        if (lexer->lookahead == '\\' && quote != '\'') {
            advance(lexer);
            if (at_eof(lexer)) {
                return;
            }
        }
        advance(lexer);
    }
    advance(lexer);
}

static bool skip_probe_span(const SubstitutionProbeSpan *spans, uint32_t size, uint32_t *index, uint32_t *position) {
    while (*index < size && spans[*index].start < *position) (*index)++;
    if (*index == size || spans[*index].start != *position || spans[*index].end == 0) return false;
    *position = spans[*index].end;
    (*index)++;
    return true;
}

static bool skip_raw_command_noncode(SubstitutionProbeInput *input, uint32_t *position, uint32_t start,
                                      uint32_t end, bool in_heredoc) {
    if (skip_probe_span(input->command_comments.contents, input->command_comments.size,
                        &input->command_comment_index, position)) return true;
    const int32_t *source = input->buffered.contents;
    if (in_heredoc && source[*position] == '#' && (*position == start || is_separator(source[*position - 1]))) {
        while (*position < end && source[*position] != '\n') (*position)++;
        return true;
    }
    return source[*position] == '(' && skip_probe_span(input->normalized_spans.contents, input->normalized_spans.size,
                                                       &input->normalized_span_index, position);
}

// Bash's assignment check balances raw parentheses inside `$()` before resuming the bracket count.
// code-gauge-allow functionCognitiveComplexity -- Parenthesis, quote and comment boundaries share one source cursor.
static uint32_t raw_command_end(SubstitutionProbeInput *input, uint32_t content_start, uint32_t end, bool in_heredoc) {
    uint32_t depth = 1;
    int32_t quote = 0;
    uint32_t i = content_start;
    while (i < end) {
        bool nested_backquote = in_heredoc && quote != '`' && input->buffered.contents[i] == '`';
        if ((!quote || nested_backquote) &&
            skip_probe_span(input->shell_quotes.contents, input->shell_quotes.size, &input->shell_quote_index, &i)) continue;
        if (!quote && skip_raw_command_noncode(input, &i, content_start, end, in_heredoc)) continue;
        int32_t c = input->buffered.contents[i++];
        if (c == '\\' && quote != '\'') {
            i++;
        } else if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"' || c == '`') {
            quote = c;
        } else if (c == '(') {
            depth++;
        } else if (c == ')' && --depth == 0) {
            return i;
        }
    }
    return 0;
}

static uint32_t probe_heredoc_delimited_end(SubstitutionProbeInput *input, uint32_t content_start, uint32_t end,
                                           uint8_t delimiter) {
    SubstitutionProbeInput nested = {
        .lexer = input->lexer,
        .buffered = input->buffered,
        .position = content_start,
        .limit = end,
        .bounded_delimiter = delimiter,
    };
    SubstitutionProbeResult result = probe_substitution(&nested, true, false, false);
    nested.buffered = (CodePoints)array_new();
    delete_substitution_probe(&nested);
    return result.complete ? nested.position : 0;
}

static uint32_t raw_heredoc_expansion_end(SubstitutionProbeInput *input, uint32_t opener, uint32_t end) {
    if (input->buffered.contents[opener] == '{') return probe_heredoc_delimited_end(input, opener + 1, end, '}');
    uint32_t raw_end = raw_command_end(input, opener + 1, end, true);
    if (raw_end) return raw_end;
    // A tight comment can hide the closer from Bash's raw matcher even though the shell found it.
    return probe_heredoc_delimited_end(input, opener + 1, end, ')') ? end : 0;
}

// Bash tests the bracket balance against the printed substitution, including its heredoc text.
static uint32_t count_heredoc_subscript_brackets(SubstitutionProbeInput *input, SubstitutionProbeSpan span,
                                                uint32_t *depth) {
    const int32_t *source = input->buffered.contents;
    uint32_t end = input->position;
    uint32_t i = span.start;
    while (*depth > 0 && i < span.printed_end) {
        int32_t c = source[i];
        if (c == '\\') {
            i += 2;
            continue;
        }
        uint32_t closing;
        if (c == '\'' || c == '"' || c == '`') {
            closing = probe_heredoc_delimited_end(input, i + 1, end, (uint8_t)c);
        } else if (c == '$' && i + 1 < end && (source[i + 1] == '(' || source[i + 1] == '{')) {
            closing = raw_heredoc_expansion_end(input, i + 1, end);
        } else {
            *depth += (c == '[') - (c == ']');
            i++;
            continue;
        }
        if (!closing) {
            *depth = 0;
            break;
        }
        i = closing;
    }
    return i < span.printed_end ? span.printed_end : i;
}

static bool adjacent_substitution_heredocs(const int32_t *source, uint32_t end, uint32_t next) {
    while (end < next && source[end] != '\n') end++;
    return end < next && end + 1 == next;
}

static bool count_process_heredoc_brackets(SubstitutionProbeInput *input, uint32_t *position, uint32_t *depth) {
    uint32_t index = input->heredoc_body_index;
    while (index < input->heredoc_bodies.size && input->heredoc_bodies.contents[index].start < *position &&
           input->heredoc_bodies.contents[index].printed_end <= *position) index++;
    input->heredoc_body_index = index;
    if (index == input->heredoc_bodies.size) return false;
    SubstitutionProbeSpan span = input->heredoc_bodies.contents[index];
    if (span.start > *position || span.end < span.start) return false;
    span.start = *position;
    for (++index; index < input->heredoc_bodies.size; index++) {
        SubstitutionProbeSpan next = input->heredoc_bodies.contents[index];
        if (next.end < next.start || !adjacent_substitution_heredocs(input->buffered.contents, span.end, next.start)) break;
        span.end = next.end;
        span.printed_end = next.printed_end;
    }
    *position = count_heredoc_subscript_brackets(input, span, depth);
    input->heredoc_body_index = index;
    return true;
}

static bool printed_command_has_heredoc(SubstitutionProbeInput *input, uint32_t start, uint32_t end) {
    while (input->heredoc_body_index < input->heredoc_bodies.size &&
           input->heredoc_bodies.contents[input->heredoc_body_index].start < start) input->heredoc_body_index++;
    return input->heredoc_body_index < input->heredoc_bodies.size &&
           input->heredoc_bodies.contents[input->heredoc_body_index].start < end;
}

static bool skip_printed_subscript_expansion(SubstitutionProbeInput *input, uint32_t *position, bool quoted,
                                             uint32_t *depth) {
    uint32_t start = *position;
    if (!skip_probe_span(input->quote_substitutions.contents, input->quote_substitutions.size,
                         &input->quote_substitution_index, position)) return false;
    if (!quoted && input->buffered.contents[start + 1] == '(') {
        bool has_heredoc = printed_command_has_heredoc(input, start, *position);
        uint32_t limit = has_heredoc ? input->position : *position;
        uint32_t end = raw_command_end(input, start + 2, limit, has_heredoc);
        if (end) *position = end;
        else if (has_heredoc) *depth = 0;
    }
    return true;
}

// Bash counts unquoted brackets in a process substitution's words, outside nested substitutions.
// code-gauge-allow functionCognitiveComplexity -- Keep expansion spans, raw quotes and brackets in one forward pass.
static void count_printed_subscript_brackets(SubstitutionProbeInput *input, uint32_t *depth) {
    int32_t quote = 0;
    uint32_t i = 0;
    while (*depth > 0 && i < input->position) {
        if (!quote && count_process_heredoc_brackets(input, &i, depth)) continue;
        if (!quote && skip_probe_span(input->shell_quotes.contents, input->shell_quotes.size, &input->shell_quote_index, &i)) continue;
        if (skip_printed_subscript_expansion(input, &i, quote != 0, depth)) continue;
        if (!quote && skip_probe_span(input->command_comments.contents, input->command_comments.size, &input->command_comment_index, &i)) continue;
        int32_t c = *array_get(&input->buffered, i);
        i++;
        if (c == '\\' && quote != '\'') {
            i++;
        } else if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"' || c == '`') {
            quote = c;
        } else {
            *depth += (c == '[') - (c == ']');
        }
    }
    if (quote) *depth = 0;
}

static bool has_heredoc_splices(const SubstitutionProbeInput *input) {
    for (uint32_t body = 0; body < input->heredoc_bodies.size; body++) {
        SubstitutionProbeSpan span = input->heredoc_bodies.contents[body];
        if (span.raw_heredoc) continue;
        for (uint32_t i = span.start; i + 1 < span.printed_end; i++) {
            if (input->buffered.contents[i] != '\\') continue;
            if (input->buffered.contents[++i] == '\n') return true;
        }
    }
    return false;
}

static void remap_probe_spans(SubstitutionProbeSpans *out, const SubstitutionProbeSpans *spans, const uint32_t *positions) {
    array_reserve(out, spans->size);
    for (uint32_t i = 0; i < spans->size; i++) {
        SubstitutionProbeSpan span = spans->contents[i];
        span.start = positions[span.start];
        span.end = positions[span.end];
        span.printed_end = positions[span.printed_end];
        array_push(out, span);
    }
}

static void print_ansi_quote(CodePoints *out, const SubstitutionProbeInput *input, SubstitutionProbeSpan span) {
    SubstitutionProbeInput decoder = {
        .lexer = input->lexer,
        .buffered = input->buffered,
        .position = span.start + 2,
        .limit = span.end - 1,
        .bounded_delimiter = '\'',
    };
    CodePoints decoded = array_new();
    while (!probe_eof(&decoder)) {
        int32_t c = probe_lookahead(&decoder);
        probe_advance(&decoder);
        if (c == '\\') probe_ansi_c_escape(&decoder, &decoded);
        else array_push(&decoded, c);
    }
    array_push(out, '\'');
    for (uint32_t i = 0; i < decoded.size && decoded.contents[i]; i++) {
        int32_t c = decoded.contents[i];
        if (c == '\'') {
            array_push(out, '\'');
            array_push(out, '\\');
            array_push(out, '\'');
        }
        array_push(out, c);
    }
    array_push(out, '\'');
    array_delete(&decoded);
}

static uint32_t next_ansi_quote(const SubstitutionProbeSpans *quotes, uint32_t index) {
    while (index < quotes->size && (!quotes->contents[index].ansi_quote || !quotes->contents[index].end)) index++;
    return index;
}

// Bash prints the substitution with decoded ANSI-C operands, without comments or expanding heredoc splices.
// code-gauge-allow functionNcss -- Record physical offsets and the normalized characters in the same forward pass.
// code-gauge-allow functionCognitiveComplexity -- The printed text and each of its physical source spans share one position map.
static void count_normalized_subscript_brackets(SubstitutionProbeInput *input, uint32_t *depth) {
    SubstitutionProbeInput printed = {.lexer = input->lexer, .buffered = array_new()};
    Array(uint32_t) positions = array_new();
    array_reserve(&positions, input->position + 1);
    array_reserve(&printed.buffered, input->position);
    uint32_t body = 0;
    uint32_t comment = 0;
    uint32_t ansi = next_ansi_quote(&input->shell_quotes, 0);
    uint32_t i = 0;
    while (i < input->position) {
        if (ansi < input->shell_quotes.size && i == input->shell_quotes.contents[ansi].start) {
            SubstitutionProbeSpan span = input->shell_quotes.contents[ansi];
            while (i < span.end) {
                array_push(&positions, printed.buffered.size);
                i++;
            }
            print_ansi_quote(&printed.buffered, input, span);
            ansi = next_ansi_quote(&input->shell_quotes, ansi + 1);
            continue;
        }
        if (comment < input->command_comments.size && i == input->command_comments.contents[comment].start) {
            uint32_t end = input->command_comments.contents[comment++].end;
            while (i < end) {
                array_push(&positions, printed.buffered.size);
                i++;
            }
            continue;
        }
        while (body < input->heredoc_bodies.size && i >= input->heredoc_bodies.contents[body].printed_end) body++;
        const SubstitutionProbeSpan *span = body < input->heredoc_bodies.size ? &input->heredoc_bodies.contents[body] : NULL;
        array_push(&positions, printed.buffered.size);
        int32_t c = input->buffered.contents[i++];
        if (c == '\\' && span && !span->raw_heredoc && i > span->start && i < span->printed_end) {
            int32_t escaped = input->buffered.contents[i++];
            if (escaped == '\n') {
                array_push(&positions, printed.buffered.size);
                continue;
            }
            array_push(&printed.buffered, c);
            array_push(&positions, printed.buffered.size);
            array_push(&printed.buffered, escaped);
        } else {
            array_push(&printed.buffered, c);
        }
    }
    printed.position = printed.buffered.size;
    array_push(&positions, printed.position);
    remap_probe_spans(&printed.normalized_spans, &input->normalized_spans, positions.contents);
    remap_probe_spans(&printed.heredoc_bodies, &input->heredoc_bodies, positions.contents);
    remap_probe_spans(&printed.quote_substitutions, &input->quote_substitutions, positions.contents);
    remap_probe_spans(&printed.shell_quotes, &input->shell_quotes, positions.contents);
    array_delete(&positions);
    count_printed_subscript_brackets(&printed, depth);
    delete_substitution_probe(&printed);
}

static bool skip_subscript_substitution(TSLexer *lexer, uint32_t *word_brackets) {
    advance(lexer);
    SubstitutionProbeInput input = {.lexer = lexer, .bounded_delimiter = ')'};
    SubstitutionProbeResult result = probe_substitution(&input, true, false, false);
    bool complete = result.complete && input.position == input.buffered.size;
    if (complete && word_brackets) {
        if (input.heredoc_bodies.size && (input.command_comments.size || input.has_ansi_quotes || has_heredoc_splices(&input))) {
            count_normalized_subscript_brackets(&input, word_brackets);
        } else {
            count_printed_subscript_brackets(&input, word_brackets);
        }
    }
    delete_substitution_probe(&input);
    return complete;
}

typedef enum {
    LOOP_SPLICE_DONE,
    LOOP_SPLICE_LITERAL,
    LOOP_SPLICE_REWRITTEN,
    LOOP_SPLICE_DEFERRED,
    LOOP_SPLICE_QUOTE_ESCAPE,
    LOOP_SPLICE_UNUSABLE,
} LoopSplice;

static LoopSplice skip_word_splices(Scanner *scanner, TSLexer *lexer, bool can_join);
static bool skip_loop_word_deferred_bodies(Scanner *scanner, TSLexer *lexer);

static bool assignment_splice_continues(LoopSplice splice) {
    return splice == LOOP_SPLICE_DONE || splice == LOOP_SPLICE_DEFERRED;
}

static LoopSplice scan_assignment_splices(Scanner *scanner, TSLexer *lexer, bool after_body) {
    if (lexer->lookahead != '\\') return LOOP_SPLICE_DONE;
    bool can_join = after_body || scanner->joined_line || !awaits_deferred_body(scanner);
    LoopSplice splice = skip_word_splices(scanner, lexer, can_join);
    if (splice != LOOP_SPLICE_DEFERRED) return splice;
    if (!skip_loop_word_deferred_bodies(scanner, lexer)) return LOOP_SPLICE_UNUSABLE;
    return skip_word_splices(scanner, lexer, true) == LOOP_SPLICE_DONE ? splice : LOOP_SPLICE_UNUSABLE;
}

static bool finish_escaped_word_prefix(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                       LoopSplice splice) {
    if (!valid_symbols[EXTGLOB_PREFIX]) return false;
    if (splice == LOOP_SPLICE_LITERAL || splice == LOOP_SPLICE_REWRITTEN) {
        return continue_word(scanner, lexer, true, splice == LOOP_SPLICE_REWRITTEN);
    }
    lexer->result_symbol = EXTGLOB_PREFIX;
    return splice == LOOP_SPLICE_QUOTE_ESCAPE;
}

static bool scan_bracketed_name_or_word(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                        enum TokenType bracketed_prefix);
static bool scan_name_plus_suffix(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols);
static bool preview_deferred_assignment_name(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                             bool suffix_started);

// A name at a position where both an assignment and a word may start: `name=`, `name+=`, and
// `name[…]=` are assignments, and otherwise the name may begin the literal text before a structured
// extglob group (`foo@($x)`), in which `+(` is an extglob operator rather than an unfinished `+=`.
// code-gauge-allow functionCognitiveComplexity -- The possible assignment and ordinary word share the pre-splice mark.
static bool scan_name_or_extglob_prefix(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    while (is_name_char(lexer->lookahead)) {
        advance(lexer);
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = VARIABLE_NAME;
    if (lexer->lookahead == '=') {
        return true;
    }
    if (lexer->lookahead == '+') {
        return scan_name_plus_suffix(scanner, lexer, valid_symbols);
    }
    if (lexer->lookahead == '[') {
        return scan_bracketed_name_or_word(scanner, lexer, valid_symbols, BRACKETED_WORD_PREFIX);
    }
    if (lexer->lookahead == '\\' && !scanner->joined_line && awaits_deferred_body(scanner)) {
        LoopSplice splice = skip_word_splices(scanner, lexer, false);
        if (splice == LOOP_SPLICE_DEFERRED) {
            if (skip_loop_word_deferred_bodies(scanner, lexer) &&
                preview_deferred_assignment_name(scanner, lexer, valid_symbols, false)) return true;
            lexer->result_symbol = EXTGLOB_PREFIX;
            return valid_symbols[EXTGLOB_PREFIX];
        }
        if (splice != LOOP_SPLICE_DONE) return finish_escaped_word_prefix(scanner, lexer, valid_symbols, splice);
        if (lexer->lookahead == '=') return true;
        if (lexer->lookahead == '+') return scan_name_plus_suffix(scanner, lexer, valid_symbols);
    }
    return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
}

static bool scan_name_plus_suffix(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    advance(lexer);
    bool had_splice = lexer->lookahead == '\\';
    LoopSplice splice = scan_assignment_splices(scanner, lexer, false);
    if (assignment_splice_continues(splice) && lexer->lookahead == '=') return true;
    if (splice != LOOP_SPLICE_DONE) {
        return finish_escaped_word_prefix(scanner, lexer, valid_symbols, splice);
    }
    if (!valid_symbols[EXTGLOB_PREFIX] || (had_splice && lexer->lookahead == '(')) {
        return false;
    }
    if (lexer->lookahead == '(') {
        GroupKind kind = scan_extglob_group(lexer);
        lexer->result_symbol = EXTGLOB_PREFIX;
        return kind == GROUP_STRUCTURED || (kind == GROUP_LITERAL && continue_extglob_prefix(scanner, lexer, true));
    }
    return continue_extglob_prefix(scanner, lexer, true);
}

typedef struct {
    uint32_t word_brackets;
    uint32_t index_brackets;
    bool structured;
    bool word_closed_early;
} SubscriptProbe;

static SubscriptProbe scan_subscript(Scanner *scanner, TSLexer *lexer);
static bool scan_subscript_substitution(TSLexer *lexer, int32_t opening, SubscriptProbe *probe);

// code-gauge-allow functionCognitiveComplexity -- Keep the assignment boundary and the structured word fallback on one lexer cursor.
static bool scan_bracketed_name_or_word(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                        enum TokenType bracketed_prefix) {
    SubscriptProbe probe = scan_subscript(scanner, lexer);
    if (probe.index_brackets != 0) return true;

    bool after_body = bracketed_prefix == DEFERRED_BRACKETED_WORD_PREFIX;
    LoopSplice splice = LOOP_SPLICE_UNUSABLE;
    if (!probe.word_closed_early) {
        while (probe.word_brackets > 0 && lexer->lookahead == ']') {
            probe.word_brackets--;
            advance(lexer);
        }
        if (probe.word_brackets == 0) splice = scan_assignment_splices(scanner, lexer, after_body);
    }
    if (assignment_splice_continues(splice) && lexer->lookahead == '+') {
        advance(lexer);
        splice = scan_assignment_splices(scanner, lexer, after_body || splice == LOOP_SPLICE_DEFERRED);
    }
    if (assignment_splice_continues(splice) && lexer->lookahead == '=') return true;
    if (probe.structured || after_body) {
        enum TokenType prefix = valid_symbols[bracketed_prefix] ? bracketed_prefix : EXTGLOB_PREFIX;
        lexer->result_symbol = prefix;
        return valid_symbols[prefix];
    }
    if (splice != LOOP_SPLICE_DONE) return finish_escaped_word_prefix(scanner, lexer, valid_symbols, splice);
    return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
}

// code-gauge-allow functionCognitiveComplexity -- The same scan tracks Bash word brackets and the parser index boundary.
// code-gauge-allow functionNcss -- Track the Bash word and the enclosing index in the same forward scan.
static SubscriptProbe scan_subscript(Scanner *scanner, TSLexer *lexer) {
    SubscriptProbe probe = {0};
    while (!at_eof(lexer)) {
        int32_t c = lexer->lookahead;
        probe.structured |= is_word_break(c) && (c != '\\' || scanner->backtick_depth > 0);
        if (c == '[') {
            if (!probe.word_closed_early) probe.word_brackets++;
            probe.index_brackets++;
        } else if (c == ']') {
            probe.index_brackets--;
            if (!probe.word_closed_early) {
                probe.word_brackets--;
                probe.word_closed_early = probe.word_brackets == 0 && probe.index_brackets > 0;
            }
            if (probe.index_brackets == 0) {
                advance(lexer);
                break;
            }
        } else if (c == '\\') {
            advance(lexer);
        } else if (c == '\'' || c == '"' || c == '`') {
            skip_quoted(lexer);
            continue;
        } else if (c == '<' || c == '>' || c == '$') {
            if (!scan_subscript_substitution(lexer, c, &probe)) break;
            continue;
        }
        advance(lexer);
    }
    return probe;
}

static bool scan_subscript_substitution(TSLexer *lexer, int32_t opening, SubscriptProbe *probe) {
    advance(lexer);
    if (lexer->lookahead != '(') return true;
    uint32_t *word_brackets = opening == '$' ? NULL : &probe->word_brackets;
    bool complete = skip_subscript_substitution(lexer, word_brackets);
    probe->word_closed_early |= probe->word_brackets == 0;
    return complete;
}

static bool scan_timing_word(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    bool keyword = lexer->lookahead == 't';
    const char *word = keyword ? "time" : NULL;
    enum TokenType symbol = TIMING_KEYWORD;
    bool joined = false;
    if (word == NULL) {
        advance(lexer);
        while (lexer->lookahead == '\\') {
            advance(lexer);
            if (lexer->lookahead != '\n') {
                if (joined || at_eof(lexer)) return false;
                advance(lexer);
                return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
            }
            advance(lexer);
            joined = true;
        }
        symbol = lexer->lookahead == 'p' ? TIMING_OPTION : TIMING_TERMINATOR;
        word = symbol == TIMING_OPTION ? "p" : "-";
    }
    while (*word) {
        if (lexer->lookahead == '\\') {
            advance(lexer);
            if (lexer->lookahead != '\n') {
                if (joined || at_eof(lexer)) return false;
                advance(lexer);
                return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
            }
            advance(lexer);
            joined = true;
        } else if (lexer->lookahead == *word) {
            advance(lexer);
            word++;
        } else {
            break;
        }
    }
    if (!joined && symbol != TIMING_TERMINATOR) {
        return keyword && valid_symbols[VARIABLE_NAME]
                   ? scan_name_or_extglob_prefix(scanner, lexer, valid_symbols)
                   : valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
    }
    lexer->mark_end(lexer);
    while (lexer->lookahead == '\\') {
        advance(lexer);
        if (lexer->lookahead != '\n') {
            if (joined || at_eof(lexer)) return false;
            advance(lexer);
            return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
        }
        advance(lexer);
        joined = true;
    }
    if (!*word && valid_symbols[symbol] &&
        (at_eof(lexer) || is_separator(lexer->lookahead) || is_metacharacter(lexer->lookahead) ||
         (lexer->lookahead == '`' && scanner->backtick_depth > 0))) {
        if (lexer->lookahead == '<' || lexer->lookahead == '>') {
            advance(lexer);
            bool escaped = false;
            while (lexer->lookahead == '\\') {
                advance(lexer);
                if (lexer->lookahead != '\n') {
                    escaped = true;
                    break;
                }
                advance(lexer);
            }
            if (!escaped && lexer->lookahead == '(') return false;
        }
        lexer->result_symbol = symbol;
        return true;
    }
    return !joined && valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
}

static bool finish_loop_word(Scanner *scanner, TSLexer *lexer, enum TokenType symbol, bool can_join);

static LoopSplice scan_loop_word_escape(Scanner *scanner, TSLexer *lexer, bool can_join);
static bool scan_loop_variable(Scanner *scanner, TSLexer *lexer, bool consumed, enum TokenType symbol, bool preview);

static bool preview_deferred_loop_variable(Scanner *scanner, TSLexer *lexer, enum TokenType symbol) {
    if (!skip_loop_word_deferred_bodies(scanner, lexer)) return false;
    if (skip_word_splices(scanner, lexer, true) != LOOP_SPLICE_DONE) return false;
    return finish_loop_word(scanner, lexer, symbol, true) ||
           scan_loop_variable(scanner, lexer, true, DEFERRED_LOOP_VARIABLE, true);
}

// code-gauge-allow functionCognitiveComplexity -- The variable token must mark the last literal character before a splice or boundary.
static bool scan_loop_variable(Scanner *scanner, TSLexer *lexer, bool consumed, enum TokenType symbol,
                               bool preview) {
    bool can_join = preview || scanner->joined_line || !awaits_deferred_body(scanner);
    while (!at_eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\\') {
            LoopSplice splice = scan_loop_word_escape(scanner, lexer, can_join);
            if (splice == LOOP_SPLICE_DEFERRED) {
                return consumed && preview_deferred_loop_variable(scanner, lexer, symbol);
            }
            if (splice == LOOP_SPLICE_DONE) continue;
            if (splice != LOOP_SPLICE_LITERAL && splice != LOOP_SPLICE_REWRITTEN) return false;
        } else if (is_word_break(c) || (!consumed && symbol != DEFERRED_LOOP_TAIL && c == '#')) {
            break;
        } else if (is_extglob_operator(c) && (consumed || c != '!')) {
            if (scan_word_extglob_operator(lexer) != GROUP_LITERAL) return false;
        } else {
            advance(lexer);
        }
        consumed = true;
        if (!preview) lexer->mark_end(lexer);
    }
    return consumed && finish_loop_word(scanner, lexer, symbol, can_join);
}

// code-gauge-allow functionCognitiveComplexity -- Raw and backquoted escapes share these boundary states.
static LoopSplice scan_loop_word_escape(Scanner *scanner, TSLexer *lexer, bool can_join) {
    bool rewritten = false;
    if (scanner->backtick_depth > 0) {
        BackquotedBackslashes run = read_backquoted_run(scanner, lexer, 0, can_join, false);
        if (run.deferred_continuation) return run.empty ? LOOP_SPLICE_DEFERRED : LOOP_SPLICE_UNUSABLE;
        if (run.joined && run.empty) return LOOP_SPLICE_DONE;
        if (run.run == RUN_REMOVES_LAST) return LOOP_SPLICE_QUOTE_ESCAPE;
        rewritten = backquote_run_rewrites_word(run);
        if (run.run == RUN_LEAVES_NEXT) return rewritten ? LOOP_SPLICE_REWRITTEN : LOOP_SPLICE_LITERAL;
    } else {
        advance(lexer);
        if (at_eof(lexer)) return LOOP_SPLICE_DONE;
        if (lexer->lookahead == '\n') {
            if (!can_join) return LOOP_SPLICE_DEFERRED;
            advance(lexer);
            return LOOP_SPLICE_DONE;
        }
    }
    if (at_eof(lexer) || lexer->lookahead == '\n') return LOOP_SPLICE_UNUSABLE;
    advance(lexer);
    return rewritten ? LOOP_SPLICE_REWRITTEN : LOOP_SPLICE_LITERAL;
}

static bool continue_loop_word_as_command(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, bool joined,
                                          bool can_join) {
    if (!valid_symbols[VARIABLE_NAME]) {
        return !joined && valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
    }
    if (joined) {
        do {
            while (is_name_char(lexer->lookahead)) advance(lexer);
            if (lexer->lookahead != '\\') break;
            if (skip_word_splices(scanner, lexer, can_join) != LOOP_SPLICE_DONE) return false;
        } while (is_name_char(lexer->lookahead));
    }
    return scan_name_or_extglob_prefix(scanner, lexer, valid_symbols);
}

static enum TokenType deferred_loop_keyword(enum TokenType symbol) {
    switch (symbol) {
        case LOOP_FOR: return DEFERRED_LOOP_FOR;
        case LOOP_SELECT: return DEFERRED_LOOP_SELECT;
        case LOOP_IN: return DEFERRED_LOOP_IN;
        case LOOP_DO: return DEFERRED_LOOP_DO;
        default: return ERROR_RECOVERY;
    }
}

typedef struct {
    bool consumed;
    LoopSplice ending;
} DeferredNameTail;

static DeferredNameTail scan_deferred_name_tail(Scanner *scanner, TSLexer *lexer, bool mark) {
    DeferredNameTail tail = {0};
    for (;;) {
        tail.ending = skip_word_splices(scanner, lexer, true);
        if (tail.ending != LOOP_SPLICE_DONE || !is_name_char(lexer->lookahead)) return tail;
        advance(lexer);
        if (mark) lexer->mark_end(lexer);
        tail.consumed = true;
    }
}

static bool preview_deferred_assignment_name(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                             bool suffix_started) {
    DeferredNameTail tail = scan_deferred_name_tail(scanner, lexer, false);
    if (tail.ending != LOOP_SPLICE_DONE) return false;
    bool bracketed = lexer->lookahead == '[';
    bool needs_fragment = tail.consumed || suffix_started || bracketed;
    enum TokenType symbol = needs_fragment ? DEFERRED_ASSIGNMENT_NAME : VARIABLE_NAME;
    if (!valid_symbols[symbol]) return false;
    lexer->result_symbol = symbol;
    if (bracketed) {
        enum TokenType prefix = DEFERRED_BRACKETED_WORD_PREFIX;
        return scan_bracketed_name_or_word(scanner, lexer, valid_symbols, prefix) &&
               (lexer->result_symbol == symbol || lexer->result_symbol == prefix);
    }
    if (lexer->lookahead == '+') {
        advance(lexer);
        if (scan_assignment_splices(scanner, lexer, true) != LOOP_SPLICE_DONE) return false;
    }
    return lexer->lookahead == '=';
}

static bool preview_deferred_loop_keyword(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                          enum TokenType symbol, const char *part, bool may_be_command) {
    enum TokenType fragment = *part ? deferred_loop_keyword(symbol) : symbol;
    if (fragment == ERROR_RECOVERY || !skip_loop_word_deferred_bodies(scanner, lexer)) return false;
    const char *start = part;
    for (; *part; part++) {
        if (skip_word_splices(scanner, lexer, true) != LOOP_SPLICE_DONE) return false;
        if (lexer->lookahead != *part) {
            return may_be_command && preview_deferred_assignment_name(scanner, lexer, valid_symbols, part != start);
        }
        advance(lexer);
    }
    if (skip_word_splices(scanner, lexer, true) != LOOP_SPLICE_DONE) return false;
    int32_t boundary = lexer->lookahead;
    return finish_loop_word(scanner, lexer, fragment, true) ||
           (may_be_command && boundary != '<' && boundary != '>' &&
            preview_deferred_assignment_name(scanner, lexer, valid_symbols, part != start));
}

static bool finish_deferred_loop_keyword(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols,
                                         enum TokenType symbol, const char *part, bool may_be_command) {
    if (preview_deferred_loop_keyword(scanner, lexer, valid_symbols, symbol, part, may_be_command)) return true;
    lexer->result_symbol = EXTGLOB_PREFIX;
    return may_be_command && valid_symbols[EXTGLOB_PREFIX];
}

// code-gauge-allow functionCognitiveComplexity -- Recognition and command fallback share the same lexer position.
static bool scan_loop_keyword(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols, enum TokenType symbol,
                              const char *word) {
    bool can_join = scanner->joined_line || !awaits_deferred_body(scanner);
    bool may_be_command = symbol == LOOP_FOR || symbol == LOOP_SELECT;
    bool joined = false;
    for (const char *part = word; *part; part++) {
        bool had_escape = lexer->lookahead == '\\';
        if (had_escape) lexer->mark_end(lexer);
        LoopSplice splice = skip_word_splices(scanner, lexer, can_join);
        if (splice == LOOP_SPLICE_DEFERRED) {
            return finish_deferred_loop_keyword(scanner, lexer, valid_symbols, symbol, part, may_be_command);
        }
        if (splice != LOOP_SPLICE_DONE) {
            return may_be_command && !joined && finish_escaped_word_prefix(scanner, lexer, valid_symbols, splice);
        }
        joined |= had_escape;
        if (lexer->lookahead != *part) {
            return may_be_command && continue_loop_word_as_command(scanner, lexer, valid_symbols, joined, can_join);
        }
        advance(lexer);
    }
    lexer->mark_end(lexer);
    bool had_escape = lexer->lookahead == '\\';
    LoopSplice splice = skip_word_splices(scanner, lexer, can_join);
    if (splice == LOOP_SPLICE_DEFERRED) {
        return finish_deferred_loop_keyword(scanner, lexer, valid_symbols, symbol, "", may_be_command);
    }
    if (splice != LOOP_SPLICE_DONE) {
        return may_be_command && !joined && finish_escaped_word_prefix(scanner, lexer, valid_symbols, splice);
    }
    joined |= had_escape;
    int32_t next = lexer->lookahead;
    return finish_loop_word(scanner, lexer, symbol, can_join) ||
           (may_be_command && next != '<' && next != '>' &&
            continue_loop_word_as_command(scanner, lexer, valid_symbols, joined, can_join));
}

static bool scan_assignment_operator(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    lexer->mark_end(lexer);
    LoopSplice leading = scan_assignment_splices(scanner, lexer, false);
    if (!assignment_splice_continues(leading)) return false;
    bool deferred = leading == LOOP_SPLICE_DEFERRED;
    bool append = lexer->lookahead == '+';
    if (append) {
        advance(lexer);
        if (!deferred) lexer->mark_end(lexer);
        LoopSplice suffix = scan_assignment_splices(scanner, lexer, deferred);
        if (!assignment_splice_continues(suffix)) return false;
        deferred |= suffix == LOOP_SPLICE_DEFERRED;
    }
    if (lexer->lookahead != '=') return false;
    enum TokenType symbol = append ? APPEND_ASSIGNMENT_OPERATOR : ASSIGNMENT_OPERATOR;
    if (deferred) {
        symbol = append ? DEFERRED_APPEND_ASSIGNMENT_OPERATOR : DEFERRED_ASSIGNMENT_OPERATOR;
    } else {
        advance(lexer);
        lexer->mark_end(lexer);
        if (valid_symbols[DEFERRED_OPERATOR_TAIL]) symbol = DEFERRED_OPERATOR_TAIL;
    }
    lexer->result_symbol = symbol;
    return valid_symbols[symbol];
}

// The general lexer can skip newlines as extras before an ordinary token.
static bool scan_loop_header_start(Scanner *scanner, TSLexer *lexer) {
    bool can_join = scanner->joined_line || !awaits_deferred_body(scanner);
    lexer->mark_end(lexer);
    lexer->result_symbol = LOOP_HEADER_START;
    for (;;) {
        while (is_blank(lexer->lookahead)) advance(lexer);
        if (lexer->lookahead != '\\') {
            return !at_eof(lexer) && lexer->lookahead != '\n' && lexer->lookahead != '#';
        }
        LoopSplice splice = skip_word_splices(scanner, lexer, can_join);
        if (splice == LOOP_SPLICE_DONE) continue;
        if (splice != LOOP_SPLICE_DEFERRED) return true;
        if (!skip_loop_word_deferred_bodies(scanner, lexer)) return false;
        can_join = true;
    }
}

static bool finish_loop_word(Scanner *scanner, TSLexer *lexer, enum TokenType symbol, bool can_join) {
    int32_t c = lexer->lookahead;
    if (c == '<' || c == '>') {
        advance(lexer);
        if (skip_word_splices(scanner, lexer, can_join) == LOOP_SPLICE_DONE && lexer->lookahead == '(') return false;
    } else if (!(at_eof(lexer) || is_separator(c) || is_metacharacter(c) ||
                 (c == '`' && scanner->backtick_depth > 0))) {
        return false;
    }
    lexer->result_symbol = symbol;
    return true;
}

static LoopSplice skip_word_splices(Scanner *scanner, TSLexer *lexer, bool can_join) {
    while (lexer->lookahead == '\\') {
        LoopSplice splice = scan_loop_word_escape(scanner, lexer, can_join);
        if (splice != LOOP_SPLICE_DONE) return splice;
    }
    return LOOP_SPLICE_DONE;
}

// Look past the bodies without consuming them in the parse. The token end remains before the splice.
static bool skip_loop_word_deferred_bodies(Scanner *scanner, TSLexer *lexer) {
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        const Heredoc *heredoc = array_get(&scanner->heredocs, i);
        if (!heredoc->deferred || heredoc->started) continue;
        if (scan_deferred_body(scanner, lexer, heredoc) != LINE_ENDS_BODY) return false;
    }
    if (!at_eof(lexer)) advance(lexer);
    return true;
}

static bool is_closing_reserved_word(const char word[4]);

// Marks the current position and reports whether a reserved word that ends or continues a compound
// command (`then`, `do`, `done`, `fi`, `esac`, `else`, `elif`, `}`) starts here.
static bool at_closing_reserved_word(TSLexer *lexer) {
    lexer->mark_end(lexer);
    char word[5] = {0};
    uint32_t length = 0;
    for (;;) {
        if (lexer->lookahead == '\\') {
            // Bash joins a backslash-newline before it checks where the word ends (`then\` + newline).
            advance(lexer);
            if (lexer->lookahead != '\n') {
                return false;
            }
            advance(lexer);
        } else if (length < sizeof(word) && (is_ascii_lower(lexer->lookahead) || lexer->lookahead == '}')) {
            word[length++] = (char)lexer->lookahead;
            advance(lexer);
        } else {
            break;
        }
    }
    if (length == 0 || length == sizeof(word) ||
        !(at_eof(lexer) || is_separator(lexer->lookahead) || is_metacharacter(lexer->lookahead))) {
        return false;
    }
    return is_closing_reserved_word(word);
}

static bool is_closing_reserved_word(const char word[4]) {
    static const char words[][5] = {"then", "do", "done", "fi", "esac", "else", "elif", "}"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (word[0] == words[i][0] && word[1] == words[i][1] && word[2] == words[i][2] && word[3] == words[i][3]) {
            return true;
        }
    }
    return false;
}

static bool consume_further_word_continuations(TSLexer *lexer, enum TokenType concat);
static void split_continuation(Scanner *scanner, TSLexer *lexer, bool in_word, bool in_regex);

// After a line continuation inside a word: bash removes every backslash-newline before it splits words, so
// further continuations right after this one are part of the token (`a\` + `\` + `b` is `ab`), which is a
// concatenation if the word continues on the next line. Otherwise the continuations themselves are the token,
// so that whatever follows them is lexed as it would be without them.
static bool finish_word_continuations(Scanner *scanner, TSLexer *lexer, enum TokenType concat, bool regex) {
    if (consume_further_word_continuations(lexer, concat)) {
        return true;
    }
    int32_t c = lexer->lookahead;
    if (c == '<' || c == '>') {
        advance(lexer);
        if (lexer->lookahead == '(') {
            lexer->result_symbol = concat;
            return true;
        }
        scanner->after_line_break = true;
        lexer->result_symbol = LINE_CONTINUATION;
    } else if (at_eof(lexer) || (ends_word(c, regex) && !(regex && scanner->regex_depth > 0)) ||
               (c == '`' && scanner->backtick_depth > 0)) {
        scanner->after_line_break = true;
        lexer->result_symbol = LINE_CONTINUATION;
    } else {
        lexer->result_symbol = concat;
    }
    return true;
}

static bool consume_further_word_continuations(TSLexer *lexer, enum TokenType concat) {
    while (lexer->lookahead == '\\') {
        advance(lexer);
        if (at_eof(lexer)) {
            lexer->mark_end(lexer);
            lexer->result_symbol = LINE_CONTINUATION;
            return true;
        }
        if (lexer->lookahead != '\n') {
            lexer->result_symbol = concat;
            return true;
        }
        advance(lexer);
        lexer->mark_end(lexer);
    }
    return false;
}

static bool finish_deferred_word_continuation(Scanner *scanner, TSLexer *lexer, bool regex) {
    enum TokenType concat = regex ? REGEX_CONCAT : CONCAT;
    if (lexer->lookahead == '\\' && !regex && scanner->backtick_depth > 0) {
        bool can_join = scanner->joined_line || !awaits_deferred_body(scanner);
        LoopSplice splice = skip_word_splices(scanner, lexer, can_join);
        if (splice == LOOP_SPLICE_DEFERRED) {
            split_continuation(scanner, lexer, true, false);
            return true;
        }
        if (splice != LOOP_SPLICE_DONE) {
            lexer->result_symbol = concat;
            return true;
        }
        lexer->mark_end(lexer);
    }
    return finish_word_continuations(scanner, lexer, concat, regex);
}

// Ends a line continuation's token at its backslash, since its newline ends the line after which a deferred
// body starts; the newline is read after the body.
static void split_continuation(Scanner *scanner, TSLexer *lexer, bool in_word, bool in_regex) {
    lexer->mark_end(lexer);
    scanner->split_continuation = true;
    scanner->split_continuation_in_word = in_word;
    scanner->split_continuation_in_regex = in_regex;
    lexer->result_symbol = LINE_CONTINUATION;
}

// After `$`, a bare dollar sign unless it begins an expansion or a quote.
static bool finish_bare_dollar(TSLexer *lexer) {
    lexer->mark_end(lexer);
    int32_t c = lexer->lookahead;
    lexer->result_symbol = BARE_DOLLAR;
    return at_eof(lexer) || !(starts_quoted_expansion(c) || c == '\'' || c == '"');
}

static StringStep step_closer_line_string_char(Scanner *scanner, TSLexer *lexer, int32_t c, bool ansi_c,
                                               bool *line_open, bool did_advance);

// The text of a single-quoted string on a line that ended a body at the substitution's `)`. Where the line
// is joined, the text is split at its line continuations, which are tokens of their own, and, as when bash
// joins the line, the character after any other backslash is kept with it; in a raw string that backslash
// is literal, so a quote after it still ends the string. The text also ends before the newline that ends
// the line, where a deferred body starts.
static bool scan_closer_line_string_content(Scanner *scanner, TSLexer *lexer, bool ansi_c) {
    bool line_open = scanner->joined_line || awaits_deferred_body(scanner);
    bool did_advance = scanner->closer_line_string_opened;
    scanner->closer_line_string_opened = false;
    for (;;) {
        lexer->mark_end(lexer);
        int32_t c = lexer->lookahead;
        if (at_eof(lexer) || c == '\'' || (c == '\n' && line_open && did_advance)) {
            break;
        }
        StringStep step = step_closer_line_string_char(scanner, lexer, c, ansi_c, &line_open, did_advance);
        if (step == STRING_EMIT) {
            return true;
        }
        if (step == STRING_STOP) {
            break;
        }
        did_advance = true;
    }
    lexer->result_symbol = ansi_c ? CLOSER_LINE_ANSI_C_STRING_CONTENT : CLOSER_LINE_RAW_STRING_CONTENT;
    return did_advance;
}

static StringStep step_closer_line_string_char(Scanner *scanner, TSLexer *lexer, int32_t c, bool ansi_c,
                                               bool *line_open, bool did_advance) {
    advance(lexer);
    if (c == '\\' && scanner->joined_line && lexer->lookahead == '\n') {
        if (did_advance) {
            return STRING_STOP;
        }
        advance(lexer);
        lexer->mark_end(lexer);
        lexer->result_symbol = LINE_CONTINUATION;
        return STRING_EMIT;
    }
    if (c == '\\' && !at_eof(lexer) && lexer->lookahead != '\n' && (ansi_c || lexer->lookahead != '\'')) {
        advance(lexer);
    } else if (c == '\n') {
        scanner->joined_line = false;
        *line_open = false;
    }
    return STRING_CONTINUE;
}

static bool scan_comment(TSLexer *lexer, bool backquotes);
static bool close_backtick(Scanner *scanner, TSLexer *lexer);
static bool can_start_redirect_destination(TSLexer *lexer);

static bool scan_redirect_destination_start(TSLexer *lexer) {
    for (;;) {
        if (is_blank(lexer->lookahead)) {
            skip(lexer);
        } else if (lexer->lookahead == '\\') {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead != '\n') {
                break;
            }
            skip(lexer);
        } else {
            lexer->mark_end(lexer);
            if (!can_start_redirect_destination(lexer)) {
                return false;
            }
            break;
        }
    }
    lexer->result_symbol = REDIRECT_DESTINATION_START;
    return true;
}

static bool can_start_redirect_destination(TSLexer *lexer) {
    int32_t first = lexer->lookahead;
    if (at_eof(lexer) || first == '\n' || first == '#') {
        return false;
    }
    if (first == '<' || first == '>') {
        advance(lexer);
        return lexer->lookahead == '(';
    }
    return !is_metacharacter(first);
}

static bool scan_dollar_or_substitution_start(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    lexer->mark_end(lexer);
    advance(lexer);
    if (lexer->lookahead == '(' &&
        (valid_symbols[COMMAND_SUBSTITUTION_START] || valid_symbols[ARITHMETIC_SUBSTITUTION_START])) {
        return scan_substitution_start_after_dollar(scanner, lexer, valid_symbols);
    }
    return valid_symbols[BARE_DOLLAR] && finish_bare_dollar(lexer);
}

// After the first backslash of a run that starts a word inside backquotes: the backslash that bash removes
// before `$` or `"` is a token of its own, so that what follows is parsed as an expansion or a quote.
static bool scan_backquoted_backslashes(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    bool rewritten = false;
    BackquotedRun run = read_word_backslashes(scanner, lexer, 1, &rewritten);
    if (run == TEXT_ENDS_AT_RUN) {
        return finish_backquote_escape(lexer, valid_symbols);
    }
    if (run == TEXT_DEFERRED_CONTINUATION) {
        split_continuation(scanner, lexer, false, false);
        return true;
    }
    if (run == TEXT_WORD_BEFORE_DEFERRED_CONTINUATION) {
        lexer->result_symbol = EXTGLOB_PREFIX;
        return valid_symbols[EXTGLOB_PREFIX];
    }
    if (run == TEXT_CONTINUED || run == TEXT_CONTINUED_END) {
        scanner->after_line_break = true;
        lexer->result_symbol = LINE_CONTINUATION;
        return true;
    }
    if (run == TEXT_GOES_ON && valid_symbols[LOOP_VARIABLE]) {
        lexer->mark_end(lexer);
        return scan_loop_variable(scanner, lexer, true, LOOP_VARIABLE, false);
    }
    if (run == TEXT_UNREADABLE || !valid_symbols[EXTGLOB_PREFIX]) {
        return false;
    }
    // At TEXT_ENDS, the backslashes before the removed one are a word, which ends at the mark before it.
    lexer->result_symbol = EXTGLOB_PREFIX;
    return run == TEXT_ENDS || continue_word(scanner, lexer, true, rewritten);
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    bool error_recovery = valid_symbols[ERROR_RECOVERY];
    if (error_recovery) {
        bool invalidated = false;
        for (uint32_t i = 0; i < scanner->closers.size; i++) {
            uint8_t *closer = array_get(&scanner->closers, i);
            if ((*closer & ARITHMETIC_DISTANCE) && (*closer & ARITHMETIC_DISTANCE_MASK)) {
                *closer = ARITHMETIC_DISTANCE;
                invalidated = true;
            }
        }
        if (invalidated) {
            lexer->mark_end(lexer);
            lexer->result_symbol = ARITHMETIC_CACHE_RESET;
            return true;
        }
    }
    // Tokens that must touch the previous one (concatenation, an empty assignment value) are decided
    // by the character right after it, even when blanks are skipped below to find a newline.
    int32_t first = lexer->lookahead;
    bool is_eof = at_eof(lexer);
    // Kept only if this call returns a token, so the flag lasts until the scanner's next token.
    bool after_line_break = scanner->after_line_break;
    scanner->after_line_break = false;
    bool heredoc_line_start = scanner->heredoc_line_start;
    scanner->heredoc_line_start = false;
    bool after_separate_escape = scanner->separate_escape_column != 0 &&
                                 scanner->separate_escape_column == lexer->get_column(lexer);
    scanner->separate_escape_column = 0;

    if (scanner->terminator_owed) {
        scanner->terminator_owed = false;
        if (valid_symbols[NEWLINE]) {
            lexer->result_symbol = NEWLINE;
            return true;
        }
    }

    // Counted before a heredoc body may start, so a newline right after `$(` is inside it.
    if (!error_recovery &&
        (valid_symbols[SUBSTITUTION_START] || valid_symbols[BRACE_SUBSTITUTION_START] ||
         valid_symbols[BRACKET_SUBSTITUTION_START])) {
        if (valid_symbols[SUBSTITUTION_START] && scanner->closers.size > 0 &&
            *array_back(&scanner->closers) == COMMAND_CLOSER_PENDING) {
            *array_back(&scanner->closers) = ')';
            lexer->result_symbol = SUBSTITUTION_START;
            return true;
        }
        // Nesting too deep for the serialized state is left to the parse as an error.
        if (serialized_size(scanner) + CLOSER_SIZE > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
            return false;
        }
        lexer->result_symbol = valid_symbols[SUBSTITUTION_START]         ? SUBSTITUTION_START
                               : valid_symbols[BRACE_SUBSTITUTION_START] ? BRACE_SUBSTITUTION_START
                                                                         : BRACKET_SUBSTITUTION_START;
        uint8_t closer = lexer->result_symbol == SUBSTITUTION_START         ? ')'
                         : lexer->result_symbol == BRACE_SUBSTITUTION_START ? '}'
                                                                            : ']';
        array_push(&scanner->closers, closer);
        array_push(&scanner->closer_regex_depths, scanner->regex_depth);
        return true;
    }

    if (!error_recovery && valid_symbols[REGEX_START]) {
        scanner->regex_depth = 0;
        lexer->result_symbol = REGEX_START;
        return true;
    }

    // Blanks, metacharacters, and newlines inside a regex group are part of the regex.
    bool in_regex_group = scanner->regex_depth > 0 && (valid_symbols[REGEX] || valid_symbols[REGEX_CONCAT]);

    if (scanner->heredocs.size > 0) {
        int32_t next = next_heredoc_index(scanner);
        // Only another deferred body starts at the newline of a split line continuation.
        bool deferred = next >= 0 && array_get(&scanner->heredocs, next)->deferred;
        // A deferred body starts at the end of its line even inside the body of an enclosing heredoc, but
        // the deferred bodies of one line follow one another.
        int32_t active = active_heredoc_index(scanner);
        if (active >= 0 && (valid_symbols[HEREDOC_CONTENT] || valid_symbols[HEREDOC_END]) &&
            !(deferred && !array_get(&scanner->heredocs, active)->deferred && lexer->lookahead == '\n' &&
              valid_symbols[HEREDOC_BODY_START]) &&
            !(lexer->lookahead == '`' && !array_get(&scanner->heredocs, active)->is_raw &&
              scanner->backtick_depth == 0)) {
            return scan_heredoc_content(scanner, lexer, (uint32_t)active, heredoc_line_start, valid_symbols);
        }
        // A newline inside a string is part of it, so bodies start only outside strings, except for a
        // deferred body, which bash reads right after its line wherever that line ends.
        bool in_quotes = valid_symbols[STRING_CONTENT] || valid_symbols[CLOSER_LINE_RAW_STRING_CONTENT] ||
                         valid_symbols[CLOSER_LINE_ANSI_C_STRING_CONTENT];
        if (next >= 0 && valid_symbols[HEREDOC_BODY_START] && (!in_regex_group || deferred) &&
            (deferred || (!in_quotes && !scanner->split_continuation))) {
            while (is_blank(lexer->lookahead) && !in_quotes) {
                skip(lexer);
            }
            if (lexer->lookahead == '\n') {
                // The line's heredocs cannot be located once one of them was rejected, so none gets a
                // body; scanning continues so that the change is kept with the token found below.
                if (is_rejected(array_get(&scanner->heredocs, next)) && !deferred) {
                    drop_unstarted_heredocs_at_depth(scanner);
                } else {
                    array_get(&scanner->heredocs, next)->started = true;
                    scanner->joined_line = false;
                    lexer->result_symbol = HEREDOC_BODY_START;
                    return true;
                }
            }
        }
    }

    if (error_recovery) {
        return false;
    }

    if (valid_symbols[REDIRECT_DESTINATION_START]) {
        return scan_redirect_destination_start(lexer);
    }

    // The right side of `=~` joins its parts with a concatenation of its own, since `(` and `|` continue
    // it and a group continues it up to its matching `)`.
    bool regex = valid_symbols[REGEX_CONCAT] && !valid_symbols[CONCAT];
    enum TokenType concat = regex ? REGEX_CONCAT : CONCAT;
    bool can_concat = valid_symbols[CONCAT] || regex;

    if (scanner->split_continuation && lexer->lookahead == '\n') {
        scanner->split_continuation = false;
        advance(lexer);
        lexer->mark_end(lexer);
        if (scanner->split_continuation_in_word) {
            bool in_regex = scanner->split_continuation_in_regex;
            return finish_deferred_word_continuation(scanner, lexer, in_regex);
        }
        scanner->after_line_break = true;
        lexer->result_symbol = LINE_CONTINUATION;
        return true;
    }

    if (valid_symbols[LOOP_HEADER_START]) {
        return scan_loop_header_start(scanner, lexer);
    }
    if (valid_symbols[DEFERRED_NAME_TAIL] && !awaits_deferred_body(scanner)) {
        lexer->result_symbol = DEFERRED_NAME_TAIL;
        lexer->mark_end(lexer);
        DeferredNameTail tail = scan_deferred_name_tail(scanner, lexer, true);
        bool starts_bracket = lexer->lookahead == '[';
        if (starts_bracket) lexer->mark_end(lexer);
        return tail.ending == LOOP_SPLICE_DONE && (tail.consumed || starts_bracket);
    }
    if (valid_symbols[DEFERRED_LOOP_TAIL] && !awaits_deferred_body(scanner)) {
        return scan_loop_variable(scanner, lexer, false, DEFERRED_LOOP_TAIL, false);
    }
    if (valid_symbols[ASSIGNMENT_OPERATOR] || valid_symbols[APPEND_ASSIGNMENT_OPERATOR] ||
        (valid_symbols[DEFERRED_OPERATOR_TAIL] && !awaits_deferred_body(scanner))) {
        return scan_assignment_operator(scanner, lexer, valid_symbols);
    }

    if (valid_symbols[STRING_CONTENT] && lexer->lookahead != '`') {
        return scan_string_content(scanner, lexer, valid_symbols);
    }

    if (valid_symbols[CLOSER_LINE_RAW_STRING_CONTENT] || valid_symbols[CLOSER_LINE_ANSI_C_STRING_CONTENT]) {
        return scan_closer_line_string_content(scanner, lexer, valid_symbols[CLOSER_LINE_ANSI_C_STRING_CONTENT]);
    }

    if (valid_symbols[HEREDOC_START] && scanner->heredocs.size > 0) {
        return scan_heredoc_start(scanner, lexer);
    }

    if (regex && scanner->regex_depth > 0 && !is_eof && first != '\\') {
        lexer->result_symbol = REGEX_CONCAT;
        return true;
    }

    // A line continuation after a blank separates words, so nothing concatenates at the start of the
    // next line. The column costs a scan back to the line start, so it is computed only right after
    // such a continuation and only where a concatenation could start; a concatenation then clears the
    // flag, which bounds the scans to one per continuation.

    // Like bash, `a<(cmd)` is one word. `<` and `>` end a word part otherwise, so the concatenation
    // needs a look at the next character, and a `<<` read along the way is scanned as a heredoc arrow.
    if (can_concat && (first == '<' || first == '>') && !after_separate_escape &&
        !(after_line_break && lexer->get_column(lexer) == 0)) {
        lexer->mark_end(lexer);
        advance(lexer);
        if (lexer->lookahead == '(') {
            lexer->result_symbol = concat;
            return true;
        }
        if (first == '<' && (valid_symbols[HEREDOC_ARROW] || valid_symbols[HEREDOC_ARROW_DASH])) {
            return scan_heredoc_arrow_after_first(scanner, lexer, valid_symbols);
        }
        return false;
    }

    if (can_concat && !is_eof && (!ends_word(first, regex) || (regex && scanner->regex_depth > 0)) &&
        !after_separate_escape && !(after_line_break && lexer->get_column(lexer) == 0)) {
        int32_t c = first;
        if (c == '\\' && lexer->lookahead == '\\') {
            // A backslash-newline joins lines, so the word continues only if the next line does.
            lexer->mark_end(lexer);
            advance(lexer);
            // Bash drops a backslash at the end of input like a continuation.
            if (at_eof(lexer)) {
                lexer->mark_end(lexer);
                lexer->result_symbol = LINE_CONTINUATION;
                return true;
            }
            if (scanner->backtick_depth > 0 && !regex) {
                bool can_join = scanner->joined_line || !awaits_deferred_body(scanner);
                BackquotedBackslashes run = read_backquoted_run(scanner, lexer, 1, can_join, false);
                if (run.deferred_continuation && run.empty) {
                    split_continuation(scanner, lexer, true, false);
                    return true;
                }
                if (run.joined && run.empty) {
                    lexer->mark_end(lexer);
                    return finish_word_continuations(scanner, lexer, concat, false);
                }
                lexer->result_symbol = concat;
                return true;
            }
            if (lexer->lookahead != '\n') {
                lexer->result_symbol = concat;
                return true;
            }
            if (!scanner->joined_line && awaits_deferred_body(scanner)) {
                split_continuation(scanner, lexer, true, regex);
                return true;
            }
            advance(lexer);
            lexer->mark_end(lexer);
            return finish_word_continuations(scanner, lexer, concat, regex);
        }
        if (c != '`' || scanner->backtick_depth == 0) {
            lexer->result_symbol = concat;
            return true;
        }
    }

    if (valid_symbols[EMPTY_VALUE]) {
        int32_t c = first;
        // A redirection may follow an empty value (`A=>f`), but `<(`/`>(` is a process substitution
        // value; nothing else a value may start with begins with `<` or `>`.
        if ((c == '<' || c == '>') && lexer->lookahead == c) {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '(') {
                return false;
            }
            lexer->result_symbol = EMPTY_VALUE;
            return true;
        }
        if (is_eof || is_separator(c) || c == ';' || c == '&' || c == '|' || c == ')' ||
            (c == '`' && scanner->backtick_depth > 0)) {
            lexer->result_symbol = EMPTY_VALUE;
            return true;
        }
    }

    // The rest of a line that ended a body at the substitution's `)` scans its single-quoted strings itself,
    // to remove their line continuations where the line is joined, and to end the line inside them. Inside
    // backquotes, the next backquote ends a quote, as handled below, but a newline still ends the line.
    if ((scanner->joined_line || awaits_deferred_body(scanner)) && !error_recovery) {
        while (is_blank(lexer->lookahead) && !in_regex_group) {
            skip(lexer);
        }
        if (lexer->lookahead == '\n' && scanner->joined_line && !in_regex_group) {
            // The joined line ends here; a token is returned even where the newline is only whitespace,
            // so that the line's end is kept.
            advance(lexer);
            lexer->mark_end(lexer);
            scanner->joined_line = false;
            lexer->result_symbol = valid_symbols[NEWLINE] ? NEWLINE : LINE_CONTINUATION;
            return true;
        }
    }
    if ((scanner->joined_line || awaits_deferred_body(scanner)) && scanner->backtick_depth == 0 && !error_recovery) {
        if (lexer->lookahead == '\'' && valid_symbols[CLOSER_LINE_RAW_STRING_START]) {
            advance(lexer);
            lexer->mark_end(lexer);
            scanner->closer_line_string_opened = true;
            lexer->result_symbol = CLOSER_LINE_RAW_STRING_START;
            return true;
        }
        // A `#` begins a word, and so a comment, after a blank, where a command may start (as after `;` or `(`),
        // or where no word part may follow (as after `(x)` in `(x)#c`); right after a word part it continues the word.
        bool in_word = valid_symbols[BARE_DOLLAR] && !valid_symbols[VARIABLE_NAME];
        if (lexer->lookahead == '#' && (is_blank(first) || !in_word) && scanner->joined_line &&
            valid_symbols[JOINED_COMMENT]) {
            return scan_comment(lexer, false);
        }
        // A regex reads `$` as text unless it begins a part, so it looks for `$'` itself.
        if (lexer->lookahead == '$' && valid_symbols[CLOSER_LINE_ANSI_C_STRING_START] && !valid_symbols[REGEX]) {
            lexer->mark_end(lexer);
            advance(lexer);
            if (lexer->lookahead == '(' &&
                (valid_symbols[COMMAND_SUBSTITUTION_START] || valid_symbols[ARITHMETIC_SUBSTITUTION_START])) {
                return scan_substitution_start_after_dollar(scanner, lexer, valid_symbols);
            }
            if (lexer->lookahead == '\'') {
                advance(lexer);
                lexer->mark_end(lexer);
                scanner->closer_line_string_opened = true;
                lexer->result_symbol = CLOSER_LINE_ANSI_C_STRING_START;
                return true;
            }
            return valid_symbols[BARE_DOLLAR] && finish_bare_dollar(lexer);
        }
    }

    if (valid_symbols[REGEX]) {
        if (scan_regex(scanner, lexer, valid_symbols)) {
            return true;
        }
        // Having found no text, the scan stopped before a quote, or after the `$` of `$'`.
        if ((scanner->joined_line || awaits_deferred_body(scanner)) && scanner->backtick_depth == 0 &&
            lexer->lookahead == '\'' && valid_symbols[CLOSER_LINE_ANSI_C_STRING_START]) {
            advance(lexer);
            lexer->mark_end(lexer);
            scanner->closer_line_string_opened = true;
            lexer->result_symbol = CLOSER_LINE_ANSI_C_STRING_START;
            return true;
        }
        // Backquotes are the only other part that the scanner opens.
        if (lexer->lookahead != '`') {
            return false;
        }
    }

    // A newline ends a statement where a terminator may follow and is whitespace elsewhere.
    for (;;) {
        if (is_blank(lexer->lookahead)) {
            skip(lexer);
        } else if (lexer->lookahead == '\n') {
            if (valid_symbols[NEWLINE]) {
                advance(lexer);
                lexer->mark_end(lexer);
                lexer->result_symbol = NEWLINE;
                return true;
            }
            skip(lexer);
        } else if (lexer->lookahead == '\\') {
            bool separate_escape = first != '\\' || (after_line_break && lexer->get_column(lexer) == 0);
            // A continuation is returned as a token, since tree-sitter's lexer cannot always resume
            // after one; a backslash escaping a word's first character can only start an extglob prefix
            // (`\foo@($x)`), and the word token handles it otherwise.
            advance(lexer);
            if (scanner->backtick_depth > 0 &&
                (lexer->lookahead == '\\' || lexer->lookahead == '\n' ||
                 classify_backslash_run(scanner, 1, lexer->lookahead) == RUN_REMOVES_LAST)) {
                if (!scan_backquoted_backslashes(scanner, lexer, valid_symbols)) {
                    return false;
                }
                scanner->separate_escape_column = lexer->result_symbol == BACKQUOTE_ESCAPE && separate_escape
                                                      ? lexer->get_column(lexer)
                                                      : 0;
                return true;
            }
            if (lexer->lookahead == '\n' && !scanner->joined_line && awaits_deferred_body(scanner)) {
                split_continuation(scanner, lexer, false, false);
                return true;
            }
            if (lexer->lookahead == '\n' || at_eof(lexer)) {
                advance(lexer);
                lexer->mark_end(lexer);
                scanner->after_line_break = true;
                lexer->result_symbol = LINE_CONTINUATION;
                return true;
            }
            if (valid_symbols[LOOP_VARIABLE]) {
                advance(lexer);
                lexer->mark_end(lexer);
                return scan_loop_variable(scanner, lexer, true, LOOP_VARIABLE, false);
            }
            if (valid_symbols[EXTGLOB_PREFIX]) {
                advance(lexer);
                return continue_extglob_prefix(scanner, lexer, true);
            }
            return false;
        } else {
            break;
        }
    }

    bool in_word = valid_symbols[BARE_DOLLAR] && !valid_symbols[VARIABLE_NAME];
    if (!error_recovery && scanner->backtick_depth > 0 && valid_symbols[BACKTICK_COMMENT] &&
        (valid_symbols[BACKTICK_COMMENT_BOUNDARY] || valid_symbols[BACKTICK_CLOSE]) && lexer->lookahead == '#' &&
        (is_blank(first) || !in_word || (after_line_break && lexer->get_column(lexer) == 0))) {
        return scan_comment(lexer, true);
    }

    // Each closer has its own marker, so a `]` or `}` argument inside `$( )` does not end it.
    enum TokenType end = valid_symbols[SUBSTITUTION_END] && lexer->lookahead == ')'               ? SUBSTITUTION_END
                         : valid_symbols[BRACE_SUBSTITUTION_END] && lexer->lookahead == '}'   ? BRACE_SUBSTITUTION_END
                         : valid_symbols[BRACKET_SUBSTITUTION_END] && lexer->lookahead == ']' ? BRACKET_SUBSTITUTION_END
                                                                                              : ERROR_RECOVERY;
    if (end != ERROR_RECOVERY) {
        // A substitution nested in the rest of the closing line (`EOF $(y)) c`) closes before the owed one.
        if (scanner->terminator_owed_closers > 0 && scanner->terminator_owed_closers >= scanner->closers.size) {
            scanner->terminator_owed = scanner->terminator_owed_closers == scanner->closers.size;
            scanner->terminator_owed_closers = 0;
        }
        if (scanner->closers.size > 0) {
            array_pop(&scanner->closers);
            scanner->regex_depth = array_pop(&scanner->closer_regex_depths);
        }
        discard_unstarted_heredocs(scanner);
        lexer->result_symbol = end;
        return true;
    }

    // Bash ends backquotes at the first unescaped backquote, even inside single quotes (`echo '`),
    // and then reports the unterminated quote when it runs the substitution. So a quote that the next
    // backquote cuts short closes the substitution there when it may close, and otherwise is skipped
    // up to the backquote, which then cannot be parsed; the quote never hides the text after it.
    if (scanner->backtick_depth > 0 && lexer->lookahead == '\'') {
        advance(lexer);
        lexer->mark_end(lexer);
        // A deferred body starts at the newline that ends the line, so what follows it is read later.
        bool breaks_line = awaits_deferred_body(scanner) && valid_symbols[CLOSER_LINE_RAW_STRING_START];
        while (!at_eof(lexer) && lexer->lookahead != '\'' && lexer->lookahead != '`' &&
               !(breaks_line && lexer->lookahead == '\n')) {
            // A backslash escapes a backquote or a backslash for finding the end of the backquotes; the
            // quote itself stays literal, so `'\'` still ends at its second quote.
            bool backslash = lexer->lookahead == '\\';
            advance(lexer);
            if (backslash && (lexer->lookahead == '`' || lexer->lookahead == '\\')) {
                advance(lexer);
            }
        }
        if (lexer->lookahead != '`') {
            // A quote that the backquotes do not cut short scans its text itself where a deferred body may
            // start inside it.
            if (!at_eof(lexer) && breaks_line) {
                scanner->closer_line_string_opened = true;
                lexer->result_symbol = CLOSER_LINE_RAW_STRING_START;
                return true;
            }
            return false;
        }
        if (valid_symbols[BACKTICK_CLOSE]) {
            return close_backtick(scanner, lexer);
        }
        lexer->mark_end(lexer);
        lexer->result_symbol = LINE_CONTINUATION;
        return true;
    }

    if ((valid_symbols[BACKTICK_OPEN] || valid_symbols[BACKTICK_CLOSE]) && lexer->lookahead == '`') {
        if (scanner->backtick_depth > 0 && valid_symbols[BACKTICK_CLOSE]) {
            return close_backtick(scanner, lexer);
        }
        if (scanner->backtick_depth == 0 && valid_symbols[BACKTICK_OPEN]) {
            advance(lexer);
            lexer->mark_end(lexer);
            scanner->backtick_depth++;
            scanner->backtick_in_string = valid_symbols[STRING_CONTENT];
            scanner->backtick_closers = (uint16_t)scanner->closers.size;
            scanner->backtick_regex_depth = scanner->regex_depth;
            lexer->result_symbol = BACKTICK_OPEN;
            return true;
        }
    }

    if ((valid_symbols[HEREDOC_ARROW] || valid_symbols[HEREDOC_ARROW_DASH]) && lexer->lookahead == '<') {
        return scan_heredoc_arrow(scanner, lexer, valid_symbols);
    }

    // Only one check that consumes input can run, so the prefix scan leaves names before a possible
    // assignment to their own check; digits are read once as a descriptor or a word prefix.
    if (valid_symbols[FILE_DESCRIPTOR] && is_ascii_digit(lexer->lookahead)) {
        while (is_ascii_digit(lexer->lookahead)) {
            advance(lexer);
        }
        lexer->mark_end(lexer);
        lexer->result_symbol = FILE_DESCRIPTOR;
        if (lexer->lookahead == '<' || lexer->lookahead == '>') {
            // Like bash, digits before `<(` or `>(` are a word joined with the process substitution.
            advance(lexer);
            return lexer->lookahead != '(';
        }
        return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
    }

    if (valid_symbols[LOOP_VARIABLE] && !at_eof(lexer) && !is_word_break(lexer->lookahead) && lexer->lookahead != '#') {
        return scan_loop_variable(scanner, lexer, false, LOOP_VARIABLE, false);
    }
    if (valid_symbols[LOOP_DO] && lexer->lookahead == 'd') {
        return scan_loop_keyword(scanner, lexer, valid_symbols, LOOP_DO, "do");
    }
    if (valid_symbols[LOOP_IN] && lexer->lookahead == 'i') {
        return scan_loop_keyword(scanner, lexer, valid_symbols, LOOP_IN, "in");
    }
    if (valid_symbols[LOOP_BRACE] && lexer->lookahead == '{') {
        return scan_loop_keyword(scanner, lexer, valid_symbols, LOOP_BRACE, "{");
    }
    if (valid_symbols[LOOP_FOR] && lexer->lookahead == 'f') {
        return scan_loop_keyword(scanner, lexer, valid_symbols, LOOP_FOR, "for");
    }
    if (valid_symbols[LOOP_SELECT] && lexer->lookahead == 's') {
        return scan_loop_keyword(scanner, lexer, valid_symbols, LOOP_SELECT, "select");
    }

    if (!error_recovery &&
        ((valid_symbols[TIMING_KEYWORD] && lexer->lookahead == 't') ||
         ((valid_symbols[TIMING_OPTION] || valid_symbols[TIMING_TERMINATOR]) && lexer->lookahead == '-'))) {
        return scan_timing_word(scanner, lexer, valid_symbols);
    }

    if (valid_symbols[EXTGLOB_PREFIX] && !(valid_symbols[VARIABLE_NAME] && is_name_start(lexer->lookahead)) &&
        !is_word_break(lexer->lookahead)) {
        return scan_extglob_prefix(scanner, lexer, valid_symbols[EMPTY_VALUE]);
    }

    if (valid_symbols[VARIABLE_NAME] && is_name_start(lexer->lookahead)) {
        return scan_name_or_extglob_prefix(scanner, lexer, valid_symbols);
    }

    if ((valid_symbols[BARE_DOLLAR] || (valid_symbols[COMMAND_SUBSTITUTION_START] || valid_symbols[ARITHMETIC_SUBSTITUTION_START])) && lexer->lookahead == '$') {
        if ((is_blank(first) || first == '\n') && valid_symbols[BARE_DOLLAR] && !valid_symbols[EXTGLOB_PREFIX]) {
            lexer->mark_end(lexer);
            advance(lexer);
            return lexer->lookahead != '(' && finish_bare_dollar(lexer);
        }
        return scan_dollar_or_substitution_start(scanner, lexer, valid_symbols);
    }

    // Bash reads a reserved word right after a compound command without a separator (`if (x) then`,
    // `{ (y) }`), so a zero-width terminator is returned before one there. After a word, the reserved
    // word would be an argument instead; a possible concatenation shows that a word just ended. This
    // check comes last because it consumes input even when it finds no reserved word.
    if (valid_symbols[NEWLINE] && !valid_symbols[CONCAT] && at_closing_reserved_word(lexer)) {
        lexer->result_symbol = NEWLINE;
        return true;
    }

    return false;
}

void *tree_sitter_bash_external_scanner_create(void) {
    Scanner *scanner = ts_calloc(1, sizeof(Scanner));
    array_init(&scanner->heredocs);
    array_init(&scanner->heredoc_delimiters);
    array_init(&scanner->closers);
    array_init(&scanner->closer_regex_depths);
    return scanner;
}

void tree_sitter_bash_external_scanner_destroy(void *payload) {
    Scanner *scanner = (Scanner *)payload;
    array_delete(&scanner->heredocs);
    array_delete(&scanner->heredoc_delimiters);
    array_delete(&scanner->closers);
    array_delete(&scanner->closer_regex_depths);
    ts_free(scanner);
}

bool tree_sitter_bash_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    return scan((Scanner *)payload, lexer, valid_symbols);
}

static void write_bytes(char *buffer, unsigned *size, const void *src, unsigned count);
static unsigned serialize_heredocs(Scanner *scanner, char *buffer, unsigned size);
static bool deserialize_scalars(Scanner *scanner, uint8_t sections, const char *buffer, unsigned length, unsigned *size);
static bool deserialize_closers(Scanner *scanner, const char *buffer, unsigned length, unsigned *size);
static bool read_bytes(void *dest, unsigned count, const char *buffer, unsigned length, unsigned *size);
static void deserialize_heredocs(Scanner *scanner, const char *buffer, unsigned length, unsigned size);

unsigned tree_sitter_bash_external_scanner_serialize(void *payload, char *buffer) {
    Scanner *scanner = (Scanner *)payload;
    uint8_t flags = (uint8_t)(scanner->terminator_owed | scanner->after_line_break << 1 | scanner->joined_line << 2 |
                              scanner->split_continuation << 3 | scanner->split_continuation_in_word << 4 |
                              scanner->split_continuation_in_regex << 5 | scanner->closer_line_string_opened << 6 |
                              scanner->heredoc_line_start << 7);
    uint8_t sections = (scanner->backtick_depth > 0 ? SECTION_BACKTICK : 0) |
                       (scanner->backtick_in_string ? SECTION_BACKTICK_IN_STRING : 0) |
                       (scanner->separate_escape_column != 0 ? SECTION_SEPARATE_ESCAPE : 0) |
                       (scanner->terminator_owed_closers != 0 ? SECTION_OWED_CLOSERS : 0) |
                       (scanner->regex_depth != 0 ? SECTION_REGEX_DEPTH : 0) |
                       (scanner->closers.size > 0 ? SECTION_CLOSERS : 0) |
                       (scanner->heredocs.size > 0 ? SECTION_HEREDOCS : 0);
    if (flags == 0 && sections == 0) {
        return 0;
    }
    unsigned size = 0;
    buffer[size++] = (char)flags;
    buffer[size++] = (char)sections;
    if (sections & SECTION_BACKTICK) {
        write_bytes(buffer, &size, &scanner->backtick_closers, sizeof(scanner->backtick_closers));
        write_bytes(buffer, &size, &scanner->backtick_regex_depth, sizeof(scanner->backtick_regex_depth));
    }
    if (sections & SECTION_SEPARATE_ESCAPE) {
        write_bytes(buffer, &size, &scanner->separate_escape_column, sizeof(scanner->separate_escape_column));
    }
    if (sections & SECTION_OWED_CLOSERS) {
        write_bytes(buffer, &size, &scanner->terminator_owed_closers, sizeof(scanner->terminator_owed_closers));
    }
    if (sections & SECTION_REGEX_DEPTH) {
        write_bytes(buffer, &size, &scanner->regex_depth, sizeof(scanner->regex_depth));
    }
    if (sections & SECTION_CLOSERS) {
        uint16_t closer_count = (uint16_t)scanner->closers.size;
        write_bytes(buffer, &size, &closer_count, sizeof(closer_count));
        write_bytes(buffer, &size, scanner->closers.contents, closer_count);
        write_bytes(buffer, &size, scanner->closer_regex_depths.contents, closer_count * sizeof(uint16_t));
    }
    return (sections & SECTION_HEREDOCS) ? serialize_heredocs(scanner, buffer, size) : size;
}

static unsigned serialize_heredocs(Scanner *scanner, char *buffer, unsigned size) {
    buffer[size++] = (char)scanner->heredocs.size;
    for (uint32_t i = 0; i < scanner->heredocs.size; i++) {
        Heredoc *heredoc = array_get(&scanner->heredocs, i);
        const int32_t *delimiter = heredoc_delimiter(scanner, heredoc);
        buffer[size++] = (char)heredoc->is_raw;
        buffer[size++] = (char)heredoc->allows_indent;
        buffer[size++] = (char)(heredoc->started | heredoc->deferred << 1);
        write_bytes(buffer, &size, &heredoc->depth, sizeof(heredoc->depth));
        write_bytes(buffer, &size, &heredoc->delimiter_length, sizeof(heredoc->delimiter_length));
        for (uint16_t j = 0; j < heredoc->delimiter_length; j++) {
            size += encode_varint(delimiter[j], &buffer[size]);
        }
    }
    return size;
}

static void write_bytes(char *buffer, unsigned *size, const void *src, unsigned count) {
    memcpy(&buffer[*size], src, count);
    *size += count;
}

void tree_sitter_bash_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *scanner = (Scanner *)payload;
    scanner_reset(scanner);
    if (length < 2) {
        return;
    }
    uint8_t flags = (uint8_t)buffer[0];
    uint8_t sections = (uint8_t)buffer[1];
    scanner->terminator_owed = (flags & 1) != 0;
    scanner->after_line_break = (flags & 2) != 0;
    scanner->joined_line = (flags & 4) != 0;
    scanner->split_continuation = (flags & 8) != 0;
    scanner->split_continuation_in_word = (flags & 16) != 0;
    scanner->split_continuation_in_regex = (flags & 32) != 0;
    scanner->closer_line_string_opened = (flags & 64) != 0;
    scanner->heredoc_line_start = (flags & 128) != 0;
    scanner->backtick_depth = (sections & SECTION_BACKTICK) != 0;
    scanner->backtick_in_string = (sections & SECTION_BACKTICK_IN_STRING) != 0;
    unsigned size = 2;
    if (!deserialize_scalars(scanner, sections, buffer, length, &size)) {
        return;
    }
    if ((sections & SECTION_CLOSERS) && !deserialize_closers(scanner, buffer, length, &size)) {
        return;
    }
    if (sections & SECTION_HEREDOCS) {
        deserialize_heredocs(scanner, buffer, length, size);
    }
}

static bool deserialize_scalars(Scanner *scanner, uint8_t sections, const char *buffer, unsigned length, unsigned *size) {
    if ((sections & SECTION_BACKTICK) &&
        (!read_bytes(&scanner->backtick_closers, sizeof(scanner->backtick_closers), buffer, length, size) ||
         !read_bytes(&scanner->backtick_regex_depth, sizeof(scanner->backtick_regex_depth), buffer, length, size))) {
        return false;
    }
    if ((sections & SECTION_SEPARATE_ESCAPE) &&
        !read_bytes(&scanner->separate_escape_column, sizeof(scanner->separate_escape_column), buffer, length, size)) {
        return false;
    }
    if ((sections & SECTION_OWED_CLOSERS) &&
        !read_bytes(&scanner->terminator_owed_closers, sizeof(scanner->terminator_owed_closers), buffer, length, size)) {
        return false;
    }
    return !(sections & SECTION_REGEX_DEPTH) ||
           read_bytes(&scanner->regex_depth, sizeof(scanner->regex_depth), buffer, length, size);
}

static bool deserialize_closers(Scanner *scanner, const char *buffer, unsigned length, unsigned *size) {
    uint16_t closer_count;
    if (!read_bytes(&closer_count, sizeof(closer_count), buffer, length, size) || closer_count == 0 ||
        *size + CLOSER_SIZE * closer_count > length) {
        return false;
    }
    array_reserve(&scanner->closers, closer_count);
    memcpy(scanner->closers.contents, &buffer[*size], closer_count);
    scanner->closers.size = closer_count;
    *size += closer_count;
    array_reserve(&scanner->closer_regex_depths, closer_count);
    memcpy(scanner->closer_regex_depths.contents, &buffer[*size], closer_count * sizeof(uint16_t));
    scanner->closer_regex_depths.size = closer_count;
    *size += closer_count * sizeof(uint16_t);
    return true;
}

static bool read_bytes(void *dest, unsigned count, const char *buffer, unsigned length, unsigned *size) {
    if (*size + count > length) {
        return false;
    }
    memcpy(dest, &buffer[*size], count);
    *size += count;
    return true;
}

static void deserialize_heredocs(Scanner *scanner, const char *buffer, unsigned length, unsigned size) {
    if (size >= length) {
        return;
    }
    uint8_t count = (uint8_t)buffer[size++];
    array_reserve(&scanner->heredocs, count);
    for (uint8_t i = 0; i < count && size + HEREDOC_HEADER_SIZE <= length; i++) {
        Heredoc heredoc = {0};
        heredoc.is_raw = buffer[size++];
        heredoc.allows_indent = buffer[size++];
        heredoc.started = buffer[size] & 1;
        heredoc.deferred = (buffer[size++] & 2) != 0;
        memcpy(&heredoc.depth, &buffer[size], sizeof(heredoc.depth));
        size += sizeof(heredoc.depth);
        uint16_t delimiter_length;
        memcpy(&delimiter_length, &buffer[size], sizeof(delimiter_length));
        size += sizeof(delimiter_length);
        uint32_t offset = scanner->heredoc_delimiters.size;
        heredoc.delimiter_offset = offset;
        array_reserve(&scanner->heredoc_delimiters, offset + delimiter_length);
        uint16_t decoded = 0;
        for (; decoded < delimiter_length; decoded++) {
            int32_t c;
            unsigned consumed = decode_varint(&buffer[size], length - size, &c);
            if (consumed == 0) {
                break;
            }
            size += consumed;
            scanner->heredoc_delimiters.contents[offset + decoded] = c;
        }
        scanner->heredoc_delimiters.size = offset + decoded;
        heredoc.delimiter_length = decoded;
        scanner->heredocs.contents[scanner->heredocs.size++] = heredoc;
    }
}

static bool scan_comment(TSLexer *lexer, bool backquotes) {
    while (!at_eof(lexer) && lexer->lookahead != '\n' && (!backquotes || lexer->lookahead != '`')) {
        bool backslash = lexer->lookahead == '\\';
        advance(lexer);
        if (backslash && !at_eof(lexer)) {
            advance(lexer);
        }
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = backquotes ? BACKTICK_COMMENT : JOINED_COMMENT;
    return true;
}

static bool close_backtick(Scanner *scanner, TSLexer *lexer) {
    advance(lexer);
    lexer->mark_end(lexer);
    scanner->backtick_depth--;
    scanner->backtick_in_string = false;
    scanner->regex_depth = scanner->backtick_regex_depth;
    scanner->backtick_closers = 0;
    scanner->backtick_regex_depth = 0;
    discard_unstarted_heredocs(scanner);
    lexer->result_symbol = BACKTICK_CLOSE;
    return true;
}
