---
title: Editor support
description: Calx in VS Code, Zed, Neovim, Vim, Helix, Sublime Text, bat and JetBrains IDEs, and the pieces other editors can use.
---

# Editor support

| Editor | Highlighting | Language server | Formatting | In |
| --- | --- | --- | --- | --- |
| VS Code | TextMate grammar | yes | yes | [`tools/vscode`](../../tools/vscode/README.md) |
| Zed | tree-sitter | no | through Zed's settings | [`tools/zed`](../../tools/zed/README.md) |
| Neovim | tree-sitter, or Vim's syntax file | yes | `:CalxFormat` | [`tools/vim`](../../tools/vim/README.md) |
| Vim | syntax file | no | `:CalxFormat` | [`tools/vim`](../../tools/vim/README.md) |
| Helix | tree-sitter | yes | yes | [`tools/helix`](../../tools/helix/README.md) |
| Sublime Text, bat | sublime-syntax | in Sublime, with its LSP package | with the LSP package | [`tools/sublime`](../../tools/sublime/README.md) |
| JetBrains IDEs | TextMate grammar | no | no | [`tools/vscode`](../../tools/vscode/README.md) |

The language server is [`calx lsp`](#the-language-server), part of the compiler, which gives an editor errors as you type, completion, go to definition and more.

All but bat and JetBrains IDEs also indent and toggle comments. Zed, Neovim and Helix use the tree-sitter grammar in [`tools/tree-sitter-calx`](../../tools/tree-sitter-calx/README.md), which also gives Zed and Helix text objects and Zed the outline.

## VS Code

The extension in [`tools/vscode`](../../tools/vscode/README.md) gives VS Code:

- Syntax highlighting for `.calx` files, scripts without the extension whose `#!` line runs `calx`, and ```` ```calx ```` blocks in Markdown, such as the examples in these docs.
- Everything the [language server](#the-language-server) does: errors as you type, completion, hovers, go to definition, rename, quick fixes and the rest.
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

Neovim 0.11 or newer starts the [language server](#the-language-server) with one line in `init.lua`:

```lua
vim.lsp.enable('calx')
```

## Helix

[`tools/helix`](../../tools/helix/README.md) has the entries for Helix's `languages.toml` and the queries to copy to its runtime folder. Then `hx --grammar fetch` and `hx --grammar build` build the grammar. Helix formats Calx files with `calx fmt` when they're saved, and starts the [language server](#the-language-server). It needs Helix 25.07 or newer.

## Sublime Text and bat

[`tools/sublime`](../../tools/sublime/README.md) is a package for Sublime Text 4: copy it into Sublime's `Packages` folder as `Calx`. Its `Calx.sublime-syntax` also highlights Calx in `bat`, which reads Sublime syntaxes from its config folder:

```sh
mkdir -p "$(bat --config-dir)/syntaxes"
cp tools/sublime/Calx.sublime-syntax "$(bat --config-dir)/syntaxes/"
bat cache --build
```

For the [language server](#the-language-server), install Sublime's **LSP** package and add `calx` to its settings, as the [package's README](../../tools/sublime/README.md) shows.

## JetBrains IDEs

IntelliJ IDEA, CLion and JetBrains' other IDEs highlight Calx with the VS Code extension's grammar. In **Settings > Editor > TextMate Bundles**, add the `tools/vscode` folder of a checkout.

## Other editors

These pieces aren't tied to one editor:

- **The language server**, [`calx lsp`](#the-language-server), for any editor that speaks the Language Server Protocol. It needs no options: start it, and talk to it over its standard input and output.
- **The TextMate grammar**, [`calx.tmLanguage.json`](../../tools/vscode/syntaxes/calx.tmLanguage.json), for editors that read TextMate grammars. Its scopes follow the usual names, such as `keyword.control`, `storage.type` and `entity.name.function`, so themes color it without changes.
- **The tree-sitter grammar**, [`tools/tree-sitter-calx`](../../tools/tree-sitter-calx/README.md), with its highlight, fold and indent queries in nvim-treesitter's capture names. Its `src/` has the generated parser, so it builds with only a C compiler.
- **Errors for editors.** `calx check --json --stdin path` reads the text from standard input and prints each error as a line of JSON, with positions counted the way editors count them ([the format](command.md#errors-for-editors)). An editor plugin can run it on each change.
- **Formatting.** `calx fmt --stdin path` reads the text from standard input and prints it [formatted](command.md#formatting). When the text has errors, it prints them on standard error instead and exits with status 1.

## The language server

`calx lsp` checks the files an editor has open with the compiler itself, unsaved changes included, and answers the editor's questions about them:

- **Errors as you type**, the ones `calx check` gives, with the places they're about. What's never read, such as an unused import, is faded.
- **Completion** of fields, methods, variants, types, names in scope, named arguments, the fields a literal still needs, modules in an `import`, and keywords. A name another module has comes with its import.
- **Hovers** with a name's declaration and its `///` comment, and **parameter hints** inside a call.
- **Go to definition**, into the standard library too, **find references**, and the other uses of the name at the cursor highlighted.
- **Rename**, in every file of the project that has the name. It checks each of them with the new name first, and refuses one that's taken or would mean something else. It also refuses while one of them has a syntax error, since the name could be in the part that can't be read.
- **Quick fixes**: import an unknown name, take out an unused import, `let` for a `var` that never changes, drop a `mut` that isn't needed, and `_name` for a value that isn't used.
- **Types shown in place** where a `let` or a closure's parameter leaves its type out.
- **The outline**, **symbol search**, and colors by what a name is rather than how it looks.
- **Formatting**, as `calx fmt` does it. A file with errors is left as it is.

It checks a file at a time, with what it imports. References and rename also look through the project's other files, open or not: those under the folder its modules start from and the editor's own folders, though not in folders called `build` or `node_modules` or that start with a `.`. Past 200 files with the name, or 20,000 files and folders, references gives what it found, and rename changes nothing.

An attribute that takes more than 10 seconds to run is stopped, with an error where it's used. An open file whose program has over 4 MB of source is checked again when a file it imports is saved, not at each pause in typing.
