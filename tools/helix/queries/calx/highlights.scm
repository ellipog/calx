; Written by tools/tree-sitter-calx/sync-queries.calx from
; tools/tree-sitter-calx/queries/highlights.scm, with Helix's capture names. Edit that
; file, then run the script.

; Names

(identifier) @variable

((identifier) @type
  (#match? @type "^[A-Z]"))

((identifier) @constant
  (#match? @constant "^_*[A-Z][A-Z0-9_]*[A-Z0-9]$"))

(type_identifier) @type

((type_identifier) @type.builtin
  (#any-of? @type.builtin
    "bool" "char" "rune" "str" "never" "f32" "f64"
    "i8" "i16" "i32" "i64" "isize" "u8" "u16" "u32" "u64" "usize"))

; `i32.parse(s)`, `u8.wrap(x)`: a builtin type as a value.
((identifier) @type.builtin
  (#any-of? @type.builtin
    "bool" "char" "rune" "str" "f32" "f64"
    "i8" "i16" "i32" "i64" "isize" "u8" "u16" "u32" "u64" "usize"))

(self) @variable.builtin

; Definitions

(function_item
  name: (identifier) @function)

(struct_item
  name: (identifier) @type)

(enum_item
  name: (identifier) @type)

(interface_item
  name: (identifier) @type)

(type_item
  name: (identifier) @type)

(type_parameter
  name: (identifier) @type)

(const_parameter
  name: (identifier) @constant)

(const_item
  name: (identifier) @constant)

(enum_variant
  name: (identifier) @constructor)

(field_declaration
  name: (identifier) @variable.other.member)

(parameter
  name: (identifier) @variable.parameter)

(closure_parameter
  name: (identifier) @variable.parameter)

; Modules and attributes

(module_declaration
  name: (identifier) @namespace)

(module_declaration
  name: (path
    (identifier) @namespace))

(import_path
  (identifier) @namespace)

(attribute
  "@" @attribute
  name: (identifier) @attribute)

(attribute
  "@" @attribute
  name: (path
    (identifier) @attribute))

(attribute_block
  name: (identifier) @attribute)

; Fields

(field_expression
  field: (identifier) @variable.other.member)

(optional_field_expression
  field: (identifier) @variable.other.member)

(field_initializer
  name: (identifier) @variable.other.member)

(field_pattern
  name: (identifier) @variable.other.member)

; `f(key: v)`
(argument
  name: (identifier) @variable.parameter)

; `Kind.File`, `Shape.Circle(r)`, `i32.MAX`
((field_expression
  field: (identifier) @constructor)
  (#match? @constructor "^[A-Z]"))

((scoped_identifier
  name: (identifier) @constructor)
  (#match? @constructor "^[A-Z]"))

((field_expression
  field: (identifier) @constant)
  (#match? @constant "^_*[A-Z][A-Z0-9_]*[A-Z0-9]$"))

((scoped_identifier
  name: (identifier) @constant)
  (#match? @constant "^_*[A-Z][A-Z0-9_]*[A-Z0-9]$"))

(struct_expression
  name: (identifier) @type)

(struct_pattern
  type: (identifier) @type)

(tuple_struct_pattern
  type: (identifier) @constructor)

(tuple_struct_pattern
  type: (scoped_identifier
    name: (identifier) @constructor))

; Calls

(call_expression
  function: (identifier) @function)

(call_expression
  function: (generic_function
    function: (identifier) @function))

(call_expression
  function: (field_expression
    field: (identifier) @function.method))

(call_expression
  function: (optional_field_expression
    field: (identifier) @function.method))

; `Pair(1, 2)`, `List<i32>()`, `Shape.Circle(r)`
((call_expression
  function: (identifier) @constructor)
  (#match? @constructor "^[A-Z]"))

((call_expression
  function: (generic_function
    function: (identifier) @type))
  (#match? @type "^[A-Z]"))

((call_expression
  function: (field_expression
    field: (identifier) @constructor))
  (#match? @constructor "^[A-Z]"))

((call_expression
  function: (identifier) @function.builtin)
  (#any-of? @function.builtin
    "print" "println" "eprint" "eprintln" "panic" "assert" "some" "ok" "err"))

; Literals

(integer_literal) @constant.numeric.integer

(float_literal) @constant.numeric.float

(negative_literal
  "-" @constant.numeric.integer)

(boolean_literal) @constant.builtin.boolean

(none) @constant.builtin

[
  (char_literal)
  (byte_literal)
] @constant.character

[
  (string_literal)
  (raw_string_literal)
] @string

(string_prefix) @string.special

(escape_sequence) @constant.character.escape

(format_spec) @string.special

(wildcard_pattern) @variable.builtin

; Comments

(line_comment) @comment

(doc_comment) @comment.line.documentation

(shebang) @keyword.directive

; Keywords

"fn" @keyword.function

[
  "struct"
  "enum"
  "interface"
  "type"
  "impl"
] @keyword.storage.type

[
  "let"
  "var"
  "const"
] @keyword

[
  "mut"
  "own"
  "dyn"
  "unsafe"
  "extern"
  (visibility_modifier)
  (parameter_mode)
] @keyword.storage.modifier

[
  "module"
  "import"
  "as"
] @keyword.control.import

[
  "if"
  "else"
  "match"
] @keyword.control.conditional

[
  "while"
  "for"
  "in"
  "loop"
  "parallel"
  "break"
  (continue_statement)
] @keyword.control.repeat

"return" @keyword.control.return

[
  "try"
  "fail"
  "checkout"
] @keyword.control.exception

[
  "and"
  "or"
  "not"
] @keyword.operator

; Operators and punctuation

[
  "="
  "+="
  "-="
  "*="
  "/="
  "%="
  "<<="
  ">>="
  ">>>="
  "&="
  "|="
  "^="
  "=="
  "!="
  "<"
  "<="
  ">"
  ">="
  "??"
  "|"
  "^"
  "&"
  "<<"
  ">>"
  ">>>"
  "+"
  "-"
  "*"
  "/"
  "%"
  "~"
  "!"
  "?"
  "?."
  ".."
  "..="
  "->"
  "=>"
] @operator

[
  "("
  ")"
  "["
  "]"
  "{"
  "}"
] @punctuation.bracket

(type_arguments
  [
    "<"
    ">"
  ] @punctuation.bracket)

(type_parameters
  [
    "<"
    ">"
  ] @punctuation.bracket)

(closure_parameters
  "|" @punctuation.bracket)

[
  ","
  ";"
  ":"
  "."
] @punctuation.delimiter

(interpolation
  [
    "{"
    "}"
  ] @punctuation.special)

(raw_interpolation
  [
    "#{"
    "}"
  ] @punctuation.special)
