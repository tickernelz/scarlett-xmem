#include "xmem_internal.h"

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
#define KIT_ADOPTED_LIMIT                 1024
#define KIT_ADOPTED_ENV                   "XMEM_KIT_ADOPT_CAP"
#define KIT_ADOPT_BATCH                   32


KIT_ADOPTED *g_adopted;
ULONG g_adopted_cap;
ULONG g_adopted_live;
static UINT32 g_adopted_regions;
static UINT32 g_adopted_windows;
static UINT32 g_adopted_released;
static UINT32 g_adopted_peak;
static volatile LONG g_adopt_calls;
static volatile LONG g_adopt_refused_full;
static volatile LONG g_release_calls;
static volatile LONG g_free_calls;
static volatile LONG g_free_releases;
static volatile LONG g_free_decommits;
static volatile LONG g_free_nomatch;
static volatile LONG g_freeex_calls;
static volatile LONG g_ntfree_calls;
static volatile LONG g_unmap_calls;
static volatile LONG g_unmapsection_calls;
volatile LONG g_xmem_free_calls;
volatile LONG g_xmem_free_default_calls;
volatile LONG g_xmem_free_physical_calls;
static KIT_WINDOW_RELEASED g_adopted_watch;
static KIT_VIRTUAL_FREE g_virtual_free;
static volatile LONG g_virtual_free_state;
static KIT_READ_FILE g_read_file;
static KIT_QUERY_FILE g_query_file;
static volatile LONG g_read_file_calls;
static volatile LONG g_read_file_state;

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
  char line[352];
  char paths[256];
  int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
    "[xmem_kit] adopt stats %s live=%u regions=%u windows=%u released=%u peak=%u cap=%u limit=%u calls=%ld refused_full=%ld release_calls=%ld",
    tag, (unsigned)g_adopted_live, (unsigned)g_adopted_regions, (unsigned)g_adopted_windows,
    (unsigned)g_adopted_released, (unsigned)g_adopted_peak, (unsigned)g_adopted_cap, (unsigned)kit_adopted_limit(),
    (long)InterlockedCompareExchange(&g_adopt_calls, 0, 0), (long)InterlockedCompareExchange(&g_adopt_refused_full, 0, 0),
    (long)InterlockedCompareExchange(&g_release_calls, 0, 0));
  int m = _snprintf_s(paths, sizeof(paths), _TRUNCATE,
    "[xmem_kit] free paths virtual_free=%ld virtual_free_ex=%ld nt_free_virtual_memory=%ld unmap_view=%ld unmap_section=%ld xmem_free=%ld xmem_free_default=%ld xmem_free_physical=%ld free_release=%ld free_nomatch=%ld",
    (long)InterlockedCompareExchange(&g_free_calls, 0, 0), (long)InterlockedCompareExchange(&g_freeex_calls, 0, 0),
    (long)InterlockedCompareExchange(&g_ntfree_calls, 0, 0), (long)InterlockedCompareExchange(&g_unmap_calls, 0, 0),
    (long)InterlockedCompareExchange(&g_unmapsection_calls, 0, 0), (long)InterlockedCompareExchange(&g_xmem_free_calls, 0, 0),
    (long)InterlockedCompareExchange(&g_xmem_free_default_calls, 0, 0), (long)InterlockedCompareExchange(&g_xmem_free_physical_calls, 0, 0),
    (long)InterlockedCompareExchange(&g_free_releases, 0, 0), (long)InterlockedCompareExchange(&g_free_nomatch, 0, 0));
  if (n > 0) OutputDebugStringA(line);
  if (m > 0) OutputDebugStringA(paths);
}

VOID kit_adopt_init_note(VOID) {
  kit_note_adopt_stats("init");
}

