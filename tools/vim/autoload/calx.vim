" Formats the buffer with `calx fmt`. A buffer with errors is left as it is, and the errors shown.
function! calx#format() abort
  let l:errors = tempname()
  let l:cmd = shellescape(get(g:, 'calx_command', 'calx')) . ' fmt --stdin ' . shellescape(expand('%')) . ' 2>' . shellescape(l:errors)
  let l:out = systemlist(l:cmd, getline(1, '$'))
  if v:shell_error != 0
    echohl ErrorMsg
    for l:line in filereadable(l:errors) ? readfile(l:errors) : l:out
      echomsg l:line
    endfor
    echohl None
    call delete(l:errors)
    return
  endif
  call delete(l:errors)
  if l:out ==# getline(1, '$')
    return
  endif
  let l:view = winsaveview()
  call setline(1, l:out)
  if line('$') > len(l:out)
    silent execute (len(l:out) + 1) . ',$delete _'
  endif
  call winrestview(l:view)
endfunction
