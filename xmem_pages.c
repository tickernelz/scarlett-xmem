#include "xmem_internal.h"

BOOL kit_pfn_valid(ULONG_PTR pfn) {
  KIT_ROOT *r = kit_root_of_pfn(pfn);
  return r && kit_pfn_index(pfn) < r->Pages && r->Occupied[kit_pfn_index(pfn)] != 0;
}

ULONG_PTR kit_pfn_index(ULONG_PTR pfn) {
  KIT_ROOT *r = kit_root_of_pfn(pfn);
  return r ? pfn / KIT_PFN_GRANULE - r->PfnBase - 1 : 0;
}

static BOOL kit_arena_ready(void) {
  return g_root_count != 0;
}

static BOOL kit_take_from_span(KIT_SPAN *s, ULONG_PTR count, ULONG_PTR align, ULONG_PTR *out) {
  KIT_ROOT *r = kit_root_of_addr(s->Base);
  ULONG_PTR base = kit_slot_of(r, s->Base);
  ULONG_PTR start, k, run;
  for (start = 0; start + count <= (s->Size >> KIT_PAGE_SHIFT); start++) {
    if (align > 1 && ((base + start) % align) != 0) continue;
    run = 0;
    while (run < count && r->SlotState[base + start + run] == KIT_SLOT_RESERVED && !r->Occupied[base + start + run]) run++;
    if (run < count) continue;
    for (k = 0; k < count; k++) {
      r->Occupied[base + start + k] = 1;
      out[k] = (r->PfnBase + base + start + k + 1) * KIT_PFN_GRANULE;
    }
    return TRUE;
  }
  return FALSE;
}

static BOOL kit_take_reserved(ULONG_PTR count, ULONG_PTR align, ULONG_PTR *out, KIT_ROOT *hint) {
  ULONG i, pass;
  for (pass = 0; pass < 2; pass++) {
    for (i = 0; i < g_span_count; i++) {
      KIT_SPAN *s = &g_spans[i];
      if (!s->InArena || !s->Placeholder) continue;
      if ((pass == 0) != (hint != NULL && kit_root_of_addr(s->Base) == hint)) continue;
      if (kit_take_from_span(s, count, align, out)) return TRUE;
    }
  }
  return FALSE;
}

static BOOL kit_take_free_in(KIT_ROOT *r, ULONG_PTR count, ULONG_PTR align, ULONG_PTR *out) {
  ULONG_PTR k, slot;
  for (slot = 0; slot + count <= r->Pages; slot += align) {
    for (k = 0; k < count; k++) if (r->Occupied[slot + k] || r->SlotState[slot + k] != KIT_SLOT_FREE) break;
      if (k < count) continue;
      for (k = 0; k < count; k++) {
        r->Occupied[slot + k] = 1;
        out[k] = (r->PfnBase + slot + k + 1) * KIT_PFN_GRANULE;
      }
      return TRUE;
    }
  return FALSE;
}

static BOOL kit_take_free(ULONG_PTR count, ULONG_PTR align, ULONG_PTR *out, KIT_ROOT *hint) {
  ULONG i;
  if (hint && kit_take_free_in(hint, count, align, out)) return TRUE;
  for (i = 0; i < g_root_count; i++) {
    if (&g_root[i] == hint) continue;
    if (kit_take_free_in(&g_root[i], count, align, out)) return TRUE;
  }
  return FALSE;
}

