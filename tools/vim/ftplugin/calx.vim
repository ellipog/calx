if exists('b:did_ftplugin')
  finish
endif
let b:did_ftplugin = 1

setlocal commentstring=//\ %s
setlocal comments=:///,://
setlocal formatoptions-=t formatoptions+=croqnlj
setlocal expandtab shiftwidth=4 softtabstop=4 tabstop=4
setlocal suffixesadd=.calx

command! -buffer -bar CalxFormat call calx#format()

let b:undo_ftplugin = 'setlocal commentstring< comments< formatoptions< expandtab< shiftwidth< softtabstop< tabstop< suffixesadd<'
      \ . ' | delcommand -buffer CalxFormat'

" Neovim highlights with tree-sitter when a calx parser is installed, and with syntax/calx.vim
" otherwise. Set g:calx_treesitter to 0 to keep the regular expressions.
if has('nvim') && get(g:, 'calx_treesitter', 1)
  lua pcall(vim.treesitter.start)
endif
