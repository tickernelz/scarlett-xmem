# DESIGN: anonymous xmem arena + heap windows (M1b-A)

Status: final design as implemented in the sources listed in section 16, with a measured proof per step. The M9 numbers are this box's measurements and were not re-measured. The decision history is kept with the run log; this document keeps only the decisions still in force and their evidence.

## 1. Facts that decide the design

| # | Fact | Source |
| --- | --- | --- |
| F1 | The M1 arena section (CreateFileMapping2 pagefile + MapViewOfFile) = **Substituted** 12/12: HRESULT S_OK, the GPU reads zeros, the negative control fails. | M9 evidence/A-p1, A-p2 |
| F2 | Anonymous `VirtualAlloc(MEM_COMMIT \| MEM_RESERVE)` = **Aliased** 6/6 (64 KiB x3, 1 GiB x3, 4 GiB x3), negative control passes. | M9 evidence/B-p1 |
| F3 | The CPU aliases one page at two VAs on a section **correctly** (cpu_alias=1). Only the GPU side is wrong. | M9 A4 |
| F4 | `d3d12_xs` opens **one** heap: `OpenExistingHeapFromAddress(arena_base)` then `CreatePlacedResource(heap, ResourceLocation - arena_base)`. That module is outside this issue's scope (not changed). | kit/graphics/xbox_side/xbox_device.cpp:1670-1735 |
| F5 | vkd3d-proton `OpenExistingHeapFromAddress(addr)`: `addr` must == AllocationBase, fully MEM_COMMIT, one protection region; heap size = **RegionSize**. | vkd3d-proton cae8353ed libs/vkd3d/device.c:7598-7621 |
| F6 | A host-pointer import = one VkBuffer of the heap size + `vkAllocateMemory(pHostPointer = addr, HOST_ALLOCATION_BIT_EXT)`. On failure it **falls back silently** to another host-visible allocation ("Generally the app will access the memory through the main host pointer, so it's fine"). That is "Substituted". | libs/vkd3d/memory.c:1226-1250, 1599-1603 |
| F7 | RADV 26.2.7: `pHostPointer` -> `ac_drm_create_bo_from_user_mem(pointer, size)` (amdgpu userptr: the physical pages behind that virtual address are pinned, then mapped into the GTT). The GPU reads the **physical pages of the address that was opened**. | Mesa 26.2.7 src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.c:806-840 |
| F8 | The M1 arena = 16 GiB. Heap = RegionSize = 16 GiB > RADV's maxBufferSize (4294967292). **A 16 GiB arena can never be imported, whatever its backing.** | R2 arena-probe review; F5, F6 |
| F9 | Cost of opening anonymous memory: 1 GiB 132-135 ms, 4 GiB 1148-6764 ms (page pinning). A 1 GiB section 13-369 ms (failed import -> not pinned). | M9 Q4 |
| F10 | No Win32 API maps one anonymous page at two VAs (VirtualAlloc2/MapViewOfFile3 always need a section). TuxBox uses VEH + lazy promotion to a section and tells the GPU side (`notify_backing_invalidated`) that the backing changed. | M9 README; TuxBox f7afdd1 private_views.rs:1-2, backing.rs:170 |
| F11 | `dmesg` access is refused (kernel.dmesg_restrict=1): the kernel-side cause of the section refusal **cannot be proven** from this box; the kernel-level cause stays INFERENCE. | `sysctl kernel.dmesg_restrict` |

Consequences of F4+F5+F7 (they changed the design away from M1):
1. What the GPU sees of the arena = **one contiguous committed allocation** at `arena_base`, its size = the heap size, and it must be <= maxBufferSize.
2. The pages the GPU reads for a resource = the physical pages at `arena_base + offset`. The game writes through the VA from XMemMapPhysicalPages. **If that VA is not the same physical page, the GPU reads stale data.** So the real problem is not just "section vs anonymous": **the game VA and arena_base must be the same physical pages**.

## 2. Decided from the evidence (summary)

- Every MEM_MAPPED (pagefile section or XFS file) = Substituted on this box (T1/T2/T3, 27/27) -> a real two-VA alias cannot be Aliased; only MEM_PRIVATE is read by the GPU (T0 9/9).
- A single 4094 MiB arena above 4 GiB: the M0-UMA gate passes, but the game maps pages into a mappable reservation BELOW 4 GiB (0x0D6E0000) -> refused. So the low reservation must be below 4 GiB.
- The pfn-1 == slot(VA) identity does not match the game's pattern (11361 pfn allocated before mapping, mapped onto specific VA slices) -> a PFN becomes a token; the pfn contents follow map/unmap/remap.
- One heap = one allocation <= maxMemoryAllocationSize (4294967292) and address == AllocationBase with one protection
  (vkd3d-proton device.c:7598-7621) -> a window = one whole committed region; a page guard makes it E_INVALIDARG
  (measured, 3/3 refused 0x80070057).
