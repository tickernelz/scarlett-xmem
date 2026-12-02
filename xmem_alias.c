#include "xmem_internal.h"

static KIT_ALIAS_WINDOW *kit_alias_window(KIT_ROOT *r, ULONG_PTR window) {
  if (!r->AliasWindow || window >= r->WindowCount) return NULL;
  return &r->AliasWindow[window];
}

BOOL kit_alias_slot_lazy(KIT_ROOT *r, ULONG_PTR window) {
  KIT_ALIAS_WINDOW *aw;
  if (!g_alias_lazy) return FALSE;
  if (!g_alias_adaptive) return TRUE;
  aw = kit_alias_window(r, window);
  return !aw || aw->Mode == KIT_ALIAS_MODE_LAZY;
}

static VOID kit_alias_evaluate_window(KIT_ROOT *r, ULONG_PTR window) {
  KIT_ALIAS_WINDOW *aw = kit_alias_window(r, window);
  UINT32 permille;
  if (!aw) return;
  if (aw->Mode == KIT_ALIAS_MODE_EAGER) {
    if (aw->EagerRetired < KIT_ADAPT_REPROBE_PAGES) return;
    aw->Mode = KIT_ALIAS_MODE_LAZY;
    kit_note("alias window lazy, reprobe after pages", (ULONGLONG)window, (ULONGLONG)aw->EagerRetired);
    aw->Armed = 0;
    aw->Filled = 0;
    aw->EagerRetired = 0;
    return;
  }
  if (aw->Armed < KIT_ADAPT_MIN_PAGES) return;
  permille = (UINT32)(((UINT64)aw->Filled * 1000) / aw->Armed);
  if (permille >= KIT_ADAPT_EAGER_PERMILLE) {
    aw->Mode = KIT_ALIAS_MODE_EAGER;
    kit_note("alias window eager, filled permille", (ULONGLONG)window, (ULONGLONG)permille);
  }
  aw->Armed = 0;
  aw->Filled = 0;
}

VOID kit_alias_evaluate(VOID) {
  ULONG i;
  ULONG_PTR w;
  if (!g_alias_adaptive) return;
  for (i = 0; i < g_root_count; i++)
    for (w = 0; w < g_root[i].WindowCount; w++) kit_alias_evaluate_window(&g_root[i], w);
}

BOOL kit_alias_write_back(KIT_ROOT *r, ULONG_PTR slot) {
  PUCHAR va = r->Base + (slot << KIT_PAGE_SHIFT);
  ULONG_PTR pfn = r->SlotPfn[slot];
  KIT_ROOT *owner = kit_root_of_pfn(pfn);
  ULONG_PTR i = kit_pfn_index(pfn);
  MEMORY_BASIC_INFORMATION mbi;
  DWORD old = 0;
  if (r->SlotLazy[slot] == KIT_SLOT_LAZY_ARMED) return TRUE;
  if (!VirtualQuery(va, &mbi, sizeof mbi)) {
    kit_report_failure("alias write back: query", GetLastError());
    return FALSE;
  }
  if (mbi.Protect == PAGE_READONLY) return TRUE;
  if (owner->Home[i] && owner->Home[i] != (ULONG_PTR)va) {
    memcpy((PVOID)owner->Home[i], va, (SIZE_T)KIT_PAGE);
    kit_count_copy();
  } else {
    if (!owner->Store[i]) owner->Store[i] = (PUCHAR)HeapAlloc(g_heap, 0, (SIZE_T)KIT_PAGE);
    if (!owner->Store[i]) {
      kit_report_failure("alias write back: store", ERROR_NOT_ENOUGH_MEMORY);
      return FALSE;
    }
    memcpy(owner->Store[i], va, (SIZE_T)KIT_PAGE);
    kit_count_copy();
    owner->HasData[i] = 1;
  }
  if (!VirtualProtect(va, (SIZE_T)KIT_PAGE, PAGE_READONLY, &old)) {
    kit_report_failure("alias write back: re-arm", GetLastError());
    return FALSE;
  }
  r->SlotAlias[slot] = KIT_ALIAS_WATCHED;
  g_stats.AliasSyncs++;
  return TRUE;
}

BOOL kit_alias_guard(PUCHAR page) {
  DWORD old = 0;
  if (!VirtualProtect(page, (SIZE_T)KIT_PAGE, PAGE_NOACCESS, &old)) {
    kit_report_failure("alias: guard", GetLastError());
    return FALSE;
  }
  g_stats.AliasLazyArms++;
  return TRUE;
}

BOOL kit_alias_fill(PUCHAR page, KIT_ROOT *owner, ULONG_PTR i) {
  PUCHAR src = owner->Home[i] ? (PUCHAR)owner->Home[i] : owner->Store[i];
  DWORD old = 0;
  if (!VirtualProtect(page, (SIZE_T)KIT_PAGE, PAGE_READWRITE, &old)) {
    kit_report_failure("alias: fill access", GetLastError());
    return FALSE;
  }
  if (src && src != page) { memcpy(page, src, (SIZE_T)KIT_PAGE); kit_count_copy(); }
  else if (!src) RtlZeroMemory(page, (SIZE_T)KIT_PAGE);
  g_stats.Fills++;
  if (!VirtualProtect(page, (SIZE_T)KIT_PAGE, PAGE_READONLY, &old)) {
    kit_report_failure("alias: write watch", GetLastError());
    return FALSE;
  }
  return TRUE;
}

