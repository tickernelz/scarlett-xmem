#include "xmem_internal.h"

HANDLE g_process;
CRITICAL_SECTION g_lock;
HANDLE g_heap;
XMEM_ALLOCATION_HOOKS *g_hooks;
BOOL g_lock_ready;
static KIT_VIRTUAL_ALLOC2 g_virtual_alloc2;
KIT_ROOT g_root[KIT_ROOTS];
ULONG g_root_count;
ULONG_PTR g_total_pages;
KIT_SPAN g_spans[KIT_MAX_SPANS];
ULONG g_span_count;
SIZE_T g_game_used_peak;
LONG g_state;
int g_alias_mirror;
int g_alias_lazy;
int g_alias_adaptive;
KIT_STATS g_stats;

volatile LONG64 g_copy_bytes;
LONG g_budget_state = -1;
LONG g_budget_tripped;
LONG g_budget_streak;
UINT64 g_budget_limit;
int g_budget_intervals = KIT_BUDGET_DEFAULT_INTERVALS;

VOID kit_count_copy(VOID)
{
  InterlockedExchangeAdd64(&g_copy_bytes, (LONG64)KIT_PAGE);
}

VOID kit_note_alias_summary(const char *tag)
{
  char line[256];
  DWORD saved = GetLastError();
  _snprintf(line, sizeof line - 1,
    "[xmem_kit] alias stats %s maps=%llu mirrors=%llu lazy_arms=%llu lazy_faults=%llu copy_bytes=%llu syncs=%llu unmaps=%llu",
    tag,
    (unsigned long long)g_stats.Maps,
    (unsigned long long)g_stats.AliasMirrors,
    (unsigned long long)g_stats.AliasLazyArms,
    (unsigned long long)g_stats.AliasLazyFaults,
    (unsigned long long)InterlockedCompareExchange64(&g_copy_bytes, 0, 0),
    (unsigned long long)g_stats.AliasSyncs,
    (unsigned long long)g_stats.Unmaps);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(saved);
}
VOID kit_report_failure(const char *what, DWORD error) {
  char line[160];
  DWORD saved = GetLastError();
  _snprintf(line, sizeof line - 1, "[xmem_kit] %s failed: %lu", what, (unsigned long)error);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(saved);
}

static VOID kit_trace_alloc(DWORD kind, PVOID base, SIZE_T size, DWORD allocation_type, ULONGLONG flags, PVOID result) {
  char line[240];
  DWORD err = result ? 0UL : GetLastError();
  _snprintf(line, sizeof line - 1, "[xmem_kit] t%d base=%p size=%llu at=%08lx flags=%llx -> %p err=%lu", (unsigned)kind, base,
            (unsigned long long)size, (unsigned long)allocation_type, (unsigned long long)flags, result, (unsigned long)err);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(err);
}

VOID kit_trace_map(DWORD kind, PVOID va, ULONG_PTR n, PVOID result) {
  char line[200];
  DWORD err = result ? 0UL : GetLastError();
  _snprintf(line, sizeof line - 1, "[xmem_kit] m%d va=%p pages=%llu -> %p err=%lu", (unsigned)kind, va, (unsigned long long)n, result, (unsigned long)err);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(err);
}

VOID kit_note(const char *what, ULONGLONG a, ULONGLONG b) {
  char line[200];
  DWORD saved = GetLastError();
  _snprintf(line, sizeof line - 1, "[xmem_kit] %s %llu %llu", what, (unsigned long long)a, (unsigned long long)b);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(saved);
}

VOID kit_budget_configure(VOID) {
  char buf[32];
  DWORD n = GetEnvironmentVariableA("XMEM_KIT_BUDGET_MB", buf, sizeof buf);
  UINT64 mb = 0;
  DWORD k = 0;
  g_budget_limit = 0;
  if (n > 0 && n < sizeof buf) {
    for (; k < n && buf[k] >= '0' && buf[k] <= '9'; ++k) mb = mb * 10 + (UINT64)(buf[k] - '0');
    if (k == n && mb > 0 && mb <= KIT_BUDGET_MAX_MB) g_budget_limit = mb << 20;
  }
  n = GetEnvironmentVariableA("XMEM_KIT_BUDGET_INTERVALS", buf, sizeof buf);
  if (n > 0 && n < sizeof buf) {
    UINT64 v = 0;
    for (k = 0; k < n && buf[k] >= '0' && buf[k] <= '9'; ++k) v = v * 10 + (UINT64)(buf[k] - '0');
    if (k == n && v >= 1 && v <= 1000) g_budget_intervals = (int)v;
  }
}