- An explicit flush with no caller = silently stale data -> no mirror/flush anywhere.

## 6. M0 runs that changed the design

- 00:31:32 single 4094 MiB arena at 0x7ff000000000 (identity PFN): M0-UMA gate passes; the blocker = the game's GPU heap
  (196 MiB placeholder reservation BELOW 4 GiB, flags 0x7, then 5x MEM_REPLACE_PLACEHOLDER flags 0x27) filled by
  XMemMapPhysicalPages -> "map refused: reservation outside the arena".
- 00:44:28 low reservation, no window active, arena_base = a window: "D3D12ConfigureVirtualMemoryX: xmem arena is empty".
- 00:47:54 window 0 committed at init: the title exits right after placing the 196 MiB reservation (the area is already committed,
  not a real placeholder).
- 00:51:44/00:53:26/00:55:28: pfn from another reservation (the big root) refused ("page from another reserve").
- 00:58:48 (final): every map accepted; window 0 active; d3d12_xs "window heap 0: open hr=0 gpu_alias=0".

## 7. Final design (see README.md for the manual)

1. Low reservation below 4 GiB, the size of the largest free run (2046 MiB at 0x7ffe0000; 4094 MiB does not fit, err 8).
2. Big 24 GiB reservation at a free location for the game's two 24 GiB reservations.
3. Lazy windows: committed whole at the first map; Base == AllocationBase; one protection.
4. PFN = a global token; mapped to any VA; a real alias is refused.
5. arena_base/size = the low reservation (the address range), not a window.
6. d3d12_xs contract: xmem_kit_window_of(address) -> {Base, Size}; heap = OpenExistingHeapFromAddress(Base);
   resource offset = address - Base. The GPU shim canary on window 0x7fff0000/2046 MiB = gpu_alias=0 in M0,
   while the arena probe on the same heap = Aliased 9/9 -> analysed in the arena-probe review (R2).

## 8. Reproduction

    heavy --kind replay --label zha<N>-arena-t  --mem 8G  --cpu 400% -- bash run.sh            (M9V2_STAGE=T)
    M9V2_STAGE=V3 heavy --kind replay --label zha<N>-arena-probe --mem 12G --cpu 400% -- bash run.sh
    heavy --kind build --label zha<N>-xmem-build -- bash -c "bash build.sh && bash build.sh"
    WINEPREFIX=<prefix> WINEDEBUG=-all wine test/xmem_kit_test.exe   (85 checks, RESULT: ALL PASSED)

## 9. Multi-VA aliasing and the low-4 GiB layout (run 20261201-105243)

The GDK contract allows aliasing: XMemMapPhysicalPages "may be used to map the same physical pages multiple times in
the virtual address space" (evidence/gdk-docs/xmem/xmemmapphysicalpages.md:40). The game exercises it at the gate
after the arena is built: one scatter call maps 6720 pages (420 MiB) that are **all** already mapped, from the low
root (Home window 0, 0x830E0000) into the big root window 4 (0x7FF400000000).

Anonymous pages cannot be aliased (F10), so the kit serves the second VA as a **mirror**: private pages in the
requested VA, filled lazily on the first access since section 11 (an eager copy with XMEM_KIT_ALIAS=eager), write
watch (PAGE_READONLY, one VEH clear per written page) and
a write-back at unmap; xmem_kit_alias_flush() writes every dirty mirror back to its canonical page and re-arms the
watch. The mirror is opt-in (XMEM_KIT_ALIAS=mirror; the init line "alias mode, env bytes" prints the mode and the
GetEnvironmentVariableA result); the default stays the ERROR_NOT_SUPPORTED refusal that the CPU test asserts. The
GPU still reads only the canonical page: a caller that must publish mirror writes before a submission calls
xmem_kit_alias_flush() first (d3d12_xs does not call it yet).

Measured with the mirror (xmem.dll bcbae825): the scatter returns TRUE, the game passes the gate, and the next stop
is d3d12_xs ("CreatePlacedRawShaderResourceViewX: NOT IN ARENA MAP, not written", then the title's fail-fast
c0000602 after D3D12Device8.GetResourceAllocationInfo2). Open measurement: whether the write-back must be
bidirectional (canonical writes after a mirror exists).

Low-4 GiB layout (same run): at DLL_PROCESS_ATTACH and at the first XMem call the largest free run below 4 GiB is
identical, 2048.12 MiB at 0x7FFE1000; the used part is 19 regions / 7.93 MB, all below that base, so a 4094 MiB
placeholder cannot fit (err 8; Wine prints "allocate_virtual_memory out of memory ... size ffe00000") and the
2047.996 MiB window at 0x7FFF0000 is the correct maximum. Reserving earlier does not help, and the title's own
modules are above 4 GiB (image base 0x140000000); the fragmentation is the Wine loader's own small allocations.