static BOOL kit_alias_lazy_fill(KIT_ROOT *r, ULONG_PTR slot) {
  PUCHAR va = r->Base + (slot << KIT_PAGE_SHIFT);
  KIT_ROOT *owner = kit_root_of_pfn(r->SlotPfn[slot]);
  ULONG_PTR i = kit_pfn_index(r->SlotPfn[slot]);
  DWORD old = 0;
  if (!VirtualProtect(va, (SIZE_T)KIT_PAGE, PAGE_READWRITE, &old)) return FALSE;
  if (!kit_alias_fill(va, owner, i)) return FALSE;
  r->SlotLazy[slot] = KIT_SLOT_LAZY_FILLED;
  g_stats.AliasLazyFaults++;
  kit_note_alias_summary("lazy fault");
  return TRUE;
}

static BOOL kit_alias_open_page(KIT_ROOT *r, ULONG_PTR slot, ULONG_PTR page_at, BOOL write) {
  DWORD old = 0;
  if (r->SlotLazy[slot] == KIT_SLOT_LAZY_ARMED) {
    if (!kit_alias_lazy_fill(r, slot)) return FALSE;
    if (!write) return TRUE;
  }
  if (!VirtualProtect((PVOID)page_at, (SIZE_T)KIT_PAGE, PAGE_READWRITE, &old)) return FALSE;
  r->SlotAlias[slot] = KIT_ALIAS_OPEN;
  return TRUE;
}