VOID kit_budget_emit(const char *text) {
  char wrapped[320];
  DWORD written = 0;
  HANDLE err;
  const int n = _snprintf(wrapped, sizeof wrapped - 1, "%s\n", text);
  wrapped[sizeof wrapped - 1] = 0;
  err = GetStdHandle(STD_ERROR_HANDLE);
  if (n > 0 && err && err != INVALID_HANDLE_VALUE) {
    const DWORD len = (DWORD)lstrlenA(wrapped);
    if (WriteFile(err, wrapped, len, &written, NULL) && written == len) return;
  }
  OutputDebugStringA(text);
}

SIZE_T kit_align_up(SIZE_T v, SIZE_T a) {
  return (SIZE_T)(((ULONGLONG)v + a - 1) & ~((ULONGLONG)a - 1));
}

VOID kit_bind_kernelbase(void) {
  HMODULE kb = LoadLibraryA("kernelbase");
  g_virtual_alloc2 = (KIT_VIRTUAL_ALLOC2)(void (*)(void))GetProcAddress(kb, "VirtualAlloc2");
}

VOID kit_resolve_title_hooks(void) {
  HMODULE exe = GetModuleHandleA(NULL);
  g_hooks = NULL;
  if (!exe) return;
  g_hooks = (XMEM_ALLOCATION_HOOKS *)GetProcAddress(exe, "__XMemAllocationHooks__");
}

static SIZE_T kit_desired_bytes(const char *name, ULONGLONG def) {
  ULONGLONG want = def;
  char buf[48];
  DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
  if (n && n < sizeof buf) {
    ULONGLONG mb = 0;
    const char *p = buf;
    while (*p >= '0' && *p <= '9') mb = mb * 10 + (ULONGLONG)(*p++ - '0');
    if (mb >= (KIT_MIN_ARENA_BYTES >> 20)) want = mb << 20;
  }
  return (SIZE_T)(want & ~((ULONGLONG)KIT_2MB - 1));
}

static VOID kit_note_region(const char *tag, PUCHAR at, SIZE_T bytes) {
  char name[MAX_PATH];
  char line[320];
  HMODULE mod = NULL;
  name[0] = 0;
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at, &mod) && mod) {
    GetModuleBaseNameA(GetCurrentProcess(), mod, name, sizeof name);
  }
  _snprintf(line, sizeof line - 1, "[xmem_kit] %s base=%p size=%llu module=%s", tag, at, (unsigned long long)bytes, name);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
}

#define KIT_LOW4G_REGIONS_LOGGED 8

void kit_note_free_low(const char *tag) {
  MEMORY_BASIC_INFORMATION mbi;
  PUCHAR at = (PUCHAR)KIT_PAGE;
  SIZE_T best = 0, free_bytes = 0, used_bytes = 0;
  PUCHAR best_at = NULL;
  ULONG runs = 0, used = 0;
  while ((ULONG_PTR)at < KIT_LOW_4G_LIMIT && VirtualQuery(at, &mbi, sizeof mbi) && mbi.RegionSize) {
    if (mbi.State == MEM_FREE) {
      if (mbi.RegionSize > best) {
        best = (SIZE_T)mbi.RegionSize;
        best_at = at;
      }
      runs++;
      free_bytes += (SIZE_T)mbi.RegionSize;
    } else {
      used_bytes += (SIZE_T)mbi.RegionSize;
      if (used < KIT_LOW4G_REGIONS_LOGGED) kit_note_region(tag, at, (SIZE_T)mbi.RegionSize);
      used++;
    }
    at += mbi.RegionSize;
  }
  kit_note("low4g free", (ULONGLONG)(ULONG_PTR)best_at, (ULONGLONG)best);
  kit_note("low4g free runs", (ULONGLONG)runs, 0);
  kit_note("low4g free total", (ULONGLONG)free_bytes, (ULONGLONG)used_bytes);
  kit_note("low4g used regions", (ULONGLONG)used, (ULONGLONG)runs);
}

