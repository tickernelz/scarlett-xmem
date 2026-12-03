# Windows

A window is a slice of a reservation: the whole low reservation for a low-reservation window, at most 4094 MiB per window for the big reservation (`<= maxMemoryAllocationSize`).

A window is committed whole when `XMemMapPhysicalPages` first touches it: `VirtualAlloc2 MEM_COMMIT` on the window, after every child placeholder inside it is released. The result is one `MEM_PRIVATE PAGE_READWRITE` region with `Base == AllocationBase`.

A commit at init is not allowed. The game places its real placeholder reservations after the device is created, and on an already-committed area it exits immediately (measured on 2026-12-01 at 00:47:54; the xmem.dll sha was not recorded for this run; DESIGN.md section 6). `xmem_kit_window_of(address)` is TRUE only for an active window.

Requests larger than the arena:

- `XMemAllocatePhysicalPages(n)` returns TRUE with the number of pages available (partial allocation, the XMem contract), or FALSE plus `ERROR_NOT_ENOUGH_MEMORY` when 0 pages are available.
- An `XMemVirtualAlloc(XMEM_MAPPABLE)` that does not fit the arena is placed outside the arena as a real placeholder; `XMemMapPhysicalPages` on that address returns NULL plus `ERROR_NOT_SUPPORTED` (the `OutsideArena` counter).
- No path reports success for work that did not happen.

## Adopted windows

`xmem_kit_window_adopt(UINT64 allocation_base, UINT64 region_size) -> BOOL` registers a `MEM_PRIVATE` reservation that `d3d12_xs` knows nothing about as an active window, without changing a byte inside it. `d3d12_xs` uses it when the `XMemAlloc` block from the game's `__XMemAllocationHooks__` (2 MiB pages, `AllocatorId D3D`, `GRAPHICS_WRITECOMBINE`) lands outside the kit arena. Measured: `block=0xe1e0000`, `AllocationBase=0xe1d0000 RegionSize=0x4010000`, kit arena `0x7fff0000+0x7ff00000`.

Conditions the adopt checks: `VirtualQuery(allocation_base).AllocationBase == allocation_base`, `State == MEM_COMMIT`, `Type == MEM_PRIVATE`, `region_size <= RegionSize`. Every refusal logs `[xmem_kit] window adopt refused: <reason>` with the xmem-side `VirtualQuery` values.

A region larger than `KIT_WINDOW_LIMIT` (4294967292, one heap) is adopted as several windows of at most that size, each with its own index; the log says `adopted` or `adopted part`. Re-adopting the same `allocation_base` returns TRUE (idempotent, logged as `adopt: already adopted`).

Capacity comes from measured demand. The table starts at 8 slots, doubles on demand up to `KIT_ADOPTED_LIMIT = 1024`, and logs every growth (`window adopt table grew slots=N live=M`). `XMEM_KIT_ADOPT_CAP` pins the limit (host tests only). A live table at the limit returns FALSE plus `window adopt refused (table full)` and an `adopt stats` line; records whose region was freed behind the kit's back are reaped first (`window released stale`).

The limit is measured, not chosen. Three valid CERT runs at the old limit of 64 held exactly 64 live windows and dropped 304-315 later adopts (`adopt stats table full`, `run-20261204-012324/012630/013143.log`), and the game then stopped in its own crash handler. With `XMEM_KIT_ADOPT_CAP=1024` two valid CERT runs peaked at 256 live windows with zero refusals (`run-20261204-020004`, `020248`); 1024 keeps four times that measured peak. Every `adopt stats` line reports `calls`, `refused_full`, `release_calls`, `free_calls`, `free_release`, `free_decommit` and `free_nomatch` next to `live`/`peak`, and the line is repeated whenever live crosses a multiple of 64.

Re-adopting an allocation base whose window covers less than the requested extent drops the old parts and adopts the full extent (`adopt: extending a window that did not cover its allocation`), so a window first adopted from one committed region still covers the whole allocation once the game commits the rest. The dropped parts go through the release watcher in batches of 32 (`KIT_ADOPT_BATCH`), so `d3d12_xs` drops the heap it opened on the old base and withdraws the old VA-shift window; when the table cannot hold the extension the call returns FALSE and the old window is left intact.

Release: the kit patches the title exe's import of `VirtualFree` once at init (logged as `virtual free hook patched=1`) and drops the adopted slots after a successful free, `MEM_RELEASE` by allocation base and `MEM_DECOMMIT` by range, logging `window released base= size=` and `adopt stats after release`. `xmem_kit_window_release(base, size)` does the same on demand (`size == 0` releases every slot of that allocation base). `xmem_kit_window_release_watch(cb)` registers one `VOID WINAPI cb(UINT64 base, UINT64 size)` called once per released window after the table lock is dropped; `d3d12_xs` uses it to release the heap it opened for that window. The callback must not call back into xmem. `xmem_kit_window_adopt_stats(&live, &regions, &windows, &released)` returns the counters.

An adopted `KIT_WINDOW` has `Base == AllocationBase`, `Size == region_size` (or the slice size) and `Index == KIT_ROOTS + slot`: one index contract, so `xmem_kit_window_at` and `xmem_kit_window_of` return the same `Index`, and the log `[xmem_kit] window adopted ... index=` prints it. `xmem_kit_window_at/count/of` walk `g_root[]` first, then the adopted table, so existing users keep their behaviour.

Re-measured arena probe for the adopt build (three runs of three reps, xmem.dll `162e868f...3d2`): `aliased=3 refused=3 other=0 exit=0` on every run, `match=pre=4 post=4` on 9/9 windows, `control=pass` 9/9, dual-VA `refused` 9/9, identical line for line to the earlier reference (`e31195f0`). Adopt does not change the arena probe result.

Limits that are not xmem's: the `OpenExistingHeapFromAddress` heap in vkd3d-proton for an adopted window has `type=4 (CUSTOM) flags=0xe1`, which is cross-adapter, so the resource must carry `D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER`, and only buffers are accepted. A 2D texture gets `E_INVALIDARG` at every offset, format and layout (measured by the graphics heap probe, recorded with the graphics evidence). The GPU reading an adopted window is proven for buffers (`gpu_alias=1`; the UMA gate passes for window 2).
