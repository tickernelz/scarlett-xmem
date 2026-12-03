# Measurements

Every number here was measured on an AMD Radeon RX 6800 XT with RADV 26.2.7, vkd3d-proton `cae8353ed` and Wine. It is one machine and one card.

## Arena probe

Three runs of three reps per build. The probe opens a heap on a window base, places a resource at a game VA offset, writes through the game VA and checks that the GPU reads it, with a negative control.

- xmem.dll `928ec92f93931245`: 32-bit reservation 9/9 below 4 GiB; `window_of` TRUE, `Base == AllocationBase`, `RegionSize == Size` 9/9; heap from `window.Base` plus resource at the game VA offset, write through the game VA = Aliased 9/9, negative control pass 9/9; dual-VA refused err 50 9/9; stderr import-failure 0.

## Game runs that changed the design

- 2026-12-01 00:31:32, build before the low reservation (the xmem.dll sha was not recorded for this run; it predates the published history): the UMA gate passes; the blocker was the game's 196 MiB GPU heap reservation below 4 GiB (`0x0D6E0000`) mapped for 11361 pages, answered with `map refused: reservation outside the arena`.
- 2026-12-01 00:44:28, `arena_base` set to the active window (the xmem.dll sha was not recorded for this run; it predates the published history): `D3D12ConfigureVirtualMemoryX: xmem arena is empty`, then int3 at `0x141E1CFE9`. Because of that, `arena_base` and `arena_size` now report the low reservation.
- 2026-12-01 00:58:48, xmem.dll `e31195f0`, d3d12_xs `87847012`: `map refused` gone, 5/5 `XMemMapPhysicalPages` accepted, window 0 active (`0x7fff0000`, 2046 MiB). Next gate in `d3d12_xs`: `window heap 0: open hr=0 gpu_alias=0`.

The debug lines t0 (`XMemVirtualAlloc`) and m0/m1/m2 (`MapPhysicalPages`, `Scatter`, `AllocatePhysicalPages`) are always on: size, flags, result address, error. The design record with every run is DESIGN.md.

## Outside span page table

`test/xmem_bench.exe` reserves one-page spans, then a 32 GiB mappable span, takes 99,776 page tokens and times `XMemMapPhysicalPages(span, 99776, tokens)`. `XMEM_KIT_BENCH_SPANS` sets the span table size, `XMEM_KIT_LOW_MB` and `XMEM_KIT_RESERVE_MB` change the arena.

- Before the per-span index (`xmem.dll` `08472981`), `XMEM_KIT_BENCH_SPANS=4000 XMEM_KIT_LOW_MB=64 XMEM_KIT_RESERVE_MB=6656 wine test/xmem_bench.exe`: `pages=99776 spans=4001 ms=2719.5 / 2852.2 / 2654.8`.
- After (`xmem.dll` `71a3a035`), same command: `pages=99776 spans=4001 ms=2470.4 / 2756.5 / 3371.5`.
- The removed work, timed through `xmem_kit_span_of` on the same table: `199552 lookups spans=4001 ms=185.2 / 185.3 / 185.4`; the export also takes the lock, so that is an upper bound for the two lookups per page the map call no longer makes.
- Default arena, 33 spans, no `XMEM_KIT_*` set: before `pages=99776 spans=33 ms=14122.9 / 11295.7 / 11803.8`, after `ms=11354.2 / 12358.8 / 11216.6`.

The fresh map is dominated by committing the 6.09 GiB run and by the per-page store scan over both reservations, so the 199,552 span-table scans removed per call sit inside the run-to-run noise of the whole call; the third line measures exactly that work.

A span an outside `VirtualFree` freed, or an overlapping reservation replaced, now clears `Home` and `MapCount` for the pages it held and keeps their contents when the VA is still committed. `bash test.sh` (150 checks) and `XMEM_KIT_ALIAS=mirror bash test.sh` (195 checks) cover both; the same test binary against `2780269` fails at `span drop: the dropped span's token maps into another span` with error 50, and page faults in mirror mode.

