# DESIGN: anonymous xmem arena + heap windows (M1b-A)

Status: final design as implemented in xmem_kit.c, with a measured proof per step. The M9 numbers are this box's measurements and were not re-measured. The decision history is kept with the run log; this document keeps only the decisions still in force and their evidence.

## 1. Facts that decide the design

| # | Fact | Source |
| --- | --- | --- |
| F1 | The M1 arena section (CreateFileMapping2 pagefile + MapViewOfFile) = **Substituted** 12/12: HRESULT S_OK, the GPU reads zeros, the negative control fails. | M9 probe logs A-p1, A-p2 |
| F2 | Anonymous `VirtualAlloc(MEM_COMMIT \| MEM_RESERVE)` = **Aliased** 6/6 (64 KiB x3, 1 GiB x3, 4 GiB x3), negative control passes. | M9 probe log B-p1 |
| F3 | The CPU aliases one page at two VAs on a section **correctly** (cpu_alias=1). Only the GPU side is wrong. | M9 A4 |
| F4 | `d3d12_xs` opens **one** heap: `OpenExistingHeapFromAddress(arena_base)` then `CreatePlacedResource(heap, ResourceLocation - arena_base)`. That module is outside this issue's scope (not changed). | kit/graphics/xbox_side/xbox_device.cpp:1670-1735 |
| F5 | vkd3d-proton `OpenExistingHeapFromAddress(addr)`: `addr` must == AllocationBase, fully MEM_COMMIT, one protection region; heap size = **RegionSize**. | vkd3d-proton cae8353ed libs/vkd3d/device.c:7598-7621 |
| F6 | A host-pointer import = one VkBuffer of the heap size + `vkAllocateMemory(pHostPointer = addr, HOST_ALLOCATION_BIT_EXT)`. On failure it **falls back silently** to another host-visible allocation ("Generally the app will access the memory through the main host pointer, so it's fine"). That is "Substituted". | libs/vkd3d/memory.c:1226-1250, 1599-1603 |
| F7 | RADV 26.2.7: `pHostPointer` -> `ac_drm_create_bo_from_user_mem(pointer, size)` (amdgpu userptr: the physical pages behind that virtual address are pinned, then mapped into the GTT). The GPU reads the **physical pages of the address that was opened**. | Mesa 26.2.7 src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.c:806-840 |
| F8 | The M1 arena = 16 GiB. Heap = RegionSize = 16 GiB > RADV's maxBufferSize (4294967292). **A 16 GiB arena can never be imported, whatever its backing.** | R2; F5, F6 |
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
   while the arena probe on the same heap = Aliased 9/9 -> analysed separately.

## 8. Reproduction

    heavy --kind replay --label run<N>-arena-t     --mem 8G  --cpu 400% -- bash run.sh        (M9V2_STAGE=T; run.sh is the M9 probe harness, kept with the review record)
    M9V2_STAGE=V3 heavy --kind replay --label run<N>-arena-probe --mem 12G --cpu 400% -- bash run.sh
    heavy --kind build --label run<N>-xmem-build -- bash -c "bash build.sh && bash build.sh"
    WINEPREFIX=<prefix> WINEDEBUG=-all wine test/xmem_kit_test.exe   (38 checks, RESULT: ALL PASSED)