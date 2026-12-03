# Build and test

Requirements: `x86_64-w64-mingw32-gcc` and binutils (`objdump`, `objcopy`), coreutils (`sha256sum`), `file`, `bc`, and `wine` or `wine64` for the host test. On Debian or Ubuntu:

```sh
sudo apt-get install -y gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64 file bc wine wine64
```

From a fresh clone:

```sh
git clone https://github.com/tickernelz/scarlett-xmem.git
cd scarlett-xmem
bash build.sh
bash test.sh
```

`build.sh` writes `xmem.dll` (the source of record for the overlay), `libxmem_kit.a`, `exports.txt`, `objdump-p.txt`, `xmem.text`, and the sha256 of both. Two builds in a row give the same sha256. The export name table must be alphabetical, because `GetProcAddress` in Wine does a binary search; declare the kit exports in that order.

`test.sh` creates a Wine prefix under `./.test-prefix` (gitignored), boots it on the first run, and runs `test/xmem_kit_test.exe`; set `XMEM_TEST_PREFIX=<dir>` to use another prefix. Exit code 0 with `RESULT: ALL PASSED (116 checks)` is a pass.

The default run of 116 checks covers: the low reservation and placeholder behaviour below 4 GiB, window activation with `Base == AllocationBase` in one `MEM_COMMIT PAGE_READWRITE` region, pfn-token allocation, map, unmap and remap with the page contents following the pfn, scatter mapping, the default alias refusal, adopt, release and re-adopt including the table-full negative control and growth past eight slots, the release watcher, the page token of a mapped address (own slot and a token from another slot swapped in, plus the unmapped slot) and its round trip through `xmem_kit_resolve`, stats and copy counters, and the budget guard: the off case in-process, then over-budget, under-budget and alternating child processes, where only the violating child exits 77, with exactly one line. `XMEM_KIT_ALIAS=mirror` or `eager` adds the mirror checks, including the alias slot's own token and its resolve to the canonical VA, and ReadFile into mirror pages after a refused VirtualProtect and across a window boundary (157 checks; 173 with `XMEM_KIT_BENCH_PAGES=6720` and `XMEM_KIT_ARENA_MB=1536`); `adaptive` runs its three window scenarios on top of the mirror set (249 checks).

CI runs `tools/check-file-size.sh`: a tracked file above 2000 lines fails unless it is listed in `.filesize-allow`, and a file above the 1000-line target warns. CI also runs `tools/check-comments.py`, which fails on a block of three or more comment lines, a docstring over two lines or a comment-heavy file, and its controls in `tools/test_check_comments.py`. The source layout is in DESIGN.md section 16.
