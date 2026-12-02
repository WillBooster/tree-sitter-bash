/**
 * @file Bash grammar for tree-sitter
 * @license MIT
 */

// @ts-check

// The CLI injects the DSL before loading this CommonJS grammar.
const { grammar, alias, choice, field, optional, prec, repeat, repeat1, seq, sym, token } =
  /** @type {typeof globalThis & import('@willbooster/web-tree-sitter/dsl').DSL} */ (globalThis);

// Characters that end an unquoted word part: metacharacters, quotes, and characters that begin an
// expansion. `#` only starts a comment at the beginning of a word, so it is handled separately. Like
// bash, only a space, a tab, and a newline separate words; any other whitespace (CR, a no-break space)
// is part of a word.
const WORD_BREAKS = [
  ' ',
  String.raw`\t`,
  String.raw`\n`,
  '|',
  '&',
  ';',
  '(',
  ')',
  '<',
  '>',
  '"',
  "'",
  '`',
  '$',
  String.raw`\\`,
];

// Extglob groups nest (`@(a|+([0-9]))`); a regular expression expresses a fixed depth, and three levels
// cover every nested pattern in the example corpora.
// The depth must match EXTGLOB_LITERAL_DEPTH in src/scanner.c.
const EXTGLOB_GROUP = extglobGroup('[?*+@]', 3);
const EXTGLOB_NEGATION = extglobGroup('!', 3);

