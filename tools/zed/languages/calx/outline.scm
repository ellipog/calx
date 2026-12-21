(doc_comment) @annotation

(function_item
  (visibility_modifier)? @context
  "fn" @context
  name: (_) @name) @item

(struct_item
  (visibility_modifier)? @context
  "struct" @context
  name: (_) @name) @item

(enum_item
  (visibility_modifier)? @context
  "enum" @context
  name: (_) @name) @item

(enum_variant
  name: (_) @name) @item

(interface_item
  (visibility_modifier)? @context
  "interface" @context
  name: (_) @name) @item

(impl_item
  "impl" @context
  interface: (_)? @name
  "for"? @context
  type: (_) @name) @item

(const_item
  (visibility_modifier)? @context
  "const" @context
  name: (_) @name) @item

(type_item
  (visibility_modifier)? @context
  "type" @context
  name: (_) @name) @item

(field_declaration
  name: (_) @name) @item
