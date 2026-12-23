# Calx for VS Code

Support for the [Calx](https://calxlang.com) language:

- **Syntax highlighting** for `.calx` files, and for the ```` ```calx ```` blocks in Markdown, such as the examples in the Calx docs.
- **Errors as you type**, from the compiler. Notes, such as where something was first declared, show as related locations.
- **Completion**, with a name's import added when another module has it, hovers with a name's declaration and docs, and parameter hints.
- **Go to definition**, find references, rename, the outline, and symbol search.
- **Quick fixes**, such as importing an unknown name, and the types a `let` leaves out shown in place.
- **Formatting.** Format Document, and format on save with `"editor.formatOnSave": true`, run `calx fmt` on the file. A file with errors is left as it is.
- **Run File** (the play button in the editor's title bar, or **Calx: Run File** in the command palette) saves the file and runs `calx run` on it in a terminal panel.
- Comment toggling, bracket matching, auto-closing pairs, indentation, and `///` continuing on the next line of a doc comment.

## Installing

The extension isn't on the Marketplace yet. Package it from a checkout of the calx repo and install it:

```sh
calx run tools/vscode/package.calx -- --install
```

That writes `build/vscode/calx-<version>.vsix` and installs it with VS Code's `code` command. Reload VS Code's window afterwards. You can also install the `.vsix` from the Extensions view: **...** > **Install from VSIX...**.

## Finding the compiler

All but highlighting needs the `calx` compiler. The extension uses the first of these that exists:

1. The `calx.compilerPath` setting.
2. `build/compiler/<platform>/calx`, as compiler/README.md builds it, in a checkout of the calx repo that contains the file, or in a `calx` folder next to one of the folders the file is in. So files in the calx repo and in a calcite checkout beside it both find it.
3. The same path under `$CALX_HOME`.
4. `calx` on `PATH`.

If it can't run the compiler, it says so once and highlighting still works.

## Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `calx.compilerPath` | empty | The `calx` compiler to run |
| `calx.languageServer` | `true` | Use the compiler's language server. When off, files are only checked and formatted |
| `calx.checkOnType` | `true` | Check as you type. When off, files are checked when opened and saved |

## Tasks

Tasks of type `calx` run the compiler on a file, for `tasks.json`:

```json
{
  "label": "run hello",
  "type": "calx",
  "command": "run",
  "file": "tests/basics/hello.calx"
}
```

`command` is `check`, `build` or `run`, and `"release": true` adds `--release`.

## How it works

The grammars are TextMate grammars in `syntaxes/`. Everything the compiler knows comes from its [language server](../../docs/reference/editors.md#the-language-server), `calx lsp`: `client.js` runs it and exchanges messages with it, and `server.js` turns its answers into VS Code's. **Calx: Restart Language Server** starts it anew. For formatting, the extension pipes the editor's text to `calx fmt --stdin <path>` and replaces the text with what that prints.

With a compiler from before the language server, or with `calx.languageServer` off, the extension pipes the editor's text to `calx check --json --stdin <path>`, which prints each diagnostic as a line of JSON with editor positions ([the format](../../docs/reference/command.md#errors-for-editors)).

## Developing

```sh
cd tools/vscode
npm ci
npm test
```

The tests check the scopes the grammar gives a list of lines, tokenize every Calx example in the repo (the tests and the docs) to make sure none of it is marked invalid, and test the code that finds the compiler, reads its output and talks to its language server. CI runs them.

To try a change without packaging, open `tools/vscode` in VS Code and press F5, which starts a window with the extension loaded from this folder. The file icons come from `assets/logo` when packaging, so that window shows the default icon.
