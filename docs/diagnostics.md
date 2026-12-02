# Stats and budget guard

## xmem_kit_stats(KIT_STATS*)

Diagnostic counters: Maps, Fills, Unmaps, AliasRefused, OutsideArena, PagesFromReserve, PagesFromPool, WindowsActivated, IdentityMaps, AliasMirrors, AliasSyncs, AliasLazyArms, AliasLazyFaults. `AliasLazyArms` counts mirror pages armed without a copy and `AliasLazyFaults` the pages filled on the first fault; `xmem_kit_copy_bytes(&u64)` reports the 64 KiB copies done so far. `XMEM_KIT_TRACE=1` enables the reservation-selection debug line.

The second arena probe (3 runs, xmem.dll `a1eba7e8`): `v2_base` Aliased 9/9 control pass; `v2_identity.1` Aliased 3/3; Q4 1 GiB Aliased 9/9; dual-VA refused err 50 9/9; stderr import-failure 0.

## Budget guard

`xmem_kit_budget_interval(copied_bytes, frames)` decides one memstats interval against the per-frame copy budget. `d3d12_xs` calls it every memstats interval with `copied_bytes` = xmem copy bytes + ext copy bytes and `frames` = frames presented in that interval. Default off.

`XMEM_KIT_BUDGET_MB=338` arms it; 0 or unset keeps it off. `XMEM_KIT_BUDGET_INTERVALS=N` (default 3, range 1 to 1000) is how many consecutive intervals must exceed the budget. `per_frame = copied_bytes / frames`; an interval with `frames == 0` compares `copied_bytes` itself, so a copy burst that presents no frame still counts. Any interval under the budget resets the streak. On the trip it writes exactly one line, `scarlett-kit xmem: budget: EXCEEDED copied_per_frame=<bytes> limit=<bytes> intervals=<N>`, to stderr (fallback `OutputDebugString`) and terminates the process with exit code 77, which the launcher records as `exit=77`. Arming the budget without `SK_MEMSTATS` still counts ext copies; `d3d12_xs` only suppresses the memstats line.
