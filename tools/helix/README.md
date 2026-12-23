# Calx for Helix

Highlighting, indentation, text objects, formatting with `calx fmt`, and the [language server](../../docs/reference/editors.md#the-language-server) for Calx in [Helix](https://helix-editor.com) 25.07 or newer, from the [tree-sitter grammar](../tree-sitter-calx/README.md).

## Install

Helix's config folder is `~/.config/helix`, or `%AppData%\helix` on Windows.

1. Add the entries in [`languages.toml`](languages.toml) to the `languages.toml` in Helix's config folder.
2. Copy `queries/calx` to `runtime/queries/calx` in Helix's config folder.
3. Fetch and build the grammar:

   ```sh
   hx --grammar fetch
   hx --grammar build
   ```

`hx --health calx` checks each part. Calx files are formatted when they're saved; set `auto-format = false` to stop that.

## Queries

`queries/calx/highlights.scm` is written by `tools/tree-sitter-calx/sync-queries.calx`, so edit `tools/tree-sitter-calx/queries/highlights.scm` instead. The other queries are Helix's own.
