# Arena

At init the DLL creates two virtual reservations. Each is a placeholder region (`PAGE_NOACCESS`, one `AllocationBase`).

- Low reservation: below 4 GiB (`HighestEndingAddress 0xFFFFFFFF`), sized to the largest free run there. Measured in the Wine process: 2046 MiB at `0x7ffe0000`; init prints `low4g free <address> <size>` and `reserve low`. `xmem_kit_arena_base()` and `xmem_kit_arena_size()` report this reservation (the valid address range for `D3D12ConfigureVirtualMemoryX`) and whether its window is committed.
- Big reservation: 24 GiB at a free location (`XMEM_KIT_RESERVE_MB`), for the game's 24 GiB mappable reservation.

`XMEM_KIT_LOW_MB` and `XMEM_KIT_RESERVE_MB` change the sizes, rounded down to 2 MiB.

Measured heap limit, 4096 MiB: vkd3d-proton rejects `4294967296 exceeds maxMemoryAllocationSize of 4294967292` and then falls back silently (`V2-4096-p1.txt`, kept with the arena-probe review).

## A released reservation leaves a hole

The game calls `kernel32!VirtualFree` directly. On a reservation inside the arena that releases real arena memory and leaves a hole (proven in the CPU test). `xmem.dll` detects it: `xmem_kit_arena_size()` returns the size of the still-intact RW region from `arena_base` (0 when the base is gone) and prints one debug line. The heap that `d3d12_xs` opens covers only that region.
