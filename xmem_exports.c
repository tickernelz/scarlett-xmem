#include "xmem_internal.h"

__declspec(dllexport) PVOID WINAPI xmem_kit_arena_base(VOID) {
  if (!kit_ready() || !g_root[KIT_ROOT_LOW].Base) return NULL;
  return g_root[KIT_ROOT_LOW].Base;
}

__declspec(dllexport) SIZE_T WINAPI xmem_kit_arena_size(VOID) {
  if (!kit_ready() || !g_root[KIT_ROOT_LOW].Base) return 0;
  return g_root[KIT_ROOT_LOW].Size;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_is_physical_address(PVOID address) {
  return kit_root_of_addr(address) != NULL;
}

__declspec(dllexport) ULONG_PTR WINAPI xmem_kit_page_of_address(PVOID address) {
  KIT_ROOT *r = kit_root_of_addr(address);
  ULONG_PTR slot;
  ULONG_PTR pfn;
  if (!r) {
    if (kit_outside_resolve((PUCHAR)address, &pfn)) return pfn;
    return 0;
  }
  slot = kit_slot_of(r, (PUCHAR)address);
  return slot < r->Pages ? r->SlotPfn[slot] : 0;
}

__declspec(dllexport) SIZE_T WINAPI xmem_kit_page_size(VOID) {
  return (SIZE_T)KIT_PAGE;
}

__declspec(dllexport) PVOID WINAPI xmem_kit_resolve(ULONG_PTR page_number) {
  KIT_ROOT *r = kit_root_of_pfn(page_number);
  ULONG_PTR i;
  if (!r || !kit_pfn_valid(page_number)) return NULL;
  i = kit_pfn_index(page_number);
  return r->Home[i] ? (PVOID)r->Home[i] : NULL;
}

__declspec(dllexport) VOID WINAPI xmem_kit_stats(KIT_STATS *stats) {
  if (!stats || !kit_ready()) return;
  EnterCriticalSection(&g_lock);
  *stats = g_stats;
  LeaveCriticalSection(&g_lock);
}

__declspec(dllexport) BOOL WINAPI xmem_kit_copy_bytes(UINT64 *out) {
  if (!out) return FALSE;
  *out = (UINT64)InterlockedCompareExchange64(&g_copy_bytes, 0, 0);
  return TRUE;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_span_of(UINT64 address, KIT_SPAN_INFO *out) {
  KIT_SPAN *span;
  if (!out || !kit_ready()) return FALSE;
  EnterCriticalSection(&g_lock);
  span = kit_span_find((PUCHAR)(ULONG_PTR)address);
  if (!span) {
    LeaveCriticalSection(&g_lock);
    return FALSE;
  }
  out->Base = (UINT64)(ULONG_PTR)span->Base;
  out->Size = (UINT64)span->Size;
  out->XboxProtection = span->XboxProtection;
  out->Mappable = span->Mappable;
  out->InArena = span->InArena;
  out->Placeholder = span->Placeholder;
  LeaveCriticalSection(&g_lock);
  return TRUE;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_budget_interval(UINT64 copied_bytes, UINT64 frames) {
  UINT64 per_frame;
  char line[320];
  if (g_budget_state < 0) {
    if (InterlockedCompareExchange(&g_budget_state, 2, -1) == -1) {
      kit_budget_configure();
      InterlockedExchange(&g_budget_state, g_budget_limit ? 1 : 0);
    } else {
      while (g_budget_state == 2) SwitchToThread();
    }
  }
  if (g_budget_state == 0) return FALSE;
  per_frame = frames ? copied_bytes / frames : copied_bytes;
  if (per_frame > g_budget_limit) {
    if (InterlockedIncrement(&g_budget_streak) >= g_budget_intervals && InterlockedCompareExchange(&g_budget_tripped, 1, 0) == 0) {
      _snprintf(line, sizeof line - 1,
        "scarlett-kit xmem: budget: EXCEEDED copied_per_frame=%llu limit=%llu intervals=%d",
        (unsigned long long)per_frame, (unsigned long long)g_budget_limit, g_budget_intervals);
      line[sizeof line - 1] = 0;
      kit_budget_emit(line);
      TerminateProcess(GetCurrentProcess(), KIT_BUDGET_EXIT_CODE);
      Sleep(1000);
    }
    return TRUE;
  }
  InterlockedExchange(&g_budget_streak, 0);
  return FALSE;
}

__declspec(dllexport) ULONG_PTR WINAPI xmem_kit_alias_flush(VOID) {
  ULONG i;
  ULONG_PTR flushed = 0;
  if (!kit_ready()) return 0;
  EnterCriticalSection(&g_lock);
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    ULONG_PTR p;
    for (p = 0; p < r->Pages; p++) {
      ULONG_PTR before;
      if (!r->SlotAlias[p] || r->SlotState[p] != KIT_SLOT_MAPPED) continue;
      before = g_stats.AliasSyncs;
      if (kit_alias_write_back(r, p) && g_stats.AliasSyncs != before) flushed++;
    }
  }
  LeaveCriticalSection(&g_lock);
  if (flushed) kit_note("alias flush pages", flushed, 0);
  return flushed;
}


__declspec(dllexport) BOOL WINAPI XMemTransferMemory(DWORD transfer_type, SIZE_T transfer_size) {
  if (transfer_type >= XMEM_TRANSFER_TYPES) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  if (transfer_size == 0) return TRUE;
  kit_report_failure("XMemTransferMemory: title/tools partitions do not exist on PC", ERROR_NOT_SUPPORTED);
  SetLastError(ERROR_NOT_SUPPORTED);
  return FALSE;
}

__declspec(dllexport) BOOL WINAPI XMemIsToolsMemAvailable(VOID) {
  return FALSE;
}

__declspec(dllexport) BOOL WINAPI XMemGetWorkingSetStatistics(DWORD working_set_flags, XMEM_WORKING_SET_STATISTICS *statistics) {
  MEMORYSTATUSEX ms;
  PERFORMANCE_INFORMATION pi;
  PROCESS_MEMORY_COUNTERS pmc;
  if (!statistics || !kit_ready()) {
    SetLastError(statistics ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  RtlZeroMemory(statistics, sizeof *statistics);
  ms.dwLength = sizeof ms;
  pi.cb = sizeof pi;
  pmc.cb = sizeof pmc;
  if (!GlobalMemoryStatusEx(&ms)) {
    SetLastError(GetLastError());
    return FALSE;
  }
  statistics->GameLimit = (SIZE_T)ms.ullTotalPhys;
  if (GetPerformanceInfo(&pi, sizeof pi)) statistics->GameLimit = (SIZE_T)pi.PhysicalTotal * (SIZE_T)pi.PageSize;
  if (GetProcessMemoryInfo(g_process, &pmc, sizeof pmc)) {
    statistics->GameUsed = (SIZE_T)pmc.WorkingSetSize;
    statistics->CpuPageTableSize = (UINT32)pmc.PageFaultCount;
  }
  statistics->GameAllocatedPhysicalPageCount = (UINT32)kit_allocated_pages();
  statistics->GpuOptimalBandwidthLimit = statistics->GameLimit;
  statistics->GpuOptimalBandwidthUsed = statistics->GameUsed;
  if (statistics->GameUsed > g_game_used_peak) g_game_used_peak = statistics->GameUsed;
  statistics->GameUsedPeak = g_game_used_peak;
  (void)working_set_flags;
  return TRUE;
}

static SIZE_T kit_xalloc_alignment(ULONGLONG attributes) {
  ULONGLONG field = (attributes >> XALLOC_ALIGNMENT_SHIFT) & 0x1F;
  return field == 0 ? 1 : (SIZE_T)1 << field;
}

__declspec(dllexport) PVOID WINAPI XMemAllocDefault(SIZE_T size, ULONGLONG attributes) {
  SIZE_T alignment;
  if (!kit_ready()) return NULL;
  alignment = kit_xalloc_alignment(attributes);
  ULONGLONG memory_type = (attributes >> XALLOC_MEMORY_TYPE_SHIFT) & 0xF;
  SIZE_T total;
  PUCHAR block;
  PUCHAR user;
  if (memory_type >= XALLOC_MEMTYPE_PHYSICAL_MIN && memory_type <= XALLOC_MEMTYPE_PHYSICAL_MAX) {
    return kit_phys_alloc(size, alignment);
  }
  if (alignment <= 16) {
    PVOID p = HeapAlloc(g_heap, HEAP_ZERO_MEMORY, size ? size : 1);
    if (!p) SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return p;
  }
  if (size > ~(SIZE_T)0 - alignment - sizeof(SIZE_T)) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  total = size + alignment + sizeof(SIZE_T);
  block = (PUCHAR)HeapAlloc(g_heap, HEAP_ZERO_MEMORY, total);
  if (!block) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  user = (PUCHAR)kit_align_up((SIZE_T)(block + sizeof(SIZE_T)), alignment);
  ((SIZE_T *)user)[-1] = (SIZE_T)block;
  return user;
}

__declspec(dllexport) VOID WINAPI XMemFreeDefault(PVOID address, ULONGLONG attributes) {
  ULONGLONG memory_type = (attributes >> XALLOC_MEMORY_TYPE_SHIFT) & 0xF;
  InterlockedIncrement(&g_xmem_free_default_calls);
  SIZE_T alignment;
  if (!address) return;
  if (memory_type >= XALLOC_MEMTYPE_PHYSICAL_MIN && memory_type <= XALLOC_MEMTYPE_PHYSICAL_MAX) {
    if (!kit_phys_free(address)) kit_report_failure("XMemFreeDefault: address is not an allocated physical block", ERROR_INVALID_ADDRESS);
    return;
  }
  alignment = kit_xalloc_alignment(attributes);
  HeapFree(g_heap, 0, alignment <= 16 ? address : (PVOID)((SIZE_T *)address)[-1]);
}

__declspec(dllexport) PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes) {
  if (!kit_ready()) return NULL;
  return g_hooks && g_hooks->AllocRoutine ? g_hooks->AllocRoutine(size, attributes) : XMemAllocDefault(size, attributes);
}

__declspec(dllexport) VOID WINAPI XMemFree(PVOID address, ULONGLONG attributes) {
  InterlockedIncrement(&g_xmem_free_calls);
  if (!address || !kit_ready()) return;
  if (g_hooks && g_hooks->FreeRoutine) g_hooks->FreeRoutine(address, attributes);
  else XMemFreeDefault(address, attributes);
}

static BOOL kit_initialize(void) {
  if (g_state == KIT_STATE_READY) return TRUE;
  if (g_state == KIT_STATE_FAILED) {
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  if (InterlockedCompareExchange(&g_state, KIT_STATE_INITIALIZING, KIT_STATE_UNINITIALIZED) != KIT_STATE_UNINITIALIZED) {
    while (g_state == KIT_STATE_INITIALIZING) SwitchToThread();
    if (g_state != KIT_STATE_READY) {
      SetLastError(ERROR_NOT_SUPPORTED);
      return FALSE;
    }
    return TRUE;
  }
  g_process = GetCurrentProcess();
  g_heap = HeapCreate(0, 0, 0);
  if (!g_heap) {
    kit_report_failure("HeapCreate", GetLastError());
    InterlockedExchange(&g_state, KIT_STATE_FAILED);
    return FALSE;
  }
  kit_bind_kernelbase();
  kit_resolve_title_hooks();
  kit_hook_title_virtual_free();
  kit_adopt_init_note();
  {
    char mode[16];
    DWORD n = GetEnvironmentVariableA("XMEM_KIT_ALIAS", mode, sizeof mode);
    if (n > 0 && n < sizeof mode) {
      if (lstrcmpiA(mode, "mirror") == 0) {
        g_alias_mirror = 1;
        g_alias_lazy = 1;
      } else if (lstrcmpiA(mode, "eager") == 0) {
        g_alias_mirror = 1;
        g_alias_lazy = 0;
      } else if (lstrcmpiA(mode, "adaptive") == 0) {
        g_alias_mirror = 1;
        g_alias_lazy = 1;
        g_alias_adaptive = 1;
      }
    }
    kit_note("alias mode, env bytes", (ULONGLONG)g_alias_mirror, (ULONGLONG)n);
    kit_note("alias lazy, eager bytes", (ULONGLONG)g_alias_lazy, (ULONGLONG)n);
    if (g_alias_adaptive) kit_note("alias adaptive, eager permille", 1, (ULONGLONG)KIT_ADAPT_EAGER_PERMILLE);
  }
  if (g_alias_mirror) kit_hook_title_read_file();
  if (g_alias_mirror) AddVectoredExceptionHandler(1, kit_alias_veh);
  if (!kit_bind_arena()) {
    kit_report_failure("arena: physical page APIs fail with ERROR_NOT_SUPPORTED", ERROR_NOT_SUPPORTED);
  }
  InterlockedExchange(&g_state, KIT_STATE_READY);
  return TRUE;
}

BOOL kit_ready(void) {
  if (g_state == KIT_STATE_READY) return TRUE;
  return kit_initialize();
}

static VOID kit_shutdown(void) {
  KIT_ROOT *r;
  ULONG i;
  ULONG_PTR p;
  if (g_state != KIT_STATE_READY) return;
  kit_phys_shutdown();
  for (i = 0; i < g_root_count; i++) {
    r = &g_root[i];
    for (p = 0; p < r->Pages; p++) if (r->Store && r->Store[p]) HeapFree(g_heap, 0, r->Store[p]);
    if (r->AliasWindow) HeapFree(g_heap, 0, r->AliasWindow);
    if (r->Occupied) HeapFree(g_heap, 0, r->Occupied);
    if (r->Base) VirtualFree(r->Base, 0, XMEM_MEM_RELEASE);
  }
  RtlZeroMemory(g_root, sizeof g_root);
  g_root_count = 0;
  g_total_pages = 0;
  if (g_adopted) HeapFree(g_heap, 0, g_adopted);
  g_adopted = NULL;
  g_adopted_cap = 0;
  g_adopted_live = 0;
  if (g_heap) {
    HeapDestroy(g_heap);
    g_heap = NULL;
  }
  g_state = KIT_STATE_UNINITIALIZED;
}


BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  switch (reason) {
    case DLL_PROCESS_ATTACH:
      DisableThreadLibraryCalls(instance);
      InitializeCriticalSection(&g_lock);
      g_lock_ready = TRUE;
      kit_note_free_low("low4g attach");
      return TRUE;
    case DLL_PROCESS_DETACH:
      if (!reserved) {
        kit_shutdown();
        if (g_lock_ready) DeleteCriticalSection(&g_lock);
      }
      return TRUE;
    default:
      return TRUE;
  }
}