The t0/m0/m1/m2 trace lines now print err only when the call failed: the old lines printed a stale
ERROR_ENVVAR_NOT_FOUND (203) left by the GetEnvironmentVariableA of XMEM_KIT_LOW_MB after a successful call.

Direction for the arena backing (director, D9): Vulkan heap[1] is DEVICE_LOCAL 15.98 GiB with memoryTypes[3]/[4]
carrying 0x0007 (DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT), VK_EXT_external_memory_host is available; the arena
backing moves to that type with a 64 KiB page table, 13 GB VRAM cap and GTT spill. The mirror above stays the
interim path until that lands.

## 11. Lazy per-page mirror fill (2026-12-01)

The mirror of section 9 copied every mirrored page at map time: the game's scatter maps 6720 pages, so each map copied
6720 x 64 KiB = 440,401,920 B before the game touched a single byte, measured 40 pages touched (notes §17). That is
above a whole 30 fps frame budget (338 MB) and it is paid per map, not per page used.

Decision: arm instead of copy. With XMEM_KIT_ALIAS=mirror (default from launcher/scarlett.sh) a mirrored page is
protected PAGE_NOACCESS at map, and the first read or write fault on it copies the canonical page into it
(kit_alias_lazy_fill, one 64 KiB copy, g_stats.AliasLazyFaults). XMEM_KIT_ALIAS=eager keeps the old whole-copy
path so the two can be measured with the same binary.

Invariants that keep the mirror truthful (each one is asserted by the CPU test):
1. A lazy page holds no private data, so xmem_kit_alias_flush() and the write-back at unmap skip it: canonical is
   still the source, nothing is written back over it.
2. After the fill the page is PAGE_READONLY (write watch), so a later write faults, becomes PAGE_READWRITE and is
   dirty exactly as in section 9. xmem_kit_alias_flush() writes every dirty page back and re-arms the watch; the
   flush loop still visits every mapped mirror slot, so there is no path on which a dirty page escapes it.
3. Unmap of a lazy page clears the lazy flag in the slot: the next map of that slot re-arms.
4. The VEH now serves read faults as well (EXCEPTION_READ_FAULT) but only for lazy slots; execute faults are still
   passed on, and a non-lazy write keeps the old one-VirtualProtect path.

Measured (xmem.dll c5f9778f, .text 9aaf93ea, test exe aa650f46, same binary, 6720 pages of 64 KiB,
XMEM_KIT_BENCH_PAGES=6720, one process per mode):

| case | mode | map | bytes copied at map | bytes copied total | faults | ms |
| --- | --- | --- | --- | --- | --- | --- |
| map only | lazy | 6720 armed | 0 | 0 | 0 | 5.20 |
| map only | eager | 6720 copied | 440,401,920 | 440,401,920 | 0 | 157.03 |
| all 6720 touched | lazy | 6720 armed | 0 | 440,401,920 | 6720 (1.000/page) | 5.20 + 193.23 |
| all 6720 touched | eager | 6720 copied | 440,401,920 | 440,401,920 | 0 | 157.03 + 0.11 |
| 40 touched (the game) | lazy | 6720 armed | 0 | 2,621,440 | 40 | 5.73 + 0.93 |
| 40 touched (the game) | eager | 6720 copied | 440,401,920 | 440,401,920 | 0 | 133.21 |

So the 6720-page map costs 5.2-5.7 ms and 0 B instead of 133-157 ms and 440,401,920 B, and the game's 40 touched pages
add 0.93 ms and 2,621,440 B. Honest cost when every page is touched: the 6720 first-fault fills cost 193 ms, about
36 ms more than one eager copy (5.4 us per fault), so lazy only wins where pages are untouched; for the measured game
pattern (40 of 6720) that is a 168x reduction in copied bytes and a 20x reduction in map time.

CPU test: default 38/38 ALL PASSED (the alias refusal is still the default), mirror 58/58, eager 58/58, both including
the new read-after-lazy-fill byte comparison and the 40-page flush check. Two builds in a row gave the same dll and
.text sha256.

Reproduction:

    heavy --kind build --label xmem-build -- bash -c "bash build.sh && bash build.sh"
    XMEM_KIT_ARENA_MB=1536 WINEPREFIX=<prefix> WINEDEBUG=-all wine test/xmem_kit_test.exe
    XMEM_KIT_ALIAS=mirror XMEM_KIT_ARENA_MB=1536 XMEM_KIT_BENCH_PAGES=6720 WINEPREFIX=<prefix> WINEDEBUG=-all wine test/xmem_kit_test.exe
    XMEM_KIT_ALIAS=eager  XMEM_KIT_ARENA_MB=1536 XMEM_KIT_BENCH_PAGES=6720 WINEPREFIX=<prefix> WINEDEBUG=-all wine test/xmem_kit_test.exe

