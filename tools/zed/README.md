# Calx for Zed

Highlighting, indentation, bracket matching, the outline and symbol search, and vim mode's text objects for Calx in [Zed](https://zed.dev), from the [tree-sitter grammar](../tree-sitter-calx/README.md).

## Install

In a checkout of this repo, run **zed: install dev extension** from Zed's command palette and pick this folder. Zed builds the grammar at the commit `extension.toml` names.

## Formatting

An extension can't set a formatter, so add `calx fmt` to Zed's settings:

```json
"languages": {
  "Calx": {
    "formatter": {
      "external": { "command": "calx", "arguments": ["fmt", "--stdin", "{buffer_path}"] }
    }
  }
}
```

Zed formats on save by default. A file with errors is left as it is.

## Queries

`languages/calx/highlights.scm` is written by `tools/tree-sitter-calx/sync-queries.calx`, so edit `tools/tree-sitter-calx/queries/highlights.scm` instead. The other queries are Zed's own.
