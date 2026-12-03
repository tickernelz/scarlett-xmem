# Physical pages

A PFN is a page token, not a dense page number: it is `(PfnBase of the reservation + slot + 1) * 16`, because the console keeps one 21-bit field per page holding `pfn >> 4` (`text.asm` 0x141e6c35b) and hands that field back as the token. A token that is not a multiple of 16 is refused. `xmem_kit_page_of_address(va)` returns the token that the slot holding `va` has mapped, 0 when that slot holds no page, so `xmem_kit_resolve` takes it back to the VA the pfn is homed at whether or not the pfn belongs to that slot. For an alias mirror slot that is the canonical VA, not the alias: `resolve(page_of_address(alias))` returns the canonical page's address. Occupied means owned by the game. A PFN from any reservation may be mapped to a VA of any reservation: the game allocates 32753 + 44113 pfn without a reservation, then maps some of them onto GPU heap slices below 4 GiB.

`XMemAllocatePhysicalPages(n)` takes from the game's placeholder reservation (span `InArena+Placeholder`) when it fits, then per page, then from free slots. `XMemMapPhysicalPages(va, pfn)` maps a pfn to any VA inside the reservation, not identity: when the pfn was never mapped or was unmapped, its contents (a 64 KiB store) are copied to the VA, `Home[pfn] = VA`, `MapCount[pfn] = 1`. A CPU write at the game VA is a write to the page of the window that `d3d12_xs` opened as a heap, so the GPU reads it directly, with no flush and no mirror. `XMemMapPhysicalPages(va, n, NULL)` unmaps: the VA contents are saved into the pfn store and the slot returns to RESERVED. `xmem_kit_resolve(pfn) = Home[pfn]`, NULL when not mapped.

## Aliasing

Mapping an already-mapped pfn to a second VA is allowed by the GDK (`xmemmapphysicalpages.md:40`) but refused by default here: NULL/FALSE plus `ERROR_NOT_SUPPORTED` plus `AliasRefused` plus `[xmem_kit] map refused`. Only a section can alias, and a section is Substituted on this box.

With `XMEM_KIT_ALIAS=mirror` the second VA is served as a mirror instead: the page is armed `PAGE_NOACCESS` and copied from the canonical page on the first read or write fault (lazy per-page fill, one 64 KiB copy per touched page), then one write-watch fault per written page, a write-back at unmap, and `xmem_kit_alias_flush()` for callers that must publish before a submission. A lazy page is never written back: the canonical page is still the source. `XMEM_KIT_ALIAS=eager` keeps the whole-copy-at-map behaviour for measurement. `XMEM_KIT_ALIAS=adaptive` starts every window lazy and switches one window to eager for its next maps when at least 80% of its retired lazy pages had been filled (samples of 1,024 pages or more), then re-probes after 65,536 eager retirements; a switch never touches slots that are already mapped (DESIGN.md section 12).

A remap of a pfn onto its own VA is free (`IdentityMaps`).

`RelabelRefused`: mapping a not-yet-mapped pfn to a slot that is not its home. The game computes a resource's GPU address from the PFN, and moving a pfn's home makes the resource read another page silently.

`XMemAllocatePhysicalPages(n)` takes all n pages from one reservation when they fit (a reservation that never supplied goes first), then per page, then from the free pool. A reservation whose pfns were all freed becomes a candidate again (`EverSupplied` stays, `SuppliedPages` is zeroed).

## Mappable reservations outside the arena

The game reserves `XMemVirtualAlloc(NULL, 6538919936, MEM_64K_PAGES|MEM_RESERVE, 0x23)`, which is 6.09 GiB, exactly 99,776 pages of 64 KiB, with `MEM_MAPPABLE`, then calls `XMemMapPhysicalPages(va, 99776)` with a token from `XMemAllocatePhysicalPages` (root 1). The kit used to answer `map refused: reservation outside the reserve` because `kit_map_one` can only alias a slot inside the kit arena.

