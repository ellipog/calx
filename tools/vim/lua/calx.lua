local M = {}

-- Whether 0-based row `row` of the current buffer starts inside a raw string, by the tree-sitter
-- tree, or nil when the buffer has no calx parser.
function M.in_raw_string(row)
  local ok, parser = pcall(vim.treesitter.get_parser, 0, 'calx')
  if not ok or not parser then
    return nil
  end
  parser:parse()
  local node = vim.treesitter.get_node({ pos = { row, 0 }, ignore_injections = true })
  while node do
    if node:type() == 'raw_string_literal' then
      return node:start() < row
    end
    node = node:parent()
  end
  return false
end

return M
