#include <windows.h>
#include <memoryapi.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define KIT_PAGE                        0x10000ULL
#define KIT_PAGE_SHIFT                  16
#define KIT_2MB                         0x200000ULL
#define KIT_CLUSTER_PAGES               32
#define KIT_MIN_ARENA_BYTES             (64ULL << 20)
#define KIT_4K                          0x1000ULL
#define KIT_LOW_4G_LIMIT                0x100000000ULL
#define KIT_DEFAULT_ADDRESS_BITS        40
#define KIT_MAX_SPANS                   4096
#define KIT_RESERVE_BYTES               (24ULL << 30)
#define KIT_MAX_WINDOW_BYTES            (4096ULL << 20)
#define KIT_WINDOW_LIMIT                 4294967292ULL
#define KIT_DEFAULT_WINDOW_BYTES        (KIT_MAX_WINDOW_BYTES - KIT_2MB)
#define KIT_ARENA_PAGES(bytes)          ((ULONG_PTR)((bytes) >> KIT_PAGE_SHIFT))

#define XMEM_MAPPABLE_FLAG              0x00000020ULL
#define XMEM_ADDRESS_32BIT_FLAG         0x00000004ULL

#define XMEM_MEM_COMMIT                 0x00001000UL
#define XMEM_MEM_RESERVE                0x00002000UL
#define XMEM_MEM_REPLACE_PLACEHOLDER    0x00004000UL
#define XMEM_MEM_RESERVE_PLACEHOLDER    0x00040000UL
#define XMEM_MEM_PRESERVE_PLACEHOLDER   0x00000002UL
#define XMEM_MEM_RELEASE                0x00008000UL
#define XMEM_MEM_DECOMMIT               0x00004000UL
#define XMEM_MEM_2MB_PAGES              0x20000000UL
#define XMEM_MEM_64K_PAGES              0x20400000UL
#define XMEM_HOST_PROTECTION_MASK       0x000000FFUL

#define XMEM_TRANSFER_TYPES             3

#define XALLOC_ALIGNMENT_SHIFT          24
#define XALLOC_MEMORY_TYPE_SHIFT        29
#define XALLOC_MEMTYPE_PHYSICAL_MIN     7
#define XALLOC_MEMTYPE_PHYSICAL_MAX     9

typedef struct _XMEM_WORKING_SET_STATISTICS {
  SIZE_T GameLimit;
  SIZE_T GameUsed;
  SIZE_T ToolsLimit;
  SIZE_T ToolsUsed;
  UINT32 StackUsed;
  UINT32 GameAllocatedPhysicalPageCount;
  SIZE_T GpuOptimalBandwidthLimit;
  SIZE_T GpuOptimalBandwidthUsed;
  SIZE_T ToolsGpuOptimalBandwidthLimit;
  SIZE_T ToolsGpuOptimalBandwidthUsed;
  UINT32 KernelPoolUsed;
  UINT32 KernelPoolLimit;
  UINT32 DirectStorageUsed;
  UINT32 FramePreserveBufferSize;
  SIZE_T GameUsedPeak;
  UINT32 GpuPageTableSize;
  UINT32 CpuPageTableSize;
  SIZE_T reserved1[2];
} XMEM_WORKING_SET_STATISTICS;

typedef PVOID (WINAPI *XMEMALLOC_ROUTINE)(SIZE_T, ULONGLONG);
typedef VOID (WINAPI *XMEMFREE_ROUTINE)(PVOID, ULONGLONG);

typedef struct _XMEM_ALLOCATION_HOOKS {
  XMEMALLOC_ROUTINE AllocRoutine;
  XMEMFREE_ROUTINE FreeRoutine;
} XMEM_ALLOCATION_HOOKS;

typedef PVOID (WINAPI *KIT_VIRTUAL_ALLOC2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);

typedef struct _KIT_SPAN {
  PUCHAR Base;
  SIZE_T Size;
  ULONG XboxProtection;
  BOOL Mappable;
  BOOL InArena;
  BOOL Placeholder;
} KIT_SPAN;

typedef struct _KIT_SPAN_INFO {
  UINT64 Base;
  UINT64 Size;
  ULONG XboxProtection;
  BOOL Mappable;
  BOOL InArena;
  BOOL Placeholder;
} KIT_SPAN_INFO;
typedef struct _KIT_ALIAS_WINDOW {
  UCHAR Mode;
  UINT32 Armed;
  UINT32 Filled;
  UINT32 EagerRetired;
} KIT_ALIAS_WINDOW;

typedef struct _KIT_ROOT {
  PUCHAR Base;
  SIZE_T Size;
  ULONG_PTR Pages;
  ULONG_PTR PfnBase;
  SIZE_T WindowBytes;
  ULONG_PTR WindowCount;
  PUCHAR Occupied;
  PUCHAR MapCount;
  PUCHAR HasData;
  PUCHAR SlotState;
  PUCHAR SlotUsed;
  PUCHAR SlotAlias;
  PUCHAR SlotLazy;
  PUCHAR WindowActive;
  KIT_ALIAS_WINDOW *AliasWindow;
  PUCHAR *Store;
  ULONG_PTR *Home;
  ULONG_PTR *SlotPfn;
  BOOL Low4G;
} KIT_ROOT;

typedef struct _KIT_WINDOW {
  UINT64 Base;
  UINT64 Size;
  UINT32 Index;
  UINT32 Reserved;
} KIT_WINDOW;

