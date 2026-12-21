if exists('b:did_indent')
  finish
endif
let b:did_indent = 1

setlocal autoindent nolisp nosmartindent nocindent
setlocal indentexpr=GetCalxIndent(v:lnum)
setlocal indentkeys=0{,0},0),0],!^F,o,O,e

let b:undo_indent = 'setlocal autoindent< lisp< smartindent< cindent< indentexpr< indentkeys<'
      \ . ' | unlet! b:calx_scan b:calx_scan_tick'

if exists('*GetCalxIndent')
  finish
endif

" Indents as `calx fmt` lays code out: a block or bracket that ends a line opens a level, a
" statement that runs on past its line goes on one level in, and a line that starts with a
" closing bracket goes back out.

let s:any_close = '"#\+{\@!'

" When line `lnum` starts inside a raw string, whose lines keep the indent they have, a pattern
" for the quote and `#`s that end it. Otherwise ''.
function! s:RawClose(lnum) abort
  if exists('b:current_syntax')
    return synIDattr(synID(a:lnum, 1, 1), 'name') =~# '^calxRaw' ? s:any_close : ''
  endif
  if has('nvim')
    let l:in = luaeval('require("calx").in_raw_string(_A)', a:lnum - 1)
    if l:in isnot v:null
      return l:in ? s:any_close : ''
    endif
  endif
  return s:ScannedClose(a:lnum)
endfunction

function! s:InRawString(lnum) abort
  return s:RawClose(a:lnum) !=# ''
endfunction

" Without syntax highlighting or a tree-sitter parser, RawClose for each line comes from reading
" the buffer from the top, kept until the buffer changes.
function! s:ScannedClose(lnum) abort
  if get(b:, 'calx_scan_tick', -1) != b:changedtick
    let b:calx_scan_tick = b:changedtick
    let b:calx_scan = ['', '']
  endif
  let l:scan = b:calx_scan
  while len(l:scan) <= a:lnum
    let l:n = len(l:scan)
    call add(l:scan, s:Scan(getline(l:n - 1), l:scan[l:n - 1])[1])
  endwhile
  return l:scan[a:lnum]
endfunction

let s:char = '^''\(\\.[^'']*\|[^''\\]\)'''

" Where the raw string at `at` ends, past its closing quote, or -1 if it runs past the line, or `at`
" itself if no raw string starts there.
function! s:RawEnd(text, at) abort
  let l:hashes = matchstr(a:text, '^#\+\ze"', a:at)
  if l:hashes ==# ''
    return a:at
  endif
  return matchend(a:text, '"' . l:hashes . '{\@!', a:at + len(l:hashes) + 1)
endfunction

" Where the string whose text starts at `start` ends, past its closing quote, or -1 if it runs to
" the end of the line. Its `{...}` hold code, with strings and characters of their own.
function! s:StringEnd(text, start) abort
  let l:i = a:start
  let l:depth = 0
  while 1
    let l:at = match(a:text, l:depth == 0 ? '[\\"{]' : '[{}"''#]', l:i)
    if l:at < 0
      return -1
    endif
    let l:c = a:text[l:at]
    let l:i = l:at + 1
    if l:c ==# '\'
      let l:i += 1
    elseif l:c ==# '{'
      let l:depth += 1
    elseif l:c ==# '}'
      let l:depth -= 1
    elseif l:c ==# "'"
      let l:i = max([l:i, matchend(a:text, s:char, l:at)])
    elseif l:c ==# '#'
      let l:end = s:RawEnd(a:text, l:at)
      if l:end < 0
        return -1
      endif
      let l:i = max([l:i, l:end])
    elseif l:depth == 0
      return l:i
    else
      let l:i = s:StringEnd(a:text, l:i)
      if l:i < 0
        return -1
      endif
    endif
  endwhile
endfunction

