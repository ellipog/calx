# Calx for Vim and Neovim

This folder is a plugin for Vim and Neovim. It gives Calx:

- Filetype detection, for `.calx` files and scripts whose `#!` line runs `calx`.
- Highlighting. Neovim uses the [tree-sitter grammar](../tree-sitter-calx/README.md) once its parser is installed, and `syntax/calx.vim` until then, as Vim does.
- Indentation in the layout `calx fmt` writes, and comments that `gc` and `gq` know, `///` included.
- The [language server](../../docs/reference/editors.md#the-language-server) in Neovim 0.11 or newer: errors as you type, completion, hovers, go to definition, rename and quick fixes. Start it with `vim.lsp.enable('calx')` in `init.lua`.
- `:CalxFormat`, which runs `calx fmt` on the buffer. A buffer with errors is left as it is, and the errors shown. Set `g:calx_command` if `calx` isn't on `PATH`; the language server uses it too.

## Install

With [vim-plug](https://github.com/junegunn/vim-plug):

```vim
Plug 'ellipog/calx', { 'rtp': 'tools/vim' }
```

With [lazy.nvim](https://github.com/folke/lazy.nvim):

```lua
{ 'ellipog/calx', config = function(plugin) vim.opt.rtp:append(plugin.dir .. '/tools/vim') end }
```

Or from a checkout, in your vimrc:

```vim
set runtimepath+=~/src/calx/tools/vim
```

To format on save:

```vim
autocmd BufWritePre *.calx CalxFormat
```

## The parser for Neovim

The plugin has the queries. The parser is built with a C compiler into a `parser` folder on Neovim's runtimepath. From a checkout:

```sh
mkdir -p ~/.local/share/nvim/site/parser
cc -shared -fPIC -O2 -I tools/tree-sitter-calx/src tools/tree-sitter-calx/src/parser.c \
    tools/tree-sitter-calx/src/scanner.c -o ~/.local/share/nvim/site/parser/calx.so
```

On Windows it's `calx.dll`, in `~\AppData\Local\nvim-data\site\parser`.

Or [nvim-treesitter](https://github.com/nvim-treesitter/nvim-treesitter)'s `main` branch builds it, and `:TSUpdate` keeps it current:

```lua
vim.api.nvim_create_autocmd('User', {
  pattern = 'TSUpdate',
  callback = function()
    require('nvim-treesitter.parsers').calx = {
      install_info = { url = 'https://github.com/ellipog/calx', location = 'tools/tree-sitter-calx' },
    }
  end,
})
```

Then run `:TSInstall calx`. Set `g:calx_treesitter = 0` to highlight with `syntax/calx.vim` even when the parser is there.

`queries/calx` is written by `tools/tree-sitter-calx/sync-queries.calx`, so edit `tools/tree-sitter-calx/queries` instead.
