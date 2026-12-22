# Calx for Sublime Text and bat

`Calx.sublime-syntax` highlights Calx in [Sublime Text](https://www.sublimetext.com) 4 and in [bat](https://github.com/sharkdp/bat). It gives the same scopes as the [VS Code grammar](../vscode/syntaxes/calx.tmLanguage.json), so themes color both alike. The two `.tmPreferences` files give Sublime Text comment toggling and indentation.

## Sublime Text

Copy this folder into Sublime's `Packages` folder (**Preferences > Browse Packages...**) as `Calx`.

### The language server

With the [LSP](https://packagecontrol.io/packages/LSP) package installed, add `calx` to `LSP.sublime-settings` (**Preferences > Package Settings > LSP > Settings**) for errors as you type, completion, go to definition and [the rest](../../docs/reference/editors.md#the-language-server):

```json
{
  "clients": {
    "calx": { "enabled": true, "command": ["calx", "lsp"], "selector": "source.calx" }
  }
}
```

## bat

```sh
mkdir -p "$(bat --config-dir)/syntaxes"
cp Calx.sublime-syntax "$(bat --config-dir)/syntaxes/"
bat cache --build
```