static BOOL kit_reserve_root(ULONG root, SIZE_T bytes, PVOID highest) {
  KIT_ROOT *r = &g_root[root];
  MEM_ADDRESS_REQUIREMENTS req;
  PUCHAR base;
  PUCHAR maps;
  MEMORY_BASIC_INFORMATION mbi;
  SIZE_T window = bytes < KIT_DEFAULT_WINDOW_BYTES ? bytes : KIT_DEFAULT_WINDOW_BYTES;
  RtlZeroMemory(&req, sizeof req);
  req.LowestStartingAddress = (PVOID)(ULONG_PTR)KIT_PAGE;
  req.HighestEndingAddress = highest;
  base = (PUCHAR)kit_virtual_alloc2(NULL, bytes, XMEM_MEM_RESERVE | XMEM_MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, highest ? &req : NULL);
  if (!base) return FALSE;
  if (!VirtualQuery(base, &mbi, sizeof mbi) || mbi.State != MEM_RESERVE || mbi.AllocationProtect != PAGE_NOACCESS || mbi.RegionSize != bytes) {
    kit_report_failure("reserve is not one placeholder region", ERROR_NOT_SUPPORTED);
    VirtualFree(base, 0, XMEM_MEM_RELEASE);
    return FALSE;
  }
  maps = (PUCHAR)HeapAlloc(g_heap, HEAP_ZERO_MEMORY, (SIZE_T)(bytes >> KIT_PAGE_SHIFT) * (7 + sizeof(void *) + 2 * sizeof(ULONG_PTR)) + (SIZE_T)(((bytes + window - 1) / window + 7) & ~(ULONG_PTR)7));
  if (!maps) {
    kit_report_failure("reserve maps", ERROR_NOT_ENOUGH_MEMORY);
    VirtualFree(base, 0, XMEM_MEM_RELEASE);
    return FALSE;
  }
  r->Base = base;
  r->Size = bytes;
  r->Pages = bytes >> KIT_PAGE_SHIFT;
  r->PfnBase = g_total_pages;
  r->WindowBytes = window;
  r->WindowCount = (bytes + window - 1) / window;
  r->Occupied = maps;
  r->MapCount = maps + r->Pages;
  r->HasData = maps + r->Pages * 2;
  r->SlotState = maps + r->Pages * 3;
  r->SlotUsed = maps + r->Pages * 4;
  r->SlotAlias = maps + r->Pages * 5;
  r->SlotLazy = maps + r->Pages * 6;
  r->WindowActive = maps + r->Pages * 7;
  r->Store = (PUCHAR *)(r->WindowActive + ((r->WindowCount + 7) & ~(ULONG_PTR)7));
  r->Home = (ULONG_PTR *)(r->Store + r->Pages);
  r->SlotPfn = r->Home + r->Pages;
  r->AliasWindow = (KIT_ALIAS_WINDOW *)HeapAlloc(g_heap, HEAP_ZERO_MEMORY, r->WindowCount * sizeof(KIT_ALIAS_WINDOW));
  if (!r->AliasWindow) {
    kit_report_failure("reserve alias windows", ERROR_NOT_ENOUGH_MEMORY);
    HeapFree(g_heap, 0, maps);
    RtlZeroMemory(r, sizeof *r);
    VirtualFree(base, 0, XMEM_MEM_RELEASE);
    return FALSE;
  }
  r->Low4G = root == KIT_ROOT_LOW;
  g_total_pages += r->Pages;
  kit_note(r->Low4G ? "reserve low" : "reserve big", (ULONGLONG)(ULONG_PTR)base, (ULONGLONG)bytes);
  return TRUE;
}

BOOL kit_bind_arena(void) {
  SIZE_T bytes;
  kit_note_free_low("low4g used");
  for (bytes = kit_desired_bytes("XMEM_KIT_LOW_MB", KIT_DEFAULT_WINDOW_BYTES); bytes >= KIT_MIN_ARENA_BYTES; bytes >>= 1) {
    if (kit_reserve_root(KIT_ROOT_LOW, bytes, (PVOID)(ULONG_PTR)(KIT_LOW_4G_LIMIT - 1))) break;
    kit_note("reserve low failed", (ULONGLONG)bytes, (unsigned long)GetLastError());
  }
  g_root_count = g_root[KIT_ROOT_LOW].Base ? 1 : 0;
  for (bytes = kit_desired_bytes("XMEM_KIT_RESERVE_MB", KIT_RESERVE_BYTES); bytes >= KIT_MIN_ARENA_BYTES; bytes >>= 1) {
    if (kit_reserve_root(KIT_ROOT_BIG, bytes, NULL)) {
      g_root_count = 2;
      break;
    }
    kit_note("reserve big failed", (ULONGLONG)bytes, (unsigned long)GetLastError());
  }
  return g_root_count != 0;
}