## 10. Arena backing v2: D9 measured, premise replaced (2026-12-01)

Measured with the M9 vkhost probe (native Vulkan, RADV 26.2.7, RX 6800 XT), three runs,
its H-p{1,2,3} logs, kept with the review record. The probe calls Vulkan directly, not through vkd3d-proton; it answers what
the driver does when asked. The in-stack path (Wine PE + vkd3d-proton OpenExistingHeapFromAddress) was measured by
M9: anonymous = Aliased 6/6 (evidence/B-p1); section = Substituted 12/12.

| measurement | result | probe phase |
| --- | --- | --- |
| heap[1] / memoryTypes 3 and 4 | 16368 MiB DEVICE_LOCAL heap; types 3,4 flags 0x0007 on heap 1 | HEAP/TYPE |
| host pointer import of a 64 KiB anonymous region, all 11 memory types incl. 0x0007 | vkAllocateMemory = VK_SUCCESS, canary after import visible to the GPU, negative control passes, 11/11 aliased, 0 substituted, 3 runs | HI/CANARY |
| where an imported 1 GiB region lives | VRAM delta +2 / +10.5 MiB (accounting noise), GTT delta exactly +1024 MiB; vkMapMemory returns the imported VA itself (map_is_import_va=1) | VRAMD |
| native 1 GiB allocation on type 3 | VRAM delta exactly +1024 MiB, GTT delta 0 | VRAMD |
| CPU write bandwidth, 64 MiB memset | system RAM steady 29-37 GB/s, first-write page fault-in 3.0-3.3 GB/s; native type-3 VRAM 3.60 GB/s (BAR/PCIe, matches D9 correction); imported host memory 26-47 GB/s = cached RAM | BW |
| maxMemoryAllocationSize = maxBufferSize | 4294967292 (the 4 GiB ceiling is RADV's, not vkd3d-proton's). vkAllocateMemory of 16 GiB returns VK_SUCCESS anyway; binding a 16 GiB buffer is still capped by maxBufferSize, so one window stays <= 4 GiB | LIMITS, CAP |
| VK_EXT_memory_budget at probe time | heap 1 budget 11,019 / 11,337 / 11,359 MiB, usage ~0.3 MiB; heap 0 budget ~31.7 GiB | CAP |
| VRAM fill, native type 3, 1 GiB steps, stopped 1 GiB short of full | 11/11 VK_SUCCESS, VRAM delta +1024 MiB per step, GTT delta 0 at every step; no spill observed (the fill stopped before exhaustion, it did not prove no spill at 15.98 GiB) | CAP |
| 64 KiB page copy, 1024 pages | GTT to VRAM 2.79-2.85 us/page (23.0-23.5 GB/s), VRAM to GTT 4.07-4.66 us/page (14.1-16.1 GB/s) when VRAM is not near-full; in the run with CAP before SPILL the first VRAM-to-GTT burst cost 32.70 us/page (2.00 GB/s), about 12x worse under VRAM pressure | SPILL |
| vkMapMemory twice on one native type-3 allocation | same VA both times (distinct_va=0) | MAP2 |
| one BO exported as dma-buf, imported twice (types 2 and 3) | two distinct VAs, CPU cross-visibility 8/8, GPU copy from both buffers 8/8, negative control passes: a true alias at the Vulkan level | FD2VK |
| one dma-buf fd mmaped twice | two distinct VAs, cross 8/8: a true alias at the Linux VMA level | FD2MMAP |
| vkd3d-proton d3d12core.dll strings | contains VK_EXT_external_memory_host, VK_KHR_external_memory_win32 and the diagnostic "Attempting to import host memory, but VK_EXT_external_memory_host is not supported. Falling back."; contains VK_EXT_memory_budget too | strings |

Consequences that replace the earlier premise (called out explicitly, per the D9 correction):

- "Importing a host pointer into type 0x0007 puts the arena in VRAM" is false on RADV 26.2.7. The import succeeds
  (VK_SUCCESS, aliased, zero copy) but the pages stay pinned system RAM in GTT: the memory-type index is cosmetic
  for host imports. The 3.6 GB/s CPU write rate is what native type-3 VRAM gives; imported memory writes at RAM speed,
  which is how the probe proved placement without root.
- The "13 GB VRAM cap" is withdrawn. The cap is the driver's memory budget at run time: measured 11.1 GiB on heap 1
  while the desktop was up. The title declares a TileHeap of 6236 MB (crash report run-20261201-100917), under half the
  budget. CPU-written arena data stays in system RAM; the GPU working set reaches VRAM through vkd3d-proton's own
  device-local allocations and GPU copies (23-27 GB/s measured), not through xmem.
