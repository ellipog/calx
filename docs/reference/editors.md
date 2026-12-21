---
title: Editor support
description: Calx in VS Code, Zed, Neovim, Vim, Helix, Sublime Text, bat and JetBrains IDEs, and the pieces other editors can use.
---

# Editor support

| Editor | Highlighting | Errors as you type | Formatting | In |
| --- | --- | --- | --- | --- |
| VS Code | TextMate grammar | yes | yes | [`tools/vscode`](../../tools/vscode/README.md) |
| Zed | tree-sitter | no | through Zed's settings | [`tools/zed`](../../tools/zed/README.md) |
| Neovim | tree-sitter, or Vim's syntax file | no | `:CalxFormat` | [`tools/vim`](../../tools/vim/README.md) |
| Vim | syntax file | no | `:CalxFormat` | [`tools/vim`](../../tools/vim/README.md) |
| Helix | tree-sitter | no | yes | [`tools/helix`](../../tools/helix/README.md) |
| Sublime Text, bat | sublime-syntax | no | no | [`tools/sublime`](../../tools/sublime/README.md) |
| JetBrains IDEs | TextMate grammar | no | no | [`tools/vscode`](../../tools/vscode/README.md) |

All but bat and JetBrains IDEs also indent and toggle comments. Zed, Neovim and Helix use the tree-sitter grammar in [`tools/tree-sitter-calx`](../../tools/tree-sitter-calx/README.md), which also gives Zed and Helix text objects and Zed the outline.

## VS Code

The extension in [`tools/vscode`](../../tools/vscode/README.md) gives VS Code:

- Syntax highlighting for `.calx` files, scripts without the extension whose `#!` line runs `calx`, and ```` ```calx ```` blocks in Markdown, such as the examples in these docs.
- The compiler's errors as you type. A moment after each change, it runs `calx check` on the editor's text and underlines what it reports.
- **Format Document**, and format on save with `"editor.formatOnSave": true`, which run [`calx fmt`](command.md#formatting) on the editor's text. A file with errors is left as it is.
- **Calx: Run File**, the play button in the editor's title bar, which saves the file and runs `calx run` on it.
- Comment toggling, bracket matching and indentation, and `///` continuing on the next line of a doc comment.

Install it from a checkout of this repo, then reload VS Code's window:

```sh
calx run tools/vscode/package.calx -- --install
```

It finds the compiler built into `build/compiler/<platform>` when the file is in this repo or in a checkout next to it, such as calcite's. Elsewhere, set `calx.compilerPath`, or put `calx` on `PATH`. The [extension's README](../../tools/vscode/README.md) has the details and its settings.

## Zed

The extension in [`tools/zed`](../../tools/zed/README.md) installs with **zed: install dev extension** from a checkout. Zed builds the grammar itself. To format with `calx fmt`, add it to Zed's settings:

```json
"languages": {
  "Calx": {
    "formatter": {
      "external": { "command": "calx", "arguments": ["fmt", "--stdin", "{buffer_path}"] }
    }
  }
}
```

## Neovim and Vim

[`tools/vim`](../../tools/vim/README.md) is a plugin for both:

```vim
Plug 'ellipog/calx', { 'rtp': 'tools/vim' }
```

Vim highlights with its syntax file. Neovim highlights with the tree-sitter grammar once its parser is built, with a C compiler or through nvim-treesitter, as the [plugin's README](../../tools/vim/README.md) shows. `:CalxFormat` formats the buffer with `calx fmt`.

## Helix

[`tools/helix`](../../tools/helix/README.md) has the entries for Helix's `languages.toml` and the queries to copy to its runtime folder. Then `hx --grammar fetch` and `hx --grammar build` build the grammar. Helix formats Calx files with `calx fmt` when they're saved. It needs Helix 25.07 or newer.

## Sublime Text and bat

[`tools/sublime`](../../tools/sublime/README.md) is a package for Sublime Text 4: copy it into Sublime's `Packages` folder as `Calx`. Its `Calx.sublime-syntax` also highlights Calx in `bat`, which reads Sublime syntaxes from its config folder:

```sh
mkdir -p "$(bat --config-dir)/syntaxes"
cp tools/sublime/Calx.sublime-syntax "$(bat --config-dir)/syntaxes/"
bat cache --build
```

## JetBrains IDEs

IntelliJ IDEA, CLion and JetBrains' other IDEs highlight Calx with the VS Code extension's grammar. In **Settings > Editor > TextMate Bundles**, add the `tools/vscode` folder of a checkout.

## Other editors

These pieces aren't tied to one editor:

- **The TextMate grammar**, [`calx.tmLanguage.json`](../../tools/vscode/syntaxes/calx.tmLanguage.json), for editors that read TextMate grammars. Its scopes follow the usual names, such as `keyword.control`, `storage.type` and `entity.name.function`, so themes color it without changes.
- **The tree-sitter grammar**, [`tools/tree-sitter-calx`](../../tools/tree-sitter-calx/README.md), with its highlight, fold and indent queries in nvim-treesitter's capture names. Its `src/` has the generated parser, so it builds with only a C compiler.
- **Errors for editors.** `calx check --json --stdin path` reads the text from standard input and prints each error as a line of JSON, with positions counted the way editors count them ([the format](command.md#errors-for-editors)). An editor plugin can run it on each change.
- **Formatting.** `calx fmt --stdin path` reads the text from standard input and prints it [formatted](command.md#formatting). When the text has errors, it prints them on standard error instead and exits with status 1.

The language server planned for Phase 9 will add errors as you type, completion, go to definition and hover docs to every editor that speaks the Language Server Protocol, and replace the VS Code extension's own checking.