LONG CALLBACK kit_alias_veh(EXCEPTION_POINTERS *info) {
  EXCEPTION_RECORD *rec;
  ULONG_PTR at, page_at;
  ULONG i;
  if (!info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
  rec = info->ExceptionRecord;
  if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  if (rec->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;
  at = rec->ExceptionInformation[1];
  page_at = at & ~(ULONG_PTR)(KIT_PAGE - 1);
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    ULONG_PTR slot;
    if (page_at < (ULONG_PTR)r->Base || page_at >= (ULONG_PTR)r->Base + r->Size) continue;
    slot = kit_slot_of(r, (PUCHAR)page_at);
    if (!r->SlotAlias || !r->SlotAlias[slot]) return EXCEPTION_CONTINUE_SEARCH;
    return kit_alias_open_page(r, slot, page_at, rec->ExceptionInformation[0] != 0) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

BOOL kit_alias_touches(PVOID at, SIZE_T bytes) {
  ULONG_PTR begin = (ULONG_PTR)at;
  ULONG_PTR end = begin + bytes;
  ULONG i;
  if (!bytes || end < begin) return FALSE;
  for (i = 0; i < g_root_count; i++) {
    ULONG_PTR lo = (ULONG_PTR)g_root[i].Base;
    if (g_root[i].SlotAlias && end > lo && begin < lo + g_root[i].Size) return TRUE;
  }
  return FALSE;
}

static ULONG_PTR kit_alias_open_run(KIT_ROOT *r, ULONG_PTR from, ULONG_PTR to) {
  DWORD old = 0;
  ULONG_PTR page;
  if (!from || to <= from) return 0;
  if (VirtualProtect((PVOID)from, (SIZE_T)(to - from), PAGE_READWRITE, &old)) return (to - from) >> KIT_PAGE_SHIFT;
  kit_report_failure("alias: open pages for a read", GetLastError());
  for (page = from; page < to; page += KIT_PAGE) {
    ULONG_PTR slot = kit_slot_of(r, (PUCHAR)page);
    r->SlotAlias[slot] = KIT_ALIAS_WATCHED;
    if (r->SlotLazy[slot] == KIT_SLOT_LAZY_PENDING) r->SlotLazy[slot] = KIT_SLOT_LAZY_ARMED;
  }
  return 0;
}

ULONG_PTR kit_alias_prepare_write(PVOID at, SIZE_T bytes, BOOL skip_covered) {
  ULONG_PTR begin = (ULONG_PTR)at & ~(ULONG_PTR)(KIT_PAGE - 1);
  ULONG_PTR end = (ULONG_PTR)at + bytes;
  ULONG_PTR opened = 0;
  ULONG i;
  if (!bytes || end < (ULONG_PTR)at) return 0;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    ULONG_PTR lo = (ULONG_PTR)r->Base;
    ULONG_PTR hi = lo + r->Size;
    ULONG_PTR page, run = 0, run_limit = 0;
    if (!r->SlotAlias || end <= lo || begin >= hi) continue;
    for (page = begin < lo ? lo : begin; page < end && page < hi; page += KIT_PAGE) {
      ULONG_PTR slot = kit_slot_of(r, (PUCHAR)page);
      if (r->SlotAlias[slot] != KIT_ALIAS_WATCHED) {
        opened += kit_alias_open_run(r, run, page);
        run = 0;
        continue;
      }
      if (run && page >= run_limit) {
        opened += kit_alias_open_run(r, run, page);
        run = 0;
      }
      if (r->SlotLazy[slot] == KIT_SLOT_LAZY_ARMED) {
        if (skip_covered && page >= (ULONG_PTR)at && page + KIT_PAGE <= end) {
          r->SlotLazy[slot] = KIT_SLOT_LAZY_PENDING;
        } else if (!kit_alias_lazy_fill(r, slot)) {
          opened += kit_alias_open_run(r, run, page);
          run = 0;
          continue;
        }
      }
      r->SlotAlias[slot] = KIT_ALIAS_OPEN;
      if (!run) {
        run = page;
        run_limit = lo + (kit_window_of_slot(r, slot) + 1) * r->WindowBytes;
      }
    }
    opened += kit_alias_open_run(r, run, page < hi ? page : hi);
  }
  return opened;
}

VOID kit_alias_finish_write(PVOID at, SIZE_T bytes, SIZE_T written) {
  ULONG_PTR begin = (ULONG_PTR)at & ~(ULONG_PTR)(KIT_PAGE - 1);
  ULONG_PTR end = (ULONG_PTR)at + bytes;
  ULONG_PTR landed = (ULONG_PTR)at + (written < bytes ? written : bytes);
  ULONG i;
  if (!bytes || end < (ULONG_PTR)at) return;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    ULONG_PTR lo = (ULONG_PTR)r->Base;
    ULONG_PTR hi = lo + r->Size;
    ULONG_PTR page;
    if (!r->SlotAlias || end <= lo || begin >= hi) continue;
    for (page = begin < lo ? lo : begin; page < end && page < hi; page += KIT_PAGE) {
      ULONG_PTR slot = kit_slot_of(r, (PUCHAR)page);
      if (r->SlotLazy[slot] != KIT_SLOT_LAZY_PENDING) continue;
      if (landed < page + KIT_PAGE) {
        KIT_ROOT *owner = kit_root_of_pfn(r->SlotPfn[slot]);
        ULONG_PTR k = kit_pfn_index(r->SlotPfn[slot]);
        PUCHAR src = owner->Home[k] ? (PUCHAR)owner->Home[k] : owner->Store[k];
        SIZE_T keep = landed > page ? (SIZE_T)(landed - page) : 0;
        if (src && src != (PUCHAR)page) memcpy((PUCHAR)page + keep, src + keep, (SIZE_T)KIT_PAGE - keep);
        else if (!src) RtlZeroMemory((PUCHAR)page + keep, (SIZE_T)KIT_PAGE - keep);
        kit_count_copy();
      }
      r->SlotLazy[slot] = KIT_SLOT_LAZY_FILLED;
      g_stats.AliasLazyFaults++;
    }
  }
}

BOOL kit_unmap_slot(KIT_ROOT *r, ULONG_PTR slot) {
  PUCHAR va = r->Base + (slot << KIT_PAGE_SHIFT);
  ULONG_PTR pfn = r->SlotPfn[slot];
  KIT_ROOT *owner = kit_root_of_pfn(pfn);
  ULONG_PTR i;
  if (r->SlotState[slot] != KIT_SLOT_MAPPED) return TRUE;
  i = kit_pfn_index(pfn);
  if (r->SlotAlias[slot]) {
    ULONG_PTR window = kit_window_of_slot(r, slot);
    UCHAR lazy = r->SlotLazy[slot];
    KIT_ALIAS_WINDOW *aw;
    if (!kit_alias_write_back(r, slot)) return FALSE;
    aw = kit_alias_window(r, window);
    if (aw) {
      if (lazy) {
        aw->Armed++;
        if (lazy == KIT_SLOT_LAZY_FILLED) aw->Filled++;
      } else {
        aw->EagerRetired++;
      }
    }
    r->SlotAlias[slot] = 0;
    r->SlotLazy[slot] = 0;
    if (owner->MapCount[i]) owner->MapCount[i]--;
    if (!owner->MapCount[i]) owner->Home[i] = 0;
    r->SlotPfn[slot] = 0;
    r->SlotState[slot] = KIT_SLOT_RESERVED;
    g_stats.Unmaps++;
    return TRUE;
  }
  if (!owner->Store[i]) owner->Store[i] = (PUCHAR)HeapAlloc(g_heap, 0, (SIZE_T)KIT_PAGE);
  if (!owner->Store[i]) {
    kit_report_failure("unmap: store", ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
  }
  memcpy(owner->Store[i], va, (SIZE_T)KIT_PAGE);
  kit_count_copy();
  owner->HasData[i] = 1;
  if (owner->MapCount[i]) owner->MapCount[i]--;
  owner->Home[i] = 0;
  r->SlotPfn[slot] = 0;
  r->SlotState[slot] = KIT_SLOT_RESERVED;
  g_stats.Unmaps++;
  return TRUE;
}
