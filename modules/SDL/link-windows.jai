// Windows SDK system libraries needed by SDL2-static. A named constant is
// required: a bare "#library" line at top level is skipped by the parser, and
// "link_always" is what makes the link include the library even when no
// "#foreign" procedure names it.
sdl2_user32 :: #library,system,link_always "user32"; @native(external)
sdl2_gdi32 :: #library,system,link_always "gdi32"; @native(external)
sdl2_winmm :: #library,system,link_always "winmm"; @native(external)
sdl2_imm32 :: #library,system,link_always "imm32"; @native(external)
sdl2_ole32 :: #library,system,link_always "ole32"; @native(external)
sdl2_oleaut32 :: #library,system,link_always "oleaut32"; @native(external)
sdl2_version :: #library,system,link_always "version"; @native(external)
sdl2_uuid :: #library,system,link_always,no_dll "uuid"; @native(external)
sdl2_advapi32 :: #library,system,link_always "advapi32"; @native(external)
sdl2_setupapi :: #library,system,link_always "setupapi"; @native(external)
sdl2_shell32 :: #library,system,link_always "shell32"; @native(external)
sdl2_bcrypt :: #library,system,link_always "bcrypt"; @native(external)

sdl2_dinput8 :: #library,system,link_always "dinput8"; @native(external)
sdl2_kernel32 :: #library,system,link_always "kernel32"; @native(external)