- Spill cost for one 64 KiB page is 2.8 us into VRAM / 4.1-4.7 us out of VRAM when VRAM has headroom, and collapses
  by about 12x when VRAM is near full (32.7 us/page). A 16 GiB arena is not refused by vkAllocateMemory, but no
  single buffer or window can exceed 4294967292 bytes, so the window sub-allocation in section 7 stands.
- Dual-VA true aliasing exists at the Vulkan and Linux levels (FD2VK, FD2MMAP), but neither path is reachable from a
  Win32 DLL in the game process without a Wine unix-side shim, and vkd3d-proton exposes neither through D3D12.
  The kit therefore keeps the mirror of section 9: the canonical page is what the GPU reads, the second VA is a copy
  with a write watch. The 64 KiB page table is unchanged: pfn -> canonical arena page; a second live VA of one pfn
  must be a mirror, never a second GPU-visible mapping.
- xmem_kit_alias_flush() is still required before a submission that must see mirror writes: canonical writes need no
  flush (the GPU reads the arena pages), mirror writes do, because the mirror is a private copy. A native VRAM arena
  would not have changed this; it would have added a 3.6 GB/s CPU write ceiling (measured) for no offsetting win,
  since CPU-filled game data is written once and read many times over PCIe from pinned RAM at 23-27 GB/s.

Decision: no backing change ships. The anonymous private arena of section 7 is the backing; the heap import through
vkd3d-proton is the GPU path (M9-B, Aliased). If VRAM residency of specific resources is ever wanted for bandwidth, it
belongs to d3d12_xs resource placement (committed resources on a device-local heap), not to the arena: the arena is
CPU-addressed by contract and its pages must accept CPU writes at RAM speed.

Reproduction:

    heavy --kind replay --label vkhost -- bash run.sh H

## 12. Adaptive lazy/eager per window (2026-12-01)

Section 11 left the fill choice to the process env. The game's own numbers from the arena-probe runs show one window can be both:
102,912 mapped pages against 6,720 mirrored, 40 filled. A window that is remapped every frame with a high fill ratio
pays lazy's 28.75 us/page fault on every touch, a window that is touched 40 times in 6,720 pages pays eager's
440,401,920 B for nothing. This section makes the choice per window, from measurement of that same window.

Cost model (measured, section 11 table): lazy = 5.20 + f x 193.23 ms per 6,720-page map, eager = 157.03 + 0.11 ms,
so the break-even fill ratio is 0.786; with the 40-page fault cost it is 0.972. A wrong eager choice on the game's
sparse window costs 151 ms per map, a wrong lazy choice on a fully touched window costs at most 41 ms, so the
threshold is rounded up. Director proposed 60%; the data says that loses 36 ms per map at 0.60.

Policy:
- A window (kit_window_of_slot of the mirror VA) owns KIT_ALIAS_WINDOW {Mode, Armed, Filled, EagerRetired}.
  Allocated HEAP_ZERO_MEMORY sized WindowCount inside kit_reserve_root, separate from the maps block so slot offsets
  do not move. Mode starts LAZY.
- SlotLazy is a tri-state: 0 eager, 1 armed and never filled, 2 armed and filled. Every retire of an alias slot in
  kit_unmap_slot counts the slot by its own encoding, not by the current mode: 1/2 add Armed and 2 adds Filled,
  0 adds EagerRetired. Canonical (non-alias) retires never count.
- kit_alias_evaluate runs at the end of every XMemMapPhysicalPages and XMemMapPhysicalPagesScatter call under g_lock.
  A LAZY window with Armed >= KIT_ADAPT_MIN_PAGES (1024, 64 MiB) switches to EAGER when
  Filled x 1000 / Armed >= KIT_ADAPT_EAGER_PERMILLE (800); the sample resets after every evaluation.
- An EAGER window returns to LAZY after KIT_ADAPT_REPROBE_PAGES (65,536) eager retirements (9.75 cycles of 6,720).
  Reset is not keyed on the window going empty: a full map/unmap per cycle would erase the decision every cycle.
- The mode applies to the next map only. An installed slot is never re-protected or re-filled by a switch, and the
  VEH still serves a fault by the slot's own encoding.
- XMEM_KIT_ALIAS=adaptive (mirror = 1, lazy = 1, adaptive = 1). mirror stays pure lazy and eager stays pure eager in
  the same binary; without the env the alias is still refused. launcher/scarlett.sh keeps mirror until G3.
- One kit_note per switch, English, no KIT_STATS fields added (xmem_kit_stats copies the whole struct):
  "alias window eager, filled permille" <window> <permille> and
  "alias window lazy, reprobe after pages" <window> <eager retired>. Init prints "alias adaptive, eager permille" 1 800.

