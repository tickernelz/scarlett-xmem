#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
CC=x86_64-w64-mingw32-gcc
CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -shared -static-libgcc -Wl,--enable-stdcall-fixup -Wl,-s -Wl,--no-insert-timestamp)
"$CC" "${CFLAGS[@]}" xmem_kit.c xmem_kit.def -o xmem.dll -lkernel32 -Wl,--out-implib,libxmem_kit.a
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -o test/xmem_kit_test.exe test/xmem_kit_test.c
x86_64-w64-mingw32-objdump -p xmem.dll > objdump-p.txt
sed -n '/Export Address Table -- Ordinal Base/,/^$/p;/\[Ordinal\/Name Pointer\] Table/,/^$/p' objdump-p.txt > exports.txt
grep "DLL Name" objdump-p.txt > imports.txt
file xmem.dll > file.txt
x86_64-w64-mingw32-objcopy -O binary --only-section=.text xmem.dll xmem.text
sha256sum xmem.dll xmem.text
