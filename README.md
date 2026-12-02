# xmem.dll replacement - scarlett-kit M1b (anonymous arena + heap windows)

For a box whose driver refuses a host-pointer import of MEM_MAPPED
(RADV 26.2.7 + vkd3d-proton cae8353ed, RX 6800 XT). Design and evidence: DESIGN.md; the raw probe logs are kept with the review record.
Exports XMem* (12, spelling exactly as in the title's import table). Kit exports: xmem_kit_alias_flush, xmem_kit_arena_base,
xmem_kit_arena_size, xmem_kit_budget_interval, xmem_kit_is_physical_address, xmem_kit_page_of_address, xmem_kit_page_size,
xmem_kit_resolve, xmem_kit_span_of, xmem_kit_stats, xmem_kit_window_adopt,
xmem_kit_window_adopt_stats, xmem_kit_window_adopted_count, xmem_kit_window_release, xmem_kit_window_release_watch.

## Build and test

Requirements: x86_64-w64-mingw32-gcc and binutils (objdump, objcopy), coreutils (sha256sum), file, bc, and wine or
wine64 for the host test. On Debian or Ubuntu:

    sudo apt-get install -y gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64 file bc wine wine64

From a fresh clone:

    git clone https://github.com/tickernelz/scarlett-xmem.git
    cd scarlett-xmem
    bash build.sh
    bash test.sh

build.sh writes xmem.dll (the source of record for overlay/m0 via launcher/scarlett.sh), libxmem_kit.a,
exports.txt, objdump-p.txt, xmem.text, and the sha256 of both. Two builds in a row give the same sha256.
The export name table must be alphabetical (GetProcAddress in Wine does a binary search): declare the kit exports in that order.
test.sh creates a Wine prefix under ./.test-prefix (gitignored), boots it on the first run, and runs test/xmem_kit_test.exe;
set XMEM_TEST_PREFIX=<dir> to use another prefix. Exit code 0 with `RESULT: ALL PASSED (85 checks)` is a pass.

The CPU test covers, in the default run of 85 checks: the low reservation and placeholder behaviour below 4 GiB, window
activation with Base == AllocationBase in one MEM_COMMIT PAGE_READWRITE region, pfn-token allocation, map, unmap and remap
with the page contents following the pfn, scatter mapping, the default alias refusal, adopt, release and re-adopt including
the table-full negative control and growth past eight slots, the release watcher, stats and copy counters, and the budget
guard (off case in-process, then over-budget, under-budget and alternating child processes; only the violating child exits 77,
with exactly one line). XMEM_KIT_ALIAS=mirror or eager adds the mirror checks (89 checks; 105 with XMEM_KIT_BENCH_PAGES=6720 and
XMEM_KIT_ARENA_MB=1536); adaptive adds three window scenarios (181 checks).

CI runs `tools/check-file-size.sh`: a tracked file above 2000 lines fails unless it is listed in `.filesize-allow`, and a
file above the 1000-line target warns. CI also runs `tools/check-comments.py`, which fails on a block of three or more comment lines, a docstring over two lines or a comment-heavy file, and its controls in `tools/test_check_comments.py`. Source layout: DESIGN.md section 16.

## Arena

Two virtual reservations (PAGE_NOACCESS placeholders, one AllocationBase each), created at init:
- Low reservation: below 4 GiB (HighestEndingAddress 0xFFFFFFFF), the size of the largest free run there
  (measured in the Wine process: 2046 MiB at 0x7ffe0000; printed as "low4g free <address> <size>" + "reserve low").
  xmem_kit_arena_base()/arena_size() report this reservation (the valid address range for D3D12ConfigureVirtualMemoryX),
  whether its window is committed or not.
- Big reservation: 24 GiB at a free location (XMEM_KIT_RESERVE_MB), for the game's 24 GiB mappable reservation.
XMEM_KIT_LOW_MB / XMEM_KIT_RESERVE_MB change the sizes (rounded down to 2 MiB). Measured heap limit 4096 MiB:
vkd3d-proton rejects "4294967296 exceeds maxMemoryAllocationSize of 4294967292" and then falls back silently
(evidence/V2-4096-p1.txt).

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
own index (the log says `adopted` or `adopted part`). Re-adopting the same `allocation_base` returns TRUE (idempotent, logged as
`adopt: already adopted`).

Capacity comes from measured demand, not a guessed constant. The table starts at 8 slots (the widest count of outside-arena regions in
the M0 run logs is 7), doubles on demand up to `KIT_ADOPTED_LIMIT = 64`, and logs every growth (`window adopt table grew slots=N
live=M`). `XMEM_KIT_ADOPT_CAP` pins the limit (host tests only). A live table at the limit returns FALSE plus
`window adopt refused (table full)` and an `adopt stats` line; records whose region was freed behind the kit's back are reaped first
(`window released stale`).

Release: the kit patches the title exe's import of `VirtualFree` once at init (logged as `virtual free hook patched=1`) and drops the
adopted slots after a successful free, `MEM_RELEASE` by allocation base and `MEM_DECOMMIT` by range, logging `window released base=
size=` and `adopt stats after release`. `xmem_kit_window_release(base, size)` does the same on demand (`size == 0` releases every slot
of that allocation base). `xmem_kit_window_release_watch(cb)` registers one `VOID WINAPI cb(UINT64 base, UINT64 size)` called once per
released window after the table lock is dropped; `d3d12_xs` uses it to release the heap it opened for that window. The callback must
not call back into xmem. `xmem_kit_window_adopt_stats(&live, &regions, &windows, &released)` returns the counters.

An adopted `KIT_WINDOW`: `Base == AllocationBase`, `Size == region_size` (or the slice size), `Index == KIT_ROOTS + slot` (one index contract;
`xmem_kit_window_at` and `xmem_kit_window_of` return the same `Index`, and the log `[xmem_kit] window adopted ... index=` prints it).
`xmem_kit_window_at/count/of` walk `g_root[]` first, then the adopted table, so existing users keep their behaviour.

Re-measured arena probe for the adopt sha (stage V3, 3 runs x 3 reps, `hashes-arena-final-162e868f.txt`, xmem `162e868f...3d2`): `aliased=3 refused=3 other=0 exit=0` on every run, `match=pre=4 post=4` on 9/9 windows, `control=pass` 9/9, dual-VA `refused` 9/9 - **identical line for line to reference `e31195f0` (`hashes-arena-final.txt`)**. Adopt does not change the arena probe result.

Limits that are not xmem's: the `OpenExistingHeapFromAddress` heap in vkd3d-proton for an adopted window has `type=4 (CUSTOM) flags=0xe1`
= cross-adapter -> the resource must carry `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER`, and **only buffers are accepted** (a 2D texture gets
`E_INVALIDARG` at every offset/format/layout; measured `kit/graphics/build/evidence-m2c/heap-probe-e14s3/`). The GPU reading an adopted window is proven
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

Mapping an already-mapped pfn to a second VA (the GDK allows it, xmemmapphysicalpages.md:40) is refused by default
(NULL/FALSE + ERROR_NOT_SUPPORTED + AliasRefused + `[xmem_kit] map refused`): only a section can alias, and a section is
Substituted on this box (T2/T3). With XMEM_KIT_ALIAS=mirror the second VA is served as a mirror instead: the page is
armed PAGE_NOACCESS and copied from the canonical page on the first read or write fault (lazy per-page fill; one
64 KiB copy per touched page), one write-watch fault per written page after that, a write-back at unmap, and
xmem_kit_alias_flush() for callers that must publish before a submission. A lazy page is never written back: the
canonical page is still the source. XMEM_KIT_ALIAS=eager keeps the old whole-copy-at-map behaviour for measurement.
XMEM_KIT_ALIAS=adaptive starts every window lazy and switches one window to eager for its next maps when at least 80%
of its retired lazy pages had been filled (samples of 1,024 pages or more), then re-probes after 65,536 eager
retirements; a switch never touches slots that are already mapped (DESIGN.md section 12).
A remap of a pfn onto its own VA is free (IdentityMaps).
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

Diagnostic counters for M0: Maps, Fills, Unmaps, AliasRefused, OutsideArena, PagesFromReserve, PagesFromPool,
WindowsActivated, IdentityMaps, AliasMirrors, AliasSyncs, AliasLazyArms, AliasLazyFaults. AliasLazyArms counts mirror
pages armed without a copy, AliasLazyFaults the pages filled on the first fault; xmem_kit_copy_bytes(&u64) reports the
64 KiB copies done so far. XMEM_KIT_TRACE=1 enables the reservation-selection debug line.

V2 probe result (3 runs, xmem.dll a1eba7e8): v2_base Aliased 9/9 control pass; v2_identity.1 Aliased 3/3;
Q4 1 GiB Aliased 9/9; dual-VA refused err 50 9/9; stderr import-failure 0.

## Budget guard

`xmem_kit_budget_interval(copied_bytes, frames)` decides one memstats interval against the per-frame copy budget; d3d12_xs
calls it every memstats interval with `copied_bytes` = xmem copy bytes + ext copy bytes and `frames` = frames presented in
that interval. Default off. `XMEM_KIT_BUDGET_MB=338` arms it (0 or unset keeps it off); `XMEM_KIT_BUDGET_INTERVALS=N`
(default 3, range 1..1000) is how many consecutive intervals must exceed the budget. `per_frame = copied_bytes / frames`;
an interval with `frames == 0` compares `copied_bytes` itself, so a copy burst that presents no frame still counts. Any
interval under the budget resets the streak. On the trip it writes exactly one line
`scarlett-kit xmem: budget: EXCEEDED copied_per_frame=<bytes> limit=<bytes> intervals=<N>` to stderr (fallback:
OutputDebugString) and terminates the process with exit code 77, which the launcher records as `exit=77`. Arming the
budget without SK_MEMSTATS still counts ext copies (d3d12_xs only suppresses the memstats line).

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
