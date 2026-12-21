" Calx syntax for Vim, and for Neovim without the tree-sitter parser.

if exists('b:current_syntax')
  finish
endif

syntax case match
" A raw string can run for hundreds of lines, so the state at a line is only known from the top.
syntax sync fromstart

" Names. Of two matches at one place the later wins, and a keyword wins over both.
syntax match calxUserType '\<\u\w*\>'
syntax match calxConstantName '\<_*\u[A-Z0-9_]*[A-Z0-9]\>'
syntax match calxCall '\<[a-z_]\w*\ze\s*('
syntax match calxAttribute '@\h\w*\(\.\h\w*\)*'

syntax keyword calxConditional if else match
syntax keyword calxRepeat while for in loop break continue parallel
syntax keyword calxReturn return
syntax keyword calxException try fail checkout
syntax keyword calxKeyword let var const
syntax keyword calxInclude module import as
syntax keyword calxModifier pub mut own dyn unsafe extern
syntax keyword calxOperatorWord and or not
syntax keyword calxBoolean true false
syntax keyword calxNone none
syntax keyword calxSelf self Self
syntax keyword calxType bool char rune str never f32 f64 i8 i16 i32 i64 isize u8 u16 u32 u64 usize
syntax keyword calxBuiltin print println eprint eprintln panic assert some ok err
syntax keyword calxFn fn nextgroup=calxFunctionName skipwhite
syntax keyword calxTypeKeyword struct enum interface type impl nextgroup=calxTypeName skipwhite
syntax match calxFunctionName '\h\w*' contained
syntax match calxTypeName '\h\w*' contained

" Numbers. A suffix such as `u8` or `f32` names the type, and a fraction needs a digit after the
" dot, so `0..3` is a range.
syntax match calxNumber '\<\d[0-9_]*\(\a\w*\)\=\>'
syntax match calxNumber '\<0[xX][0-9A-Fa-f_]\+\w*\>'
syntax match calxNumber '\<0[oO][0-7_]\+\w*\>'
syntax match calxNumber '\<0[bB][01_]\+\w*\>'
syntax match calxFloat '\<\d[0-9_]*\.\d[0-9_]*\([eE][+-]\=\d[0-9_]*\)\=\(\a\w*\)\=\>'
syntax match calxFloat '\<\d[0-9_]*[eE][+-]\=\d[0-9_]*\(\a\w*\)\=\>'

syntax match calxChar /'\([^'\\]\|\\\([ntr0\\"'{}]\|u{\x\{1,6}}\)\)'/
syntax match calxChar /\<b'\([^'\\]\|\\\([ntr0\\"'{}]\|x\x\x\)\)'/

" The code an interpolation holds.
syntax cluster calxCode contains=calxUserType,calxConstantName,calxCall,calxConditional,calxRepeat,calxReturn,calxException,calxKeyword,calxModifier,calxOperatorWord,calxBoolean,calxNone,calxSelf,calxType,calxBuiltin,calxNumber,calxFloat,calxChar,calxStringPrefix,calxString,calxRawString

" Strings. Each `{...}` interpolates, `\{` is a brace, and a string ends at its line's end.
syntax match calxStringPrefix '\<\h\w*\ze"'
syntax region calxString matchgroup=calxQuote start=+"+ end=+"+ end=+$+ contains=calxEscape,calxInterpolation
syntax match calxEscape /\\\([ntr0\\"'{}]\|u{\x\{1,6}}\)/ contained
syntax region calxInterpolation matchgroup=calxInterpolationDelimiter start=+{+ end=+}+ contained contains=@calxCode,calxFormatSpec,calxBraces
syntax region calxBraces start=+{+ end=+}+ contained transparent contains=@calxCode,calxBraces
syntax match calxFormatSpec /:[^}()"]*\ze}/ contained

" Raw strings: `#"..."#`, with more `#`s to hold `"#`. An interpolation takes as many `#`s
" before its `{` as the string has, so each count has its own regions. Code doesn't use more
" than three, and a string with more is highlighted without its interpolations.
syntax region calxRawString matchgroup=calxRawQuote start=+#"+ end=+"#\({\)\@!+ contains=calxRawInterpolation1
syntax region calxRawString matchgroup=calxRawQuote start=+##"+ end=+"##\({\)\@!+ contains=calxRawInterpolation2
syntax region calxRawString matchgroup=calxRawQuote start=+###"+ end=+"###\({\)\@!+ contains=calxRawInterpolation3
syntax region calxRawString matchgroup=calxRawQuote start=+\z(####\+\)"+ end=+"\z1\({\)\@!+
syntax region calxRawInterpolation1 matchgroup=calxInterpolationDelimiter start=+#{+ end=+}+ contained contains=@calxCode,calxFormatSpec,calxBraces
syntax region calxRawInterpolation2 matchgroup=calxInterpolationDelimiter start=+##{+ end=+}+ contained contains=@calxCode,calxFormatSpec,calxBraces
syntax region calxRawInterpolation3 matchgroup=calxInterpolationDelimiter start=+###{+ end=+}+ contained contains=@calxCode,calxFormatSpec,calxBraces

" Comments: `///` is a doc comment, and four or more slashes an ordinary one.
syntax keyword calxTodo TODO FIXME XXX NOTE contained
syntax match calxComment '//.*$' contains=calxTodo,@Spell
syntax match calxDocComment '///\([^/].*\)\=$' contains=calxTodo,@Spell
syntax match calxShebang '\%^#!.*$'

highlight default link calxUserType Type
highlight default link calxConstantName Constant
highlight default link calxCall Function
highlight default link calxAttribute PreProc
highlight default link calxConditional Conditional
highlight default link calxRepeat Repeat
highlight default link calxReturn Statement
highlight default link calxException Exception
highlight default link calxKeyword Keyword
highlight default link calxInclude Include
highlight default link calxModifier StorageClass
highlight default link calxOperatorWord Operator
highlight default link calxBoolean Boolean
highlight default link calxNone Constant
highlight default link calxSelf Special
highlight default link calxType Type
highlight default link calxBuiltin Function
highlight default link calxFn Keyword
highlight default link calxTypeKeyword Structure
highlight default link calxFunctionName Function
highlight default link calxTypeName Type
highlight default link calxNumber Number
highlight default link calxFloat Float
highlight default link calxChar Character
highlight default link calxStringPrefix Special
highlight default link calxString String
highlight default link calxRawString String
highlight default link calxQuote String
highlight default link calxRawQuote String
highlight default link calxEscape SpecialChar
highlight default link calxInterpolationDelimiter Delimiter
highlight default link calxFormatSpec SpecialChar
highlight default link calxTodo Todo
highlight default link calxComment Comment
highlight default link calxDocComment SpecialComment
highlight default link calxShebang PreProc

let b:current_syntax = 'calx'
