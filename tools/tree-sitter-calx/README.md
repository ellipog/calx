# tree-sitter-calx

The [tree-sitter](https://tree-sitter.github.io) grammar for Calx. Zed, Neovim and Helix highlight Calx with it ([editor support](../../docs/reference/editors.md)). `src/` holds the parser tree-sitter generates from `grammar.js`, so an editor builds it with only a C compiler.

- `grammar.js`: the grammar, following `compiler/src/lexer.cpp` and `compiler/src/parser.cpp`.
- `src/scanner.c`: the tokens a regular expression can't say. A line break ends a statement only where one can end something, so a line that ends in an operator goes on. Strings and raw strings are lexed here, and a `<` right after a name starts generic arguments.
- `queries/`: highlights, folds and indents, in nvim-treesitter's capture names.
- `test/corpus/`: parse tests. `test/highlight/`: highlight tests.
- `check-corpus.calx`: parses every test and docs example in the repo, and reports each syntax error on a line the compiler accepts.
- `sync-queries.calx`: writes the copies of `queries/` that the Zed, Helix and Vim plugins load, with each editor's capture names.

## Changing it

Use tree-sitter CLI 0.26.9, which CI checks the generated files against. The parser is generated for ABI 14, which every editor's tree-sitter loads.

```sh
cd tools/tree-sitter-calx
tree-sitter generate --abi 14
tree-sitter test
calx check-corpus.calx
calx sync-queries.calx
```

`tree-sitter test --update` rewrites the corpus's expected trees, so read the diff before keeping it. After a change is merged, set the commit that `tools/zed/extension.toml` and `tools/helix/languages.toml` fetch the grammar from to the merged commit.
