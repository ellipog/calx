-- `calx lsp`, for vim.lsp.enable('calx') in Neovim 0.11 or newer.
return {
  cmd = { vim.g.calx_command or 'calx', 'lsp' },
  filetypes = { 'calx' },
  root_markers = { 'calx.toml', '.git' },
}