" A line's code, with each string and character left as empty quotes, and without its comment
" or the text of a raw string it starts or ends in, and RawClose for the line after it. `close`
" is RawClose for this line.
function! s:Scan(text, close) abort
  let l:i = 0
  if a:close !=# ''
    let l:i = matchend(a:text, a:close)
    if l:i < 0
      return ['', a:close]
    endif
  endif
  let l:out = ''
  while 1
    let l:at = match(a:text, '[#"''/]', l:i)
    if l:at < 0
      return [l:out . strpart(a:text, l:i), '']
    endif
    let l:out .= strpart(a:text, l:i, l:at - l:i)
    let l:c = a:text[l:at]
    let l:i = l:at + 1
    if l:c ==# '/'
      if a:text[l:i] ==# '/'
        return [l:out, '']
      endif
      let l:out .= l:c
    elseif l:c ==# '#'
      let l:end = s:RawEnd(a:text, l:at)
      if l:end < 0
        return [l:out, '"' . matchstr(a:text, '^#\+', l:at) . '{\@!']
      endif
      let l:out .= l:end == l:at ? l:c : '""'
      let l:i = max([l:i, l:end])
    elseif l:c ==# "'"
      let l:end = matchend(a:text, s:char, l:at)
      let l:out .= l:end < 0 ? l:c : "''"
      let l:i = max([l:i, l:end])
    else
      let l:i = s:StringEnd(a:text, l:i)
      if l:i < 0
        return [l:out, '']
      endif
      let l:out .= '""'
    endif
  endwhile
endfunction

function! s:Code(lnum) abort
  return s:Scan(getline(a:lnum), s:RawClose(a:lnum))[0]
endfunction

" The brackets in the code that close ones from earlier lines, and those it leaves open.
function! s:Brackets(code) abort
  let l:closes = 0
  let l:opens = 0
  for l:c in split(substitute(a:code, '[^(){}[\]]', '', 'g'), '\zs')
    if l:c =~# '[({[]'
      let l:opens += 1
    elseif l:opens > 0
      let l:opens -= 1
    else
      let l:closes += 1
    endif
  endfor
  return [l:closes, l:opens]
endfunction

" Whether the statement on the line goes on to the next one, after a binary operator.
function! s:EndsInOperator(code) abort
  return a:code =~# '\(\s\(and\|or\|[-+*/%&|^<>]=\=\|==\|!=\|<<=\=\|>>=\=\|??\|=\|->\|=>\|\.\.=\=\)\)\s*$'
endfunction

function! s:Continues(code) abort
  return s:EndsInOperator(a:code) || (s:Brackets(a:code)[1] > 0 && a:code !~# '[{(\[]\s*$')
endfunction

" The first line of the statement that line `lnum` ends in. Brackets that start the line close
" ones whose lines it already lines up with, so only those after them send the search back.
function! s:StatementStart(lnum) abort
  let l:lnum = a:lnum
  let l:closed = s:Brackets(substitute(s:Code(l:lnum), '^\s*[)\]}]*', '', ''))[0]
  let l:limit = max([1, a:lnum - 500])
  while l:lnum > l:limit
    let l:prev = prevnonblank(l:lnum - 1)
    if l:prev == 0
      break
    endif
    let l:code = s:Code(l:prev)
    if l:closed == 0 && !s:InRawString(l:lnum) && !s:EndsInOperator(l:code)
      break
    endif
    let [l:closes, l:opens] = s:Brackets(l:code)
    let l:closed = max([0, l:closed - l:opens]) + l:closes
    let l:lnum = l:prev
  endwhile
  return l:lnum
endfunction

function! GetCalxIndent(lnum) abort
  if s:InRawString(a:lnum)
    return getline(a:lnum) =~# '\S' ? indent(a:lnum) : indent(prevnonblank(a:lnum - 1))
  endif
  let l:prev = prevnonblank(a:lnum - 1)
  if l:prev == 0
    return 0
  endif
  let l:code = s:Code(l:prev)
  let l:indent = indent(s:StatementStart(l:prev))
  if l:code =~# '[{(\[]\s*$' || s:Continues(l:code)
    let l:indent += shiftwidth()
  endif
  if getline(a:lnum) =~# '^\s*[})\]]'
    let l:indent -= shiftwidth()
  endif
  return max([0, l:indent])
endfunction