__declspec(dllexport) BOOL WINAPI XMemAllocatePhysicalPages(ULONGLONG xmem_flags, PULONG_PTR number_of_pages, PULONG_PTR page_array) {
  ULONG_PTR want, i;
  BOOL clusters = (xmem_flags & 0x20000000ULL) != 0;
  ULONG_PTR step = clusters ? KIT_CLUSTER_PAGES : 1;
  if (!kit_ready() || !number_of_pages || !page_array || !kit_arena_ready()) {
    kit_report_failure("XMemAllocatePhysicalPages: bad arguments or arena unavailable", ERROR_NOT_SUPPORTED);
    SetLastError(number_of_pages && page_array ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  want = number_of_pages[0];
  number_of_pages[0] = 0;
  if (want == 0) return TRUE;
  if (clusters && (want % KIT_CLUSTER_PAGES) != 0) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  EnterCriticalSection(&g_lock);
  {
    KIT_ROOT *hint = NULL;
    if (kit_take_reserved(want, step, &page_array[0], NULL)) {
      number_of_pages[0] = want;
      g_stats.PagesFromReserve += want;
    } else {
      while (number_of_pages[0] + step <= want && kit_take_reserved(step, step, &page_array[number_of_pages[0]], hint)) {
        number_of_pages[0] += step;
        g_stats.PagesFromReserve += step;
        if (!hint) hint = kit_root_of_pfn(page_array[0]);
      }
      while (number_of_pages[0] + step <= want && kit_take_free(step, step, &page_array[number_of_pages[0]], hint)) {
        number_of_pages[0] += step;
        g_stats.PagesFromPool += step;
      }
    }
  }
  LeaveCriticalSection(&g_lock);
  kit_trace_map(2, NULL, number_of_pages[0] ? page_array[0] : 0, (PVOID)(ULONG_PTR)number_of_pages[0]);
  if (number_of_pages[0]) {
    ULONG ri;
    ULONG_PTR per[KIT_ROOTS];
    RtlZeroMemory(per, sizeof per);
    for (i = 0; i < number_of_pages[0]; i++) for (ri = 0; ri < g_root_count; ri++) per[ri] += kit_root_of_pfn(page_array[i]) == &g_root[ri];
    for (ri = 0; ri < g_root_count; ri++) kit_note("alloc per root", (ULONGLONG)ri, (ULONGLONG)per[ri]);
    kit_note("alloc first last", (ULONGLONG)page_array[0], (ULONGLONG)page_array[number_of_pages[0] - 1]);
  }
  if (number_of_pages[0] == 0) {
    kit_report_failure("XMemAllocatePhysicalPages: arena exhausted", ERROR_NOT_ENOUGH_MEMORY);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
  }
  SetLastError(ERROR_SUCCESS);
  return TRUE;
}

static BOOL kit_map_one(PUCHAR page, ULONG_PTR pfn) {
  KIT_ROOT *r = kit_root_of_addr(page);
  ULONG_PTR slot = kit_slot_of(r, page);
  KIT_ROOT *owner = kit_root_of_pfn(pfn);
  ULONG_PTR i;
  if (!kit_pfn_valid(pfn)) {
    kit_report_failure("map: invalid page number", ERROR_INVALID_PARAMETER);
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  i = kit_pfn_index(pfn);
  if (owner->MapCount[i] && owner->Home[i] == (ULONG_PTR)page) {
    g_stats.IdentityMaps++;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
  }
  if (owner->MapCount[i] && !g_alias_mirror) {
    g_stats.AliasRefused++;
    kit_note("map refused: page already mapped", (ULONGLONG)pfn, (ULONGLONG)(ULONG_PTR)page);
    kit_note("map refused: home of pfn, requested va", (ULONGLONG)owner->Home[i], (ULONGLONG)(ULONG_PTR)page);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  if (r->SlotState[slot] == KIT_SLOT_MAPPED && !kit_unmap_slot(r, slot)) return FALSE;
  if (!kit_window_activate(r, kit_window_of_slot(r, slot))) {
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  if (owner->MapCount[i]) {
    BOOL lazy = kit_alias_slot_lazy(r, kit_window_of_slot(r, slot));
    if (!(lazy ? kit_alias_guard(page) : kit_alias_fill(page, owner, i))) {
      SetLastError(ERROR_NOT_SUPPORTED);
      return FALSE;
    }
    r->SlotState[slot] = KIT_SLOT_MAPPED;
    r->SlotUsed[slot] = 1;
    r->SlotAlias[slot] = KIT_ALIAS_WATCHED;
    r->SlotLazy[slot] = (UCHAR)(lazy ? KIT_SLOT_LAZY_ARMED : KIT_SLOT_EAGER);
    r->SlotPfn[slot] = pfn;
    owner->MapCount[i]++;
    g_stats.AliasMirrors++;
    if (g_stats.AliasMirrors <= 4) kit_note("alias mirror pfn, va", (ULONGLONG)pfn, (ULONGLONG)(ULONG_PTR)page);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
  }
  if (r->SlotUsed[slot]) {
    if (owner->Store[i]) { memcpy(page, owner->Store[i], (SIZE_T)KIT_PAGE); kit_count_copy(); }
    else RtlZeroMemory(page, (SIZE_T)KIT_PAGE);
    g_stats.Fills++;
  }
  r->SlotState[slot] = KIT_SLOT_MAPPED;
  r->SlotUsed[slot] = 1;
  r->SlotLazy[slot] = 0;
  owner->Home[i] = (ULONG_PTR)page;
  owner->MapCount[i] = 1;
  r->SlotPfn[slot] = pfn;
  g_stats.Maps++;
  return TRUE;
}

static BOOL kit_unmap_page(PUCHAR page) {
  KIT_ROOT *r = kit_root_of_addr(page);
  if (!r) return FALSE;
  return kit_unmap_slot(r, kit_slot_of(r, page));
}

typedef struct _KIT_PHYS_ALLOC {
  PUCHAR Va;
  ULONG_PTR Pages;
  PULONG_PTR Pfns;
  KIT_ROOT *Root;
  ULONG_PTR Slot;
} KIT_PHYS_ALLOC;

static KIT_PHYS_ALLOC *g_phys_allocs;
static ULONG g_phys_alloc_count;
static ULONG g_phys_alloc_cap;

static BOOL kit_phys_find_run(KIT_ROOT *r, ULONG_PTR pages, SIZE_T min_alignment, ULONG_PTR *slot_out) {
  ULONG_PTR c, run;
  for (c = 0; c + pages <= r->Pages; c++) {
    PUCHAR at = r->Base + (SIZE_T)(c << KIT_PAGE_SHIFT);
    if (((ULONG_PTR)at & ((ULONG_PTR)min_alignment - 1)) != 0) continue;
    if (!r->WindowActive[kit_window_of_slot(r, c)]) continue;
    if (kit_window_of_slot(r, c) != kit_window_of_slot(r, c + pages - 1)) continue;
    run = 0;
    while (run < pages && r->SlotState[c + run] == KIT_SLOT_FREE) run++;
    if (run < pages) {
      c += run;
      continue;
    }
    *slot_out = c;
    return TRUE;
  }
  return FALSE;
}

static BOOL kit_phys_unmap_slot(KIT_ROOT *r, ULONG_PTR slot) {
  ULONG_PTR pfn;
  KIT_ROOT *owner;
  ULONG_PTR i;
  if (r->SlotState[slot] != KIT_SLOT_MAPPED) return TRUE;
  if (r->SlotAlias[slot]) return kit_unmap_slot(r, slot);
  pfn = r->SlotPfn[slot];
  if (pfn) {
    owner = kit_root_of_pfn(pfn);
    if (owner) {
      i = kit_pfn_index(pfn);
      if (owner->Home[i] == (ULONG_PTR)(r->Base + (SIZE_T)(slot << KIT_PAGE_SHIFT))) {
        if (owner->MapCount[i]) owner->MapCount[i]--;
        owner->Home[i] = 0;
      }
    }
  }
  r->SlotPfn[slot] = 0;
  r->SlotLazy[slot] = 0;
  g_stats.Unmaps++;
  return TRUE;
}

static VOID kit_phys_release_pages(PULONG_PTR pfns, ULONG_PTR count) {
  ULONG_PTR i;
  for (i = 0; i < count; i++) {
    KIT_ROOT *owner = kit_root_of_pfn(pfns[i]);
    ULONG_PTR k = kit_pfn_index(pfns[i]);
    if (owner->MapCount[k]) continue;
    if (owner->Store[k]) HeapFree(g_heap, 0, owner->Store[k]);
    owner->Store[k] = NULL;
    owner->HasData[k] = 0;
    owner->Occupied[k] = 0;
  }
}

static BOOL kit_phys_register(PUCHAR va, PULONG_PTR pfns, ULONG_PTR pages, KIT_ROOT *r, ULONG_PTR slot) {
  if (g_phys_alloc_count == g_phys_alloc_cap) {
    ULONG cap = g_phys_alloc_cap ? g_phys_alloc_cap * 2 : 8;
    KIT_PHYS_ALLOC *next = (KIT_PHYS_ALLOC *)HeapAlloc(g_heap, 0, (SIZE_T)(cap * sizeof *next));
    if (!next) return FALSE;
    if (g_phys_allocs) {
      memcpy(next, g_phys_allocs, (SIZE_T)(g_phys_alloc_count * sizeof *next));
      HeapFree(g_heap, 0, g_phys_allocs);
    }
    g_phys_allocs = next;
    g_phys_alloc_cap = cap;
  }
  g_phys_allocs[g_phys_alloc_count].Va = va;
  g_phys_allocs[g_phys_alloc_count].Pages = pages;
  g_phys_allocs[g_phys_alloc_count].Pfns = pfns;
  g_phys_allocs[g_phys_alloc_count].Root = r;
  g_phys_allocs[g_phys_alloc_count].Slot = slot;
  g_phys_alloc_count++;
  return TRUE;
}

PVOID kit_phys_alloc(SIZE_T size, SIZE_T alignment) {
  ULONG_PTR pages = (ULONG_PTR)(size >> KIT_PAGE_SHIFT) + (((size & ((SIZE_T)KIT_PAGE - 1)) != 0) ? 1 : 0);
  SIZE_T min_alignment = alignment < (SIZE_T)KIT_PAGE ? (SIZE_T)KIT_PAGE : alignment;
  PULONG_PTR pfns;
  KIT_ROOT *r = NULL;
  ULONG_PTR slot = 0, i, taken = 0, mapped = 0;
  PUCHAR va;
  ULONG order;
  if (pages == 0) pages = 1;
  if (g_root_count == 0) {
    kit_report_failure("XMemAllocDefault: physical arena unavailable", ERROR_NOT_SUPPORTED);
    SetLastError(ERROR_NOT_SUPPORTED);
    return NULL;
  }
  pfns = (PULONG_PTR)HeapAlloc(g_heap, 0, (SIZE_T)(pages * sizeof *pfns));
  if (!pfns) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  EnterCriticalSection(&g_lock);
  for (order = 0; order < KIT_ROOTS && !r; order++) {
    KIT_ROOT *cand = &g_root[order == 0 ? KIT_ROOT_BIG : KIT_ROOT_LOW];
    if (!cand->Base || pages > cand->Pages) continue;
    if (kit_phys_find_run(cand, pages, min_alignment, &slot)) r = cand;
  }
  if (!r) {
    LeaveCriticalSection(&g_lock);
    HeapFree(g_heap, 0, pfns);
    kit_report_failure("XMemAllocDefault: no free run for the physical allocation", ERROR_NOT_ENOUGH_MEMORY);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  va = r->Base + (SIZE_T)(slot << KIT_PAGE_SHIFT);
  for (i = 0; i < pages; i++) r->SlotState[slot + i] = KIT_SLOT_RESERVED;
  while (taken < pages && kit_take_free(1, 1, pfns + taken, r)) taken++;
  if (taken == pages) {
    for (i = 0; i < pages; i++) {
      if (!kit_map_one(va + (SIZE_T)(i << KIT_PAGE_SHIFT), pfns[i])) break;
      mapped++;
    }
  }
  if (mapped != pages || !kit_phys_register(va, pfns, pages, r, slot)) {
    for (i = 0; i < pages; i++) kit_phys_unmap_slot(r, slot + i);
    for (i = 0; i < pages; i++) r->SlotState[slot + i] = KIT_SLOT_FREE;
    kit_phys_release_pages(pfns, taken);
    LeaveCriticalSection(&g_lock);
    HeapFree(g_heap, 0, pfns);
    kit_report_failure("XMemAllocDefault: physical allocation failed", ERROR_NOT_ENOUGH_MEMORY);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  LeaveCriticalSection(&g_lock);
  kit_note("physical alloc", (ULONGLONG)(ULONG_PTR)va, (ULONGLONG)pages);
  SetLastError(ERROR_SUCCESS);
  return va;
}

BOOL kit_phys_free(PVOID address) {
  ULONG idx;
  KIT_PHYS_ALLOC a;
  ULONG_PTR i;
  EnterCriticalSection(&g_lock);
  for (idx = 0; idx < g_phys_alloc_count; idx++) if ((PUCHAR)address == g_phys_allocs[idx].Va) break;
  if (idx == g_phys_alloc_count) {
    LeaveCriticalSection(&g_lock);
    return FALSE;
  }
  a = g_phys_allocs[idx];
  for (i = 0; i < a.Pages; i++) {
    if (!kit_phys_unmap_slot(a.Root, a.Slot + i)) {
      kit_report_failure("XMemFreeDefault: physical page unmap", ERROR_NOT_ENOUGH_MEMORY);
      LeaveCriticalSection(&g_lock);
      return TRUE;
    }
  }
  for (i = 0; i < a.Pages; i++) a.Root->SlotState[a.Slot + i] = KIT_SLOT_FREE;
  kit_phys_release_pages(a.Pfns, a.Pages);
  HeapFree(g_heap, 0, a.Pfns);
  g_phys_allocs[idx] = g_phys_allocs[--g_phys_alloc_count];
  LeaveCriticalSection(&g_lock);
  return TRUE;
}

VOID kit_phys_shutdown(void) {
  ULONG i;
  for (i = 0; i < g_phys_alloc_count; i++) if (g_phys_allocs[i].Pfns) HeapFree(g_heap, 0, g_phys_allocs[i].Pfns);
  if (g_phys_allocs) HeapFree(g_heap, 0, g_phys_allocs);
  g_phys_allocs = NULL;
  g_phys_alloc_count = 0;
  g_phys_alloc_cap = 0;
}

__declspec(dllexport) BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR number_of_pages, PULONG_PTR page_array) {
  InterlockedIncrement(&g_xmem_free_physical_calls);
  ULONG_PTR i;
  KIT_ROOT *r;
  if (!kit_ready()) return FALSE;
  if (!page_array || !number_of_pages) {
    SetLastError(number_of_pages ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS);
    return page_array != NULL;
  }
  EnterCriticalSection(&g_lock);
  for (i = 0; i < number_of_pages; i++) {
    if (!kit_pfn_valid(page_array[i])) {
      kit_report_failure("XMemFreePhysicalPages: unknown page number", ERROR_INVALID_PARAMETER);
      LeaveCriticalSection(&g_lock);
      SetLastError(ERROR_INVALID_PARAMETER);
      return FALSE;
    }
    r = kit_root_of_pfn(page_array[i]);
    if (r->MapCount[kit_pfn_index(page_array[i])] != 0) {
      kit_report_failure("XMemFreePhysicalPages: page still mapped", ERROR_BUSY);
      LeaveCriticalSection(&g_lock);
      SetLastError(ERROR_BUSY);
      return FALSE;
    }
  }
  for (i = 0; i < number_of_pages; i++) {
    r = kit_root_of_pfn(page_array[i]);
    if (r->Store[kit_pfn_index(page_array[i])]) HeapFree(g_heap, 0, r->Store[kit_pfn_index(page_array[i])]);
    r->Store[kit_pfn_index(page_array[i])] = NULL;
    r->HasData[kit_pfn_index(page_array[i])] = 0;
    r->Occupied[kit_pfn_index(page_array[i])] = 0;
  }
  LeaveCriticalSection(&g_lock);
  SetLastError(ERROR_SUCCESS);
  return TRUE;
}

static BOOL kit_inside_span(const KIT_SPAN *span, PUCHAR page, ULONG_PTR count) {
  if ((ULONG_PTR)page & ((SIZE_T)KIT_PAGE - 1)) return FALSE;
  if (page < span->Base || page >= span->Base + span->Size) return FALSE;
  return (SIZE_T)count <= (span->Size - (SIZE_T)(page - span->Base)) >> KIT_PAGE_SHIFT;
}

static BOOL kit_store_page_outside(PUCHAR page, BOOL release_va) {
  ULONG i;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *owner = &g_root[i];
    ULONG_PTR k;
    for (k = 0; k < owner->Pages; k++) {
      if (!owner->MapCount[k] || owner->Home[k] != (ULONG_PTR)page) continue;
      if (!owner->Store[k]) owner->Store[k] = (PUCHAR)HeapAlloc(g_heap, 0, (SIZE_T)KIT_PAGE);
      if (!owner->Store[k]) {
        kit_report_failure("outside unmap: store", ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
      }
      memcpy(owner->Store[k], page, (SIZE_T)KIT_PAGE);
      kit_count_copy();
      owner->HasData[k] = 1;
      owner->Home[k] = 0;
      owner->MapCount[k] = 0;
      if (release_va && !VirtualFree(page, (SIZE_T)KIT_PAGE, XMEM_MEM_RELEASE | XMEM_MEM_PRESERVE_PLACEHOLDER)) {
        kit_report_failure("outside unmap: restore placeholder", GetLastError());
        return FALSE;
      }
      g_stats.Unmaps++;
      return TRUE;
    }
  }
  return TRUE;
}

VOID kit_outside_forget_span(KIT_SPAN *span) {
  SIZE_T pages = span->Size >> KIT_PAGE_SHIFT;
  SIZE_T s;
  if (!span->SlotPfn) return;
  for (s = 0; s < pages; s++) {
    ULONG_PTR pfn = span->SlotPfn[s];
    PUCHAR at = span->Base + (s << KIT_PAGE_SHIFT);
    KIT_ROOT *owner;
    ULONG_PTR k;
    MEMORY_BASIC_INFORMATION mbi;
    if (!pfn) continue;
    owner = kit_root_of_pfn(pfn);
    if (!owner) continue;
    k = kit_pfn_index(pfn);
    if (owner->Home[k] != (ULONG_PTR)at) continue;
    if (VirtualQuery(at, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
      if (!owner->Store[k]) owner->Store[k] = (PUCHAR)HeapAlloc(g_heap, 0, (SIZE_T)KIT_PAGE);
      if (owner->Store[k]) {
        memcpy(owner->Store[k], at, (SIZE_T)KIT_PAGE);
        kit_count_copy();
        owner->HasData[k] = 1;
      }
    }
    owner->Home[k] = 0;
    owner->MapCount[k] = 0;
    g_stats.Unmaps++;
  }
}

static ULONG_PTR *kit_outside_table(KIT_SPAN *span) {
  if (!span->SlotPfn) {
    SIZE_T pages = span->Size >> KIT_PAGE_SHIFT;
    span->SlotPfn = (ULONG_PTR *)HeapAlloc(g_heap, HEAP_ZERO_MEMORY, sizeof(ULONG_PTR) * pages);
    if (!span->SlotPfn) {
      kit_report_failure("outside table: heap", ERROR_NOT_ENOUGH_MEMORY);
      return NULL;
    }
  }
  return span->SlotPfn;
}

static SIZE_T kit_outside_index(KIT_SPAN *span, PUCHAR page) {
  return (SIZE_T)(page - span->Base) >> KIT_PAGE_SHIFT;
}

static BOOL kit_outside_put(KIT_SPAN *span, PUCHAR page, ULONG_PTR pfn) {
  ULONG_PTR *table;
  if (!span) return FALSE;
  table = kit_outside_table(span);
  if (!table) return FALSE;
  table[kit_outside_index(span, page)] = pfn;
  return TRUE;
}

static ULONG_PTR kit_outside_pfn_of(KIT_SPAN *span, PUCHAR page) {
  if (!span || !span->SlotPfn) return 0;
  return span->SlotPfn[kit_outside_index(span, page)];
}

static VOID kit_outside_drop(KIT_SPAN *span, PUCHAR page) {
  if (!span || !span->SlotPfn) return;
  span->SlotPfn[kit_outside_index(span, page)] = 0;
}

BOOL kit_outside_resolve(PUCHAR page, ULONG_PTR *pfn_out) {
  ULONG_PTR pfn = kit_outside_pfn_of(kit_span_find(page), page);
  if (!pfn) return FALSE;
  if (pfn_out) *pfn_out = pfn;
  return TRUE;
}

static BOOL kit_outside_release_va(KIT_SPAN *span, PUCHAR page) {
  ULONG_PTR pfn = kit_outside_pfn_of(span, page);
  if (pfn) {
    KIT_ROOT *owner = kit_root_of_pfn(pfn);
    ULONG_PTR k = kit_pfn_index(pfn);
    if (owner && owner->MapCount[k] && owner->Home[k] == (ULONG_PTR)page) {
      if (!owner->Store[k]) owner->Store[k] = (PUCHAR)HeapAlloc(g_heap, 0, (SIZE_T)KIT_PAGE);
      if (!owner->Store[k]) {
        kit_report_failure("outside release: store", ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
      }
      memcpy(owner->Store[k], page, (SIZE_T)KIT_PAGE);
      kit_count_copy();
      owner->HasData[k] = 1;
      owner->Home[k] = 0;
      owner->MapCount[k] = 0;
    }
    kit_outside_drop(span, page);
    if (!VirtualFree(page, (SIZE_T)KIT_PAGE, XMEM_MEM_RELEASE | XMEM_MEM_PRESERVE_PLACEHOLDER)) {
      kit_report_failure("outside release: restore placeholder", GetLastError());
      return FALSE;
    }
    g_stats.Unmaps++;
    return TRUE;
  }
  return kit_store_page_outside(page, TRUE);
}

static BOOL kit_unmap_page_outside(KIT_SPAN *span, PUCHAR page) {
  return kit_outside_release_va(span, page);
}

static VOID kit_fill_outside(PUCHAR page, ULONG_PTR pfn) {
  KIT_ROOT *owner = kit_root_of_pfn(pfn);
  ULONG_PTR i = kit_pfn_index(pfn);
  if (owner->Store[i]) { memcpy(page, owner->Store[i], (SIZE_T)KIT_PAGE); kit_count_copy(); }
  else RtlZeroMemory(page, (SIZE_T)KIT_PAGE);
  g_stats.Fills++;
  owner->Home[i] = (ULONG_PTR)page;
  owner->MapCount[i] = 1;
  g_stats.Maps++;
}

static BOOL kit_page_mapped_anywhere(ULONG_PTR pfn) {
  KIT_ROOT *owner = kit_root_of_pfn(pfn);
  return owner && owner->MapCount[kit_pfn_index(pfn)];
}

static ULONG_PTR kit_window_of_addr_value(ULONG_PTR at, ULONG_PTR *root_out) {
  ULONG i;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    if (at >= (ULONG_PTR)r->Base && at < (ULONG_PTR)r->Base + r->Size) {
      if (root_out) *root_out = i;
      return (at - (ULONG_PTR)r->Base) / r->WindowBytes;
    }
  }
  if (root_out) *root_out = ~(ULONG_PTR)0;
  return ~(ULONG_PTR)0;
}

static VOID kit_note_aliases(const char *what, ULONG_PTR n, PULONG_PTR page_array, PUCHAR va) {
  ULONG_PTR i, aliased = 0, first = 0, home = 0, home_root = 0, va_root = 0, home_win = 0, va_win = 0, first_at = 0;
  if (!page_array) return;
  for (i = 0; i < n; i++) {
    KIT_ROOT *owner;
    ULONG_PTR k;
    if (!kit_pfn_valid(page_array[i])) continue;
    owner = kit_root_of_pfn(page_array[i]);
    k = kit_pfn_index(page_array[i]);
    if (!owner->MapCount[k]) continue;
    if (!aliased) {
      first = page_array[i];
      home = owner->Home[k];
      first_at = (ULONG_PTR)(va + ((SIZE_T)i << KIT_PAGE_SHIFT));
      home_win = kit_window_of_addr_value(home, &home_root);
      va_win = kit_window_of_addr_value(first_at, &va_root);
    }
    aliased++;
  }
  if (!aliased) return;
  kit_note(what, aliased, n);
  kit_note("alias first pfn, requested va", first, first_at);
  kit_note("alias home va, window", home, home_win);
  kit_note("alias home root, requested root", home_root, va_root);
  kit_note("alias requested window", va_win, first_at);
}

static BOOL kit_commit_run_in_placeholder(KIT_SPAN *span, PUCHAR at, SIZE_T bytes) {
  PUCHAR base = span->Base;
  SIZE_T head = (SIZE_T)(at - base), total = span->Size;
  if (head + bytes > total) return FALSE;
  if (!kit_commit_placeholder_range(at, bytes, PAGE_READWRITE)) {
    kit_report_failure("outside commit: range is not placeholder", GetLastError() ? GetLastError() : ERROR_INVALID_ADDRESS);
    SetLastError(ERROR_INVALID_ADDRESS);
    return FALSE;
  }
  span->Placeholder = TRUE;
  return TRUE;
}

static VOID kit_mark_fresh_outside(PUCHAR page, ULONG_PTR pfn);

static BOOL kit_map_run_outside(KIT_SPAN *span, PUCHAR page, ULONG_PTR count, PULONG_PTR page_array) {
  ULONG_PTR i;
  BOOL alias = FALSE, fresh = TRUE;
  LARGE_INTEGER f, c0, c1;
  if (!page_array) {
    for (i = 0; i < count; i++) {
      if (!kit_outside_release_va(span, page + ((SIZE_T)i << KIT_PAGE_SHIFT))) return FALSE;
    }
    return TRUE;
  }
  for (i = 0; i < count; i++) {
    if (!kit_pfn_valid(page_array[i])) {
      kit_report_failure("outside map: invalid page number", ERROR_INVALID_PARAMETER);
      SetLastError(ERROR_INVALID_PARAMETER);
      return FALSE;
    }
    if (kit_page_mapped_anywhere(page_array[i])) alias = TRUE;
    else if (alias) {
      kit_report_failure("outside map: a run mixes mapped and unmapped pages", ERROR_NOT_SUPPORTED);
      SetLastError(ERROR_NOT_SUPPORTED);
      return FALSE;
    }
  }
  if (alias && !g_alias_mirror) {
    g_stats.AliasRefused++;
    kit_note("outside map refused: page already mapped", (ULONGLONG)page_array[0], (ULONGLONG)(ULONG_PTR)page);
    kit_note("outside map refused: home of pfn, requested va", (ULONGLONG)kit_root_of_pfn(page_array[0])->Home[kit_pfn_index(page_array[0])], (ULONGLONG)(ULONG_PTR)page);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  for (i = 0; i < count; i++) {
    if (!kit_outside_release_va(span, page + ((SIZE_T)i << KIT_PAGE_SHIFT))) return FALSE;
  }
  QueryPerformanceCounter(&c0);
  if (!kit_commit_run_in_placeholder(span, page, (SIZE_T)count << KIT_PAGE_SHIFT)) return FALSE;
  if (alias) {
    for (i = 0; i < count; i++) {
      KIT_ROOT *owner = kit_root_of_pfn(page_array[i]);
      ULONG_PTR k = kit_pfn_index(page_array[i]);
      PUCHAR at = page + ((SIZE_T)i << KIT_PAGE_SHIFT);
      PUCHAR src = owner->Home[k] ? (PUCHAR)owner->Home[k] : owner->Store[k];
      if (src && src != at) {
        memcpy(at, src, (SIZE_T)KIT_PAGE);
        kit_count_copy();
      } else if (!src) RtlZeroMemory(at, (SIZE_T)KIT_PAGE);
      if (!kit_outside_put(span, at, page_array[i])) {
        kit_report_failure("outside copy: page table", ERROR_NOT_ENOUGH_MEMORY);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
      }
      g_stats.Fills++;
    }
    QueryPerformanceCounter(&c1);
    QueryPerformanceFrequency(&f);
    kit_note("outside copy: pages", (ULONGLONG)count, (ULONGLONG)(ULONG_PTR)page);
    kit_note("outside copy ms*1000", (ULONGLONG)(((c1.QuadPart - c0.QuadPart) * 1000000) / f.QuadPart), (ULONGLONG)(ULONG_PTR)page);
    return TRUE;
  }
  for (i = 0; i < count; i++) {
    KIT_ROOT *owner = kit_root_of_pfn(page_array[i]);
    ULONG_PTR k = kit_pfn_index(page_array[i]);
    if (owner->Store[k] || owner->HasData[k]) {
      fresh = FALSE;
      break;
    }
  }
  if (!fresh) {
    for (i = 0; i < count; i++) kit_fill_outside(page + ((SIZE_T)i << KIT_PAGE_SHIFT), page_array[i]);
  } else {
    for (i = 0; i < count; i++) kit_mark_fresh_outside(page + ((SIZE_T)i << KIT_PAGE_SHIFT), page_array[i]);
  }
  for (i = 0; i < count; i++) {
    if (!kit_outside_put(span, page + ((SIZE_T)i << KIT_PAGE_SHIFT), page_array[i])) {
      kit_report_failure("outside map: page table", ERROR_NOT_ENOUGH_MEMORY);
      SetLastError(ERROR_NOT_ENOUGH_MEMORY);
      return FALSE;
    }
  }
  QueryPerformanceCounter(&c1);
  QueryPerformanceFrequency(&f);
  kit_note("virtual map run: pages, fresh, ms*1000", (ULONGLONG)count, (ULONGLONG)(fresh ? 1 : 0));
  kit_note("virtual map run ms*1000", (ULONGLONG)(((c1.QuadPart - c0.QuadPart) * 1000000) / f.QuadPart), (ULONGLONG)(ULONG_PTR)page);
  return TRUE;
}

static VOID kit_mark_fresh_outside(PUCHAR page, ULONG_PTR pfn) {
  KIT_ROOT *owner = kit_root_of_pfn(pfn);
  ULONG_PTR i = kit_pfn_index(pfn);
  owner->Home[i] = (ULONG_PTR)page;
  owner->MapCount[i] = 1;
  g_stats.Maps++;
}

static BOOL kit_map_one_outside(KIT_SPAN *span, PUCHAR page, ULONG_PTR pfn) {
  return kit_map_run_outside(span, page, 1, &pfn);
}

__declspec(dllexport) PVOID WINAPI XMemMapPhysicalPages(PVOID virtual_address, ULONG_PTR number_of_pages, PULONG_PTR page_array) {
  PUCHAR page = (PUCHAR)virtual_address;
  KIT_SPAN *span;
  ULONG_PTR i = 0;
  BOOL ok = TRUE;
  if (!page || !kit_ready() || !kit_arena_ready()) {
    kit_report_failure("XMemMapPhysicalPages: null address or arena unavailable", page ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
    SetLastError(page ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
    return NULL;
  }
  EnterCriticalSection(&g_lock);
  span = kit_span_find(page);
  if (span && span->Mappable) kit_note_aliases("alias pages in map", number_of_pages, page_array, page);
  if (!span || !span->Mappable || !kit_inside_span(span, page, number_of_pages)) {
    kit_report_failure("XMemMapPhysicalPages: address is not inside an xmem mappable reservation", ERROR_INVALID_ADDRESS);
    SetLastError(ERROR_INVALID_ADDRESS);
    LeaveCriticalSection(&g_lock);
    return NULL;
  }
  while (i < number_of_pages && ok) {
    if (!span->InArena) {
      ok = kit_map_run_outside(span, page, number_of_pages, page_array);
      i = ok ? number_of_pages : i;
    } else if (!page_array) ok = kit_unmap_page(page + ((SIZE_T)i << KIT_PAGE_SHIFT));
    else ok = kit_map_one(page + ((SIZE_T)i << KIT_PAGE_SHIFT), page_array[i]);
    i++;
  }
  if (ok) kit_note("virtual map", (ULONGLONG)(ULONG_PTR)page, (ULONGLONG)number_of_pages);
  else kit_note("virtual map failed at page", (ULONGLONG)i, (ULONGLONG)(ULONG_PTR)page);
  if (ok) kit_note_alias_summary("map");
  kit_alias_evaluate();
  LeaveCriticalSection(&g_lock);
  kit_trace_map(0, virtual_address, number_of_pages, ok ? virtual_address : NULL);
  if (!ok) return NULL;
  SetLastError(ERROR_SUCCESS);
  return virtual_address;
}

__declspec(dllexport) PVOID WINAPI xmem_kit_place_pages(PVOID virtual_address, ULONG_PTR number_of_pages, PULONG_PTR page_array) {
  PUCHAR page = (PUCHAR)virtual_address;
  KIT_SPAN *span;
  ULONG_PTR i;
  BOOL ok = TRUE;
  if (!page || !number_of_pages || !kit_ready()) {
    SetLastError(!page || !number_of_pages ? ERROR_INVALID_PARAMETER : ERROR_NOT_SUPPORTED);
    return NULL;
  }
  EnterCriticalSection(&g_lock);
  span = kit_span_find(page);
  if (!span || !kit_inside_span(span, page, number_of_pages)) {
    kit_report_failure("xmem_kit_place_pages: address is not inside a known span", ERROR_INVALID_ADDRESS);
    SetLastError(ERROR_INVALID_ADDRESS);
    LeaveCriticalSection(&g_lock);
    return NULL;
  }
  if (!span->InArena) {
    ok = kit_map_run_outside(span, page, number_of_pages, page_array);
  } else {
    for (i = 0; i < number_of_pages && ok; i++) {
      PUCHAR at = page + ((SIZE_T)i << KIT_PAGE_SHIFT);
      ok = page_array ? kit_map_one(at, page_array[i]) : kit_unmap_page(at);
    }
  }
  LeaveCriticalSection(&g_lock);
  if (!ok) return NULL;
  SetLastError(ERROR_SUCCESS);
  return virtual_address;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_unplace_pages(PVOID virtual_address, ULONG_PTR number_of_pages) {
  PUCHAR page = (PUCHAR)virtual_address;
  KIT_SPAN *span;
  ULONG_PTR i;
  BOOL ok = TRUE;
  if (!page || !number_of_pages || !kit_ready()) {
    SetLastError(!page || !number_of_pages ? ERROR_INVALID_PARAMETER : ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  EnterCriticalSection(&g_lock);
  span = kit_span_find(page);
  if (!span || !kit_inside_span(span, page, number_of_pages)) {
    SetLastError(ERROR_INVALID_ADDRESS);
    LeaveCriticalSection(&g_lock);
    return FALSE;
  }
  if (!span->InArena) {
    ok = kit_map_run_outside(span, page, number_of_pages, NULL);
  } else {
    for (i = 0; i < number_of_pages && ok; i++) ok = kit_unmap_page(page + ((SIZE_T)i << KIT_PAGE_SHIFT));
  }
  LeaveCriticalSection(&g_lock);
  if (!ok) return FALSE;
  SetLastError(ERROR_SUCCESS);
  return TRUE;
}

__declspec(dllexport) BOOL WINAPI XMemMapPhysicalPagesScatter(PVOID *virtual_address_array, ULONG_PTR number_of_pages, PULONG_PTR page_array) {
  ULONG_PTR i;
  BOOL ok = TRUE;
  if (!virtual_address_array) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  if (number_of_pages == 0) return TRUE;
  if (!kit_ready() || !kit_arena_ready()) {
    kit_report_failure("XMemMapPhysicalPagesScatter: arena unavailable", ERROR_NOT_SUPPORTED);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  EnterCriticalSection(&g_lock);
  kit_note_aliases("alias pages in scatter", number_of_pages, page_array, (PUCHAR)virtual_address_array[0]);
  for (i = 0; i < number_of_pages && ok; i++) {
    PUCHAR page = (PUCHAR)virtual_address_array[i];
    KIT_SPAN *span = page ? kit_span_find(page) : NULL;
    ULONG_PTR pfn = page_array ? page_array[i] : 0;
    if (!span || !span->Mappable || !kit_inside_span(span, page, 1)) {
      kit_report_failure("scatter: address is not inside an xmem mappable reservation", ERROR_INVALID_ADDRESS);
      SetLastError(ERROR_INVALID_ADDRESS);
      ok = FALSE;
      break;
    }
    if (!span->InArena) ok = pfn ? kit_map_one_outside(span, page, pfn) : kit_unmap_page_outside(span, page);
    else ok = pfn ? kit_map_one(page, pfn) : kit_unmap_page(page);
  }
  if (ok) kit_note_alias_summary("scatter");
  kit_alias_evaluate();
  LeaveCriticalSection(&g_lock);
  kit_trace_map(1, number_of_pages ? virtual_address_array[0] : NULL, number_of_pages, ok ? (PVOID)1 : NULL);
  if (!ok) return FALSE;
  SetLastError(ERROR_SUCCESS);
  return TRUE;
}