#define KIT_ROOTS                      2
#define KIT_ROOT_LOW                   0
#define KIT_ROOT_BIG                   1
#define KIT_SLOT_FREE                   0
#define KIT_SLOT_RESERVED               1
#define KIT_SLOT_MAPPED                 2
#define KIT_SLOT_EAGER                  0
#define KIT_SLOT_LAZY_ARMED             1
#define KIT_SLOT_LAZY_FILLED            2
#define KIT_ALIAS_MODE_LAZY             0
#define KIT_ALIAS_MODE_EAGER            1
#define KIT_ADAPT_EAGER_PERMILLE        800
#define KIT_ADAPT_MIN_PAGES             1024
#define KIT_ADAPT_REPROBE_PAGES         65536
#define KIT_BUDGET_EXIT_CODE            77
#define KIT_BUDGET_DEFAULT_INTERVALS    3
#define KIT_BUDGET_MAX_MB               65536

typedef struct _KIT_STATS {
  ULONG_PTR Maps;
  ULONG_PTR Fills;
  ULONG_PTR Unmaps;
  ULONG_PTR AliasRefused;
  ULONG_PTR OutsideArena;
  ULONG_PTR PagesFromReserve;
  ULONG_PTR PagesFromPool;
  ULONG_PTR WindowsActivated;
  ULONG_PTR IdentityMaps;
  ULONG_PTR AliasMirrors;
  ULONG_PTR AliasSyncs;
  ULONG_PTR AliasLazyArms;
  ULONG_PTR AliasLazyFaults;
} KIT_STATS;

static HANDLE g_process;
static CRITICAL_SECTION g_lock;
static HANDLE g_heap;
static XMEM_ALLOCATION_HOOKS *g_hooks;
static BOOL g_lock_ready;
static KIT_VIRTUAL_ALLOC2 g_virtual_alloc2;
static KIT_ROOT g_root[KIT_ROOTS];
static ULONG g_root_count;
static ULONG_PTR g_total_pages;
static KIT_SPAN g_spans[KIT_MAX_SPANS];
static ULONG g_span_count;
static SIZE_T g_game_used_peak;
static LONG g_state;
static int g_alias_mirror;
static int g_alias_lazy;
static int g_alias_adaptive;
static KIT_STATS g_stats;

static volatile LONG64 g_copy_bytes;
static LONG g_budget_state = -1;
static LONG g_budget_tripped;
static LONG g_budget_streak;
static UINT64 g_budget_limit;
static int g_budget_intervals = KIT_BUDGET_DEFAULT_INTERVALS;

static VOID kit_count_copy(VOID)
{
  InterlockedExchangeAdd64(&g_copy_bytes, (LONG64)KIT_PAGE);
}

static VOID kit_note_alias_summary(const char *tag)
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
static BOOL kit_ready(void);
static PVOID kit_virtual_alloc2(PVOID base, SIZE_T size, DWORD allocation_type, DWORD protection, const MEM_ADDRESS_REQUIREMENTS *req);
static PVOID kit_replace_placeholder_piece(PUCHAR at, SIZE_T size, BOOL commit, ULONG protection);
static BOOL kit_unmap_slot(KIT_ROOT *r, ULONG_PTR slot);
static ULONG_PTR kit_pfn_index(ULONG_PTR pfn);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_at(UINT32 index, KIT_WINDOW *out);
static PVOID kit_virtual_alloc2(PVOID base, SIZE_T size, DWORD allocation_type, DWORD protection, const MEM_ADDRESS_REQUIREMENTS *req);
static PVOID kit_replace_placeholder_piece(PUCHAR at, SIZE_T size, BOOL commit, ULONG protection);
static BOOL kit_unmap_slot(KIT_ROOT *r, ULONG_PTR slot);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_at(UINT32 index, KIT_WINDOW *out);
__declspec(dllexport) UINT32 WINAPI xmem_kit_window_adopted_count(VOID);
__declspec(dllexport) ULONG_PTR WINAPI xmem_kit_page_of_address(PVOID address);

#define KIT_STATE_UNINITIALIZED    0
#define KIT_STATE_INITIALIZING     1
#define KIT_STATE_READY            2
#define KIT_STATE_FAILED          (-1)