Wine 11.21 facts, host probe with no game: `MEM_REPLACE_PLACEHOLDER` fails on a placeholder produced by a split (`VirtualAlloc2` gives `ERROR_INVALID_ADDRESS` 487, `VirtualAlloc` gives `ERROR_INVALID_PARAMETER` 87), while `VirtualFree(mid, MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)` succeeds. What works: release the whole placeholder, then `VirtualAlloc2(RESERVE|COMMIT)` on the run range, then `VirtualAlloc2(RESERVE_PLACEHOLDER)` for head and tail in 0.1 ms. Writing 6.1 GiB (memset) takes 3.7 s and is real private memory (~6 GB).

Implementation: `kit_map_run_outside(span, page, count, page_array)` validates every pfn (none may be mapped already), saves the old VA contents into `Store`, runs `kit_commit_run_in_placeholder` once per run, then `kit_fill_outside` per page (copy `Store` or zero, `Home`, `MapCount`). Unmap outside the arena is `kit_store_page_outside`: contents go to `Store` and the VA stays committed, because the kit does not turn it back into a placeholder. Log lines are `virtual map <va> <pages>` and `virtual map failed at page`. Honest limit: `XMemMapPhysicalPagesScatter` outside the arena maps one page per step, so it is correct but slow for a big run.

The first two measured runs on this path (xmem `339aee28` / `d199b3a3`) stopped without `int3` and without a `virtual map` line: the process was killed by SIGTERM (`exit=143`), the `heavy` default `--mem 8G --swap 0` cgroup OOM, while the game committed 6.1 GiB of private memory. Not a shim failure. A run with `--mem 14G` waits for the box (avail > 20 GB, at most one other job).

## Physical XMemAlloc

The game's audio init calls `XMemAlloc(size, 0xF0814000)` for a 384 KiB pool buffer and for a 10 MiB or 30 MiB pool. Decoded with `XALLOC_ATTRIBUTES`, `0xF0814000` is object type 0, 64 KiB page size, allocator id 129 (Audio), 64 KiB alignment, memory type 7 (PHYSICAL_CACHEABLE). `XMemAlloc` dispatches through the title's `__XMemAllocationHooks__` to `XMemAllocDefault`, which used to refuse physical memory types (7..9) with `ERROR_NOT_SUPPORTED`; the returned NULL made the audio init function return false, and the game stopped at its breakpoint check.

`XMemAllocDefault` now serves physical memory types from the arena. `kit_phys_alloc` finds a run of free 64 KiB slots, at the requested alignment, inside a window that is already active (big root first, then low root), takes the same number of physical pages from the free pool, and maps them into the run. The returned VA is real committed arena memory: CPU writes through it are visible to the GPU through the window heap, and the pages are counted in `GameAllocatedPhysicalPageCount`. Physical allocations are never placed in a window that would have to be activated first, so an allocation never commits or destroys a region the game reserved for its own purposes. Each allocation is recorded and `XMemFreeDefault` unmaps it, frees its physical pages, and returns the slots. Calling `XMemFreeDefault` with physical attributes on an address that is not one of these blocks is reported and ignored, so it cannot free a heap block by mistake.

The host test proves the 384 KiB and 10 MiB blocks with the exact game attributes: aligned, writable and readable end to end, a physical arena address, reusable after free, and reading zeroes on reuse rather than the previous bytes. A block beyond the arena size is refused with NULL.

## Page placement for the graphics shim

`xmem_kit_place_pages(va, count, page_array)` and `xmem_kit_unplace_pages(va, count)` serve `CopyPageMappingsX` and `ClearPageMappingsX` in the graphics shim. They accept a span the game created without `MEM_MAPPABLE` (the page-pool destination at `0x640000000` sits in a 24 GiB span whose `Mappable` is false) and keep the span state in this DLL:

- a page in a placeholder takes its sub-range out of the placeholder and replaces only that range, so a later map into the same span still succeeds;
- a token that is already mapped is copied into the destination page (an eager copy of the canonical page, not a live alias: a later write to the canonical page does not reach the destination) and the copy is counted in `Fills`, not in `Maps`;
- unplace saves the canonical page into `Store`, clears `Home` and `MapCount` and returns the VA to a placeholder, so the token can be mapped somewhere else with its content intact.

Every outside mapping is indexed per span in `KIT_SPAN.SlotPfn`, one slot per 64 KiB page, allocated on the first placement (3 MiB for 24 GiB) instead of a global table.
