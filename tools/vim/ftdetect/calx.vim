autocmd BufNewFile,BufRead *.calx setfiletype calx
autocmd BufNewFile,BufRead * if !did_filetype() && getline(1) =~# '^#!.*\<calx\>' | setfiletype calx | endif