Eager fill now sets PAGE_READWRITE before the copy. A window that was lazy in an earlier cycle leaves its pages
PAGE_READONLY after flush; the first adaptive test remapped that slot eagerly and died on an unhandled page fault
writing into a read-only page (measured, before the fix). kit_alias_lazy_fill already did this for the lazy path.

CPU test (xmem.dll 84c26264, .text 8670883a, test exe 4ec0356b, two identical builds, XMEM_KIT_ALIAS=adaptive,
XMEM_KIT_BENCH_PAGES=6720, window 0 = 0x7fff0000 2,046 MiB):

| cycle | mode at map | map ms | copy at map B | read ms | write ms | flush ms | unmap ms |
| --- | --- | --- | --- | --- | --- | --- | --- |
| dense 1 | lazy | 5.21 | 0 | 231.54 (6,720 faults) | 50.76 | 140.74 | 50.90 |
| dense 2 | eager | 69.08 | 440,401,920 | 34.35 | 52.15 | 143.63 | 50.70 |
| dense 3 | eager | 71.67 | 440,401,920 | 38.78 | 51.26 | 150.66 | 50.23 |
| sparse 12 | lazy | 16.18 | 0 (40 faults, 2,621,440 B) | 0.98 | | 0.52 | |
| sparse 13 | lazy | 3.81 | 0 (40 faults, 2,621,440 B) | 1.01 | | 0.47 | |
| sparse 14 | lazy | 3.44 | 0 (40 faults, 2,621,440 B) | 0.92 | | 0.41 | |

Switch log from the same run: "alias window eager, filled permille 0 1000" after dense cycle 1 (6,720/6,720),
"alias window lazy, reprobe after pages 0 67200" after dense cycle 11, then cycles 12-14 arm all 6,720 pages with
0 B at map and 40 faults. A second dense sample of 1,024 pages flips the window again while 6,720 lazy slots stay
PAGE_NOACCESS and read the canonical bytes, which pins "a switch never touches an installed slot".
Canonical readback equals the mirror in all three modes (I1), flush and unmap publish the dirty pages (I2), and
mirror/eager/default keep 58/58/38 checks with the same bench numbers as c5f9778f (I4): mirror map 5.39 ms,
eager map 171.00 ms, 440,401,920 B, 40-page case 2,621,440 B.
Adaptive runs 134 checks: 58 shared + the three scenarios plus the slot and canonical-write pins.

Reproduction:

    heavy --kind build --label xmem-build -- bash -c "bash build.sh && bash build.sh"
    XMEM_KIT_ALIAS=adaptive XMEM_KIT_BENCH_PAGES=6720 WINEPREFIX=<prefix> WINEDEBUG=-all wine test/xmem_kit_test.exe
    XMEM_KIT_ALIAS=adaptive XMEM_KIT_BENCH_PAGES=6720 WINEPREFIX=<prefix> WINEDEBUG=+debugstr wine test/xmem_kit_test.exe 2>&1 | grep "alias window"

## 13. Budget guard (2026-12-01)

The guard lives in xmem.dll (`xmem_kit_budget_interval`) because the env knob is an xmem one and d3d12_xs already reads
xmem stats through GetProcAddress. Call site: `sk_memstats_maybe_emit` in kit/graphics/xbox_side/xbox_device.cpp passes
each interval's `copied` (xmem_copy_bytes delta + ext_copy_bytes delta) and `d_frames`. Counters keep accumulating while
the budget is armed even with SK_MEMSTATS off (`sk_stats_on`), so arming the budget alone cannot undercount ext copies;
only the memstats line is suppressed in that case.