KIT_ROOT *kit_root_of_addr(const void *at) {
  ULONG i;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    if ((const PUCHAR)at >= r->Base && (const PUCHAR)at < r->Base + r->Size) return r;
  }
  return NULL;
}

KIT_ROOT *kit_root_of_pfn(ULONG_PTR pfn) {
  ULONG i;
  if ((pfn % KIT_PFN_GRANULE) != 0) return NULL;
  pfn /= KIT_PFN_GRANULE;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    if (pfn > r->PfnBase && pfn <= r->PfnBase + r->Pages) return r;
  }
  return NULL;
}

ULONG_PTR kit_slot_of(KIT_ROOT *r, PUCHAR at) {
  return (ULONG_PTR)((at - r->Base) >> KIT_PAGE_SHIFT);
}

ULONG_PTR kit_window_of_slot(KIT_ROOT *r, ULONG_PTR slot) {
  return (ULONG_PTR)((slot << KIT_PAGE_SHIFT) / r->WindowBytes);
}

ULONG_PTR kit_allocated_pages(void) {
  ULONG i;
  ULONG_PTR p, n = 0;
  for (i = 0; i < g_root_count; i++)
    for (p = 0; p < g_root[i].Pages; p++) n += g_root[i].Occupied[p] != 0;
  return n;
}

KIT_SPAN *kit_span_find(PUCHAR at) {
  ULONG i;
  for (i = 0; i < g_span_count; i++) {
    KIT_SPAN *s = &g_spans[i];
    if (at >= s->Base && at < s->Base + s->Size) return s;
  }
  return NULL;
}

static VOID kit_span_drop(ULONG index) {
  KIT_SPAN *span = &g_spans[index];
  kit_outside_forget_span(span);
  if (span->SlotPfn) {
    HeapFree(g_heap, 0, span->SlotPfn);
    span->SlotPfn = NULL;
  }
  g_spans[index] = g_spans[g_span_count - 1];
  g_span_count--;
}

static BOOL kit_span_is_live(const KIT_SPAN *s) {
  MEMORY_BASIC_INFORMATION mbi;
  return VirtualQuery(s->Base, &mbi, sizeof mbi) && mbi.State != MEM_FREE;
}

