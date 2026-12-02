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