Rule: `per_frame = copied_bytes / frames`, and `frames == 0` compares `copied_bytes` itself (an interval that presents no
frame cannot copy more than one frame's budget for free). N consecutive over-budget intervals trip it once, any interval
under the limit resets the streak, and the trip writes one stderr line plus `TerminateProcess(GetCurrentProcess(), 77)`
(`scarlett-kit xmem: budget: EXCEEDED copied_per_frame=<bytes> limit=<bytes> intervals=<N>`). Default off
(`XMEM_KIT_BUDGET_MB` unset or 0); `XMEM_KIT_BUDGET_INTERVALS` defaults to 3.

Evidence (CPU, no game run): the suite drives the export in-process for the off case, then spawns three children of the
same test exe against the same DLL. Violating child (2 MiB/frame, limit 1 MiB, N=2): exit 77 and exactly one EXCEEDED
line. Under-budget child (256 KiB/frame): exit 0, no line. Alternating child (2 MiB then 256 KiB, four times): exit 0,
no line, which proves the streak resets. Default suite 49/49, XMEM_KIT_ALIAS=mirror 53/53; two builds byte-identical.

## 15. Adopt table sizing and release (2026-12-01)

Sizing comes from measurement. Command: parse the 8 newest `overlay/m0/logs/run-*.log` for `[xmem_kit] t0 base=.. -> base` and
`[xmem_kit] window adopt*`. Numbers: every run asks for 6-7 distinct `XMemVirtualAlloc` regions outside the arena (committed and
reserved mixed), adopts one distinct game reservation (`base=0x800000000 size=0x89800000` = 2,305,818,624 B, one slot because it is
below `KIT_WINDOW_LIMIT`), and rejects one `CreatePlacedResourceX1` location as outside every window (`0x1330000` at `0x127800000`,
19.2 MiB; only one line because it is `SK_LOG_ONCE`). Live adopt demand at the X1 gate is therefore 2 windows by inference from those
two lines, and the widest observed source count is 7 regions. No `adopt refused` line exists in any game log.

Decision: start at 8 slots (7 measured regions rounded up), double on demand, log every growth (`window adopt table grew slots=N
live=M`). 64 is the sanity ceiling (8x the measured source count); a live table at the ceiling refuses honestly (`window adopt refused
(table full)` plus `adopt stats`), so demand above 64 becomes a new measurement instead of silent growth. The allocation base is the
region identity, so the parts of a region above 4 GiB are released together.

Release. `game_scarlett_master.exe` imports `VirtualFree` from `api-ms-win-core-memory-l1-1-0.dll` (objdump of the import table), and
the header has no CFG (`DllCharacteristics=0x8160`, bit 14 clear), so the kit patches that IAT entry once at init and drops the
matching adopted slots after a successful free. `MEM_RELEASE` matches by allocation base, `MEM_DECOMMIT` by range. Records whose
region disappeared behind the kit's back are reaped by `VirtualQuery` before the table grows or refuses.
`xmem_kit_window_release_watch` passes each released window to `d3d12_xs` after the lock is dropped, so the device can release the
`OpenExistingHeapFromAddress` heap it holds for that window.

Host evidence (`test/xmem_kit_test.c`, wine, `XMEM_KIT_ARENA_MB=64`): 85 checks pass, including adopt -> `VirtualFree` ->
`window released` -> re-adopt the same base, the explicit release export, the watcher arguments, ten live regions growing the table
8 -> 16, and the negative control (`XMEM_KIT_ADOPT_CAP=1`: the second live adopt returns FALSE and logs `window adopt refused (table
full)`, then the first free lets it through). Game logs so far cannot supply the release count: before this change nothing observed a
free, so the first run prints `virtual free hook patched=` and any `window released` line.

## 16. Source layout and the file-size budget (2026-12-02)

xmem.dll is built from one file per responsibility. No file owns behaviour that another file owns.

| file | lines | owns |
| --- | --- | --- |
| xmem_internal.h | 288 | shared constants, types, global state, prototypes |
| xmem_arena.c | 659 | global state, debug lines, budget config, arena reservations, spans, window activation, placeholder replace, XMemVirtualAlloc |
| xmem_pages.c | 668 | pfn allocation and free, map and unmap, outside-arena runs, XMemAllocatePhysicalPages, XMemFreePhysicalPages, XMemMapPhysicalPages, XMemMapPhysicalPagesScatter, physical XMemAllocDefault blocks |
| xmem_alias.c | 283 | lazy and eager mirror, write watch, VEH, opening mirror pages before a kernel write, alias flush bookkeeping |
| xmem_adopt.c | 447 | adopted game reservations, title import patching (VirtualFree and ReadFile hooks), window accessors and their exports |
| xmem_exports.c | 325 | stats, transfer and tools stubs, XMemAlloc and XMemFree, XAlloc alignment, DllMain |

The split is a move: every function body is the pre-split body line for line. Only linkage changed (a helper that crosses a
file boundary is no longer static) and the adopt types moved to the header. Evidence: the concatenation of the five files
equals the old xmem_kit.c body apart from those declarations, the export name table and ordinals are unchanged, and the CPU
test passed with the same check count at the split (85 default; 99 since the physical XMemAllocDefault checks landed).

File-size budget: `tools/check-file-size.sh` fails a tracked file above 2000 lines unless it is listed in `.filesize-allow`,
and warns above the 1000-line target. CI runs it plus a negative control: 2100 lines fails, 1100 lines warns, and an
allow-listed 2100-line file passes.

## 17. File reads into mirror pages (2026-12-03)

A mirror page is PAGE_NOACCESS (lazy) or PAGE_READONLY (filled, write watch) until the VEH opens it. The VEH only sees
faults raised by user-mode code. A ReadFile into such a page is written by the kernel (pread), which takes no fault the
VEH can serve: Wine returns STATUS_ACCESS_VIOLATION and ReadFile fails with 998 (ERROR_NOACCESS).

The title hit this on its first boot. Its loader reads `G:\shaders.rpf` with `ReadFile(handle, 0x7FF420000000,
271044608, &got, &ov)` into 4,136 freshly mapped mirror pages; /proc/<pid>/maps showed the whole range `---p`. The
title's read loop (game rva 0x140314200) only stops on errors 6, 38 and 87, so 998 became `Sleep(1)` and a retry, about
780 times a second (117,014 calls in 150 s under WINEDEBUG=+file), and the game stayed on a black loading screen.

Fix: with XMEM_KIT_ALIAS set to mirror, eager or adaptive, DllMain patches the title's ReadFile import, like the
VirtualFree hook (section 15; both go through one import patcher that stores the original pointer before it writes
the IAT). A read whose destination misses every root costs one range compare per root and goes straight through.
Otherwise, before the real ReadFile, the hook opens every watched mirror page of the destination:

- A slot records whether its page is open: `SlotAlias` is 1 (watched: PAGE_NOACCESS or PAGE_READONLY) or 2 (open,
  PAGE_READWRITE, dirty). The VEH write path and the hook set 2; the write-back that re-arms a page to read-only sets
  1 again. An open page is skipped, so a second read into the same pages makes no VirtualProtect call.
- Contiguous pages are opened with one VirtualProtect per run, not one per page. A run ends at a window boundary:
  each window is its own VirtualAlloc2 allocation, and VirtualProtect on Windows accepts only a range inside one
  allocation (ERROR_INVALID_ADDRESS, 487). Wine accepts a range across windows, so the title's 4,136-page read opened
  there either way.
- A slot is marked open before its run's VirtualProtect. When that call fails, every slot of the run goes back to
  watched and a covered lazy page back to armed, so the next read into those pages opens them again instead of
  skipping pages that are still PAGE_NOACCESS or PAGE_READONLY.
- A lazy page that the read covers completely is not filled from its canonical page first, when the handle is
  synchronous (`NtQueryInformationFile` FileModeInformation, one call per such read). After ReadFile returns, the
  bytes the read did not write (a short read at end of file, or a failed read) are copied from the canonical page,
  so the page ends exactly as a CPU write of the returned bytes would leave it. A partly covered page, or any page
  under an asynchronous handle, is filled first as before, because an overlapped read can land after the call
  returns.

The hook logs `read file into mirror pages: calls, pages opened by this call` at the 1st, 2nd, 4th, ... such read.

Host evidence (`test/xmem_kit_test.c`, mirror block): a 128 KiB file is read with ReadFile into two untouched mirror
pages, then flushed. Before the hook: `ReadFile into mirror pages -> 0 got=0 error=998` in mirror, eager and adaptive.
With the hook: `-> 1 got=131072 error=0`, the bytes match the file and the canonical pages hold them after the flush.
Checks: mirror 139, eager 139, adaptive 231, no alias 99, all passed. They include a read of three mirror pages from a
file two pages and 100 bytes long, whose unread rest must keep the canonical bytes (with the repair disabled this
check fails: `FAIL mirror short read: the unread rest of the last page keeps the canonical bytes`), and the same read
through an overlapped handle.

Two scenarios swap the VirtualProtect import of xmem.dll for a rule. `mirror open refused` refuses every call longer
than one page while a read lands 100 bytes into three mirror pages: that read fails with 998, the next read lands the
file bytes and the first 100 bytes keep the canonical ones. With the slots left open after the failure the next read
fails too: `FAIL mirror open refused: the next read opens the pages again and lands` (`-> 0 got=0 error=998`).
`mirror window edge` reserves more than one window in the big root, maps two mirror pages across a window boundary
and refuses a call whose first and last byte lie in different allocations, as Windows does: the read lands with no
refusal. Without the cut at the boundary: `FAIL mirror window edge: every VirtualProtect stays in one allocation and
the read lands` (`refused=1`, error 998).

Cost (`XMEM_KIT_ARENA_MB=1024 XMEM_KIT_BENCH_READ_PAGES=1024 XMEM_KIT_ALIAS=mirror bash test.sh`, one 64 MiB ReadFile
from a file in the page cache, three runs each, ms):

| destination | first hook (206873b) | this design |
| --- | --- | --- |
| plain buffer, already touched | 7.1-10.4 | 7.3-9.2 |
| plain buffer, first touch | 27.8-29.9 | 28.2-30.4 |
| mirror pages, untouched (lazy) | 39.1-41.5 | 29.1-31.1 |
| mirror pages, already open | 7.4-9.0 | 8.4-9.2 |

The cut at window boundaries costs nothing measurable on the same command: mirror untouched 29.2-31.2 ms before it
(9b1b398) and 27.9-31.2 ms after, mirror open 6.3-7.1 ms before and 5.8-7.0 ms after.

An untouched mirror read now costs what a first-touch read of a plain buffer costs (the kernel faults the pages in
either way); the 64 KiB canonical copy per page is gone. An open mirror read costs what a plain read costs.