static KIT_SPAN *kit_span_add(PUCHAR base, SIZE_T size, ULONG xbox_protection, BOOL mappable) {
  ULONG i;
  KIT_SPAN *s;
  if (g_span_count >= KIT_MAX_SPANS) {
    for (i = 0; i < g_span_count;) {
      if (!kit_span_is_live(&g_spans[i])) {
        kit_span_drop(i);
        continue;
      }
      i++;
    }
  }
  for (i = 0; i < g_span_count; i++) {
    KIT_SPAN *o = &g_spans[i];
    if (base < o->Base + o->Size && o->Base < base + size) kit_span_drop(i--);
  }
  if (g_span_count >= KIT_MAX_SPANS) {
    kit_report_failure("span table full", ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  s = &g_spans[g_span_count++];
  s->Base = base;
  s->Size = size;
  s->XboxProtection = xbox_protection;
  s->Mappable = mappable;
  s->InArena = kit_root_of_addr(base) != NULL;
  s->Placeholder = TRUE;
  s->SlotPfn = NULL;
  return s;
}

BOOL kit_window_activate(KIT_ROOT *r, ULONG_PTR window) {
  PUCHAR at = r->Base + window * r->WindowBytes;
  SIZE_T bytes = r->WindowBytes;
  SIZE_T covered = 0;
  MEMORY_BASIC_INFORMATION mbi;
  if (window >= r->WindowCount) return FALSE;
  if (window + 1 == r->WindowCount) bytes = r->Size - (SIZE_T)window * r->WindowBytes;
  if (bytes > KIT_WINDOW_LIMIT) bytes = (SIZE_T)KIT_WINDOW_LIMIT & ~((SIZE_T)KIT_PAGE - 1);
  if (r->WindowActive[window]) return TRUE;
  while (covered < bytes) {
    if (!VirtualQuery(at + covered, &mbi, sizeof mbi)) return FALSE;
    if (mbi.State != MEM_FREE) {
      if (!VirtualFree((PUCHAR)mbi.AllocationBase, 0, XMEM_MEM_RELEASE)) {
        kit_report_failure("window: release placeholders", GetLastError());
        return FALSE;
      }
      continue;
    }
    covered += mbi.RegionSize;
  }
  if (kit_virtual_alloc2(at, bytes, XMEM_MEM_RESERVE | XMEM_MEM_COMMIT, PAGE_READWRITE, NULL) != at) {
    kit_report_failure("window: commit", GetLastError());
    return FALSE;
  }
  if (!VirtualQuery(at, &mbi, sizeof mbi) || mbi.RegionSize != bytes || mbi.AllocationBase != at || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) {
    kit_report_failure("window is not one committed region", ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  RtlZeroMemory(r->SlotUsed + (kit_slot_of(r, at)), (SIZE_T)(bytes >> KIT_PAGE_SHIFT));
  r->WindowActive[window] = 1;
  g_stats.WindowsActivated++;
  kit_note("window active", (ULONGLONG)(ULONG_PTR)at, (ULONGLONG)bytes);
  return TRUE;
}

BOOL kit_placeholder_at(PUCHAR at, SIZE_T size) {
  SIZE_T covered = 0;
  MEMORY_BASIC_INFORMATION mbi;
  KIT_ROOT *r = kit_root_of_addr(at);
  KIT_SPAN *span;
  ULONG_PTR s;
  ULONG_PTR n = (SIZE_T)size >> KIT_PAGE_SHIFT;
  if (r) {
    if (!kit_root_of_addr(at + size - 1) || kit_root_of_addr(at + size - 1) != r) return FALSE;
    span = kit_span_find(at);
    if (!span || !span->InArena || !span->Placeholder || (SIZE_T)(at - span->Base) + size > span->Size) return FALSE;
    for (s = 0; s < n; s++) if (r->SlotState[kit_slot_of(r, at) + s] == KIT_SLOT_MAPPED) return FALSE;
    return TRUE;
  }
  while (covered < size) {
    if (!VirtualQuery(at + covered, &mbi, sizeof mbi)) return FALSE;
    if (mbi.State != MEM_RESERVE || mbi.Type != MEM_PRIVATE || mbi.AllocationProtect != PAGE_NOACCESS) return FALSE;
    covered += mbi.RegionSize;
  }
  return TRUE;
}

static BOOL kit_address_requirements(ULONGLONG xmem_flags, DWORD allocation_type, MEM_ADDRESS_REQUIREMENTS *req) {
  ULONGLONG bits = (xmem_flags >> 12) & 7;
  BOOL low = (xmem_flags & XMEM_ADDRESS_32BIT_FLAG) != 0;
  SIZE_T alignment = 0;
  if ((allocation_type & XMEM_MEM_64K_PAGES) == XMEM_MEM_2MB_PAGES) alignment = (SIZE_T)KIT_2MB;
  else if ((allocation_type & XMEM_MEM_64K_PAGES) == XMEM_MEM_64K_PAGES) alignment = (SIZE_T)KIT_PAGE;
  if (!low && !bits && alignment == 0) return FALSE;
  RtlZeroMemory(req, sizeof *req);
  req->Alignment = alignment;
  if (low) {
    req->HighestEndingAddress = (PVOID)(ULONG_PTR)(KIT_LOW_4G_LIMIT - 1);
    return TRUE;
  }
  req->LowestStartingAddress = (PVOID)(ULONG_PTR)KIT_LOW_4G_LIMIT;
  req->HighestEndingAddress = bits ? (PVOID)(ULONG_PTR)(((ULONGLONG)1 << (47 - bits)) - 1) : (PVOID)(ULONG_PTR)(((ULONGLONG)1 << KIT_DEFAULT_ADDRESS_BITS) - 1);
  return TRUE;
}

static ULONG kit_host_protection(DWORD xbox_protection) {
  return (ULONG)xbox_protection & XMEM_HOST_PROTECTION_MASK;
}


PVOID kit_virtual_alloc2(PVOID base, SIZE_T size, DWORD allocation_type, DWORD protection, const MEM_ADDRESS_REQUIREMENTS *req) {
  MEM_EXTENDED_PARAMETER param;
  if (!req) return g_virtual_alloc2(g_process, base, size, allocation_type, protection, NULL, 0);
  param.Type = MemExtendedParameterAddressRequirements;
  param.Reserved = 0;
  param.Pointer = (PVOID)req;
  return g_virtual_alloc2(g_process, base, size, allocation_type, protection, &param, 1);
}

static PVOID kit_replace_placeholder_piece(PUCHAR at, SIZE_T size, BOOL commit, ULONG protection) {
  MEMORY_BASIC_INFORMATION head;
  SIZE_T covered = 0;
  if (!kit_placeholder_at(at, size)) {
    kit_report_failure("replace: range is not entirely placeholder", ERROR_INVALID_ADDRESS);
    SetLastError(ERROR_INVALID_ADDRESS);
    return NULL;
  }
  while (covered < size) {
    SIZE_T piece_size;
    SIZE_T take;
    PVOID p;
    if (!VirtualQuery(at + covered, &head, sizeof head)) return NULL;
    piece_size = head.RegionSize;
    take = piece_size < size - covered ? piece_size : size - covered;
    if (take < piece_size) {
      if (!VirtualFree(at + covered, take, XMEM_MEM_RELEASE | XMEM_MEM_PRESERVE_PLACEHOLDER)) {
        kit_report_failure("replace: split placeholder piece", GetLastError());
        return NULL;
      }
    }
    p = kit_virtual_alloc2(at + covered, take, XMEM_MEM_RESERVE | (commit ? XMEM_MEM_COMMIT : 0) | XMEM_MEM_REPLACE_PLACEHOLDER, commit ? protection : PAGE_NOACCESS, NULL);
    if (p != at + covered) {
      kit_report_failure("replace: VirtualAlloc2 MEM_REPLACE_PLACEHOLDER", GetLastError());
      return NULL;
    }
    covered += take;
  }
  return at;
}

BOOL kit_commit_placeholder_range(PUCHAR at, SIZE_T size, DWORD protection) {
  return kit_replace_placeholder_piece(at, size, TRUE, protection) != NULL;
}

static PVOID kit_reserve_in_root(KIT_ROOT *r, SIZE_T size, DWORD allocation_type) {
  SIZE_T pages = size >> KIT_PAGE_SHIFT;
  SIZE_T align = ((allocation_type & XMEM_MEM_64K_PAGES) == XMEM_MEM_2MB_PAGES) ? (KIT_CLUSTER_PAGES) : 1;
  ULONG_PTR c, run, i, step = align > 1 ? KIT_CLUSTER_PAGES : 1;
  PUCHAR at;
  MEMORY_BASIC_INFORMATION mbi;
  if (pages > r->Pages) return NULL;
  for (c = 0; c + pages <= r->Pages; c += step) {
    if (align > 1 && (c % align) != 0) continue;
    run = 0;
    while (run < pages && r->SlotState[c + run] == KIT_SLOT_FREE) run++;
    if (run < pages) continue;
    at = r->Base + (c << KIT_PAGE_SHIFT);
    if (!VirtualQuery(at, &mbi, sizeof mbi)) continue;
    if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) {
      for (i = 0; i < pages; i++) r->SlotState[c + i] = KIT_SLOT_RESERVED;
      return at;
    }
    if (mbi.State != MEM_RESERVE || mbi.AllocationProtect != PAGE_NOACCESS) continue;
    if (pages == r->Pages || (c == 0 && size >= (SIZE_T)mbi.RegionSize)) {
      for (i = 0; i < pages; i++) r->SlotState[c + i] = KIT_SLOT_RESERVED;
      return at;
    }
    if (!VirtualFree(at, size, XMEM_MEM_RELEASE | XMEM_MEM_PRESERVE_PLACEHOLDER)) {
      kit_report_failure("reserve: split placeholder", GetLastError());
      return NULL;
    }
    for (i = 0; i < pages; i++) r->SlotState[c + i] = KIT_SLOT_RESERVED;
    return at;
  }
  return NULL;
}

static PVOID kit_reserve_placeholder(PVOID base, SIZE_T size, ULONGLONG xmem_flags, DWORD allocation_type) {
  MEM_ADDRESS_REQUIREMENTS req;
  BOOL constrained = FALSE;
  PVOID at = NULL;
  BOOL mappable = (xmem_flags & XMEM_MAPPABLE_FLAG) != 0;
  BOOL low = (xmem_flags & XMEM_ADDRESS_32BIT_FLAG) != 0;
  KIT_SPAN *span;
  ULONG root = low ? KIT_ROOT_LOW : KIT_ROOT_BIG;
  ULONG i;
  size = kit_align_up(size, (SIZE_T)KIT_PAGE);
  if (base == NULL) {
    for (i = 0; i < (low ? 1 : KIT_ROOTS) && !at; i++) {
      KIT_ROOT *r = &g_root[(root + i) % KIT_ROOTS];
      if (r->Base) at = kit_reserve_in_root(r, size, allocation_type);
    }
    if (at) {
      span = kit_span_add((PUCHAR)at, size, 0, mappable);
      if (!span) return NULL;
      kit_note("placeholder in reserve", (ULONGLONG)(ULONG_PTR)at, (ULONGLONG)size);
      return at;
    }
    g_stats.OutsideArena += size >> KIT_PAGE_SHIFT;
    kit_note("placeholder outside reserve", (ULONGLONG)size, 0);
  }
  if (base == NULL) constrained = kit_address_requirements(xmem_flags, allocation_type, &req);
  at = kit_virtual_alloc2(base, size, XMEM_MEM_RESERVE | XMEM_MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, constrained ? &req : NULL);
  if (!at) return NULL;
  kit_note("placeholder outside", (ULONGLONG)(ULONG_PTR)at, (ULONGLONG)size);
  span = kit_span_add((PUCHAR)at, size, 0, mappable);
  if (!span) {
    VirtualFree(at, 0, XMEM_MEM_RELEASE);
    return NULL;
  }
  return at;
}

static PVOID kit_virtual_alloc(PVOID base_address, SIZE_T size, DWORD allocation_type, ULONGLONG xmem_flags, DWORD page_protection) {
  PUCHAR base = (PUCHAR)base_address;
  BOOL commit = (allocation_type & XMEM_MEM_COMMIT) != 0;
  BOOL reserve = (allocation_type & XMEM_MEM_RESERVE) != 0;
  BOOL placeholder_kind = (allocation_type & XMEM_MEM_64K_PAGES) == XMEM_MEM_64K_PAGES && !commit;
  BOOL placeholder_explicit = (allocation_type & XMEM_MEM_RESERVE_PLACEHOLDER) != 0;
  BOOL replace = (allocation_type & XMEM_MEM_REPLACE_PLACEHOLDER) != 0;
  BOOL mappable = (xmem_flags & XMEM_MAPPABLE_FLAG) != 0;
  ULONG protection = kit_host_protection(page_protection);
  MEM_ADDRESS_REQUIREMENTS req;
  BOOL constrained = FALSE;
  PVOID result = NULL;
  SIZE_T page_bytes = (allocation_type & XMEM_MEM_64K_PAGES) == XMEM_MEM_64K_PAGES ? (SIZE_T)KIT_PAGE : ((allocation_type & XMEM_MEM_2MB_PAGES) ? (SIZE_T)KIT_2MB : (SIZE_T)KIT_4K);
  KIT_ROOT *r = base ? kit_root_of_addr(base) : NULL;
  KIT_SPAN *span;
  ULONG_PTR slot, i;
  if (!g_virtual_alloc2) {
    kit_report_failure("XMemVirtualAlloc: VirtualAlloc2 missing (kernelbase)", ERROR_NOT_SUPPORTED);
    SetLastError(ERROR_NOT_SUPPORTED);
    return NULL;
  }
  if (size == 0) {
    kit_report_failure("XMemVirtualAlloc: size 0", ERROR_INVALID_PARAMETER);
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
  }
  if (protection == 0) protection = PAGE_NOACCESS;
  if (commit && !reserve && base) page_bytes = (SIZE_T)KIT_PAGE;
  if (base) base = (PUCHAR)((ULONG_PTR)base & ~((ULONG_PTR)page_bytes - 1));
  size = kit_align_up(size, page_bytes);
  if (r) {
    if (!kit_root_of_addr(base + size - 1) || kit_root_of_addr(base + size - 1) != r) {
      SetLastError(ERROR_INVALID_ADDRESS);
      return NULL;
    }
    span = kit_span_find(base);
    if (!span) {
      SetLastError(ERROR_INVALID_ADDRESS);
      return NULL;
    }
    if (mappable) span->Mappable = TRUE;
    if (commit) {
      slot = kit_slot_of(r, base);
      for (i = 0; i < (size >> KIT_PAGE_SHIFT); i++) {
        if (r->SlotState[slot + i] == KIT_SLOT_MAPPED) kit_unmap_slot(r, slot + i);
        r->SlotState[slot + i] = KIT_SLOT_RESERVED;
      }
      if (!kit_window_activate(r, kit_window_of_slot(r, slot))) return NULL;
      span->Placeholder = FALSE;
      kit_note("commit in reserve", (ULONGLONG)(ULONG_PTR)base, (ULONGLONG)size);
      return base;
    }
    return base;
  }
  if (replace && placeholder_kind) {
    if (!kit_placeholder_at(base, size)) {
      kit_report_failure("XMemVirtualAlloc: replace placeholder on non-placeholder", ERROR_INVALID_ADDRESS);
      SetLastError(ERROR_INVALID_ADDRESS);
      return NULL;
    }
    return base;
  }
  if (replace) {
    if (!kit_replace_placeholder_piece(base, size, commit, protection)) return NULL;
    kit_span_add(base, size, page_protection, mappable);
    return base;
  }
  if (placeholder_kind || placeholder_explicit) {
    if (mappable && !placeholder_kind) {
      kit_report_failure("XMemVirtualAlloc: XMEM_MAPPABLE needs MEM_64K_PAGES or MEM_2MB_PAGES", ERROR_INVALID_PARAMETER);
      SetLastError(ERROR_INVALID_PARAMETER);
      return NULL;
    }
    result = kit_reserve_placeholder(base, size, xmem_flags, allocation_type);
    if (!result) kit_report_failure("XMemVirtualAlloc: placeholder reserve", GetLastError());
    return result;
  }
  constrained = base == NULL && kit_address_requirements(xmem_flags, allocation_type, &req);
  if (base && commit && !reserve) {
    if (kit_placeholder_at(base, size)) {
      if (!kit_replace_placeholder_piece(base, size, TRUE, protection)) return NULL;
      kit_span_add(base, size, page_protection, FALSE);
      return base;
    }
    result = VirtualAlloc(base, size, XMEM_MEM_COMMIT, protection);
    if (!result) {
      kit_report_failure("XMemVirtualAlloc: commit", GetLastError());
      return NULL;
    }
    return result;
  }
  if (!commit && !reserve) {
    kit_report_failure("XMemVirtualAlloc: no MEM_COMMIT or MEM_RESERVE", ERROR_INVALID_PARAMETER);
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
  }
  if ((allocation_type & XMEM_MEM_64K_PAGES) == XMEM_MEM_2MB_PAGES && mappable) {
    kit_report_failure("XMemVirtualAlloc: XMEM_MAPPABLE with 2 MiB pages is not implemented", ERROR_NOT_SUPPORTED);
    SetLastError(ERROR_NOT_SUPPORTED);
    return NULL;
  }
  result = kit_virtual_alloc2(base, size, (reserve ? XMEM_MEM_RESERVE : 0) | (commit ? XMEM_MEM_COMMIT : 0), protection, constrained ? &req : NULL);
  if (!result) {
    kit_report_failure("XMemVirtualAlloc", GetLastError());
    return NULL;
  }
  return result;
}

__declspec(dllexport) PVOID WINAPI XMemVirtualAlloc(PVOID base_address, SIZE_T size, DWORD allocation_type, ULONGLONG xmem_flags, DWORD page_protection) {
  PVOID result;
  if (!kit_ready()) return NULL;
  EnterCriticalSection(&g_lock);
  result = kit_virtual_alloc(base_address, size, allocation_type, xmem_flags, page_protection);
  LeaveCriticalSection(&g_lock);
  kit_trace_alloc(0, base_address, size, allocation_type, xmem_flags, result);
  return result;
}