static ULONG kit_adopted_reap_locked(KIT_ADOPT_FREED *out, ULONG max) {
  ULONG i, n = 0;
  for (i = 0; i < g_adopted_cap && n < max; i++) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!g_adopted[i].Active) continue;
    memset(&mbi, 0, sizeof mbi);
    if (VirtualQuery((LPCVOID)(ULONG_PTR)g_adopted[i].Region, &mbi, sizeof mbi) &&
        (ULONG_PTR)mbi.AllocationBase == (ULONG_PTR)g_adopted[i].Region &&
        mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE) continue;
    out[n].Base = g_adopted[i].Base;
    out[n].Size = g_adopted[i].Size;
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
  for (i = 0; i < g_adopted_cap && n < max; i++) {
    KIT_ADOPTED *a = &g_adopted[i];
    UINT64 end, want;
    if (!a->Active) continue;
    end = a->Base + a->Size;
    want = size ? base + size : base + 1;
    if (a->Region != base && !(a->Base < want && end > base)) continue;
    out[n].Base = a->Base;
    out[n].Size = a->Size;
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
  KIT_ADOPT_FREED freed[KIT_ADOPT_BATCH];
  ULONG freed_n = 0;
  BOOL ok = FALSE;
  if (!allocation_base || !region_size) {
    kit_note_adopted("adopt refused: null base or size", allocation_base, region_size, 0);
    return FALSE;
  }
  if (!kit_ready()) return FALSE;
  InterlockedIncrement(&g_adopt_calls);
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
      UINT64 covered = 0;
      ULONG j, kept = 0;
      for (j = 0; j < g_adopted_cap; j++) {
        if (!g_adopted[j].Active || g_adopted[j].Region != allocation_base) continue;
        if (g_adopted[j].Base + g_adopted[j].Size > covered) covered = g_adopted[j].Base + g_adopted[j].Size;
        kept++;
      }
      if (covered >= allocation_base + region_size) {
        LeaveCriticalSection(&g_lock);
        kit_note_adopted("adopt: already adopted", allocation_base, region_size, KIT_ROOTS + (UINT32)i);
        return TRUE;
      }
      ULONG need;
      if (kept > KIT_ADOPT_BATCH) {
        LeaveCriticalSection(&g_lock);
        kit_note_adopted("adopt refused (too many parts to report, the window keeps its old extent)", allocation_base, region_size, (UINT32)kept);
        return FALSE;
      }
      need = g_adopted_live - kept + parts;
      if (need > kit_adopted_limit()) {
        LeaveCriticalSection(&g_lock);
        InterlockedIncrement(&g_adopt_refused_full);
        kit_note_adopted("adopt refused (table full, the window keeps its old extent)", allocation_base, region_size, (UINT32)kept);
        kit_note_adopt_stats("table full");
        return FALSE;
      }
      if (!kit_adopted_reserve_locked(need)) {
        LeaveCriticalSection(&g_lock);
        kit_note_adopted("adopt refused (table alloc, the window keeps its old extent)", allocation_base, region_size, (UINT32)kept);
        return FALSE;
      }
      kit_note_adopted("adopt: extending a window that did not cover its allocation", allocation_base, region_size, (UINT32)kept);
      for (j = 0; j < g_adopted_cap && freed_n < kept; j++) {
        if (!g_adopted[j].Active || g_adopted[j].Region != allocation_base) continue;
        freed[freed_n].Base = g_adopted[j].Base;
        freed[freed_n].Size = g_adopted[j].Size;
        freed_n++;
        g_adopted[j].Active = FALSE;
        if (g_adopted_live) g_adopted_live--;
        g_adopted_released++;
      }
      break;
    }
  }
  if (g_adopted_cap - g_adopted_live < parts || g_adopted_live + parts > kit_adopted_limit())
    freed_n = kit_adopted_reap_locked(freed, KIT_ADOPT_BATCH);
  if (g_adopted_live + parts > kit_adopted_limit()) {
    InterlockedIncrement(&g_adopt_refused_full);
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
    if (g_adopted_live > g_adopted_peak) {
      g_adopted_peak = g_adopted_live;
      if ((g_adopted_live & 63) == 0) kit_note_adopt_stats("peak");
    }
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
  KIT_ADOPT_FREED freed[KIT_ADOPT_BATCH];
  ULONG n;
  if (!base) return FALSE;
  if (!kit_ready()) return FALSE;
  InterlockedIncrement(&g_release_calls);
  for (;;) {
    EnterCriticalSection(&g_lock);
    n = kit_adopted_release_locked(base, size, freed, KIT_ADOPT_BATCH);
    LeaveCriticalSection(&g_lock);
    if (!n) break;
    kit_adopted_notify(freed, n);
    if (n < KIT_ADOPT_BATCH) break;
  }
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

static ULONG kit_adopted_release_now(UINT64 base, UINT64 size) {
  KIT_ADOPT_FREED freed[KIT_ADOPT_BATCH];
  ULONG total = 0, n;
  if (!g_adopted || !g_adopted_cap) return 0;
  for (;;) {
    EnterCriticalSection(&g_lock);
    n = kit_adopted_release_locked(base, size, freed, KIT_ADOPT_BATCH);
    LeaveCriticalSection(&g_lock);
    if (!n) break;
    kit_adopted_notify(freed, n);
    total += n;
    if (n < KIT_ADOPT_BATCH) break;
  }
  return total;
}

static BOOL WINAPI kit_virtual_free_hook(PVOID address, SIZE_T size, DWORD type) {
  BOOL ok;
  ULONG matched = 0;
  LONG calls;
  if (!g_virtual_free) {
    SetLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
  }
  ok = g_virtual_free(address, size, type);
  calls = InterlockedIncrement(&g_free_calls);
  if (ok && address && g_state == KIT_STATE_READY) {
    if (type & XMEM_MEM_RELEASE) {
      InterlockedIncrement(&g_free_releases);
      matched = kit_adopted_release_now((UINT64)(ULONG_PTR)address, 0);
    } else if (type & XMEM_MEM_DECOMMIT) {
      InterlockedIncrement(&g_free_decommits);
      matched = kit_adopted_release_now((UINT64)(ULONG_PTR)address, (UINT64)size);
    }
  }
  if (ok && !matched) InterlockedIncrement(&g_free_nomatch);
  if ((calls & (calls - 1)) == 0) kit_note_adopt_stats("free calls");
  return ok;
}

typedef BOOL (WINAPI *KIT_VIRTUAL_FREE_EX)(HANDLE, PVOID, SIZE_T, DWORD);
typedef LONG (WINAPI *KIT_NT_FREE_VIRTUAL_MEMORY)(HANDLE, PVOID *, PSIZE_T, ULONG);
typedef BOOL (WINAPI *KIT_UNMAP_VIEW)(LPCVOID);
typedef LONG (WINAPI *KIT_NT_UNMAP_SECTION)(HANDLE, PVOID);
static KIT_VIRTUAL_FREE_EX g_virtual_free_ex;
static KIT_NT_FREE_VIRTUAL_MEMORY g_nt_free_virtual_memory;
static KIT_UNMAP_VIEW g_unmap_view;
static KIT_NT_UNMAP_SECTION g_nt_unmap_section;

static BOOL WINAPI kit_virtual_free_ex_hook(HANDLE process, PVOID address, SIZE_T size, DWORD type) {
  BOOL ok;
  InterlockedIncrement(&g_freeex_calls);
  if (!g_virtual_free_ex) {
    SetLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
  }
  ok = g_virtual_free_ex(process, address, size, type);
  if (ok && address && g_state == KIT_STATE_READY && process == g_process) {
    if (type & XMEM_MEM_RELEASE) kit_adopted_release_now((UINT64)(ULONG_PTR)address, 0);
    else if (type & XMEM_MEM_DECOMMIT) kit_adopted_release_now((UINT64)(ULONG_PTR)address, (UINT64)size);
  }
  return ok;
}

static LONG WINAPI kit_nt_free_virtual_memory_hook(HANDLE process, PVOID *base, PSIZE_T size, ULONG type) {
  LONG status;
  PVOID address = base ? *base : NULL;
  SIZE_T want = size ? *size : 0;
  InterlockedIncrement(&g_ntfree_calls);
  if (!g_nt_free_virtual_memory) return -1073741822L;
  status = g_nt_free_virtual_memory(process, base, size, type);
  if (status >= 0 && address && g_state == KIT_STATE_READY && process == g_process) {
    if (type & XMEM_MEM_RELEASE) kit_adopted_release_now((UINT64)(ULONG_PTR)address, 0);
    else if (type & XMEM_MEM_DECOMMIT) kit_adopted_release_now((UINT64)(ULONG_PTR)address, (UINT64)want);
  }
  return status;
}

static BOOL WINAPI kit_unmap_view_hook(LPCVOID address) {
  InterlockedIncrement(&g_unmap_calls);
  if (!g_unmap_view) {
    SetLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
  }
  return g_unmap_view(address);
}

static LONG WINAPI kit_nt_unmap_section_hook(HANDLE process, PVOID base) {
  InterlockedIncrement(&g_unmapsection_calls);
  if (!g_nt_unmap_section) return -1073741822L;
  return g_nt_unmap_section(process, base);
}

static BOOL kit_handle_synchronous(HANDLE file) {
  ULONG_PTR status_block[2] = {0, 0};
  ULONG mode = 0;
  if (!g_query_file || g_query_file(file, status_block, &mode, sizeof mode, 16) < 0) return FALSE;
  return (mode & 0x30) != 0;
}

static BOOL WINAPI kit_read_file_hook(HANDLE file, PVOID buffer, DWORD bytes, PDWORD read, LPOVERLAPPED overlapped) {
  BOOL synchronous, ok;
  DWORD error;
  SIZE_T written = 0;
  ULONG_PTR opened;
  LONG calls;
  if (!g_read_file) {
    SetLastError(ERROR_INVALID_FUNCTION);
    return FALSE;
  }
  if (!buffer || !bytes || g_state != KIT_STATE_READY || !kit_alias_touches(buffer, bytes)) return g_read_file(file, buffer, bytes, read, overlapped);
  synchronous = kit_handle_synchronous(file);
  opened = kit_alias_prepare_write(buffer, bytes, synchronous);
  ok = g_read_file(file, buffer, bytes, read, overlapped);
  error = GetLastError();
  if (ok) written = read ? (SIZE_T)*read : overlapped ? (SIZE_T)overlapped->InternalHigh : 0;
  if (synchronous) kit_alias_finish_write(buffer, bytes, written);
  calls = InterlockedIncrement(&g_read_file_calls);
  if (opened && (calls & (calls - 1)) == 0) kit_note("read file into mirror pages: calls, pages opened by this call", (ULONGLONG)calls, (ULONGLONG)opened);
  SetLastError(error);
  return ok;
}

static BOOL kit_patch_title_import(const char *name, ULONG_PTR hook, ULONG_PTR *original) {
  BOOL patched = FALSE;
#ifdef _WIN32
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
          if (strcmp((const char *)entry->Name, name) != 0) continue;
          if (!*original) *original = iat->u1.Function;
          if (!VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), PAGE_READWRITE, &old)) continue;
          iat->u1.Function = hook;
          VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), old, &old);
          patched = TRUE;
        }
      }
    }
  }
