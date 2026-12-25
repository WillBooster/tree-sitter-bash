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
    TIMING_KEYWORD,
    TIMING_OPTION,
    TIMING_TERMINATOR,
    BACKQUOTE_ESCAPE,
    REDIRECT_DESTINATION_START,
    ARITHMETIC_JOIN,
};

enum { COMMAND_CLOSER_PENDING = 1, ARITHMETIC_CLOSER = 2 };
enum { MAX_GROUP_LENGTH = 1024 };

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
    return closer == COMMAND_CLOSER_PENDING || closer == ARITHMETIC_CLOSER ? ')' : closer;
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

// Reads a run after the `count` backslashes already read; optional marks let a token end before the last.
static uint32_t read_backslash_run(TSLexer *lexer, uint32_t count, bool mark) {
    while (lexer->lookahead == '\\') {
        if (mark) lexer->mark_end(lexer);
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
} BackquotedBackslashes;

static bool awaits_deferred_body(Scanner *scanner);

// Bash removes source continuations while reading backquotes, then the resulting command text can
// contain another continuation. A remaining backslash can instead escape the next physical line's first character.
static BackquotedBackslashes read_backquoted_run(Scanner *scanner, TSLexer *lexer, uint32_t count, bool join_lines, bool mark) {
    count = read_backslash_run(lexer, count, mark);
    BackquotedBackslashes result = {.run = classify_backslash_run(scanner, count, lexer->lookahead), .count = count};
    if (!join_lines || scanner->backtick_depth == 0 || lexer->lookahead != '\n') {
        return result;
    }
    uint32_t carried = 0;
    bool literal = false;
    while (lexer->lookahead == '\n') {
        carried += count / 2;
        bool removed = count % 2 != 0;
        if (!removed && carried % 2 == 0) {
            result.run = RUN_LEAVES_NEXT;
            result.count = count;
            result.empty = !literal && carried == 0;
            return result;
        }
        if (!removed) {
            literal |= carried > 1;
            carried = 0;
        }
        advance(lexer);
        if (mark) lexer->mark_end(lexer);
        result.joined = true;
        count = read_backslash_run(lexer, 0, mark);
    }
    // Each retained slash represents a source pair for the shared classifier.
    result.run = classify_backslash_run(scanner, 2 * carried + count, lexer->lookahead);
    bool removable = lexer->lookahead == '$' || (lexer->lookahead == '"' && scanner->backtick_in_string);
    carried += (count + !removable) / 2;
    result.count = count;
    result.empty = !literal && carried == 0;
    return result;
}

typedef enum { TEXT_GOES_ON, TEXT_ENDS, TEXT_ENDS_AT_RUN, TEXT_UNREADABLE, TEXT_CONTINUED, TEXT_CONTINUED_END } BackquotedRun;

// After a backslash that bash removes inside backquotes, which is a token of its own.
static bool finish_backquote_escape(TSLexer *lexer, const bool *valid_symbols) {
    lexer->mark_end(lexer);
    lexer->result_symbol = BACKQUOTE_ESCAPE;
    return valid_symbols[BACKQUOTE_ESCAPE];
}

// Reads a run of backslashes in a word after the `count` already read, and the character it escapes. The word
// ends at the backslash that bash removes: at the run, or after the backslashes before that one, where the end is
// marked.
static BackquotedRun read_word_backslashes(Scanner *scanner, TSLexer *lexer, uint32_t count, bool *rewritten) {
    BackquotedBackslashes result = read_backquoted_run(scanner, lexer, count,
                                                       scanner->joined_line || !awaits_deferred_body(scanner), true);
    count = result.count;
    BackslashRun run = result.run;
    *rewritten |= result.joined || (run == RUN_LEAVES_NEXT && count % 2 != 0);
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
        // The word token would read an even run as leaving the character unescaped.
        *rewritten |= count % 2 == 0;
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
        for (;;) {
            if (at_eof(lexer)) {
                return false;
            }
            advance(lexer);
            LineEnd end = scan_deferred_body_line(scanner, lexer, heredoc);
            if (end == LINE_ENDS_AT_CLOSER) {
                return true;
            }
            if (end == LINE_ENDS_BODY) {
                break;
            }
        }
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

static bool skip_parenthesized(TSLexer *lexer);

// Bash reads `$((` as arithmetic if the second `(` closes right before the substitution's `)`.
static bool scan_substitution_start_after_dollar(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->lookahead != '(' || serialized_size(scanner) + CLOSER_SIZE > TREE_SITTER_SERIALIZATION_BUFFER_SIZE) {
        return false;
    }
    advance(lexer);
    bool arithmetic = lexer->lookahead == '(';
    // A `$((` inside arithmetic is taken as arithmetic too, so that nested openers are not scanned repeatedly.
    bool inside_parent = scanner->backtick_depth == 0 || scanner->closers.size > scanner->backtick_closers;
    bool nested = inside_parent && scanner->closers.size > 0 && *array_back(&scanner->closers) == ARITHMETIC_CLOSER;
    if (arithmetic && !nested && skip_parenthesized(lexer)) {
        arithmetic = lexer->lookahead == ')';
    }
    if (arithmetic && valid_symbols[ARITHMETIC_SUBSTITUTION_START]) {
        array_push(&scanner->closers, ARITHMETIC_CLOSER);
        lexer->result_symbol = ARITHMETIC_SUBSTITUTION_START;
    } else if (valid_symbols[COMMAND_SUBSTITUTION_START]) {
        array_push(&scanner->closers, COMMAND_CLOSER_PENDING);
        lexer->result_symbol = COMMAND_SUBSTITUTION_START;
    } else {
        return false;
    }
    array_push(&scanner->closer_regex_depths, scanner->regex_depth);
    return true;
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

static int32_t simple_ansi_c_escape(int32_t c) {
    switch (c) {
        case 'a': return 7;
        case 'b': return 8;
        case 'e':
        case 'E': return 27;
        case 'f': return 12;
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'v': return 11;
        case '\\':
        case '\'':
        case '"':
        case '?': return c;
        default: return -1;
    }
}

static void push_ansi_c_escape(TSLexer *lexer, CodePoints *out) {
    int32_t c = lexer->lookahead;
    int32_t value = simple_ansi_c_escape(c);
    if (value >= 0) {
        advance(lexer);
        array_push(out, value);
        return;
    }
    if (c >= '0' && c <= '7') {
        bool has_digits;
        array_push(out, read_number(lexer, 8, 3, &has_digits));
        return;
    }
    int max_digits = c == 'x' ? 2 : c == 'u' ? 4 : c == 'U' ? 8 : 0;
    if (max_digits > 0) {
        advance(lexer);
        bool has_digits;
        value = read_number(lexer, 16, max_digits, &has_digits);
        if (!has_digits || value < 0) {
            array_push(out, '\\');
            array_push(out, c);
        } else {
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

    int32_t quote = 0;
    bool ansi_c = false;
    while (!at_eof(lexer)) {
        if (quote) {
            scan_quoted_heredoc_delimiter(scanner, lexer, &quote, ansi_c);
        } else if (is_blank(lexer->lookahead) && scanner->heredoc_delimiters.size == offset && !heredoc->is_raw) {
            // Blanks before the word separate it from the operator, also after a line continuation
            // (`<<\<newline>  EOF`).
            skip(lexer);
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
            push_ansi_c_escape(lexer, &scanner->heredoc_delimiters);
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

static bool scan_regex_start(Scanner *scanner, TSLexer *lexer);

// The literal text of the right side of `=~`, which, like bash, reads `(` and `|` as regex characters
// and a parenthesized group, blanks and metacharacters included, as part of the word up to its matching
// `)`. Quotes and expansions are separate parts, so the group depth is kept for the text after them.
static bool scan_regex(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    uint32_t depth = scanner->regex_depth;
    bool did_advance = depth == 0 && scan_regex_start(scanner, lexer);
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

// Skips the blanks and line continuations before a regex. Returns whether the backslash that ended them
// escapes a character, which is then read as the start of the regex.
static bool scan_regex_start(Scanner *scanner, TSLexer *lexer) {
    for (;;) {
        if (is_blank(lexer->lookahead)) {
            skip(lexer);
            continue;
        }
        if (lexer->lookahead != '\\' || awaits_deferred_body(scanner)) {
            return false;
        }
        advance(lexer);
        if (lexer->lookahead != '\n') {
            if (!at_eof(lexer)) {
                advance(lexer);
            }
            return true;
        }
        // This also drops the backslash read above from the token.
        skip(lexer);
    }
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
static bool finish_word_backslash_prefix(TSLexer *lexer, BackquotedRun run, bool consumed);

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
                return finish_word_backslash_prefix(lexer, run, consumed);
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

static bool finish_word_backslash_prefix(TSLexer *lexer, BackquotedRun run, bool consumed) {
    lexer->result_symbol = EXTGLOB_PREFIX;
    return run == TEXT_ENDS || run == TEXT_CONTINUED_END || (run == TEXT_ENDS_AT_RUN && consumed);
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

// Skips quoted text and backslash escapes as bash does when it matches parentheses. Reports false if the group does
// not close within the limit, which keeps parsing linear where many groups stay open; the longest group in a survey of
// open-source scripts has 203 characters.
static bool skip_parenthesized(TSLexer *lexer) {
    uint32_t depth = 0;
    int32_t quote = 0;
    for (uint32_t length = 0; length < MAX_GROUP_LENGTH && !at_eof(lexer); length++) {
        int32_t c = lexer->lookahead;
        advance(lexer);
        if (c == '\\' && quote != '\'') {
            advance(lexer);
        } else if (quote != 0) {
            quote = c == quote ? 0 : quote;
        } else if (c == '\'' || c == '"' || c == '`') {
            quote = c;
        } else if (c == '(') {
            depth++;
        } else if (c == ')' && --depth == 0) {
            return true;
        }
    }
    return false;
}

// A name at a position where both an assignment and a word may start: `name=`, `name+=`, and
// `name[…]=` are assignments, and otherwise the name may begin the literal text before a structured
// extglob group (`foo@($x)`), in which `+(` is an extglob operator rather than an unfinished `+=`.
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
        advance(lexer);
        if (lexer->lookahead == '=') {
            return true;
        }
        if (!valid_symbols[EXTGLOB_PREFIX]) {
            return false;
        }
        if (lexer->lookahead == '(') {
            GroupKind kind = scan_extglob_group(lexer);
            lexer->result_symbol = EXTGLOB_PREFIX;
            return kind == GROUP_STRUCTURED || (kind == GROUP_LITERAL && continue_extglob_prefix(scanner, lexer, true));
        }
        return continue_extglob_prefix(scanner, lexer, true);
    }
    if (lexer->lookahead == '[') {
        // Like bash, the subscript extends to the matching `]` across lines; without one the name
        // still starts an assignment, so the parse reports the missing `]`.
        uint32_t depth = 0;
        while (!at_eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '[') {
                depth++;
            } else if (c == ']' && --depth == 0) {
                advance(lexer);
                break;
            } else if (c == '\\') {
                advance(lexer);
            } else if (c == '\'' || c == '"' || c == '`') {
                // Brackets inside quotes do not count (`A["]"]=x`).
                skip_quoted(lexer);
                continue;
            } else if (c == '$') {
                advance(lexer);
                if (lexer->lookahead == '(') {
                    skip_parenthesized(lexer);
                }
                continue;
            }
            advance(lexer);
        }
        if (depth == 0 && lexer->lookahead == '+') {
            advance(lexer);
        }
        if (depth != 0 || lexer->lookahead == '=') {
            return true;
        }
        return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
    }
    return valid_symbols[EXTGLOB_PREFIX] && continue_extglob_prefix(scanner, lexer, true);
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

static bool scan_named_file_descriptor(Scanner *scanner, TSLexer *lexer, bool allow_word);

static bool scan_file_descriptor(Scanner *scanner, TSLexer *lexer, bool allow_word) {
    if (lexer->lookahead == '{') {
        return scan_named_file_descriptor(scanner, lexer, allow_word);
    }
    do {
        advance(lexer);
    } while (is_ascii_digit(lexer->lookahead));

    lexer->mark_end(lexer);
    lexer->result_symbol = FILE_DESCRIPTOR;
    if (lexer->lookahead == '<' || lexer->lookahead == '>') {
        // Digits before a process substitution start an argument.
        advance(lexer);
        return lexer->lookahead != '(';
    }
    return allow_word && continue_extglob_prefix(scanner, lexer, true);
}

static BackquotedRun scan_named_descriptor_backslash(Scanner *scanner, TSLexer *lexer, bool *rewritten, bool *joined);

// Input that is no descriptor is read as the word check would read it from the `{`, except that a line
// continuation outside backquotes, which that check leaves to the word token, ends the scan.
// code-gauge-allow functionCognitiveComplexity -- Name scanning and the word fallback share the current cursor and token end.
// code-gauge-allow functionNcss -- The same cursor must recognize the identifier, its closing brace, and the following operator.
static bool scan_named_file_descriptor(Scanner *scanner, TSLexer *lexer, bool allow_word) {
    advance(lexer);
    bool has_name = false;
    bool closed = false;
    bool rewritten = false;
    bool joined = false;
    TSLexerCheckpoint end;
    for (;;) {
        int32_t c = lexer->lookahead;
        if (c == '\\') {
            BackquotedRun run = scan_named_descriptor_backslash(scanner, lexer, &rewritten, &joined);
            if (run == TEXT_CONTINUED) continue;
            return !joined && allow_word && (word_backslash_continues(run)
                ? continue_word(scanner, lexer, true, rewritten)
                : finish_word_backslash_prefix(lexer, run, true));
        }
        if (closed) break;
        if (c == '}' && has_name) {
            advance(lexer);
            // Unlike the current position, the marked end stays in the included range that holds the brace.
            lexer->mark_end(lexer);
            lexer->get_mark_end_checkpoint(lexer, &end);
            closed = true;
        } else if (is_ascii_alpha(c) || c == '_' || (has_name && is_ascii_digit(c))) {
            advance(lexer);
            has_name = true;
        } else {
            break;
        }
    }
    if (closed && (lexer->lookahead == '<' || lexer->lookahead == '>')) {
        lexer->mark_end(lexer);
        advance(lexer);
        if (lexer->lookahead != '(') {
            lexer->mark_end_at(lexer, &end);
            lexer->result_symbol = FILE_DESCRIPTOR;
            return true;
        }
        // A word joined with the process substitution, a token of its own only where backquotes rewrote it.
        lexer->result_symbol = EXTGLOB_PREFIX;
        return !joined && allow_word && rewritten;
    }
    return !joined && allow_word && continue_word(scanner, lexer, true, rewritten);
}

static BackquotedRun scan_named_descriptor_backslash(Scanner *scanner, TSLexer *lexer, bool *rewritten, bool *joined) {
    if (scanner->backtick_depth > 0) {
        return read_word_backslashes(scanner, lexer, 0, rewritten);
    }
    advance(lexer);
    if (lexer->lookahead == '\n' && (scanner->joined_line || !awaits_deferred_body(scanner))) {
        advance(lexer);
        *joined = true;
        return TEXT_CONTINUED;
    }
    return read_word_backslashes(scanner, lexer, 1, rewritten);
}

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
    if (run == TEXT_CONTINUED || run == TEXT_CONTINUED_END) {
        scanner->after_line_break = true;
        lexer->result_symbol = LINE_CONTINUATION;
        return true;
    }
    if (run == TEXT_UNREADABLE || !valid_symbols[EXTGLOB_PREFIX]) {
        return false;
    }
    // At TEXT_ENDS, the backslashes before the removed one are a word, which ends at the mark before it.
    lexer->result_symbol = EXTGLOB_PREFIX;
    return run == TEXT_ENDS || continue_word(scanner, lexer, true, rewritten);
}

// Parts of an arithmetic operand join only when nothing separates them: in `$a $op $b` an expansion
// supplies the operator.
static bool starts_joined_arithmetic_part(const Scanner *scanner, int32_t c) {
    return is_ascii_alpha(c) || is_ascii_digit(c) || c == '_' || c == '$' || c == '#' || c == '"' ||
           (c == '`' && scanner->backtick_depth == 0);
}

static bool scan(Scanner *scanner, TSLexer *lexer, const bool *valid_symbols) {
    bool error_recovery = valid_symbols[ERROR_RECOVERY];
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

    if (!error_recovery && valid_symbols[ARITHMETIC_JOIN] && starts_joined_arithmetic_part(scanner, first)) {
        lexer->result_symbol = ARITHMETIC_JOIN;
        return true;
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
            return finish_word_continuations(scanner, lexer, in_regex ? REGEX_CONCAT : CONCAT, in_regex);
        }
        scanner->after_line_break = true;
        lexer->result_symbol = LINE_CONTINUATION;
        return true;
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
            if (scanner->backtick_depth > 0 && !regex &&
                (scanner->joined_line || !awaits_deferred_body(scanner))) {
                BackquotedBackslashes run = read_backquoted_run(scanner, lexer, 1, true, false);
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
            if (scanner->backtick_depth > 0 &&
                (lexer->lookahead == '\\' || classify_backslash_run(scanner, 1, lexer->lookahead) == RUN_REMOVES_LAST)) {
                if (!scan_backquoted_backslashes(scanner, lexer, valid_symbols)) {
                    return false;
                }
                scanner->separate_escape_column = lexer->result_symbol == BACKQUOTE_ESCAPE && separate_escape
                                                      ? lexer->get_column(lexer)
                                                      : 0;
                return true;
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
    if (valid_symbols[FILE_DESCRIPTOR] && (lexer->lookahead == '{' || is_ascii_digit(lexer->lookahead))) {
        return scan_file_descriptor(scanner, lexer, valid_symbols[EXTGLOB_PREFIX]);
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
