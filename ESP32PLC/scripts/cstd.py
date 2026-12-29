Import("env")

# GCC 15 compiles C as C23 by default, where bool/true/false are keywords.
# ricmoo QRCode 0.0.1 (no newer release) typedefs bool and defines true/false
# in qrcode.h, which fails under C23. Compile C files (only) as GNU C17.
# Applied to the global env before library builders are created, so it
# reaches the libraries too.
env.Append(CFLAGS=["-std=gnu17"])
