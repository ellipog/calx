; Written by tools/tree-sitter-calx/sync-queries.calx from
; tools/tree-sitter-calx/queries/indents.scm. Edit that file, then run the script.
[
  (block)
  (declaration_list)
  (field_declaration_list)
  (ordered_field_declaration_list)
  (enum_variant_list)
  (match_block)
  (field_initializer_list)
  (arguments)
  (parameters)
  (array_expression)
  (tuple_expression)
  (parenthesized_expression)
  (import_list)
] @indent.begin

[
  "}"
  "]"
  ")"
] @indent.branch @indent.end

[
  (line_comment)
  (doc_comment)
  (raw_string_literal)
] @indent.auto
