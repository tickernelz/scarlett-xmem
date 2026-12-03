#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
CC=x86_64-w64-mingw32-gcc
CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -shared -static-libgcc -Wl,--enable-stdcall-fixup -Wl,-s -Wl,--no-insert-timestamp)
"$CC" "${CFLAGS[@]}" xmem_arena.c xmem_pages.c xmem_alias.c xmem_adopt.c xmem_exports.c xmem_kit.def -o xmem.dll -lkernel32 -Wl,--out-implib,libxmem_kit.a
x86_64-w64-mingw32-objdump -p xmem.dll > objdump-p.txt
sed -n '/Export Address Table -- Ordinal Base/,/^$/p;/\[Ordinal\/Name Pointer\] Table/,/^$/p' objdump-p.txt > exports.txt
grep "DLL Name" objdump-p.txt > imports.txt
file xmem.dll > file.txt
x86_64-w64-mingw32-objcopy -O binary --only-section=.text xmem.dll xmem.text
"$CC" -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -static-libgcc -Wl,-s -Wl,--no-insert-timestamp test/xmem_kit_test.c -o test/xmem_kit_test.exe
"$CC" -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -static-libgcc -Wl,-s -Wl,--no-insert-timestamp test/xmem_bench.c -o test/xmem_bench.exe
sha256sum xmem.dll xmem.text
