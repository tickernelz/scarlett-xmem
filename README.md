# xmem.dll replacement - scarlett-kit M1b (anonymous arena + heap windows)

For a box whose driver refuses a host-pointer import of MEM_MAPPED
(RADV 26.2.7 + vkd3d-proton cae8353ed, RX 6800 XT). Design and evidence: DESIGN.md; the raw probe logs are kept with the review record.
Exports XMem* (12, spelling exactly as in the title's import table). Kit exports: xmem_kit_arena_base, xmem_kit_arena_size,
xmem_kit_is_physical_address, xmem_kit_page_of_address, xmem_kit_page_size, xmem_kit_resolve, xmem_kit_stats.

## Build and test

    heavy --kind build --label run<N>-xmem-build -- bash build.sh
    bash test.sh

build.sh writes xmem.dll (the source of record for the launcher's overlay), libxmem_kit.a,
exports.txt, objdump-p.txt, xmem.text, test/xmem_kit_test.exe, and the sha256 of the dll and the .text section.
Two builds in a row give the same sha256.
test.sh boots a wine prefix and runs test/xmem_kit_test.exe; it passes with exit 0 and `RESULT: ALL PASSED`.
The export name table must be alphabetical (GetProcAddress in Wine does a binary search): declare the kit exports in that order.
`.github/workflows/ci.yml` runs the two builds, the export order check and the host test on every push to main and every pull request.

## Arena

Two virtual reservations (PAGE_NOACCESS placeholders, one AllocationBase each), created at init:
- Low reservation: below 4 GiB (HighestEndingAddress 0xFFFFFFFF), the size of the largest free run there
  (measured in the Wine process: 2046 MiB at 0x7ffe0000; printed as "low4g free <address> <size>" + "reserve low").
  xmem_kit_arena_base()/arena_size() report this reservation (the valid address range for D3D12ConfigureVirtualMemoryX),
  whether its window is committed or not.
- Big reservation: 24 GiB at a free location (XMEM_KIT_RESERVE_MB), for the game's 24 GiB mappable reservation.
XMEM_KIT_LOW_MB / XMEM_KIT_RESERVE_MB change the sizes (rounded down to 2 MiB). Measured heap limit 4096 MiB:
vkd3d-proton rejects "4294967296 exceeds maxMemoryAllocationSize of 4294967292" and then falls back silently
(the probe log is kept with the review record).

## Windows

A window is a slice of a reservation (low: the whole reservation; big: 4094 MiB per window, <= maxMemoryAllocationSize).
A window is committed WHOLE when XMemMapPhysicalPages first touches it (VirtualAlloc2 MEM_COMMIT on the window;
every child placeholder inside it is released first) -> one MEM_PRIVATE PAGE_READWRITE region, Base == AllocationBase.
A commit at init is not allowed: the game places its real placeholder reservations AFTER the device is created, and on an
already-committed area it exits immediately (measured, M0 00:47:54). xmem_kit_window_of(address) is TRUE only for an active window.

Requests larger than the arena:
- XMemAllocatePhysicalPages(n) returns TRUE with the number of pages available (partial allocation, the XMem contract)
  or FALSE + ERROR_NOT_ENOUGH_MEMORY when 0 pages are available.
- An XMemVirtualAlloc(XMEM_MAPPABLE) that does not fit the arena is placed outside the arena as a real placeholder;
  XMemMapPhysicalPages on that address returns NULL + ERROR_NOT_SUPPORTED (the OutsideArena counter).
- No path reports success for work that did not happen.

### Adopted windows (a MEM_PRIVATE reservation owned by a game hook)

`xmem_kit_window_adopt(UINT64 allocation_base, UINT64 region_size) -> BOOL` registers a `MEM_PRIVATE` reservation that `d3d12_xs`
knows nothing about as an active window without changing a single byte inside it. Used by `d3d12_xs` when the `XMemAlloc` block
from the game's `__XMemAllocationHooks__` (2 MiB pages, AllocatorId D3D, GRAPHICS_WRITECOMBINE) lands outside the kit arena:
measured in run M0 `m0-run-e14s3`: `block=0xe1e0000`, `AllocationBase=0xe1d0000 RegionSize=0x4010000`, kit arena `0x7fff0000+0x7ff00000`.

Conditions the adopt checks: `VirtualQuery(allocation_base).AllocationBase == allocation_base`, `State == MEM_COMMIT`, `Type == MEM_PRIVATE`,
`region_size <= RegionSize`. Every refusal logs a `[xmem_kit] window adopt refused: <reason>` line with the xmem-side `VirtualQuery` values.

A region larger than `KIT_WINDOW_LIMIT` (4294967292, i.e. one heap) is adopted as several windows of at most that size, each with its
own index (`KIT_ADOPTED_MAX = 16` entries; the log says `adopted` or `adopted part`). Re-adopting the same `allocation_base`
returns TRUE (idempotent, logged as `adopt: already adopted`). A full table returns FALSE + `adopt refused (table full)`.
There is no release path: adopted entries stay active for the life of the process (the current user is the `m9-uma-v2` probe, design
`AD`, which frees its reservation at the end of every rep and relies on the idempotence when `VirtualAlloc` returns the same address).

An adopted `KIT_WINDOW`: `Base == AllocationBase`, `Size == region_size` (or the slice size), `Index == KIT_ROOTS + slot` (one index contract;
`xmem_kit_window_at` and `xmem_kit_window_of` return the same `Index`, and the log `[xmem_kit] window adopted ... index=` prints it).
`xmem_kit_window_at/count/of` walk `g_root[]` first, then the adopted table, so existing users keep their behaviour.

Re-measured arena probe for the adopt sha (stage V3, 3 runs x 3 reps; the `hashes-arena-final-162e868f.txt` log is kept with the review record; xmem `162e868f...3d2`): `aliased=3 refused=3 other=0 exit=0` on every run, `match=pre=4 post=4` on 9/9 windows, `control=pass` 9/9, dual-VA `refused` 9/9 - **identical line for line to reference `e31195f0` (`hashes-arena-final.txt`)**. Adopt does not change the arena probe result.

Limits that are not xmem's: the `OpenExistingHeapFromAddress` heap in vkd3d-proton for an adopted window has `type=4 (CUSTOM) flags=0xe1`
= cross-adapter -> the resource must carry `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER`, and **only buffers are accepted** (a 2D texture gets
`E_INVALIDARG` at every offset/format/layout; measured in the graphics module host-test log kept with the review record). The GPU reading an adopted window is proven
(`gpu_alias=1`, M0-UMA passes for window 2) - for buffers.

## MAPPABLE reservations outside the arena (measured, runs e14s6..e14s8)

The game reserves `XMemVirtualAlloc(NULL, 6538919936, MEM_64K_PAGES|MEM_RESERVE, 0x23)` (6.09 GiB = exactly 99,776 pages of 64 KiB, `MEM_MAPPABLE`)
then calls `XMemMapPhysicalPages(va, 99776)` with a token from `XMemAllocatePhysicalPages` (root 1). The kit used to answer
`map refused: reservation outside the reserve` because `kit_map_one` can only alias a slot inside the kit arena.

Wine 11.21 facts (host probe, no game): `MEM_REPLACE_PLACEHOLDER` **fails** on a placeholder produced by a split
(`VirtualAlloc2` -> `ERROR_INVALID_ADDRESS` 487, `VirtualAlloc` -> `ERROR_INVALID_PARAMETER` 87), while
`VirtualFree(mid, MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)` succeeds. What works: **release the whole placeholder ->
`VirtualAlloc2(RESERVE|COMMIT)` on the run range -> `VirtualAlloc2(RESERVE_PLACEHOLDER)` for head/tail** (0.1 ms);
writing 6.1 GiB (memset) = 3.7 s and is real private memory (~6 GB).

Implementation: `kit_map_run_outside(span, page, count, page_array)` - validate every pfn (none may be mapped already),
save the old VA contents into `Store`, `kit_commit_run_in_placeholder` (the pattern above, once per run), then `kit_fill_outside`
per page (copy `Store`/zero, `Home`/`MapCount`). Unmap outside the arena = `kit_store_page_outside` (contents -> `Store`, the VA stays
committed; the kit does not turn it back into a placeholder). Log lines `virtual map <va> <pages>` / `virtual map failed at page`.
Honest limit: `XMemMapPhysicalPagesScatter` outside the arena maps one page per step (correct, slow for a big run).

The first two M0 runs on this path (e14s7, e14s8, xmem `339aee28`/`d199b3a3`) stopped without `int3` and without a
`virtual map` line: the process was killed by SIGTERM (`exit=143`) from `heavy` default `--mem 8G --swap 0` (cgroup OOM) while the game
committed 6.1 GiB of private memory - not a shim failure. A run with `heavy --mem 14G` waits for the box (avail > 20 GB, at most 1 other job).

## Physical pages = tokens

A PFN is the global page number across both reservations (PfnBase of the reservation + slot + 1); Occupied = owned by the game.
A PFN from any reservation may be mapped to a VA of any reservation (the game allocates 32753 + 44113 pfn
without a reservation, then maps some of them onto GPU heap slices below 4 GiB).
XMemAllocatePhysicalPages(n) takes from the game's placeholder reservation (span InArena+Placeholder) when it fits,
then per page, then from free slots. XMemMapPhysicalPages(va, pfn) maps a pfn to any VA inside the
reservation (not identity): when the pfn was never mapped or was unmapped, its contents (64 KiB store) are copied
to the VA; Home[pfn] = VA; MapCount[pfn] = 1. A CPU write at the game VA is a write to the page of the window that
d3d12_xs opened as a heap -> the GPU reads it directly, no flush, no mirror.
XMemMapPhysicalPages(va, n, NULL) unmaps: the VA contents are saved into the pfn store, the slot returns to RESERVED.
xmem_kit_resolve(pfn) = Home[pfn] (NULL when not mapped).

Honestly refused (NULL/FALSE + ERROR_NOT_SUPPORTED + counter + one debug line `[xmem_kit] map refused`):
- AliasRefused: mapping an already-mapped pfn to a second VA. Only possible through a section, which is
  Substituted on this box (T2/T3). There is no mirror + flush: a flush with no caller = silently stale data. Measured 9/9
  "refused err 50" in the V2 probe (not skipped).
- RelabelRefused: mapping a not-yet-mapped pfn to a slot that is not its home. The game computes a resource's GPU address
  from the PFN; moving a pfn's home makes the resource read another page silently.

XMemAllocatePhysicalPages(n) takes all n pages from one reservation when they fit (a reservation that never supplied
goes first), then per page, then from the free pool. A reservation whose pfns were all freed becomes a candidate again
(EverSupplied stays, SuppliedPages is zeroed).

## What is not intercepted

The game calls kernel32!VirtualFree directly. On a reservation inside the arena that releases real arena memory
and leaves a hole (proven in the CPU test). xmem.dll detects it: xmem_kit_arena_size() returns the size of the still-intact
RW region from arena_base (0 when the base is gone) and prints one debug line. The heap that d3d12_xs opens covers only that region.

## xmem_kit_stats(KIT_STATS*)

Diagnostic counters for M0: Maps, IdentityMaps, Unmaps, RelabelRefused, AliasRefused, OutsideArena,
PagesFromReserve, PagesFromPool. XMEM_KIT_TRACE=1 enables the reservation-selection debug line.

V2 probe result (3 runs, xmem.dll a1eba7e8): v2_base Aliased 9/9 control pass; v2_identity.1 Aliased 3/3;
Q4 1 GiB Aliased 9/9; dual-VA refused err 50 9/9; stderr import-failure 0.

## Measurements (arena probe, M9 method, 3 runs; M0 runs)

- Latest probe (xmem.dll 928ec92f93931245, 3 runs x 3 reps): 32-bit reservation 9/9 below 4 GiB; window_of TRUE,
  Base == AllocationBase, RegionSize == Size 9/9; heap from window.Base + resource at the game VA offset, write through the
  game VA = Aliased 9/9, negative control pass 9/9; dual-VA refused err 50 9/9; stderr import-failure 0.
- M0 run 00:31:32 (build before the low reservation): M0-UMA gate passes; the blocker = the game's 196 MiB GPU heap reservation
  below 4 GiB (0x0D6E0000) mapped for 11361 pages -> "map refused: reservation outside the arena".
- M0 run 00:44:28 (arena_base = the active window): "D3D12ConfigureVirtualMemoryX: xmem arena is empty" -> int3 0x141E1CFE9.
  Because of that, arena_base/size now = the low reservation.
- M0 run 00:58:48 (xmem e31195f0, d3d12_xs 87847012): "map refused" GONE, 5/5 XMemMapPhysicalPages accepted,
  window 0 active (0x7fff0000, 2046 MiB). Next gate in d3d12_xs: "window heap 0: open hr=0 gpu_alias=0".
- Debug lines t0 (XMemVirtualAlloc) and m0/m1/m2 (MapPhysicalPages/Scatter/AllocatePhysicalPages) are always on:
  size, flags, result address, error. Details in DESIGN.md.
