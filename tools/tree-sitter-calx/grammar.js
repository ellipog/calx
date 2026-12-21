/**
 * Tree-sitter grammar for Calx, following compiler/src/lexer.cpp and compiler/src/parser.cpp.
 *
 * A line break ends a statement, as in the compiler: inside `{ }` the scanner (src/scanner.c)
 * gives a `_newline` token wherever one can end something, and everywhere else a line break is
 * just space. So a line that ends in an operator, `=`, `,` or an opening bracket continues on the
 * next line, and `(` `)` and `[` `]` hold any line breaks.
 */

/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

const PREC = {
  closure: -1,
  range: 1,
  or: 2,
  and: 3,
  not: 4,
  compare: 5,
  coalesce: 6,
  bit_or: 7,
  bit_xor: 8,
  bit_and: 9,
  shift: 10,
  add: 11,
  mul: 12,
  unary: 13,
  postfix: 14,
  call: 15,
};

const IDENT = /[A-Za-z_][A-Za-z0-9_]*/;

module.exports = grammar({
  name: 'calx',

  word: $ => $.identifier,

  extras: $ => [/[ \t\r\n\f]/, $.line_comment, $.doc_comment],

  externals: $ => [
    $._newline,
    $._string_content,
    $.string_prefix,
    $._raw_string_start,
    $._raw_string_content,
    $._raw_interpolation_start,
    $._raw_string_end,
    $._generic_open,
    $._error_sentinel,
  ],

  supertypes: $ => [$._expression, $._type, $._statement, $._item],

  inline: $ => [$._terminator, $._path_segment],

  conflicts: $ => [
    // `if a == B {`: a struct literal `B { ... }`, or the `if`'s block.
    [$._expression, $.struct_expression],
    // `f(x) |y| { ... }`: a trailing closure, or `f(x) | y | { ... }`.
    [$.call_expression],
  ],

  rules: {
    source_file: $ => seq(
      optional($.shebang),
      optional(seq($.module_declaration, optional($._terminator))),
      lines($, $._item),
    ),

    shebang: _ => token(prec(1, /#![^\n]*/)),

    _terminator: $ => choice($._newline, ';'),

    // `///` starts a doc comment, and four or more slashes an ordinary one. The two never match
    // the same text, so the longer match picks one.
    doc_comment: _ => token(/\/\/\/([^\/\r\n][^\r\n]*)?/),

    line_comment: _ => token(choice(/\/\/([^\/\r\n][^\r\n]*)?/, /\/\/\/\/[^\r\n]*/)),

    // --- names -------------------------------------------------------------------------------

    identifier: _ => IDENT,

    _path_segment: $ => seq('.', $.identifier),

    // `a.b.c`, as in `module`, `import` and attribute names.
    path: $ => seq($.identifier, repeat1($._path_segment)),

    _name_or_path: $ => choice($.identifier, $.path),

    // --- items -------------------------------------------------------------------------------

    module_declaration: $ => seq('module', field('name', $._name_or_path)),

    _item: $ => choice(
      $.function_item,
      $.struct_item,
      $.enum_item,
      $.interface_item,
      $.impl_item,
      $.const_item,
      $.type_item,
      $.import_item,
      $.extern_block,
      $.attribute_block,
    ),

    attribute: $ => seq('@', field('name', $._name_or_path), optional(field('arguments', $.arguments))),

    _attributes: $ => repeat1($.attribute),

    visibility_modifier: _ => 'pub',

    extern_modifier: $ => seq('extern', optional(field('abi', $.string_literal))),

    function_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      optional(choice('unsafe', $.extern_modifier)),
      'fn',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(seq('->', field('return_type', $._type))),
      optional(seq('!', field('error_type', $._type))),
      optional(field('body', $.block)),
    ),

    struct_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      'struct',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      optional(field('body', choice($.field_declaration_list, $.ordered_field_declaration_list))),
    ),

    field_declaration_list: $ => seq(
      '{',
      separated($, $.field_declaration),
      '}',
    ),

    field_declaration: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      field('name', $.identifier),
      ':',
      field('type', $._type),
      optional(seq('=', field('default', $._expression))),
    ),

    ordered_field_declaration_list: $ => seq(
      '(',
      commaTrailing(field('type', $._type)),
      ')',
    ),

    enum_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      'enum',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      optional(seq(':', field('repr', $._type))),
      field('body', $.enum_variant_list),
    ),

    enum_variant_list: $ => seq('{', separated($, $.enum_variant), '}'),

    enum_variant: $ => seq(
      field('name', $.identifier),
      optional(field('body', choice($.field_declaration_list, $.ordered_field_declaration_list))),
      optional(seq('=', field('value', $._expression))),
    ),

    interface_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      'interface',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      field('body', $.declaration_list),
    ),

    impl_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      optional('unsafe'),
      'impl',
      optional(field('type_parameters', $.type_parameters)),
      choice(
        field('type', $._type),
        seq(field('interface', $._type), 'for', field('type', $._type)),
      ),
      field('body', $.declaration_list),
    ),

    declaration_list: $ => seq('{', lines($, $._item), '}'),

    const_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      'const',
      field('name', $.identifier),
      optional(seq(':', field('type', $._type))),
      optional(seq('=', field('value', $._expression))),
    ),

    type_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      'type',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      optional(seq(':', field('bounds', $.trait_bounds))),
      optional(seq('=', field('type', $._type))),
    ),

    import_item: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      'import',
      field('path', $.import_path),
      optional(seq('as', field('alias', $.identifier))),
    ),

    // `std.fs`, and `std.fs.{read, write as put}`, whose list ends it.
    import_path: $ => seq($.identifier, repeat(seq('.', choice($.identifier, $.import_list)))),

    import_list: $ => seq('{', commaTrailing($.import_name), '}'),

    import_name: $ => seq(
      field('name', $.identifier),
      optional(seq('as', field('alias', $.identifier))),
    ),

    extern_block: $ => seq(
      optional($._attributes),
      optional($.visibility_modifier),
      $.extern_modifier,
      field('body', $.declaration_list),
    ),

    // `name { ... }`: items that an attribute named `name` applies to.
    attribute_block: $ => seq(
      optional($._attributes),
      field('name', $.identifier),
      field('body', $.declaration_list),
    ),

    // --- generics and parameters -------------------------------------------------------------

    type_parameters: $ => seq(
      '<',
      commaTrailing(choice($.type_parameter, $.const_parameter)),
      '>',
    ),

    type_parameter: $ => seq(
      field('name', $.identifier),
      optional(seq(':', field('bounds', $.trait_bounds))),
    ),

    const_parameter: $ => seq('const', field('name', $.identifier), ':', field('type', $._type)),

    trait_bounds: $ => seq($._type, repeat(seq('+', $._type))),

    parameters: $ => seq('(', commaTrailing(choice($.parameter, $.self_parameter)), ')'),

    self_parameter: $ => choice(
      seq(optional(field('mode', $.parameter_mode)), $.self),
      seq($.self, ':', optional(field('mode', $.parameter_mode)), field('type', $._type)),
    ),

    parameter_mode: _ => choice('mut', 'own'),

    parameter: $ => seq(
      field('name', $.identifier),
      ':',
      optional(field('mode', $.parameter_mode)),
      field('type', $._type),
      optional(seq('=', field('default', $._expression))),
    ),

    // --- types -------------------------------------------------------------------------------

    _type: $ => choice(
      $._type_identifier,
      $.scoped_type_identifier,
      $.generic_type,
      $.optional_type,
      $.array_type,
      $.tuple_type,
      $.parenthesized_type,
      $.unit_type,
      $.function_type,
      $.pointer_type,
      $.dyn_type,
    ),

    _type_identifier: $ => alias($.identifier, $.type_identifier),

    scoped_type_identifier: $ => seq(
      field('path', choice($._type_identifier, $.scoped_type_identifier)),
      '.',
      field('name', $._type_identifier),
    ),

    generic_type: $ => prec(1, seq(
      field('type', choice($._type_identifier, $.scoped_type_identifier)),
      field('type_arguments', $.type_arguments),
    )),

    type_arguments: $ => seq('<', commaTrailing($._type_argument), '>'),

    _type_argument: $ => choice($._type, $.integer_literal),

    optional_type: $ => prec(2, seq($._type, token.immediate('?'))),

    array_type: $ => seq('[', field('element', $._type), ';', field('length', $._expression), ']'),

    tuple_type: $ => seq('(', $._type, ',', commaTrailing($._type), ')'),

    unit_type: _ => seq('(', ')'),

    // `(T)` is `T`, written so a `?` or `!` after it binds to the whole of a function type.
    parenthesized_type: $ => seq('(', $._type, ')'),

    // `fn(A, mut B) -> R ! E`, `unsafe fn(...)`, `extern "C" fn(...)`, and the bounds `Fn(...)`
    // and `FnMut(...)`, which are names the compiler knows.
    function_type: $ => prec.right(seq(
      choice(
        seq(optional(choice('unsafe', $.extern_modifier)), 'fn'),
        field('trait', alias(choice('Fn', 'FnMut'), $.type_identifier)),
      ),
      field('parameters', $.function_type_parameters),
      optional(seq('->', field('return_type', $._type))),
      optional(seq('!', field('error_type', $._type))),
    )),

    function_type_parameters: $ => seq(
      '(',
      commaTrailing(seq(optional(field('mode', $.parameter_mode)), $._type)),
      ')',
    ),

    pointer_type: $ => prec.right(seq('*', optional('const'), field('type', $._type))),

    dyn_type: $ => prec.right(seq('dyn', field('type', $._type))),

    // --- statements --------------------------------------------------------------------------

    block: $ => seq('{', lines($, $._statement), '}'),

    _statement: $ => choice(
      $.let_declaration,
      $.assignment,
      $.compound_assignment,
      $.expression_statement,
      $.return_statement,
      $.break_statement,
      $.continue_statement,
      $.fail_statement,
      $.while_statement,
      $.for_statement,
      $.checkout_statement,
      $.function_item,
      $.const_item,
    ),

    expression_statement: $ => $._expression,

    let_declaration: $ => seq(
      choice('let', 'var'),
      field('pattern', $._pattern),
      optional(seq(':', field('type', $._type))),
      optional(seq(
        '=',
        optional('mut'),
        field('value', $._expression),
        optional(seq('else', field('alternative', $._diverge))),
      )),
    ),

    // What follows `else` in `let x = opt else ...` and `checkout`.
    _diverge: $ => choice(
      $.return_statement,
      $.break_statement,
      $.continue_statement,
      $.fail_statement,
      $._expression,
    ),

    assignment: $ => seq(field('left', $._expression), '=', field('right', $._expression)),

    compound_assignment: $ => seq(
      field('left', $._expression),
      field('operator', choice('+=', '-=', '*=', '/=', '%=', '<<=', '>>=', '>>>=', '&=', '|=', '^=')),
      field('right', $._expression),
    ),

    return_statement: $ => prec.right(seq('return', optional($._expression))),

    break_statement: $ => prec.right(seq('break', optional($._expression))),

    continue_statement: _ => 'continue',

    fail_statement: $ => seq('fail', $._expression),

    while_statement: $ => seq(
      'while',
      field('condition', choice($._expression, $.let_condition)),
      field('body', $.block),
    ),

    let_condition: $ => seq(
      'let',
      field('pattern', $._pattern),
      '=',
      optional('mut'),
      field('value', $._expression),
    ),

    for_statement: $ => seq(
      optional($.parallel_clause),
      'for',
      field('pattern', $._pattern),
      'in',
      optional('mut'),
      field('value', $._expression),
      field('body', $.block),
    ),

    parallel_clause: $ => seq('parallel', optional(seq('(', field('pool', $._expression), ')'))),

    checkout_statement: $ => seq(
      'checkout',
      field('pattern', $._pattern),
      '=',
      field('value', $._expression),
      optional(seq('else', field('alternative', $._diverge))),
    ),

    // --- patterns ----------------------------------------------------------------------------

    _pattern: $ => choice($._pattern_one, $.or_pattern),

    or_pattern: $ => prec.left(seq($._pattern_one, repeat1(seq('|', $._pattern_one)))),

    _pattern_one: $ => choice(
      $.identifier,
      $.scoped_identifier,
      $.wildcard_pattern,
      $.none,
      $.mut_pattern,
      $.tuple_pattern,
      $.unit_pattern,
      $.tuple_struct_pattern,
      $.struct_pattern,
      $.range_pattern,
      $._pattern_literal,
    ),

    wildcard_pattern: _ => '_',

    mut_pattern: $ => seq('mut', $.identifier),

    tuple_pattern: $ => seq('(', $._pattern, choice(',', seq(',', commaTrailing($._pattern))), ')'),

    unit_pattern: _ => seq('(', ')'),

    _pattern_path: $ => choice($.identifier, $.scoped_identifier),

    // `Shape.Circle`, `i32.MAX`.
    scoped_identifier: $ => seq(
      field('path', choice($.identifier, $.scoped_identifier)),
      '.',
      field('name', $.identifier),
    ),

    tuple_struct_pattern: $ => seq(
      field('type', $._pattern_path),
      '(',
      commaTrailing($._pattern),
      ')',
    ),

    struct_pattern: $ => seq(
      field('type', $._pattern_path),
      '{',
      commaTrailing(choice($.field_pattern, $.remaining_field_pattern)),
      '}',
    ),

    field_pattern: $ => seq(field('name', $.identifier), optional(seq(':', field('pattern', $._pattern)))),

    remaining_field_pattern: _ => '..',

    range_pattern: $ => seq(
      field('start', choice($._pattern_path, $._pattern_literal)),
      choice('..', '..='),
      field('end', choice($._pattern_path, $._pattern_literal)),
    ),

    _pattern_literal: $ => choice(
      $.integer_literal,
      $.float_literal,
      $.char_literal,
      $.byte_literal,
      $.string_literal,
      $.raw_string_literal,
      $.boolean_literal,
      $.negative_literal,
    ),

    negative_literal: $ => seq('-', choice($.integer_literal, $.float_literal)),

    // --- expressions -------------------------------------------------------------------------

    _expression: $ => choice(
      $._literal,
      $.identifier,
      $.self,
      $.generic_function,
      $.unary_expression,
      $.not_expression,
      $.try_expression,
      $.binary_expression,
      $.range_expression,
      $.call_expression,
      $.field_expression,
      $.optional_field_expression,
      $.index_expression,
      $.unwrap_expression,
      $.struct_expression,
      $.array_expression,
      $.tuple_expression,
      $.unit_expression,
      $.parenthesized_expression,
      $.block,
      $.if_expression,
      $.match_expression,
      $.loop_expression,
      $.unsafe_block,
      $.closure_expression,
    ),

    _literal: $ => choice(
      $.integer_literal,
      $.float_literal,
      $.boolean_literal,
      $.none,
      $.char_literal,
      $.byte_literal,
      $.string_literal,
      $.raw_string_literal,
    ),

    self: _ => 'self',

    none: _ => 'none',

    boolean_literal: _ => choice('true', 'false'),

    // A suffix such as `u8` or `f32` names the type. Hex digits run on into the suffix, as in
    // the lexer.
    integer_literal: _ => token(choice(
      /0[xX][0-9A-Fa-f_]+[A-Za-z0-9_]*/,
      /0[oO][0-7_]+[A-Za-z0-9_]*/,
      /0[bB][01_]+[A-Za-z0-9_]*/,
      /[0-9][0-9_]*([A-DF-Za-df-z_][A-Za-z0-9_]*)?/,
    )),

    // A fraction needs a digit after the `.`, so `0..3` is a range.
    float_literal: _ => token(choice(
      /[0-9][0-9_]*\.[0-9][0-9_]*([eE][+-]?[0-9][0-9_]*)?([A-Za-z_][A-Za-z0-9_]*)?/,
      /[0-9][0-9_]*[eE][+-]?[0-9][0-9_]*([A-Za-z_][A-Za-z0-9_]*)?/,
    )),

    char_literal: _ => token(seq(
      '\'',
      choice(/[^'\\\n]/, /\\[ntr0\\"'{}]/, /\\u\{[0-9A-Fa-f]{1,6}\}/),
      '\'',
    )),

    byte_literal: _ => token(seq(
      'b\'',
      choice(/[^'\\\n]/, /\\[ntr0\\"'{}]/, /\\x[0-9A-Fa-f]{2}/),
      '\'',
    )),

    string_literal: $ => seq(
      optional(field('prefix', $.string_prefix)),
      '"',
      repeat(choice(
        alias($._string_content, $.string_content),
        $.escape_sequence,
        $.interpolation,
      )),
      token.immediate('"'),
    ),

    escape_sequence: _ => token.immediate(seq('\\', choice(/[ntr0\\"'{}]/, /u\{[0-9A-Fa-f]{1,6}\}/))),

    interpolation: $ => seq(
      token.immediate('{'),
      $._expression,
      optional(seq(':', field('format', $.format_spec))),
      '}',
    ),

    format_spec: _ => token.immediate(/[^}\n]+/),

    // `#"..."#`, with `#{expr}` inside. More `#`s hold `"#`.
    raw_string_literal: $ => seq(
      alias($._raw_string_start, '#"'),
      repeat(choice(
        alias($._raw_string_content, $.string_content),
        $.raw_interpolation,
      )),
      alias($._raw_string_end, '"#'),
    ),

    raw_interpolation: $ => seq(
      alias($._raw_interpolation_start, '#{'),
      $._expression,
      optional(seq(':', field('format', $.format_spec))),
      '}',
    ),

    // `choose<i64>`, `Pair<i32, str>`: the `<` touches the name.
    generic_function: $ => prec(PREC.call, seq(
      field('function', $.identifier),
      field('type_arguments', alias($._expression_type_arguments, $.type_arguments)),
    )),

    _expression_type_arguments: $ => seq(
      alias($._generic_open, '<'),
      commaTrailing($._type_argument),
      '>',
    ),

    unary_expression: $ => prec(PREC.unary, seq(field('operator', choice('-', '~')), field('operand', $._expression))),

    not_expression: $ => prec(PREC.not, seq('not', field('operand', $._expression))),

    try_expression: $ => prec(PREC.unary, seq('try', field('operand', $._expression))),

    binary_expression: $ => {
      const table = [
        [PREC.or, 'or', prec.left],
        [PREC.and, 'and', prec.left],
        [PREC.compare, choice('==', '!=', '<', '<=', '>', '>='), prec.left],
        [PREC.coalesce, '??', prec.right],
        [PREC.bit_or, '|', prec.left],
        [PREC.bit_xor, '^', prec.left],
        [PREC.bit_and, '&', prec.left],
        [PREC.shift, choice('<<', '>>', '>>>'), prec.left],
        [PREC.add, choice('+', '-'), prec.left],
        [PREC.mul, choice('*', '/', '%'), prec.left],
      ];
      return choice(...table.map(([p, op, assoc]) =>
        // @ts-ignore
        assoc(p, seq(field('left', $._expression), field('operator', op), field('right', $._expression))),
      ));
    },

    range_expression: $ => prec.right(PREC.range, choice(
      seq(field('start', $._expression), choice('..', '..='), field('end', $._expression)),
      seq(field('start', $._expression), choice('..', '..=')),
      seq(choice('..', '..='), field('end', $._expression)),
      '..',
    )),

    call_expression: $ => prec(PREC.call, seq(
      field('function', $._expression),
      field('arguments', $.arguments),
      optional(field('trailing', alias($.trailing_closure, $.closure_expression))),
    )),

    arguments: $ => seq('(', commaTrailing($.argument), ')'),

    argument: $ => seq(
      optional(seq(field('name', $.identifier), ':')),
      optional('mut'),
      field('value', $._expression),
    ),

    trailing_closure: $ => prec.dynamic(1, seq(
      field('parameters', $.closure_parameters),
      field('body', $.block),
    )),

    field_expression: $ => prec(PREC.postfix, seq(
      field('value', $._expression),
      '.',
      choice(
        field('field', $.identifier),
        field('field', alias(token.immediate(/[0-9]+/), $.integer_literal)),
        seq(
          field('field', $.identifier),
          field('type_arguments', alias($._expression_type_arguments, $.type_arguments)),
        ),
      ),
    )),

    optional_field_expression: $ => prec(PREC.postfix, seq(
      field('value', $._expression),
      '?.',
      field('field', $.identifier),
    )),

    index_expression: $ => prec(PREC.postfix, seq(
      field('value', $._expression),
      '[',
      field('index', $._expression),
      ']',
    )),

    unwrap_expression: $ => prec(PREC.postfix, seq($._expression, '!')),

    // In `if`, `while`, `for` and `match` heads, a `{` starts the body instead, which the parser
    // finds by trying both (see `conflicts`).
    struct_expression: $ => seq(
      field('name', choice($.identifier, $.field_expression, $.generic_function)),
      field('body', $.field_initializer_list),
    ),

    field_initializer_list: $ => seq('{', commaTrailing($.field_initializer), '}'),

    field_initializer: $ => seq(field('name', $.identifier), optional(seq(':', field('value', $._expression)))),

    array_expression: $ => seq(
      '[',
      optional(choice(
        seq(field('element', $._expression), ';', field('length', $._expression)),
        commaTrailing1(field('element', $._expression)),
      )),
      ']',
    ),

    tuple_expression: $ => seq('(', $._expression, ',', commaTrailing($._expression), ')'),

    unit_expression: _ => seq('(', ')'),

    parenthesized_expression: $ => seq('(', $._expression, ')'),

    if_expression: $ => prec.right(seq(
      'if',
      field('condition', choice($._expression, $.let_condition)),
      field('consequence', $.block),
      optional(field('alternative', $.else_clause)),
    )),

    else_clause: $ => seq('else', choice($.block, $.if_expression)),

    match_expression: $ => seq(
      'match',
      optional('mut'),
      field('value', $._expression),
      field('body', $.match_block),
    ),

    match_block: $ => seq('{', separated($, $.match_arm), '}'),

    match_arm: $ => seq(
      field('pattern', $._pattern),
      optional(seq('if', field('guard', $._expression))),
      '=>',
      field('value', choice(
        $._expression,
        $.return_statement,
        $.break_statement,
        $.continue_statement,
        $.fail_statement,
        $.assignment,
        $.compound_assignment,
      )),
    ),

    loop_expression: $ => seq('loop', field('body', $.block)),

    unsafe_block: $ => seq('unsafe', $.block),

    closure_expression: $ => prec(PREC.closure, seq(
      field('parameters', $.closure_parameters),
      field('body', $._expression),
    )),

    closure_parameters: $ => seq('|', commaTrailing($.closure_parameter), '|'),

    closure_parameter: $ => seq(
      optional('mut'),
      field('name', $.identifier),
      optional(seq(':', field('type', $._type))),
    ),
  },
});

/**
 * Items or statements one to a line: a line break or `;` ends each, and the last needs neither.
 *
 * @param {GrammarSymbols<string>} $
 * @param {RuleOrLiteral} rule
 */
function lines($, rule) {
  return optional(seq(rule, repeat(seq($._terminator, rule)), optional($._terminator)));
}

/**
 * Fields, variants and match arms: a `,` or a line break between them.
 *
 * @param {GrammarSymbols<string>} $
 * @param {RuleOrLiteral} rule
 */
function separated($, rule) {
  const sep = choice(',', $._newline);
  return optional(seq(rule, repeat(seq(sep, rule)), optional(sep)));
}

/** @param {RuleOrLiteral} rule */
function commaTrailing1(rule) {
  return seq(rule, repeat(seq(',', rule)), optional(','));
}

/** @param {RuleOrLiteral} rule */
function commaTrailing(rule) {
  return optional(commaTrailing1(rule));
}