#endif
  return patched;
}

BOOL kit_hook_title_read_file(VOID) {
  BOOL patched;
  char line[96];
  LONG state = InterlockedCompareExchange(&g_read_file_state, 1, 0);
  if (state != 0) return state == 2;
  g_query_file = (KIT_QUERY_FILE)(void (*)(void))GetProcAddress(GetModuleHandleA("ntdll"), "NtQueryInformationFile");
  patched = kit_patch_title_import("ReadFile", (ULONG_PTR)(void (*)(void))kit_read_file_hook, (ULONG_PTR *)&g_read_file);
  InterlockedExchange(&g_read_file_state, patched ? 2 : 3);
  _snprintf_s(line, sizeof(line), _TRUNCATE, "[xmem_kit] read file hook patched=%d", patched ? 1 : 0);
  OutputDebugStringA(line);
  return patched;
}

BOOL kit_hook_title_virtual_free(VOID) {
  BOOL patched, patched_ex, patched_nt, patched_unmap, patched_unmap_section;
  char line[192];
  LONG state = InterlockedCompareExchange(&g_virtual_free_state, 1, 0);
  if (state != 0) return state == 2;
  patched = kit_patch_title_import("VirtualFree", (ULONG_PTR)(void (*)(void))kit_virtual_free_hook, (ULONG_PTR *)&g_virtual_free);
  patched_ex = kit_patch_title_import("VirtualFreeEx", (ULONG_PTR)(void (*)(void))kit_virtual_free_ex_hook, (ULONG_PTR *)&g_virtual_free_ex);
  patched_nt = kit_patch_title_import("NtFreeVirtualMemory", (ULONG_PTR)(void (*)(void))kit_nt_free_virtual_memory_hook, (ULONG_PTR *)&g_nt_free_virtual_memory);
  patched_unmap = kit_patch_title_import("UnmapViewOfFile", (ULONG_PTR)(void (*)(void))kit_unmap_view_hook, (ULONG_PTR *)&g_unmap_view);
  patched_unmap_section = kit_patch_title_import("NtUnmapViewOfSection", (ULONG_PTR)(void (*)(void))kit_nt_unmap_section_hook, (ULONG_PTR *)&g_nt_unmap_section);
  InterlockedExchange(&g_virtual_free_state, patched ? 2 : 3);
  _snprintf_s(line, sizeof(line), _TRUNCATE, "[xmem_kit] free hook tree patched=%d virtual_free_ex=%d nt_free_virtual_memory=%d unmap_view=%d nt_unmap_section=%d", patched ? 1 : 0,
    patched_ex ? 1 : 0, patched_nt ? 1 : 0, patched_unmap ? 1 : 0, patched_unmap_section ? 1 : 0);
  OutputDebugStringA(line);
  return patched;
}
