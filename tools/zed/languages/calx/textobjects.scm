(function_item
  body: (_
    "{"
    (_)* @function.inside
    "}")) @function.around

(closure_expression
  body: (_) @function.inside) @function.around

(struct_item
  body: (_
    "{"
    (_)* @class.inside
    "}")) @class.around

(enum_item
  body: (_
    "{"
    (_)* @class.inside
    "}")) @class.around

(interface_item
  body: (_
    "{"
    (_)* @class.inside
    "}")) @class.around

(impl_item
  body: (_
    "{"
    (_)* @class.inside
    "}")) @class.around

(line_comment)+ @comment.around

(doc_comment)+ @comment.around
