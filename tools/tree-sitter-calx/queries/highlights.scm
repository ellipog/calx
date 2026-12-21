; Highlights for Calx, in nvim-treesitter's capture names. sync-queries.calx writes the copies for
; Zed and Helix from this file, so edit this one.
;
; Where two patterns capture the same node, the later one wins, so the general ones come first.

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
  name: (identifier) @type.definition)

(enum_item
  name: (identifier) @type.definition)

(interface_item
  name: (identifier) @type.definition)

(type_item
  name: (identifier) @type.definition)

(type_parameter
  name: (identifier) @type)

(const_parameter
  name: (identifier) @constant)

(const_item
  name: (identifier) @constant)

(enum_variant
  name: (identifier) @constructor)

(field_declaration
  name: (identifier) @variable.member)

(parameter
  name: (identifier) @variable.parameter)

(closure_parameter
  name: (identifier) @variable.parameter)

; Modules and attributes

(module_declaration
  name: (identifier) @module)

(module_declaration
  name: (path
    (identifier) @module))

(import_path
  (identifier) @module)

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
  field: (identifier) @variable.member)

(optional_field_expression
  field: (identifier) @variable.member)

(field_initializer
  name: (identifier) @variable.member)

(field_pattern
  name: (identifier) @variable.member)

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
  function: (identifier) @function.call)

(call_expression
  function: (generic_function
    function: (identifier) @function.call))

(call_expression
  function: (field_expression
    field: (identifier) @function.method.call))

(call_expression
  function: (optional_field_expression
    field: (identifier) @function.method.call))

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

(integer_literal) @number

(float_literal) @number.float

(negative_literal
  "-" @number)

(boolean_literal) @boolean

(none) @constant.builtin

[
  (char_literal)
  (byte_literal)
] @character

[
  (string_literal)
  (raw_string_literal)
] @string

(string_prefix) @string.special

(escape_sequence) @string.escape

(format_spec) @string.special

(wildcard_pattern) @character.special

; Comments

(line_comment) @comment

(doc_comment) @comment.documentation

(shebang) @keyword.directive

; Keywords

"fn" @keyword.function

[
  "struct"
  "enum"
  "interface"
  "type"
  "impl"
] @keyword.type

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
] @keyword.modifier

[
  "module"
  "import"
  "as"
] @keyword.import

[
  "if"
  "else"
  "match"
] @keyword.conditional

[
  "while"
  "for"
  "in"
  "loop"
  "parallel"
  "break"
  (continue_statement)
] @keyword.repeat

"return" @keyword.return

[
  "try"
  "fail"
  "checkout"
] @keyword.exception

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