// Text inside `${…}` and subscripts stops before `<(`/`>(`, so a process substitution there is parsed.
const EXPANSION_TEXT_BREAKS = ['}', '$', '`', '"', "'", String.raw`\\`, '<', '>'];
// oxlint-disable-next-line no-useless-escape -- Tree-sitter's regex parser requires the escaped opening brackets.
const SUBSCRIPT_TEXT = /([^\[\]$`"'\\<>]|[<>]+[^(\[\]$`"'\\<>]|\\.)+/;

const PREC = {
  COMMA: -1,
  ASSIGN: 1,
  TERNARY: 2,
  LOGICAL_OR: 3,
  LOGICAL_AND: 4,
  BITWISE_OR: 5,
  BITWISE_XOR: 6,
  BITWISE_AND: 7,
  EQUALITY: 8,
  COMPARE: 9,
  SHIFT: 10,
  ADD: 11,
  MULTIPLY: 12,
  EXPONENT: 13,
  UNARY: 14,
  PREFIX: 15,
  POSTFIX: 16,
};

const TEST_UNARY_OPERATORS = [
  '-a',
  '-b',
  '-c',
  '-d',
  '-e',
  '-f',
  '-g',
  '-h',
  '-k',
  '-p',
  '-r',
  '-s',
  '-t',
  '-u',
  '-w',
  '-x',
  '-G',
  '-L',
  '-N',
  '-O',
  '-S',
  '-z',
  '-n',
  '-o',
  '-v',
  '-R',
];
const TEST_BINARY_OPERATORS = [
  '-eq',
  '-ne',
  '-lt',
  '-le',
  '-gt',
  '-ge',
  '-nt',
  '-ot',
  '-ef',
  '==',
  '=',
  '!=',
  '<',
  '>',
];

// oxlint-disable-next-line unicorn/prefer-module -- Tree-sitter loads grammar.js as CommonJS.
module.exports = grammar({
  name: 'bash',

  externals: () => [
    sym('heredoc_start'),
    sym('_heredoc_body_start'),
    sym('heredoc_content'),
    sym('heredoc_end'),
    sym('_heredoc_arrow'),
    sym('_heredoc_arrow_dash'),
    sym('_concat'),
    sym('file_descriptor'),
    sym('variable_name'),
    sym('_bare_dollar'),
    sym('_empty_value'),
    sym('regex'),
    sym('string_content'),
    sym('_backtick_open'),
    sym('_backtick_close'),
    sym('_newline'),
    sym('_substitution_start'),
    sym('_substitution_end'),
    sym('_brace_substitution_end'),
    sym('_bracket_substitution_end'),
    sym('_extglob_prefix'),
    sym('_line_continuation'),
    sym('_brace_substitution_start'),
    sym('_bracket_substitution_start'),
    sym('_regex_start'),
    sym('_regex_concat'),
    sym('_closer_line_raw_string_start'),
    sym('_closer_line_ansi_c_string_start'),
    sym('_closer_line_raw_string_content'),
    sym('_closer_line_ansi_c_string_content'),
    sym('_joined_comment'),
    sym('_backtick_comment'),
    sym('_backtick_comment_boundary'),
    sym('__error_recovery'),
    sym('_command_substitution_start'),
    sym('_arithmetic_substitution_start'),
    sym('_arithmetic_cache_reset'),
    sym('_timing_keyword'),
    sym('_timing_option'),
    sym('_timing_terminator'),
    sym('_backquote_escape'),
    sym('_redirect_destination_start'),
    sym('_loop_do'),
    sym('_loop_in'),
    sym('_loop_variable'),
    sym('_loop_brace'),
    sym('_loop_for'),
    sym('_loop_select'),
    sym('_loop_header_start'),
    sym('_assignment_operator'),
    sym('_append_assignment_operator'),
    sym('_deferred_loop_for'),
    sym('_deferred_loop_select'),
    sym('_deferred_loop_in'),
    sym('_deferred_loop_do'),
    sym('_deferred_loop_variable'),
    sym('_deferred_assignment_operator'),
    sym('_deferred_append_assignment_operator'),
    sym('_deferred_loop_tail'),
    sym('_deferred_operator_tail'),
    sym('_deferred_assignment_name'),
    sym('_deferred_name_tail'),
    sym('_bracketed_word_prefix'),
    sym('_deferred_bracketed_word_prefix'),
  ],

  // Bash removes the backslash before `$` (and before `"` where the backquotes are inside double quotes)
  // when it reads the text of backquotes, so the scanner returns that backslash on its own and what
  // follows it is parsed as an expansion or a quote.
  extras: ($) => [
    $.comment,
    $.heredoc_body,
    /[ \t\n]/,
    /\\\n/,
    sym('_line_continuation'),
    sym('_arithmetic_cache_reset'),
    sym('_backquote_escape'),
  ],

  supertypes: ($) => [$._statement, $._arithmetic_expression],

  inline: ($) => [$._sequential_separator, $._terminator, $._command_statement, $._compound_command],

  // Until `;;` or `esac`, a case item's statements may belong to a middle item or to the last one.
  conflicts: ($) => [[$._statements, $._last_case_item]],

  word: ($) => $.word,

  rules: {
    program: ($) => optional($._statements),

    _statements: ($) => seq(repeat(seq($._statement, $._terminator)), $._statement, optional($._terminator)),

    _terminated_statements: ($) => repeat1(seq($._statement, $._terminator)),

    // A newline separates statements and can separate a loop header from its body.
    _sequential_separator: () => choice(token.nonkeyword(';'), sym('_newline')),

    _terminator: ($) => choice($._sequential_separator, token.nonkeyword('&')),

    _statement: ($) =>
      choice($._command_statement, $.pipeline, $.list, $.negated_command, $.timed_command, $.coproc_command),

    _command_statement: ($) =>
      choice($.command, $.declaration_command, $.redirected_statement, $._compound_command, $.function_definition),

    _compound_command: ($) =>
      choice(
        $.compound_statement,
        $.subshell,
        $.arithmetic_command,
        $.test_command,
        $.if_statement,
        $.while_statement,
        $.for_statement,
        $.c_style_for_statement,
        $.case_statement
      ),

    list: ($) =>
      prec.left(
        1,
        seq(
          field('left', $._statement),
          field('operator', choice(token.nonkeyword('&&'), token.nonkeyword('||'))),
          field('right', $._statement)
        )
      ),

    pipeline: ($) =>
      prec.left(
        3,
        seq(
          $._pipeline_element,
          repeat1(seq(choice(token.nonkeyword('|'), token.nonkeyword('|&')), $._pipeline_element))
        )
      ),

    _pipeline_element: ($) => choice($._command_statement, $.coproc_command),

    negated_command: ($) =>
      prec.right(2, seq(token.nonkeyword('!'), choice($._command_statement, $.pipeline, $.timed_command))),

    timed_command: ($) =>
      prec.right(
        2,
        seq(
          choice('time', alias(sym('_timing_keyword'), 'time')),
          optional(field('option', alias(choice(token.nonkeyword('-p'), sym('_timing_option')), $.word))),
          optional(alias(sym('_timing_terminator'), $.word)),
          optional(choice($._command_statement, $.pipeline, $.negated_command))
        )
      ),

    coproc_command: ($) =>
      prec.right(
        seq(
          'coproc',
          choice(
            $.command,
            // Like bash (`coproc [NAME] command [redirections]`), a compound body takes redirections.
            seq(optional(field('name', $.word)), $._compound_command, repeat(field('redirect', $._redirect)))
          )
        )
      ),

    redirected_statement: ($) =>
      prec.left(
        seq(field('body', choice($._compound_command, $.function_definition)), repeat1(field('redirect', $._redirect)))
      ),

    command: ($) =>
      prec.left(
        choice(
          seq(
            repeat($._command_prefix),
            field('name', $.command_name),
            repeat(
              seq(
                optional(sym('_backtick_comment_boundary')),
                choice(field('argument', $._argument), field('redirect', $._redirect))
              )
            )
          ),
          repeat1($._command_prefix)
        )
      ),

    _command_prefix: ($) => choice(field('assignment', $.variable_assignment), field('redirect', $._redirect)),

    command_name: ($) => seq(optional(sym('_backtick_comment_boundary')), $._word),

    declaration_command: ($) =>
      prec.left(
        seq(
          repeat($._command_prefix),
          field('name', alias(choice('declare', 'typeset', 'export', 'readonly', 'local'), $.command_name)),
          repeat(
            seq(
              optional(sym('_backtick_comment_boundary')),
              choice(field('argument', choice($.variable_assignment, $._argument)), field('redirect', $._redirect))
            )
          )
        )
      ),

    variable_assignment: ($) =>
      seq(
        field('name', choice($._assignment_name, $.subscript)),
        field('operator', choice(alias($._assignment_equals, '='), alias($._assignment_append, '+='))),
        field('value', choice($._argument, $._hash_value, $.array, sym('_empty_value')))
      ),

    _assignment_name: ($) => choice(sym('variable_name'), alias($._joined_assignment_name, sym('variable_name'))),

    _joined_assignment_name: () => seq(sym('_deferred_assignment_name'), sym('_deferred_name_tail')),

    _assignment_equals: () =>
      choice(sym('_assignment_operator'), seq(sym('_deferred_assignment_operator'), sym('_deferred_operator_tail'))),

    _assignment_append: () =>
      choice(
        sym('_append_assignment_operator'),
        seq(sym('_deferred_append_assignment_operator'), sym('_deferred_operator_tail'))
      ),

    // A value is not at the start of a word, so a leading `#` is literal (`color=#fff`).
    _hash_value: ($) => choice(alias($._hash_word, $.word), alias($._hash_concatenation, $.concatenation)),

    _hash_concatenation: ($) =>
      prec.right(
        seq(
          alias($._hash_word, $.word),
          repeat1(
            seq(
              sym('_concat'),
              choice($._word_part, alias($._hash_word, $.word), alias($._negated_extglob_pattern, $.extglob_pattern))
            )
          )
        )
      ),

    subscript: ($) =>
      seq(
        field('name', $._assignment_name),
        token.nonkeyword(token.immediate('[')),
        field('index', $._subscript_index),
        token.nonkeyword(']')
      ),

    // Like bash, the index extends to the matching `]`, so it may hold bracketed groups at any depth
    // (`A[x[1[2]]]`), blanks, and newlines.
    _subscript_index: ($) =>
      repeat1(
        choice(
          alias(token.immediate(prec(1, SUBSCRIPT_TEXT)), $.word),
          alias(token(prec(1, SUBSCRIPT_TEXT)), $.word),
          alias($._angle_text, $.word),
          $._quoted_or_expansion,
          $._subscript_group
        )
      ),

    _subscript_group: ($) => seq(token.nonkeyword('['), optional($._subscript_index), token.nonkeyword(']')),

    // Word parts that carry their own delimiters, usable where a bare word would overrun a closing
    // `]` or `}`.
    _quoted_or_expansion: ($) =>
      choice(
        $.string,
        $.raw_string,
        $.ansi_c_string,
        $.translated_string,
        $.simple_expansion,
        $.expansion,
        $.command_substitution,
        $.arithmetic_expansion,
        $.process_substitution
      ),

    array: ($) => seq(token.nonkeyword(token.immediate('(')), repeat($._argument), token.nonkeyword(')')),

    _redirect: ($) => choice($.file_redirect, $.heredoc_redirect, $.herestring_redirect),

    file_redirect: ($) =>
      seq(
        optional(field('descriptor', sym('file_descriptor'))),
        choice(
          seq(
            field(
              'operator',
              choice(
                token.nonkeyword('<'),
                token.nonkeyword('>'),
                token.nonkeyword('>>'),
                token.nonkeyword('>|'),
                token.nonkeyword('<>'),
                token.nonkeyword('&>'),
                token.nonkeyword('&>>'),
                token.nonkeyword('<&'),
                token.nonkeyword('>&')
              )
            ),
            sym('_redirect_destination_start'),
            field('destination', $._argument)
          ),
          field('operator', choice(token.nonkeyword('<&-'), token.nonkeyword('>&-')))
        )
      ),

    herestring_redirect: ($) =>
      seq(
        optional(field('descriptor', sym('file_descriptor'))),
        field('operator', token.nonkeyword('<<<')),
        sym('_redirect_destination_start'),
        field('value', $._argument)
      ),

    heredoc_redirect: () =>
      seq(
        optional(field('descriptor', sym('file_descriptor'))),
        field('operator', choice(alias(sym('_heredoc_arrow'), '<<'), alias(sym('_heredoc_arrow_dash'), '<<-'))),
        field('delimiter', sym('heredoc_start'))
      ),

    // The scanner opens a body at the newline that ends the line holding its `<<` operator, so bodies
    // appear, in operator order, wherever that newline falls.
    heredoc_body: ($) =>
      seq(
        sym('_heredoc_body_start'),
        repeat(
          choice(
            sym('heredoc_content'),
            $.simple_expansion,
            $.expansion,
            $.command_substitution,
            $.arithmetic_expansion
          )
        ),
        sym('heredoc_end')
      ),

    compound_statement: ($) => compoundStatement(optional($._terminated_statements), token.nonkeyword('{')),

    subshell: ($) => seq(token.nonkeyword('('), optional($._statements), token.nonkeyword(')')),

    arithmetic_command: ($) =>
      seq(
        token.nonkeyword('(('),
        sym('_substitution_start'),
        optional($._arithmetic_expression),
        sym('_substitution_end'),
        token.nonkeyword('))')
      ),

    test_command: ($) => seq(token.nonkeyword('[['), $._test_expression, token.nonkeyword(']]')),

    _test_expression: ($) =>
      choice(
        $._word,
        $.unary_test,
        $.binary_test,
        $.regex_test,
        alias($._test_negation, sym('negated_test')),
        alias($._test_logical, sym('logical_test')),
        alias($._test_parenthesized, sym('parenthesized_test'))
      ),

    unary_test: ($) =>
      prec(
        PREC.UNARY,
        seq(
          field('operator', alias(token.nonkeyword(choice(...TEST_UNARY_OPERATORS)), sym('test_operator'))),
          field('operand', $._argument)
        )
      ),

    // The right side of `==`/`!=` is a pattern matched as if extglob were enabled.
    binary_test: ($) =>
      prec(
        PREC.COMPARE,
        seq(
          field('left', $._word),
          field('operator', alias(token.nonkeyword(choice(...TEST_BINARY_OPERATORS)), sym('test_operator'))),
          field('right', $._argument)
        )
      ),

    // Like bash, the right side is one word whose parenthesized groups may hold blanks and
    // metacharacters; its quotes and expansions are parsed as in any other word.
    regex_test: ($) =>
      prec(
        PREC.COMPARE,
        seq(
          field('left', $._word),
          field('operator', token.nonkeyword('=~')),
          sym('_regex_start'),
          field('right', choice($._regex_part, alias($._regex_concatenation, $.concatenation)))
        )
      ),

    _regex_concatenation: ($) => prec.right(seq($._regex_part, repeat1(seq(sym('_regex_concat'), $._regex_part)))),

    _regex_part: ($) => choice(sym('regex'), $._quoted_or_expansion),

    _test_negation: ($) => prec(PREC.UNARY, seq(token.nonkeyword('!'), $._test_expression)),

    _test_logical: ($) =>
      choice(
        prec.left(PREC.LOGICAL_AND, seq($._test_expression, token.nonkeyword('&&'), $._test_expression)),
        prec.left(PREC.LOGICAL_OR, seq($._test_expression, token.nonkeyword('||'), $._test_expression))
      ),

    _test_parenthesized: ($) => seq(token.nonkeyword('('), $._test_expression, token.nonkeyword(')')),

    if_statement: ($) =>
      seq(
        'if',
        field('condition', $._terminated_statements),
        'then',
        optional(field('consequence', $._terminated_statements)),
        repeat($.elif_clause),
        optional($.else_clause),
        'fi'
      ),

    elif_clause: ($) =>
      seq(
        'elif',
        field('condition', $._terminated_statements),
        'then',
        optional(field('consequence', $._terminated_statements))
      ),

    else_clause: ($) => seq('else', optional($._terminated_statements)),

    while_statement: ($) =>
      seq(
        field('keyword', choice('while', 'until')),
        field('condition', $._terminated_statements),
        field('body', $.do_group)
      ),

    do_group: ($) => doGroup(optional($._terminated_statements), 'do'),

    _for_do_group: ($) => doGroup(optional($._terminated_statements), alias($._loop_do_word, 'do')),

    _loop_do_word: () => choice(sym('_loop_do'), seq(sym('_deferred_loop_do'), sym('_deferred_loop_tail'))),

    _loop_for_word: () => choice(sym('_loop_for'), seq(sym('_deferred_loop_for'), sym('_deferred_loop_tail'))),

    _loop_select_word: () => choice(sym('_loop_select'), seq(sym('_deferred_loop_select'), sym('_deferred_loop_tail'))),

    _loop_in_word: () => choice(sym('_loop_in'), seq(sym('_deferred_loop_in'), sym('_deferred_loop_tail'))),

    _loop_variable_word: () =>
      choice(sym('_loop_variable'), seq(sym('_deferred_loop_variable'), sym('_deferred_loop_tail'))),

    _for_brace_group: ($) => compoundStatement(optional($._terminated_statements), alias(sym('_loop_brace'), '{')),

    for_statement: ($) =>
      seq(
        field('keyword', choice(alias($._loop_for_word, 'for'), alias($._loop_select_word, 'select'))),
        sym('_loop_header_start'),
        field('variable', alias($._loop_variable_word, sym('variable_name'))),
        choice(
          seq(
            optional(
              seq(
                optional(sym('_newline')),
                optional(sym('_backtick_comment_boundary')),
                alias($._loop_in_word, 'in'),
                repeat(seq(optional(sym('_backtick_comment_boundary')), field('value', $._argument))),
                optional(sym('_backtick_comment_boundary'))
              )
            ),
            $._sequential_separator,
            field('body', choice(alias($._for_do_group, $.do_group), alias($._for_brace_group, $.compound_statement)))
          ),
          field('body', alias($._for_do_group, $.do_group))
        )
      ),

    c_style_for_statement: ($) =>
      seq(
        alias($._loop_for_word, 'for'),
        sym('_loop_header_start'),
        token.nonkeyword('(('),
        sym('_substitution_start'),
        field('initializer', optional($._arithmetic_expression)),
        token.nonkeyword(';'),
        field('condition', optional($._arithmetic_expression)),
        token.nonkeyword(';'),
        field('update', optional($._arithmetic_expression)),
        sym('_substitution_end'),
        token.nonkeyword('))'),
        optional($._sequential_separator),
        field('body', choice(alias($._for_do_group, $.do_group), alias($._for_brace_group, $.compound_statement)))
      ),

    case_statement: ($) =>
      seq(
        'case',
        field('value', $._argument),
        optional(sym('_backtick_comment_boundary')),
        'in',
        repeat($.case_item),
        optional(alias($._last_case_item, $.case_item)),
        'esac'
      ),

    case_item: ($) =>
      seq(
        $._case_patterns,
        optional($._statements),
        field('terminator', choice(token.nonkeyword(';;'), token.nonkeyword(';&'), token.nonkeyword(';;&')))
      ),

    // Only the last item may omit its terminator, but its statements still end before `esac`, which is
    // otherwise an argument (`a) echo esac`).
    _last_case_item: ($) => seq($._case_patterns, optional($._terminated_statements)),

    _case_patterns: ($) =>
      seq(
        optional(sym('_backtick_comment_boundary')),
        optional(token.nonkeyword('(')),
        field('pattern', $._argument),
        repeat(seq(token.nonkeyword('|'), field('pattern', $._argument))),
        token.nonkeyword(')')
      ),

    function_definition: ($) =>
      seq(
        choice(
          seq('function', field('name', $.word), optional(seq(token.nonkeyword('('), token.nonkeyword(')')))),
          seq(field('name', $.word), token.nonkeyword('('), token.nonkeyword(')'))
        ),
        optional(sym('_backtick_comment_boundary')),
        field('body', $._compound_command)
      ),

    _word: ($) => choice($._word_part, $.concatenation),

    // Outside command position a leading `!(` is a negated extglob group rather than `!` negating a
    // subshell.
    _argument: ($) =>
      choice(
        $._word,
        alias($._negated_extglob_word, $.word),
        alias($._negated_extglob_pattern, $.extglob_pattern),
        alias($._negated_extglob_concatenation, $.concatenation)
      ),

    // A word led by a negated group (`!($x)b`, `!(a)$x`).
    _negated_extglob_concatenation: ($) =>
      prec.right(
        seq(
          choice(alias($._negated_extglob_pattern, $.extglob_pattern), alias($._negated_extglob_word, $.word)),
          repeat1(
            seq(
              sym('_concat'),
              choice($._word_part, alias($._hash_word, $.word), alias($._negated_extglob_pattern, $.extglob_pattern))
            )
          )
        )
      ),

    _negated_extglob_word: () =>
      token(
        prec(
          1,
          seq(EXTGLOB_NEGATION, repeat(choice(noneOf(...WORD_BREAKS), /\\[^\n]/, EXTGLOB_GROUP, EXTGLOB_NEGATION)))
        )
      ),

    concatenation: ($) =>
      prec.right(
        seq(
          $._word_part,
          repeat1(
            seq(
              sym('_concat'),
              choice($._word_part, alias($._hash_word, $.word), alias($._negated_extglob_pattern, $.extglob_pattern))
            )
          )
        )
      ),

    _word_part: ($) =>
      choice(
        $.word,
        $.bracketed_word,
        // Literal text that the scanner ends before a structured extglob group (`foo@($x)`).
        alias(sym('_extglob_prefix'), $.word),
        $.extglob_pattern,
        $.string,
        $.raw_string,
        $.ansi_c_string,
        $.translated_string,
        $.simple_expansion,
        $.expansion,
        $.command_substitution,
        $.arithmetic_expansion,
        $.process_substitution,
        alias(sym('_bare_dollar'), $.word)
      ),

    bracketed_word: ($) =>
      seq(
        choice(alias(sym('_bracketed_word_prefix'), $.word), alias($._joined_bracketed_word_prefix, $.word)),
        token.nonkeyword(token.immediate('[')),
        optional($._subscript_index),
        token.nonkeyword(']')
      ),

    _joined_bracketed_word_prefix: () => seq(sym('_deferred_bracketed_word_prefix'), sym('_deferred_name_tail')),

    // An extglob group (`@(a|b)`) is part of the word; `!(` only inside a word, since a leading `!`
    // before `(` negates a subshell.
    word: () =>
      token(
        seq(
          choice(noneOf('#', ...WORD_BREAKS), /\\[^\n]/, EXTGLOB_GROUP),
          repeat(choice(noneOf(...WORD_BREAKS), /\\[^\n]/, EXTGLOB_GROUP, EXTGLOB_NEGATION))
        )
      ),

    // A `#` inside a word (`a$b#c`) is literal; only a `#` that begins a word starts a comment.
    // A group whose alternatives hold expansions (`@($(cmd)|b)`); a literal group stays inside a
    // `word`, whose token is longer than the group's opening token.
    extglob_pattern: ($) =>
      seq(
        field(
          'operator',
          choice(token.nonkeyword('?('), token.nonkeyword('*('), token.nonkeyword('+('), token.nonkeyword('@('))
        ),
        optional($._extglob_alternative),
        repeat(seq(token.nonkeyword('|'), optional($._extglob_alternative))),
        token.nonkeyword(')')
      ),

    _negated_extglob_pattern: ($) =>
      seq(
        field('operator', token.nonkeyword('!(')),
        optional($._extglob_alternative),
        repeat(seq(token.nonkeyword('|'), optional($._extglob_alternative))),
        token.nonkeyword(')')
      ),

    // An alternative may hold unquoted blanks, so each of its words is an `alternative` field; like
    // an assignment value, a word there may start with `#` (`@($x #b)`).
    _extglob_alternative: ($) => repeat1(field('alternative', choice($._argument, $._hash_value))),

    _hash_word: () =>
      token(prec(1, seq('#', repeat(choice(noneOf(...WORD_BREAKS), /\\[^\n]/, EXTGLOB_GROUP, EXTGLOB_NEGATION))))),

    string: ($) =>
      seq(
        token.nonkeyword('"'),
        repeat(
          choice(sym('string_content'), $.simple_expansion, $.expansion, $.command_substitution, $.arithmetic_expansion)
        ),
        token.nonkeyword('"')
      ),

    // Where a heredoc inside `$( )` ends on a line that holds the `)`, bash reads the rest of that line
    // with its line continuations removed, even inside single quotes, and reads the bodies still queued
    // before that line right after it, even where it ends inside quotes; the scanner then splits the
    // quoted text around the continuations and the bodies.
    raw_string: () =>
      choice(
        /'[^']*'/,
        seq(
          sym('_closer_line_raw_string_start'),
          repeat(alias(sym('_closer_line_raw_string_content'), sym('string_content'))),
          token.nonkeyword("'")
        )
      ),

    ansi_c_string: () =>
      choice(
        /\$'([^'\\]|\\(.|\n))*'/,
        seq(
          sym('_closer_line_ansi_c_string_start'),
          repeat(alias(sym('_closer_line_ansi_c_string_content'), sym('string_content'))),
          token.nonkeyword("'")
        )
      ),

    translated_string: ($) =>
      seq(
        token.nonkeyword('$"'),
        repeat(
          choice(sym('string_content'), $.simple_expansion, $.expansion, $.command_substitution, $.arithmetic_expansion)
        ),
        token.nonkeyword('"')
      ),

    simple_expansion: () =>
      seq(
        token.nonkeyword('$'),
        choice(
          alias(token.nonkeyword(token.immediate(/[A-Za-z_][A-Za-z0-9_]*/)), sym('variable_name')),
          alias(token.nonkeyword(token.immediate(/[0-9*@#?$!_-]/)), sym('special_variable_name'))
        )
      ),

    // `${#}` and `${!}` are the special parameters `#` and `!`; with a following name they are the
    // length and indirection prefixes.
    expansion: ($) =>
      seq(
        token.nonkeyword('${'),
        choice(
          seq(
            optional(field('prefix', alias(token.nonkeyword(token.immediate(choice('#', '!'))), sym('operator')))),
            field(
              'parameter',
              choice(
                alias(token.nonkeyword(token.immediate(/[A-Za-z_][A-Za-z0-9_]*/)), sym('variable_name')),
                alias(token.nonkeyword(token.immediate(/[0-9]+|[*@?$_-]/)), sym('special_variable_name')),
                alias(token.nonkeyword(token.immediate(choice('#', '!'))), sym('special_variable_name')),
                alias($._expansion_subscript, $.subscript)
              )
            ),
            optional($._expansion_operation)
          ),
          field('parameter', alias(token.nonkeyword(token.immediate(choice('#', '!'))), sym('special_variable_name'))),
          // Bash rejects `${}` and a body without a parameter (`${=1}`, `${"x"}`) only when expanding. A
          // `$name` expansion is left out, since its `$` would tie with the special parameter in `${$}`.
          repeat(
            field(
              'argument',
              choice(
                alias($._expansion_text, $.word),
                alias($._blank_expansion_text, $.word),
                alias($._angle_text, $.word),
                $.string,
                $.raw_string,
                $.ansi_c_string,
                $.translated_string,
                $.command_substitution
              )
            )
          )
        ),
        token.nonkeyword('}')
      ),

    _expansion_subscript: ($) =>
      seq(
        field('name', alias(token.nonkeyword(token.immediate(/[A-Za-z_][A-Za-z0-9_]*/)), sym('variable_name'))),
        repeat1(seq(token.nonkeyword(token.immediate('[')), field('index', $._subscript_index), token.nonkeyword(']')))
      ),

    _expansion_operation: ($) =>
      choice(
        seq(
          field(
            'operator',
            alias(
              token.nonkeyword(
                token.immediate(
                  choice(
                    ':-',
                    '-',
                    ':=',
                    '=',
                    ':?',
                    '?',
                    ':+',
                    '+',
                    '#',
                    '##',
                    '%',
                    '%%',
                    '^',
                    '^^',
                    ',',
                    ',,',
                    '~',
                    '~~',
                    '/',
                    '//',
                    '/#',
                    '/%',
                    ':',
                    '@'
                  )
                )
              ),
              sym('operator')
            )
          ),
          repeat(
            field(
              'argument',
              choice(
                alias($._expansion_text, $.word),
                alias($._blank_expansion_text, $.word),
                alias($._angle_text, $.word),
                $._quoted_or_expansion,
                alias(sym('_bare_dollar'), $.word)
              )
            )
          )
        ),
        field('operator', alias(token.nonkeyword(token.immediate(choice('*', '@'))), sym('operator'))),
        // Text without an operator (`${x y}`) is rejected by bash only when expanding.
        repeat1(
          field(
            'argument',
            choice(
              alias($._expansion_text, $.word),
              alias($._blank_expansion_text, $.word),
              alias($._angle_text, $.word),
              $._quoted_or_expansion
            )
          )
        )
      ),

    _expansion_text: () =>
      token(
        prec(
          -1,
          seq(
            choice(
              noneOf(...EXPANSION_TEXT_BREAKS, ' ', String.raw`\t`, String.raw`\n`),
              ...expansionTextUnits().slice(1)
            ),
            repeat(choice(...expansionTextUnits()))
          )
        )
      ),

    // Text led by a blank outranks `}`: otherwise the lexer, having consumed the blank as the start of
    // text, extends it into a `}` token that swallows the blank (`${x:- }`), losing the blank that bash
    // expands.
    _blank_expansion_text: () => token(prec(1, seq(/[ \t\n]/, repeat(choice(...expansionTextUnits()))))),

    // A `<` or `>` that the text above cannot end with, e.g. before `}`. A single character, so that a
    // run before `(` leaves its last `<`/`>` to open a process substitution (`${x:-a<<(b)}`).
    _angle_text: () => token(prec(-1, /[<>]/)),

    // The zero-width substitution markers let the scanner track nesting, since a heredoc opened
    // inside a substitution has its body read before the substitution ends.
    command_substitution: ($) =>
      choice(
        seq(
          sym('_command_substitution_start'),
          token.nonkeyword('$('),
          sym('_substitution_start'),
          optional($._statements),
          sym('_substitution_end'),
          token.nonkeyword(')')
        ),
        // bash 5.3 runs `${ list; }` and `${| list; }` in the current shell.
        seq(
          alias(token(/\$\{[ \t\n|]/), '${'),
          sym('_brace_substitution_start'),
          optional($._terminated_statements),
          sym('_brace_substitution_end'),
          token.nonkeyword('}')
        ),
        seq(alias(sym('_backtick_open'), '`'), optional($._statements), alias(sym('_backtick_close'), '`'))
      ),

    process_substitution: ($) =>
      seq(
        choice(token.nonkeyword('<('), token.nonkeyword('>(')),
        sym('_substitution_start'),
        optional($._statements),
        sym('_substitution_end'),
        token.nonkeyword(')')
      ),

    // Arithmetic may span lines, and a heredoc body starts only after it, so it counts as nesting.
    arithmetic_expansion: ($) =>
      choice(
        seq(
          sym('_arithmetic_substitution_start'),
          token.nonkeyword('$(('),
          optional($._arithmetic_expression),
          sym('_substitution_end'),
          token.nonkeyword('))')
        ),
        seq(
          token.nonkeyword('$['),
          sym('_bracket_substitution_start'),
          optional($._arithmetic_expression),
          sym('_bracket_substitution_end'),
          token.nonkeyword(']')
        )
      ),

    _arithmetic_expression: ($) =>
      choice(
        $.number,
        alias($._arithmetic_variable, sym('variable_name')),
        alias($._arithmetic_subscript, $.subscript),
        $.simple_expansion,
        $.expansion,
        $.command_substitution,
        $.arithmetic_expansion,
        $.string,
        alias($._arithmetic_unary, sym('unary_expression')),
        alias($._arithmetic_postfix, sym('postfix_expression')),
        alias($._arithmetic_binary, sym('binary_expression')),
        alias($._arithmetic_ternary, sym('ternary_expression')),
        alias($._arithmetic_parenthesized, sym('parenthesized_expression'))
      ),

    number: ($) =>
      choice(
        token.nonkeyword(/(0[xX][0-9a-fA-F]+|[0-9]+#[0-9a-zA-Z@_]+|[0-9]+)/),
        // The digits of a based number may come from an expansion (`10#${x}`).
        seq(token.nonkeyword(/[0-9]+#/), choice($.simple_expansion, $.expansion))
      ),

    _arithmetic_variable: () => /[A-Za-z_][A-Za-z0-9_]*/,

    _arithmetic_subscript: ($) =>
      seq(
        field('name', alias($._arithmetic_variable, sym('variable_name'))),
        token.nonkeyword(token.immediate('[')),
        field('index', $._arithmetic_expression),
        token.nonkeyword(']')
      ),

    _arithmetic_unary: ($) =>
      choice(
        prec(
          PREC.PREFIX,
          seq(field('operator', choice(token.nonkeyword('++'), token.nonkeyword('--'))), $._arithmetic_expression)
        ),
        prec(
          PREC.UNARY,
          seq(
            field(
              'operator',
              choice(token.nonkeyword('-'), token.nonkeyword('+'), token.nonkeyword('!'), token.nonkeyword('~'))
            ),
            $._arithmetic_expression
          )
        )
      ),

    _arithmetic_postfix: ($) =>
      prec(
        PREC.POSTFIX,
        seq($._arithmetic_expression, field('operator', choice(token.nonkeyword('++'), token.nonkeyword('--'))))
      ),

    _arithmetic_binary: ($) => {
      /** @type {[number, import('@willbooster/web-tree-sitter/dsl').RuleOrLiteral][]} */
      const table = [
        [PREC.COMMA, token.nonkeyword(',')],
        [
          PREC.ASSIGN,
          choice(
            token.nonkeyword('='),
            token.nonkeyword('+='),
            token.nonkeyword('-='),
            token.nonkeyword('*='),
            token.nonkeyword('/='),
            token.nonkeyword('%='),
            token.nonkeyword('**='),
            token.nonkeyword('<<='),
            token.nonkeyword('>>='),
            token.nonkeyword('&='),
            token.nonkeyword('^='),
            token.nonkeyword('|=')
          ),
        ],
        [PREC.LOGICAL_OR, token.nonkeyword('||')],
        [PREC.LOGICAL_AND, token.nonkeyword('&&')],
        [PREC.BITWISE_OR, token.nonkeyword('|')],
        [PREC.BITWISE_XOR, token.nonkeyword('^')],
        [PREC.BITWISE_AND, token.nonkeyword('&')],
        [PREC.EQUALITY, choice(token.nonkeyword('=='), token.nonkeyword('!='))],
        [
          PREC.COMPARE,
          choice(token.nonkeyword('<'), token.nonkeyword('>'), token.nonkeyword('<='), token.nonkeyword('>=')),
        ],
        [PREC.SHIFT, choice(token.nonkeyword('<<'), token.nonkeyword('>>'))],
        [PREC.ADD, choice(token.nonkeyword('+'), token.nonkeyword('-'))],
        [PREC.MULTIPLY, choice(token.nonkeyword('*'), token.nonkeyword('/'), token.nonkeyword('%'))],
        [PREC.EXPONENT, token.nonkeyword('**')],
      ];
      return choice(
        ...table.map(([precedence, operator]) => {
          const rule = seq(
            field('left', $._arithmetic_expression),
            field('operator', operator),
            field('right', $._arithmetic_expression)
          );
          return precedence === PREC.ASSIGN || precedence === PREC.EXPONENT
            ? prec.right(precedence, rule)
            : prec.left(precedence, rule);
        })
      );
    },

    _arithmetic_ternary: ($) =>
      prec.right(
        PREC.TERNARY,
        seq(
          field('condition', $._arithmetic_expression),
          token.nonkeyword('?'),
          field('consequence', $._arithmetic_expression),
          token.nonkeyword(':'),
          field('alternative', $._arithmetic_expression)
        )
      ),

    _arithmetic_parenthesized: ($) => seq(token.nonkeyword('('), $._arithmetic_expression, token.nonkeyword(')')),

    comment: () => choice(token(prec(-10, /#.*/)), sym('_joined_comment'), sym('_backtick_comment')),
  },
});

/**
 * @param {Parameters<typeof seq>[number]} statements
 * @param {Parameters<typeof seq>[number]} start
 */
function doGroup(statements, start) {
  return seq(optional(sym('_backtick_comment_boundary')), start, statements, 'done');
}

/**
 * @param {Parameters<typeof seq>[number]} statements
 * @param {Parameters<typeof seq>[number]} start
 */
function compoundStatement(statements, start) {
  return seq(start, statements, token.nonkeyword('}'));
}

/**
 * A regular expression matching any single character except the given ones.
 *
 * @param {...string} characters
 * @returns {RegExp}
 */
function noneOf(...characters) {
  return new RegExp(`[^${characters.join('')}]`);
}

// The units of text inside `${…}`: a character, a run of `<`/`>` not before `(`, and an escape.
function expansionTextUnits() {
  return [noneOf(...EXPANSION_TEXT_BREAKS), seq(/[<>]+/, noneOf('(', ...EXPANSION_TEXT_BREAKS)), /\\(.|\n)/];
}

/**
 * A regular expression matching a literal extglob group opened by `prefix`, whose body may contain
 * groups nested up to `depth` levels.
 *
 * @param {string} prefix
 * @param {number} depth
 * @returns {RegExp}
 */
function extglobGroup(prefix, depth) {
  // Quotes and expansions are left to `extglob_pattern`, which parses them. Blanks and newlines are
  // part of a group, as bash's extglob lexer keeps them in the word.
  const literal = '[^()\\\\$`\'"]';
  let body = `(?:${literal}|\\\\.)`;
  for (let level = 1; level < depth; level++) {
    body = `(?:${literal}|\\\\.|[?*+@!]\\(${body}*\\))`;
  }
  return new RegExp(`${prefix}\\(${body}*\\)`);
}