static VOID kit_report_failure(const char *what, DWORD error) {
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

static VOID kit_trace_map(DWORD kind, PVOID va, ULONG_PTR n, PVOID result) {
  char line[200];
  DWORD err = result ? 0UL : GetLastError();
  _snprintf(line, sizeof line - 1, "[xmem_kit] m%d va=%p pages=%llu -> %p err=%lu", (unsigned)kind, va, (unsigned long long)n, result, (unsigned long)err);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(err);
}

static VOID kit_note(const char *what, ULONGLONG a, ULONGLONG b) {
  char line[200];
  DWORD saved = GetLastError();
  _snprintf(line, sizeof line - 1, "[xmem_kit] %s %llu %llu", what, (unsigned long long)a, (unsigned long long)b);
  line[sizeof line - 1] = 0;
  OutputDebugStringA(line);
  SetLastError(saved);
}

static VOID kit_budget_configure(VOID) {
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

static VOID kit_budget_emit(const char *text) {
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

static SIZE_T kit_align_up(SIZE_T v, SIZE_T a) {
  return (SIZE_T)(((ULONGLONG)v + a - 1) & ~((ULONGLONG)a - 1));
}

static VOID kit_bind_kernelbase(void) {
  HMODULE kb = LoadLibraryA("kernelbase");
  g_virtual_alloc2 = (KIT_VIRTUAL_ALLOC2)(void (*)(void))GetProcAddress(kb, "VirtualAlloc2");
}

static VOID kit_resolve_title_hooks(void) {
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

static void kit_note_free_low(const char *tag) {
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

static BOOL kit_bind_arena(void) {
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

static KIT_ROOT *kit_root_of_addr(const void *at) {
  ULONG i;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    if ((const PUCHAR)at >= r->Base && (const PUCHAR)at < r->Base + r->Size) return r;
  }
  return NULL;
}

static KIT_ROOT *kit_root_of_pfn(ULONG_PTR pfn) {
  ULONG i;
  for (i = 0; i < g_root_count; i++) {
    KIT_ROOT *r = &g_root[i];
    if (pfn > r->PfnBase && pfn <= r->PfnBase + r->Pages) return r;
  }
  return NULL;
}

static ULONG_PTR kit_slot_of(KIT_ROOT *r, PUCHAR at) {
  return (ULONG_PTR)((at - r->Base) >> KIT_PAGE_SHIFT);
}

static ULONG_PTR kit_window_of_slot(KIT_ROOT *r, ULONG_PTR slot) {
  return (ULONG_PTR)((slot << KIT_PAGE_SHIFT) / r->WindowBytes);
}

static ULONG_PTR kit_allocated_pages(void) {
  ULONG i;
  ULONG_PTR p, n = 0;
  for (i = 0; i < g_root_count; i++)
    for (p = 0; p < g_root[i].Pages; p++) n += g_root[i].Occupied[p] != 0;
  return n;
}

static KIT_SPAN *kit_span_find(PUCHAR at) {
  ULONG i;
  for (i = 0; i < g_span_count; i++) {
    KIT_SPAN *s = &g_spans[i];
    if (at >= s->Base && at < s->Base + s->Size) return s;
  }
  return NULL;
}

static VOID kit_span_drop(ULONG index) {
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
  return s;
}

static BOOL kit_window_activate(KIT_ROOT *r, ULONG_PTR window) {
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

static BOOL kit_placeholder_at(PUCHAR at, SIZE_T size) {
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


static PVOID kit_virtual_alloc2(PVOID base, SIZE_T size, DWORD allocation_type, DWORD protection, const MEM_ADDRESS_REQUIREMENTS *req) {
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
    SIZE_T piece_start;
    SIZE_T piece_size;
    SIZE_T take;
    if (!VirtualQuery(at + covered, &head, sizeof head)) return NULL;
    piece_start = covered;
    piece_size = head.RegionSize;
    take = piece_size < size - piece_start ? piece_size : size - piece_start;
    if (take < piece_size) {
      if (!VirtualFree(at + piece_start, take, XMEM_MEM_RELEASE | XMEM_MEM_PRESERVE_PLACEHOLDER)) {
        kit_report_failure("replace: split placeholder piece", GetLastError());
        return NULL;
      }
    }
    covered += take;
  }
  covered = 0;
  while (covered < size) {
    PVOID p;
    if (!VirtualQuery(at + covered, &head, sizeof head)) return NULL;
    p = kit_virtual_alloc2(at + covered, head.RegionSize, XMEM_MEM_RESERVE | (commit ? XMEM_MEM_COMMIT : 0) | XMEM_MEM_REPLACE_PLACEHOLDER, commit ? protection : PAGE_NOACCESS, NULL);
    if (p != at + covered) {
      kit_report_failure("replace: VirtualAlloc2 MEM_REPLACE_PLACEHOLDER", GetLastError());
      return NULL;
    }
    covered += head.RegionSize;
  }
  return at;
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


static BOOL kit_pfn_valid(ULONG_PTR pfn) {
  KIT_ROOT *r = kit_root_of_pfn(pfn);
  return r && kit_pfn_index(pfn) < r->Pages && r->Occupied[kit_pfn_index(pfn)] != 0;
}

static ULONG_PTR kit_pfn_index(ULONG_PTR pfn) {
  KIT_ROOT *r = kit_root_of_pfn(pfn);
  return r ? pfn - r->PfnBase - 1 : 0;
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
      out[k] = r->PfnBase + base + start + k + 1;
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
        out[k] = r->PfnBase + slot + k + 1;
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

static KIT_ALIAS_WINDOW *kit_alias_window(KIT_ROOT *r, ULONG_PTR window) {
  if (!r->AliasWindow || window >= r->WindowCount) return NULL;
  return &r->AliasWindow[window];
}

static BOOL kit_alias_slot_lazy(KIT_ROOT *r, ULONG_PTR window) {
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

static VOID kit_alias_evaluate(VOID) {
  ULONG i;
  ULONG_PTR w;
  if (!g_alias_adaptive) return;
  for (i = 0; i < g_root_count; i++)
    for (w = 0; w < g_root[i].WindowCount; w++) kit_alias_evaluate_window(&g_root[i], w);
}

static BOOL kit_alias_write_back(KIT_ROOT *r, ULONG_PTR slot) {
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
  g_stats.AliasSyncs++;
  return TRUE;
}

static BOOL kit_alias_guard(PUCHAR page) {
  DWORD old = 0;
  if (!VirtualProtect(page, (SIZE_T)KIT_PAGE, PAGE_NOACCESS, &old)) {
    kit_report_failure("alias: guard", GetLastError());
    return FALSE;
  }
  g_stats.AliasLazyArms++;
  return TRUE;
}

static BOOL kit_alias_fill(PUCHAR page, KIT_ROOT *owner, ULONG_PTR i) {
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


static LONG CALLBACK kit_alias_veh(EXCEPTION_POINTERS *info) {
  EXCEPTION_RECORD *rec;
  ULONG_PTR at, page_at;
  ULONG i;
  DWORD old = 0;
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
    if (r->SlotLazy[slot] == KIT_SLOT_LAZY_ARMED) {
      if (!kit_alias_lazy_fill(r, slot)) return EXCEPTION_CONTINUE_SEARCH;
      if (rec->ExceptionInformation[0] != 0 && !VirtualProtect((PVOID)page_at, (SIZE_T)KIT_PAGE, PAGE_READWRITE, &old)) return EXCEPTION_CONTINUE_SEARCH;
      return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!VirtualProtect((PVOID)page_at, (SIZE_T)KIT_PAGE, PAGE_READWRITE, &old)) return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

static BOOL kit_unmap_slot(KIT_ROOT *r, ULONG_PTR slot) {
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
    r->SlotAlias[slot] = 1;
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

__declspec(dllexport) BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR number_of_pages, PULONG_PTR page_array) {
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

static BOOL kit_unmap_page_outside(PUCHAR page) {
  return kit_store_page_outside(page, TRUE);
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
  if (!kit_placeholder_at(base, total)) {
    kit_report_failure("outside commit: span is not one placeholder", ERROR_INVALID_ADDRESS);
    SetLastError(ERROR_INVALID_ADDRESS);
    return FALSE;
  }
  if (!VirtualFree(base, 0, XMEM_MEM_RELEASE)) {
    kit_report_failure("outside commit: release placeholder", GetLastError());
    return FALSE;
  }
  if (head && kit_virtual_alloc2(base, head, XMEM_MEM_RESERVE | XMEM_MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL) != base) {
    kit_report_failure("outside commit: head placeholder", GetLastError());
    return FALSE;
  }
  if (kit_virtual_alloc2(at, bytes, XMEM_MEM_RESERVE | XMEM_MEM_COMMIT, PAGE_READWRITE, NULL) != at) {
    kit_report_failure("outside commit: committed run", GetLastError());
    return FALSE;
  }
  if (head + bytes < total && kit_virtual_alloc2(at + bytes, total - head - bytes, XMEM_MEM_RESERVE | XMEM_MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL) != at + bytes) {
    kit_report_failure("outside commit: tail placeholder", GetLastError());
    return FALSE;
  }
  span->Placeholder = head + bytes < total;
  return TRUE;
}

static VOID kit_mark_fresh_outside(PUCHAR page, ULONG_PTR pfn);

static BOOL kit_map_run_outside(KIT_SPAN *span, PUCHAR page, ULONG_PTR count, PULONG_PTR page_array) {
  ULONG_PTR i;
  if (!page_array) {
    for (i = 0; i < count; i++) {
      if (!kit_store_page_outside(page + ((SIZE_T)i << KIT_PAGE_SHIFT), FALSE)) return FALSE;
    }
    return TRUE;
  }
  for (i = 0; i < count; i++) {
    if (!kit_pfn_valid(page_array[i])) {
      kit_report_failure("outside map: invalid page number", ERROR_INVALID_PARAMETER);
      SetLastError(ERROR_INVALID_PARAMETER);
      return FALSE;
    }
    if (kit_page_mapped_anywhere(page_array[i])) {
      g_stats.AliasRefused++;
      kit_note("outside map refused: page already mapped", (ULONGLONG)page_array[i], (ULONGLONG)(ULONG_PTR)page);
      kit_note("outside map refused: home of pfn, requested va", (ULONGLONG)kit_root_of_pfn(page_array[i])->Home[kit_pfn_index(page_array[i])], (ULONGLONG)(ULONG_PTR)page);
      SetLastError(ERROR_NOT_SUPPORTED);
      return FALSE;
    }
  }
  for (i = 0; i < count; i++) {
    if (!kit_store_page_outside(page + ((SIZE_T)i << KIT_PAGE_SHIFT), FALSE)) return FALSE;
  }
  {
    LARGE_INTEGER f, c0, c1;
    BOOL fresh = TRUE;
    for (i = 0; i < count; i++) {
      KIT_ROOT *owner = kit_root_of_pfn(page_array[i]);
      ULONG_PTR k = kit_pfn_index(page_array[i]);
      if (owner->Store[k] || owner->HasData[k]) {
        fresh = FALSE;
        break;
      }
    }
    QueryPerformanceCounter(&c0);
    if (!kit_commit_run_in_placeholder(span, page, (SIZE_T)count << KIT_PAGE_SHIFT)) return FALSE;
    if (!fresh) {
      for (i = 0; i < count; i++) kit_fill_outside(page + ((SIZE_T)i << KIT_PAGE_SHIFT), page_array[i]);
    } else {
      for (i = 0; i < count; i++) kit_mark_fresh_outside(page + ((SIZE_T)i << KIT_PAGE_SHIFT), page_array[i]);
    }
    QueryPerformanceCounter(&c1);
    QueryPerformanceFrequency(&f);
    kit_note("virtual map run: pages, fresh, ms*1000", (ULONGLONG)count, (ULONGLONG)(fresh ? 1 : 0));
    kit_note("virtual map run ms*1000", (ULONGLONG)(((c1.QuadPart - c0.QuadPart) * 1000000) / f.QuadPart), (ULONGLONG)(ULONG_PTR)page);
  }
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
    if (!span->InArena) ok = pfn ? kit_map_one_outside(span, page, pfn) : kit_unmap_page_outside(page);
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

static VOID kit_fill_window(KIT_ROOT *r, ULONG_PTR window, KIT_WINDOW *out) {
  SIZE_T bytes = r->WindowBytes;
  if (window + 1 == r->WindowCount) bytes = r->Size - (SIZE_T)window * r->WindowBytes;
  if (bytes > KIT_WINDOW_LIMIT) bytes = (SIZE_T)KIT_WINDOW_LIMIT & ~((SIZE_T)KIT_PAGE - 1);
  out->Base = (UINT64)(ULONG_PTR)(r->Base + window * r->WindowBytes);
  out->Size = (UINT64)bytes;
  out->Index = (UINT32)window;
  out->Reserved = 0;
}

#define KIT_ADOPTED_INITIAL               8
#define KIT_ADOPTED_LIMIT                 64
#define KIT_ADOPTED_ENV                   "XMEM_KIT_ADOPT_CAP"

typedef BOOL (WINAPI *KIT_VIRTUAL_FREE)(PVOID, SIZE_T, DWORD);

typedef struct _KIT_ADOPTED {
  UINT64 Base;
  UINT64 Size;
  UINT64 Region;
  BOOL Active;
} KIT_ADOPTED;

typedef VOID (WINAPI *KIT_WINDOW_RELEASED)(UINT64 Base, UINT64 Size);

typedef struct _KIT_ADOPT_FREED {
  UINT64 Base;
  UINT64 Size;
} KIT_ADOPT_FREED;

static KIT_ADOPTED *g_adopted;
static ULONG g_adopted_cap;
static ULONG g_adopted_live;
static UINT32 g_adopted_regions;
static UINT32 g_adopted_windows;
static UINT32 g_adopted_released;
static UINT32 g_adopted_peak;
static KIT_WINDOW_RELEASED g_adopted_watch;
static KIT_VIRTUAL_FREE g_virtual_free;
static volatile LONG g_virtual_free_state;

static ULONG kit_adopted_limit(VOID) {
  char text[16];
  DWORD n = GetEnvironmentVariableA(KIT_ADOPTED_ENV, text, sizeof text);
  if (n > 0 && n < sizeof text) {
    char *end = NULL;
    unsigned long v = strtoul(text, &end, 10);
    if (end && *end == 0 && v >= 1 && v <= 4096) return (ULONG)v;
  }
  return KIT_ADOPTED_LIMIT;
}

static VOID kit_note_adopted(const char *tag, UINT64 base, UINT64 size, UINT32 index) {
  char line[160];
  int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "[xmem_kit] window %s base=%llx size=%llx index=%u", tag, (unsigned long long)base, (unsigned long long)size, index);
  if (n > 0) OutputDebugStringA(line);
}

static VOID kit_note_adopt_slots(const char *tag, UINT64 slots, UINT64 live) {
  char line[160];
  int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "[xmem_kit] window %s slots=%llu live=%llu", tag, (unsigned long long)slots, (unsigned long long)live);
  if (n > 0) OutputDebugStringA(line);
}

static VOID kit_note_adopt_stats(const char *tag) {
  char line[224];
  int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
    "[xmem_kit] adopt stats %s live=%u regions=%u windows=%u released=%u peak=%u cap=%u limit=%u",
    tag, (unsigned)g_adopted_live, (unsigned)g_adopted_regions, (unsigned)g_adopted_windows,
    (unsigned)g_adopted_released, (unsigned)g_adopted_peak, (unsigned)g_adopted_cap, (unsigned)kit_adopted_limit());
  if (n > 0) OutputDebugStringA(line);
}

static ULONG kit_adopted_reap_locked(KIT_ADOPT_FREED *out, ULONG max) {
  ULONG i, n = 0;
  for (i = 0; i < g_adopted_cap; i++) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!g_adopted[i].Active) continue;
    memset(&mbi, 0, sizeof mbi);
    if (VirtualQuery((LPCVOID)(ULONG_PTR)g_adopted[i].Region, &mbi, sizeof mbi) &&
        (ULONG_PTR)mbi.AllocationBase == (ULONG_PTR)g_adopted[i].Region &&
        mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE) continue;
    if (n < max) {
      out[n].Base = g_adopted[i].Base;
      out[n].Size = g_adopted[i].Size;
    }
    n++;
    g_adopted[i].Active = FALSE;
    if (g_adopted_live) g_adopted_live--;
    g_adopted_released++;
    kit_note_adopted("released stale", g_adopted[i].Base, g_adopted[i].Size, KIT_ROOTS + (UINT32)i);
  }
  if (n) kit_note_adopt_stats("after reap");
  return n;
}

static ULONG kit_adopted_release_locked(UINT64 base, UINT64 size, KIT_ADOPT_FREED *out, ULONG max) {
  ULONG i, n = 0;
  for (i = 0; i < g_adopted_cap; i++) {
    KIT_ADOPTED *a = &g_adopted[i];
    UINT64 end, want;
    if (!a->Active) continue;
    end = a->Base + a->Size;
    want = size ? base + size : base + 1;
    if (a->Region != base && !(a->Base < want && end > base)) continue;
    if (n < max) {
      out[n].Base = a->Base;
      out[n].Size = a->Size;
    }
    n++;
    a->Active = FALSE;
    if (g_adopted_live) g_adopted_live--;
    g_adopted_released++;
    kit_note_adopted("released", a->Base, a->Size, KIT_ROOTS + (UINT32)i);
  }
  if (n) kit_note_adopt_stats("after release");
  return n;
}

static VOID kit_adopted_notify(const KIT_ADOPT_FREED *freed, ULONG n) {
  KIT_WINDOW_RELEASED cb = g_adopted_watch;
  ULONG i;
  if (!cb) return;
  for (i = 0; i < n; i++) cb(freed[i].Base, freed[i].Size);
}

static BOOL kit_adopted_reserve_locked(ULONG need) {
  ULONG limit = kit_adopted_limit();
  ULONG next;
  KIT_ADOPTED *fresh;
  if (g_adopted_cap >= need) return TRUE;
  next = g_adopted_cap ? g_adopted_cap : KIT_ADOPTED_INITIAL;
  while (next < need && next < limit) next *= 2;
  if (next > limit) next = limit;
  if (next < need) return FALSE;
  fresh = (KIT_ADOPTED *)HeapAlloc(g_heap, HEAP_ZERO_MEMORY, (SIZE_T)next * sizeof(KIT_ADOPTED));
  if (!fresh) return FALSE;
  if (g_adopted) memcpy(fresh, g_adopted, (SIZE_T)g_adopted_cap * sizeof(KIT_ADOPTED));
  if (g_adopted) HeapFree(g_heap, 0, g_adopted);
  g_adopted = fresh;
  g_adopted_cap = next;
  kit_note_adopt_slots("adopt table grew", next, g_adopted_live);
  return TRUE;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_window_adopt(UINT64 allocation_base, UINT64 region_size) {
  ULONG i, parts;
  UINT64 step;
  MEMORY_BASIC_INFORMATION mbi;
  UINT64 at, bytes, left;
  KIT_ADOPT_FREED freed[KIT_ADOPTED_LIMIT];
  ULONG freed_n = 0;
  BOOL ok = FALSE;
  if (!allocation_base || !region_size) {
    kit_note_adopted("adopt refused: null base or size", allocation_base, region_size, 0);
    return FALSE;
  }
  if (!kit_ready()) return FALSE;
  memset(&mbi, 0, sizeof(mbi));
  if (!VirtualQuery((LPCVOID)(ULONG_PTR)allocation_base, &mbi, sizeof(mbi))) {
    kit_note_adopted("adopt refused: VirtualQuery failed", allocation_base, (ULONGLONG)GetLastError(), 0);
    return FALSE;
  }
  kit_note_adopted("adopt vq: base, size", (ULONGLONG)mbi.State | ((ULONGLONG)mbi.Type << 32), (ULONGLONG)(ULONG_PTR)mbi.AllocationBase, 0);
  if ((ULONG_PTR)mbi.AllocationBase != (ULONG_PTR)allocation_base) {
    kit_note_adopted("adopt refused: not an AllocationBase", (ULONGLONG)(ULONG_PTR)mbi.AllocationBase, region_size, 0);
    return FALSE;
  }
  if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE) {
    kit_note_adopted("adopt refused: not committed private", (ULONGLONG)mbi.State, (ULONGLONG)mbi.Type, 0);
    return FALSE;
  }
  if (region_size > mbi.RegionSize) {
    kit_note_adopted("adopt refused: size beyond region", (ULONGLONG)mbi.RegionSize, region_size, 0);
    return FALSE;
  }
  step = KIT_WINDOW_LIMIT & ~((UINT64)KIT_PAGE - 1);
  parts = (ULONG)((region_size + step - 1) / step);
  if (parts == 0) parts = 1;
  EnterCriticalSection(&g_lock);
  for (i = 0; i < g_adopted_cap; i++) {
    if (g_adopted[i].Active && g_adopted[i].Region == allocation_base) {
      LeaveCriticalSection(&g_lock);
      kit_note_adopted("adopt: already adopted", allocation_base, region_size, KIT_ROOTS + (UINT32)i);
      return TRUE;
    }
  }
  if (g_adopted_cap - g_adopted_live < parts || g_adopted_live + parts > kit_adopted_limit())
    freed_n = kit_adopted_reap_locked(freed, KIT_ADOPTED_LIMIT);
  if (g_adopted_live + parts > kit_adopted_limit()) {
    kit_note_adopted("adopt refused (table full)", allocation_base, region_size, 0);
    kit_note_adopt_stats("table full");
    goto done;
  }
  if (!kit_adopted_reserve_locked(g_adopted_live + parts)) {
    kit_note_adopted("adopt refused (table alloc)", allocation_base, region_size, 0);
    goto done;
  }
  for (at = allocation_base, left = region_size; left > 0; at += bytes, left -= bytes) {
    bytes = left > step ? step : left;
    for (i = 0; i < g_adopted_cap && g_adopted[i].Active; i++) {}
    if (i == g_adopted_cap) {
      kit_note_adopted("adopt refused (table full)", at, left, 0);
      kit_note_adopt_stats("table full");
      goto done;
    }
    g_adopted[i].Base = at;
    g_adopted[i].Size = bytes;
    g_adopted[i].Region = allocation_base;
    g_adopted[i].Active = TRUE;
    g_adopted_live++;
    g_adopted_windows++;
    if (g_adopted_live > g_adopted_peak) g_adopted_peak = g_adopted_live;
    kit_note_adopted(bytes < region_size ? "adopted part" : "adopted", at, bytes, KIT_ROOTS + (UINT32)i);
  }
  g_adopted_regions++;
  ok = TRUE;
done:
  LeaveCriticalSection(&g_lock);
  kit_adopted_notify(freed, freed_n);
  return ok;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_window_release(UINT64 base, UINT64 size) {
  KIT_ADOPT_FREED freed[KIT_ADOPTED_LIMIT];
  ULONG n;
  if (!base) return FALSE;
  if (!kit_ready()) return FALSE;
  EnterCriticalSection(&g_lock);
  n = kit_adopted_release_locked(base, size, freed, KIT_ADOPTED_LIMIT);
  LeaveCriticalSection(&g_lock);
  kit_adopted_notify(freed, n);
  return TRUE;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_window_release_watch(KIT_WINDOW_RELEASED cb) {
  g_adopted_watch = cb;
  return TRUE;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_window_adopt_stats(UINT32 *live, UINT32 *regions, UINT32 *windows, UINT32 *released) {
  if (!kit_ready()) return FALSE;
  EnterCriticalSection(&g_lock);
  if (live) *live = (UINT32)g_adopted_live;
  if (regions) *regions = g_adopted_regions;
  if (windows) *windows = g_adopted_windows;
  if (released) *released = g_adopted_released;
  LeaveCriticalSection(&g_lock);
  return TRUE;
}

static VOID kit_fill_adopted(ULONG slot, KIT_WINDOW *out) {
  out->Base = g_adopted[slot].Base;
  out->Size = g_adopted[slot].Size;
  out->Index = KIT_ROOTS + (UINT32)slot;
  out->Reserved = 0;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_window_at(UINT32 index, KIT_WINDOW *out) {
  ULONG i;
  ULONG_PTR n = 0, w;
  if (!out) return FALSE;
  kit_ready();
  for (i = 0; i < g_root_count; i++) {
    for (w = 0; w < g_root[i].WindowCount; w++) {
      if (!g_root[i].WindowActive[w]) continue;
      if (n == index) {
        EnterCriticalSection(&g_lock);
        kit_fill_window(&g_root[i], w, out);
        LeaveCriticalSection(&g_lock);
        return TRUE;
      }
      n++;
    }
  }
  EnterCriticalSection(&g_lock);
  for (i = 0; i < g_adopted_cap; i++) {
    if (!g_adopted[i].Active) continue;
    if (n == index) {
      kit_fill_adopted(i, out);
      LeaveCriticalSection(&g_lock);
      return TRUE;
    }
    n++;
  }
  LeaveCriticalSection(&g_lock);
  return FALSE;
}

__declspec(dllexport) UINT32 WINAPI xmem_kit_window_count(VOID) {
  ULONG i;
  ULONG_PTR w;
  UINT32 n = 0;
  kit_ready();
  for (i = 0; i < g_root_count; i++)
    for (w = 0; w < g_root[i].WindowCount; w++) n += g_root[i].WindowActive[w] != 0;
  EnterCriticalSection(&g_lock);
  for (i = 0; i < g_adopted_cap; i++) n += g_adopted[i].Active != 0;
  LeaveCriticalSection(&g_lock);
  return n;
}

__declspec(dllexport) UINT32 WINAPI xmem_kit_window_adopted_count(VOID) {
  UINT32 i, n = 0;
  kit_ready();
  EnterCriticalSection(&g_lock);
  for (i = 0; i < g_adopted_cap; i++) n += g_adopted[i].Active != 0;
  LeaveCriticalSection(&g_lock);
  return n;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_window_of(UINT64 address, KIT_WINDOW *out) {
  KIT_ROOT *r;
  ULONG_PTR w;
  if (!out) return FALSE;
  kit_ready();
  r = kit_root_of_addr((const void *)(ULONG_PTR)address);
  if (!r) {
    UINT64 base = 0, size = 0;
    UINT32 index = 0;
    BOOL found = FALSE;
    EnterCriticalSection(&g_lock);
    for (w = 0; w < g_adopted_cap; w++) {
      if (!g_adopted[w].Active) continue;
      if (address < g_adopted[w].Base || address >= g_adopted[w].Base + g_adopted[w].Size) continue;
      base = g_adopted[w].Base;
      size = g_adopted[w].Size;
      index = KIT_ROOTS + (UINT32)w;
      found = TRUE;
      break;
    }
    LeaveCriticalSection(&g_lock);
    if (!found) return FALSE;
    out->Base = base;
    out->Size = size;
    out->Index = index;
    out->Reserved = 0;
    return TRUE;
  }
  w = kit_window_of_slot(r, kit_slot_of(r, (PUCHAR)(ULONG_PTR)address));
  if (w >= r->WindowCount || !r->WindowActive[w]) return FALSE;
  EnterCriticalSection(&g_lock);
  kit_fill_window(r, w, out);
  LeaveCriticalSection(&g_lock);
  return TRUE;
}

static VOID kit_adopted_release_now(UINT64 base, UINT64 size) {
  KIT_ADOPT_FREED freed[KIT_ADOPTED_LIMIT];
  ULONG n;
  if (!g_adopted || !g_adopted_cap) return;
  EnterCriticalSection(&g_lock);
  n = kit_adopted_release_locked(base, size, freed, KIT_ADOPTED_LIMIT);
  LeaveCriticalSection(&g_lock);
  kit_adopted_notify(freed, n);
}

static BOOL WINAPI kit_virtual_free_hook(PVOID address, SIZE_T size, DWORD type) {
  BOOL ok;
  if (!g_virtual_free) {
    SetLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
  }
  ok = g_virtual_free(address, size, type);
  if (ok && address && g_state == KIT_STATE_READY) {
    if (type & XMEM_MEM_RELEASE) kit_adopted_release_now((UINT64)(ULONG_PTR)address, 0);
    else if (type & XMEM_MEM_DECOMMIT) kit_adopted_release_now((UINT64)(ULONG_PTR)address, (UINT64)size);
  }
  return ok;
}

static BOOL kit_hook_title_virtual_free(VOID) {
  BOOL patched = FALSE;
  char line[96];
  LONG state = InterlockedCompareExchange(&g_virtual_free_state, 1, 0);
  if (state != 0) return state == 2;
#ifdef _WIN32
  {
    HMODULE exe = GetModuleHandleA(NULL);
    if (exe) {
      PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)exe;
      PIMAGE_NT_HEADERS nt = dos->e_lfanew ? (PIMAGE_NT_HEADERS)((PUCHAR)exe + dos->e_lfanew) : NULL;
      if (nt && nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress) {
        PIMAGE_IMPORT_DESCRIPTOR desc = (PIMAGE_IMPORT_DESCRIPTOR)((PUCHAR)exe + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
        for (; desc->Name; desc++) {
          PIMAGE_THUNK_DATA names = (PIMAGE_THUNK_DATA)((PUCHAR)exe + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
          PIMAGE_THUNK_DATA iat = (PIMAGE_THUNK_DATA)((PUCHAR)exe + desc->FirstThunk);
          for (; names->u1.AddressOfData; names++, iat++) {
            PIMAGE_IMPORT_BY_NAME entry;
            DWORD old = 0;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            entry = (PIMAGE_IMPORT_BY_NAME)((PUCHAR)exe + names->u1.AddressOfData);
            if (strcmp((const char *)entry->Name, "VirtualFree") != 0) continue;
            if (!g_virtual_free) g_virtual_free = (KIT_VIRTUAL_FREE)(void (*)(void))iat->u1.Function;
            if (!VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), PAGE_READWRITE, &old)) continue;
            iat->u1.Function = (ULONG_PTR)(void (*)(void))kit_virtual_free_hook;
            VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), old, &old);
            patched = TRUE;
          }
        }
      }
    }
  }
#endif
  InterlockedExchange(&g_virtual_free_state, patched ? 2 : 3);
  _snprintf_s(line, sizeof(line), _TRUNCATE, "[xmem_kit] virtual free hook patched=%d", patched ? 1 : 0);
  OutputDebugStringA(line);
  return patched;
}

__declspec(dllexport) PVOID WINAPI xmem_kit_arena_base(VOID) {
  if (!kit_ready() || !g_root[KIT_ROOT_LOW].Base) return NULL;
  return g_root[KIT_ROOT_LOW].Base;
}

__declspec(dllexport) SIZE_T WINAPI xmem_kit_arena_size(VOID) {
  if (!kit_ready() || !g_root[KIT_ROOT_LOW].Base) return 0;
  return g_root[KIT_ROOT_LOW].Size;
}

__declspec(dllexport) BOOL WINAPI xmem_kit_is_physical_address(PVOID address) {
  return xmem_kit_page_of_address(address) != 0;
}

__declspec(dllexport) ULONG_PTR WINAPI xmem_kit_page_of_address(PVOID address) {
  KIT_ROOT *r = kit_root_of_addr(address);
  if (!r) return 0;
  return r->PfnBase + kit_slot_of(r, (PUCHAR)address) + 1;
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
    kit_report_failure("XMemAllocDefault: physical memory types are not served by the default allocator", ERROR_NOT_SUPPORTED);
    SetLastError(ERROR_NOT_SUPPORTED);
    return NULL;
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
  SIZE_T alignment = kit_xalloc_alignment(attributes);
  if (!address) return;
  HeapFree(g_heap, 0, alignment <= 16 ? address : (PVOID)((SIZE_T *)address)[-1]);
}

__declspec(dllexport) PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes) {
  if (!kit_ready()) return NULL;
  return g_hooks && g_hooks->AllocRoutine ? g_hooks->AllocRoutine(size, attributes) : XMemAllocDefault(size, attributes);
}

__declspec(dllexport) VOID WINAPI XMemFree(PVOID address, ULONGLONG attributes) {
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
  if (g_alias_mirror) AddVectoredExceptionHandler(1, kit_alias_veh);
  if (!kit_bind_arena()) {
    kit_report_failure("arena: physical page APIs fail with ERROR_NOT_SUPPORTED", ERROR_NOT_SUPPORTED);
  }
  InterlockedExchange(&g_state, KIT_STATE_READY);
  return TRUE;
}

static BOOL kit_ready(void) {
  if (g_state == KIT_STATE_READY) return TRUE;
  return kit_initialize();
}

static VOID kit_shutdown(void) {
  KIT_ROOT *r;
  ULONG i;
  ULONG_PTR p;
  if (g_state != KIT_STATE_READY) return;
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
