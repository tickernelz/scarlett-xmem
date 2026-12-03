#include <windows.h>
#include <memoryapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef PVOID (WINAPI *FN_VirtualAlloc)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
typedef BOOL (WINAPI *FN_AllocatePhysicalPages)(ULONGLONG, PULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_MapPhysicalPages)(PVOID, ULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_Place)(PVOID, ULONG_PTR, PULONG_PTR);
typedef BOOL (WINAPI *FN_Unplace)(PVOID, ULONG_PTR);
typedef BOOL (WINAPI *FN_MapScatter)(PVOID *, ULONG_PTR, PULONG_PTR);
typedef BOOL (WINAPI *FN_FreePhysicalPages)(ULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_Resolve)(ULONG_PTR);
typedef BOOL (WINAPI *FN_WindowOf)(UINT64, void *);
typedef BOOL (WINAPI *FN_WindowAt)(UINT32, void *);
typedef UINT32 (WINAPI *FN_WindowCount)(VOID);
typedef BOOL (WINAPI *FN_WindowAdopt)(UINT64, UINT64);
typedef UINT32 (WINAPI *FN_AdoptedCount)(VOID);
typedef BOOL (WINAPI *FN_AdoptStats)(UINT32 *, UINT32 *, UINT32 *, UINT32 *);
typedef BOOL (WINAPI *FN_Release)(UINT64, UINT64);
typedef VOID (WINAPI *FN_Released)(UINT64, UINT64);
typedef BOOL (WINAPI *FN_ReleaseWatch)(FN_Released);
typedef PVOID (WINAPI *FN_ArenaBase)(VOID);
typedef SIZE_T (WINAPI *FN_ArenaSize)(VOID);
typedef VOID (WINAPI *FN_Stats)(void *);
typedef ULONG_PTR (WINAPI *FN_Flush)(VOID);
typedef BOOL (WINAPI *FN_CopyBytes)(UINT64 *);
typedef BOOL (WINAPI *FN_Budget)(UINT64, UINT64);
typedef PVOID (WINAPI *FN_AllocDefault)(SIZE_T, ULONGLONG);
typedef VOID (WINAPI *FN_FreeDefault)(PVOID, ULONGLONG);
typedef BOOL (WINAPI *FN_IsPhysical)(PVOID);
typedef ULONG_PTR (WINAPI *FN_PageOfAddress)(PVOID);

#define PAGE 0x10000ULL
#define XMEM_MAPPABLE 0x20ULL
#define XMEM_32BIT 0x4ULL

typedef struct { UINT64 Base, Size; UINT32 Index, Reserved; } WIN;
typedef struct { ULONG_PTR Maps, Fills, Unmaps, AliasRefused, OutsideArena, PagesFromReserve, PagesFromPool, WindowsActivated, IdentityMaps, AliasMirrors, AliasSyncs, AliasLazyArms, AliasLazyFaults; } STATS;

#define PFN_STEP 16

static int g_checks;
static UINT64 g_watch_base;
static UINT64 g_watch_size;
static int g_watch_calls;
static UINT64 g_watch_seen[64];
static int g_watch_seen_n;
static VOID WINAPI watch_released(UINT64 base, UINT64 size) { g_watch_base = base; g_watch_size = size; g_watch_calls++; if (g_watch_seen_n < 64) g_watch_seen[g_watch_seen_n++] = base; }
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL %s (line %d, err=%lu)\n", msg, __LINE__, GetLastError()); goto fail; } g_checks++; printf("ok   %s\n", msg); } while (0)
#define REQUIRE(c, msg) do { if (!(c)) { printf("FAIL %s (line %d)\n", msg, __LINE__); return 2; } } while (0)

static DWORD state_of(PVOID p) { MEMORY_BASIC_INFORMATION m; return VirtualQuery(p, &m, sizeof m) ? m.State : 0; }

static double ms(LARGE_INTEGER a, LARGE_INTEGER b, LARGE_INTEGER *f) { return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f->QuadPart; }

static void child_say(const char *text) {
  char wrapped[128];
  DWORD written = 0;
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  int n = _snprintf(wrapped, sizeof wrapped - 1, "%s\r\n", text);
  wrapped[sizeof wrapped - 1] = 0;
  if (n > 0 && out && out != INVALID_HANDLE_VALUE) {
    DWORD len = (DWORD)lstrlenA(wrapped);
    WriteFile(out, wrapped, len, &written, NULL);
  }
}

static int budget_child(const char *mode) {
  HMODULE m = LoadLibraryA("xmem.dll");
  FN_Budget budget;
  int k;
  if (!m) { printf("budget child: no xmem.dll\n"); return 3; }
  budget = (FN_Budget)(void (*)(void))GetProcAddress(m, "xmem_kit_budget_interval");
  if (!budget) { printf("budget child: no export\n"); return 3; }
  for (k = 0; k < 8; k++) {
    UINT64 copied = 256ULL << 10;
    if (strcmp(mode, "--budget-violate") == 0) copied = 2ULL << 20;
    if (strcmp(mode, "--budget-alternate") == 0 && (k & 1) == 0) copied = 2ULL << 20;
    budget(copied, 1);
  }
  child_say("budget: child held");
  return 0;
}

static void child_log_path(char *out, size_t cap, const char *name) {
  char temp[MAX_PATH];
  if (!GetTempPathA(sizeof temp, temp)) temp[0] = 0;
  _snprintf(out, cap - 1, "%s%s", temp, name);
  out[cap - 1] = 0;
}

static int run_child(const char *arg, const char *log_path, DWORD *code) {
  SECURITY_ATTRIBUTES sa;
  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  HANDLE log;
  char exe[MAX_PATH];
  char cmdline[MAX_PATH + 64];
  memset(&sa, 0, sizeof sa);
  sa.nLength = sizeof sa;
  sa.bInheritHandle = TRUE;
  log = CreateFileA(log_path, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (log == INVALID_HANDLE_VALUE) return 0;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = log;
  si.hStdError = log;
  memset(&pi, 0, sizeof pi);
  if (!GetModuleFileNameA(NULL, exe, sizeof exe)) { CloseHandle(log); return 0; }
  _snprintf(cmdline, sizeof cmdline - 1, "\"%s\" %s", exe, arg);
  cmdline[sizeof cmdline - 1] = 0;
  if (!CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) { CloseHandle(log); return 0; }
  WaitForSingleObject(pi.hProcess, 60000);
  GetExitCodeProcess(pi.hProcess, code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  CloseHandle(log);
  return 1;
}

static long file_count(const char *path, const char *needle) {
  static char buf[65536];
  FILE *f = fopen(path, "rb");
  size_t n = 0;
  long count = 0;
  const char *p;
  if (!f) return -1;
  n = fread(buf, 1, sizeof buf - 1, f);
  buf[n] = 0;
  fclose(f);
  for (p = buf; (p = strstr(p, needle)) != NULL; p++) count++;
  return count;
}

static BOOL one_region(PVOID base, SIZE_T size) {
  MEMORY_BASIC_INFORMATION a, b;
  if (!VirtualQuery(base, &a, sizeof a)) return FALSE;
  if (!VirtualQuery((PUCHAR)base + size, &b, sizeof b)) return FALSE;
  return a.State == MEM_COMMIT && a.Type == MEM_PRIVATE && a.Protect == PAGE_READWRITE && a.AllocationBase == base && a.RegionSize == size && b.AllocationBase != base;
}

typedef BOOL (WINAPI *FN_Protect)(LPVOID, SIZE_T, DWORD, PDWORD);
static FN_Protect g_protect_real;
static int g_protect_rule;
static ULONG g_protect_refused;

#define PROTECT_REFUSE_RUNS     1
#define PROTECT_ONE_ALLOCATION  2

static BOOL WINAPI protect_with_rule(LPVOID at, SIZE_T bytes, DWORD protection, PDWORD old) {
  MEMORY_BASIC_INFORMATION a, b;
  BOOL refuse = FALSE;
  if (g_protect_rule == PROTECT_REFUSE_RUNS) refuse = bytes > PAGE;
  if (g_protect_rule == PROTECT_ONE_ALLOCATION && bytes)
    refuse = VirtualQuery(at, &a, sizeof a) && VirtualQuery((PUCHAR)at + bytes - 1, &b, sizeof b) && a.AllocationBase != b.AllocationBase;
  if (refuse) {
    g_protect_refused++;
    SetLastError(ERROR_INVALID_ADDRESS);
    return FALSE;
  }
  return g_protect_real(at, bytes, protection, old);
}

static void **import_slot(HMODULE m, const char *name) {
  PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((PUCHAR)m + ((PIMAGE_DOS_HEADER)m)->e_lfanew);
  PIMAGE_IMPORT_DESCRIPTOR desc = (PIMAGE_IMPORT_DESCRIPTOR)((PUCHAR)m + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
  for (; desc->Name; desc++) {
    PIMAGE_THUNK_DATA names = (PIMAGE_THUNK_DATA)((PUCHAR)m + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
    PIMAGE_THUNK_DATA iat = (PIMAGE_THUNK_DATA)((PUCHAR)m + desc->FirstThunk);
    for (; names->u1.AddressOfData; names++, iat++) {
      if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
      if (strcmp((const char *)((PIMAGE_IMPORT_BY_NAME)((PUCHAR)m + names->u1.AddressOfData))->Name, name) == 0) return (void **)&iat->u1.Function;
    }
  }
  return NULL;
}

static HANDLE temp_file_with(const UCHAR *bytes, DWORD size, char *name) {
  char dir[MAX_PATH];
  DWORD wrote = 0;
  HANDLE fh;
  GetTempPathA(sizeof dir, dir);
  GetTempFileNameA(dir, "xmo", 0, name);
  fh = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (fh != INVALID_HANDLE_VALUE && (!WriteFile(fh, bytes, size, &wrote, NULL) || wrote != size)) {
    CloseHandle(fh);
    DeleteFileA(name);
    return INVALID_HANDLE_VALUE;
  }
  return fh;
}

static BOOL set_import(void **slot, void *to) {
  DWORD old = 0;
  if (!slot || !VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return FALSE;
  *slot = to;
  return VirtualProtect(slot, sizeof *slot, old, &old);
}

int main(int argc, char **argv) {
  if (argc > 1 && strncmp(argv[1], "--budget-", 9) == 0) return budget_child(argv[1]);
  const char *dll = argc > 1 ? argv[1] : "xmem.dll";
  HMODULE m = LoadLibraryA(dll);
  FN_VirtualAlloc va; FN_AllocatePhysicalPages app; FN_MapPhysicalPages mpp; FN_MapScatter mps; FN_FreePhysicalPages fpp; FN_Resolve rs;
  FN_WindowOf wof; FN_WindowAt wat; FN_WindowCount wcount; FN_WindowAdopt wadopt; FN_AdoptedCount acount; FN_PageOfAddress poa;
  FN_AdoptStats astats; FN_Release wrelease; FN_ReleaseWatch wwatch;
  PUCHAR res = NULL, res2 = NULL;
  ULONG_PTR pfn[300], n, i;
  WIN w;
  STATS s;
  char mode[16];
  DWORD modelen = GetEnvironmentVariableA("XMEM_KIT_ALIAS", mode, sizeof mode);
  int mirror_mode = modelen > 0 && modelen < sizeof mode && (lstrcmpiA(mode, "mirror") == 0 || lstrcmpiA(mode, "eager") == 0 || lstrcmpiA(mode, "adaptive") == 0);
  int adaptive_mode = modelen > 0 && modelen < sizeof mode && lstrcmpiA(mode, "adaptive") == 0;
  int rc = 1;
  REQUIRE(m != NULL, "LoadLibrary xmem.dll");
  va = (FN_VirtualAlloc)(void (*)(void))GetProcAddress(m, "XMemVirtualAlloc");
  app = (FN_AllocatePhysicalPages)(void (*)(void))GetProcAddress(m, "XMemAllocatePhysicalPages");
  mpp = (FN_MapPhysicalPages)(void (*)(void))GetProcAddress(m, "XMemMapPhysicalPages");
  mps = (FN_MapScatter)(void (*)(void))GetProcAddress(m, "XMemMapPhysicalPagesScatter");
  fpp = (FN_FreePhysicalPages)(void (*)(void))GetProcAddress(m, "XMemFreePhysicalPages");
  rs = (FN_Resolve)(void (*)(void))GetProcAddress(m, "xmem_kit_resolve");
  wof = (FN_WindowOf)(void (*)(void))GetProcAddress(m, "xmem_kit_window_of");
  wat = (FN_WindowAt)(void (*)(void))GetProcAddress(m, "xmem_kit_window_at");
  wcount = (FN_WindowCount)(void (*)(void))GetProcAddress(m, "xmem_kit_window_count");
  wadopt = (FN_WindowAdopt)(void (*)(void))GetProcAddress(m, "xmem_kit_window_adopt");
  acount = (FN_AdoptedCount)(void (*)(void))GetProcAddress(m, "xmem_kit_window_adopted_count");
  astats = (FN_AdoptStats)(void (*)(void))GetProcAddress(m, "xmem_kit_window_adopt_stats");
  wrelease = (FN_Release)(void (*)(void))GetProcAddress(m, "xmem_kit_window_release");
  wwatch = (FN_ReleaseWatch)(void (*)(void))GetProcAddress(m, "xmem_kit_window_release_watch");
  poa = (FN_PageOfAddress)(void (*)(void))GetProcAddress(m, "xmem_kit_page_of_address");
  REQUIRE(va && app && mpp && mps && fpp && rs && wof && wat && wcount && wadopt && acount && astats && wrelease && wwatch && poa, "all exports resolve");
  CHECK(wcount() == 0 && !wat(0, &w), "no active window before anything is mapped");
  CHECK(wof(0, &w) == FALSE, "window_of is FALSE before mapping");
  { PVOID ab = (PVOID)(ULONG_PTR)0; SIZE_T as = 0; FN_ArenaBase fb = (FN_ArenaBase)(void (*)(void))GetProcAddress(m, "xmem_kit_arena_base"); FN_ArenaSize fs = (FN_ArenaSize)(void (*)(void))GetProcAddress(m, "xmem_kit_arena_size");
    ab = fb(); as = fs();
    CHECK(ab && as >= 64ULL << 20 && (ULONG_PTR)ab < 0x100000000ULL && state_of(ab) == MEM_RESERVE, "arena_base/size report the low reserve (range) even before any window is committed"); }
  res = (PUCHAR)va(NULL, 64 * PAGE, 0x42000, XMEM_32BIT, 0x1);
  printf("     reservation=0x%p (below 4 GiB: %d)\n", res, res && (ULONG_PTR)res < 0x100000000ULL);
  CHECK(res && state_of(res) == MEM_RESERVE, "32-bit placeholder reservation 64 pages -> real placeholder (PAGE_NOACCESS)");
  CHECK((ULONG_PTR)res < 0x100000000ULL, "  and it landed below 4 GiB");
  CHECK(va(res + 32 * PAGE, 32 * PAGE, 0x20406000, 0x27, 0x4) == res + 32 * PAGE, "MEM_REPLACE_PLACEHOLDER on the second half (game pattern 0x27)");
  n = 64; CHECK(app(0, &n, pfn) && n == 64, "AllocatePhysicalPages 64");
  { int aligned = 1, distinct = 1; ULONG_PTR j;
    for (j = 0; j < n; j++) if ((pfn[j] % PFN_STEP) != 0) aligned = 0;
    for (j = 1; j < n; j++) if ((pfn[j] / PFN_STEP) == (pfn[j - 1] / PFN_STEP)) distinct = 0;
    CHECK(aligned, "allocated pfn tokens are multiples of 16 (the title stores pfn>>4 in 21 bits)");
    CHECK(distinct, "  and pfn>>4 is unique per page, so that 21-bit field round-trips"); }
  CHECK(!wof((UINT64)(ULONG_PTR)res, &w) && wcount() == 0, "window_of is FALSE while the reservation is still a placeholder");
  CHECK(mpp(res + 32 * PAGE, 32, pfn + 32) == res + 32 * PAGE, "map 32 pages into the second half (any pfn to any VA)");
  CHECK(state_of(res + 32 * PAGE) == MEM_COMMIT, "  the VA is committed now");
  CHECK(wof((UINT64)(ULONG_PTR)res + 32 * PAGE, &w) && wcount() == 1, "window_of is TRUE after the first map");
  CHECK(w.Base <= (UINT64)(ULONG_PTR)res && (UINT64)(ULONG_PTR)res + 64 * PAGE <= w.Base + w.Size, "  window covers the reservation");
  CHECK(w.Size <= 4294967292ULL && one_region((PVOID)(ULONG_PTR)w.Base, (SIZE_T)w.Size), "  window: Base == AllocationBase, one MEM_COMMIT PAGE_READWRITE region, <= maxMemoryAllocationSize");
  CHECK(wat(0, &w) && w.Index == 0, "window_at(0)");
  res[32 * PAGE + 7] = 0x5A;
  CHECK(rs((ULONG_PTR)pfn[32]) == res + 32 * PAGE, "resolve(pfn) == the VA it is mapped to (token, not identity)");
  CHECK(poa(res + 32 * PAGE) == pfn[32] && rs((ULONG_PTR)poa(res + 32 * PAGE)) == res + 32 * PAGE, "page_of_address(va) == the token mapped at that slot, and resolve takes it back");
  CHECK(mpp(res + 32 * PAGE, 1, NULL) == res + 32 * PAGE, "unmap page 32");
  CHECK(state_of(res + 32 * PAGE) == MEM_COMMIT, "  VA stays committed (window is one region)");
  { ULONG_PTR one[1]; one[0] = pfn[32];
    CHECK(mpp(res + 32 * PAGE, 1, one) == res + 32 * PAGE && res[32 * PAGE + 7] == 0x5A, "remap page 32: content followed the pfn through unmap/remap"); }
  CHECK(mpp(res, 32, pfn) == res, "map 32 pages into the first half");
  CHECK(rs((ULONG_PTR)pfn[0]) == res, "resolve(pfn[0]) == first half");
  res2 = (PUCHAR)va(NULL, 16 * PAGE, 0x42000, XMEM_32BIT, 0x1);
  CHECK(res2 && (ULONG_PTR)res2 < 0x100000000ULL, "second 32-bit reservation");
  CHECK(va(res2, 16 * PAGE, 0x20406000, 0x27, 0x4) == res2, "  replace placeholder (0x27)");
  if (!mirror_mode) {
    CHECK(mpp(res2, 1, pfn) == NULL && GetLastError() == ERROR_NOT_SUPPORTED, "mapping a pfn that is already mapped elsewhere -> NULL ERROR_NOT_SUPPORTED (real alias refused)");
  } else {
    FN_Flush flush = (FN_Flush)(void (*)(void))GetProcAddress(m, "xmem_kit_alias_flush");
    STATS st;
    ULONG_PTR k;
    int same = 1;
    CHECK(flush != NULL, "mirror: xmem_kit_alias_flush resolves");
    for (k = 0; k < PAGE; k++) res[k] = (UCHAR)(k * 7 + 3);
    CHECK(mpp(res2, 1, pfn) == res2, "mirror: second VA of an already mapped pfn accepted");
    CHECK(poa(res2) == pfn[0] && rs((ULONG_PTR)poa(res2)) == res && res != res2, "mirror: the alias slot reports the token, resolve returns the canonical VA");
    for (k = 0; k < PAGE; k++) if (res2[k] != res[k]) { same = 0; break; }
    CHECK(same, "mirror: page read after lazy fill equals the canonical source, 65536 bytes");
    ((FN_Stats)(void (*)(void))GetProcAddress(m, "xmem_kit_stats"))(&st);
    printf("     alias arms=%llu lazy faults=%llu\n", (unsigned long long)st.AliasLazyArms, (unsigned long long)st.AliasLazyFaults);
    res2[11] = (UCHAR)~res2[11];
    CHECK(flush() >= 1 && res[11] == res2[11], "mirror: flush writes a dirty mirror page back to the canonical page");
    {
      static UCHAR file_bytes[2 * 65536];
      char dir[MAX_PATH], name[MAX_PATH];
      HANDLE fh;
      DWORD wrote = 0, got = 0, err;
      OVERLAPPED at;
      BOOL ok;
      for (k = 0; k < sizeof file_bytes; k++) file_bytes[k] = (UCHAR)(k * 13 + 1);
      GetTempPathA(sizeof dir, dir);
      GetTempFileNameA(dir, "xmr", 0, name);
      fh = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      CHECK(fh != INVALID_HANDLE_VALUE && WriteFile(fh, file_bytes, sizeof file_bytes, &wrote, NULL) && wrote == sizeof file_bytes, "mirror read: temp file written");
      CHECK(mpp(res2 + PAGE, 2, pfn + 1) == res2 + PAGE, "mirror read: map two untouched mirror pages of mapped pfns");
      ZeroMemory(&at, sizeof at);
      ok = ReadFile(fh, res2 + PAGE, sizeof file_bytes, &got, &at);
      err = ok ? 0 : GetLastError();
      printf("     ReadFile into mirror pages -> %d got=%lu error=%lu\n", ok, (unsigned long)got, (unsigned long)err);
      CHECK(ok && got == sizeof file_bytes && memcmp(res2 + PAGE, file_bytes, sizeof file_bytes) == 0, "mirror read: ReadFile into mirror pages lands the file bytes");
      CHECK(flush() >= 2 && memcmp(res + PAGE, file_bytes, sizeof file_bytes) == 0, "mirror read: flush carries the read bytes to the canonical pages");
      CloseHandle(fh);
      DeleteFileA(name);
      CHECK(mpp(res2 + PAGE, 2, NULL) == res2 + PAGE, "mirror read: unmap the mirror pages");
    }
    {
      static UCHAR tail_bytes[2 * 65536 + 100];
      char dir[MAX_PATH], name[MAX_PATH];
      HANDLE fh, ah, ev;
      DWORD wrote = 0, got = 0;
      OVERLAPPED at;
      BOOL ok;
      int tail_ok = 1;
      for (k = 0; k < sizeof tail_bytes; k++) tail_bytes[k] = (UCHAR)(k * 7 + 5);
      for (k = PAGE; k < 4 * PAGE; k++) res[k] = 0x6b;
      GetTempPathA(sizeof dir, dir);
      GetTempFileNameA(dir, "xmt", 0, name);
      fh = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      CHECK(fh != INVALID_HANDLE_VALUE && WriteFile(fh, tail_bytes, sizeof tail_bytes, &wrote, NULL) && wrote == sizeof tail_bytes, "mirror short read: file of two pages and 100 bytes written");
      CHECK(mpp(res2 + PAGE, 3, pfn + 1) == res2 + PAGE, "mirror short read: map three untouched mirror pages");
      ZeroMemory(&at, sizeof at);
      ok = ReadFile(fh, res2 + PAGE, (DWORD)(3 * PAGE), &got, &at);
      printf("     ReadFile of three pages past the end of a shorter file -> %d got=%lu\n", ok, (unsigned long)got);
      CHECK(ok && got == sizeof tail_bytes && memcmp(res2 + PAGE, tail_bytes, sizeof tail_bytes) == 0, "mirror short read: the file bytes land");
      for (k = sizeof tail_bytes; k < 3 * PAGE; k++) if (res2[PAGE + k] != 0x6b) { tail_ok = 0; break; }
      CHECK(tail_ok, "mirror short read: the unread rest of the last page keeps the canonical bytes");
      CHECK(mpp(res2 + PAGE, 3, NULL) == res2 + PAGE, "mirror short read: unmap");
      CloseHandle(fh);
      ah = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
      ev = CreateEventA(NULL, TRUE, FALSE, NULL);
      CHECK(ah != INVALID_HANDLE_VALUE && ev != NULL, "mirror async read: overlapped handle opened");
      CHECK(mpp(res2 + PAGE, 3, pfn + 1) == res2 + PAGE, "mirror async read: map three untouched mirror pages");
      ZeroMemory(&at, sizeof at);
      at.hEvent = ev;
      got = 0;
      ok = ReadFile(ah, res2 + PAGE, (DWORD)(3 * PAGE), NULL, &at);
      if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(ah, &at, &got, TRUE);
      else if (ok) GetOverlappedResult(ah, &at, &got, FALSE);
      printf("     overlapped ReadFile into mirror pages -> %d got=%lu\n", ok, (unsigned long)got);
      tail_ok = 1;
      for (k = sizeof tail_bytes; k < 3 * PAGE; k++) if (res2[PAGE + k] != 0x6b) { tail_ok = 0; break; }
      CHECK(ok && got == sizeof tail_bytes && memcmp(res2 + PAGE, tail_bytes, sizeof tail_bytes) == 0 && tail_ok, "mirror async read: the file bytes land and the rest keeps the canonical bytes");
      CHECK(mpp(res2 + PAGE, 3, NULL) == res2 + PAGE, "mirror async read: unmap");
      CloseHandle(ah);
      CloseHandle(ev);
      DeleteFileA(name);
    }
    {
      static UCHAR open_bytes[2 * 65536];
      char name[MAX_PATH];
      HANDLE fh;
      DWORD got = 0, err = 0;
      OVERLAPPED at;
      BOOL ok;
      int head_ok = 1;
      void **protect = import_slot(m, "VirtualProtect");
      for (k = 0; k < sizeof open_bytes; k++) open_bytes[k] = (UCHAR)(k * 3 + 1);
      for (k = PAGE; k < 4 * PAGE; k++) res[k] = 0x6b;
      fh = temp_file_with(open_bytes, sizeof open_bytes, name);
      CHECK(fh != INVALID_HANDLE_VALUE, "mirror open refused: temp file written");
      CHECK(protect != NULL, "mirror open refused: xmem.dll imports VirtualProtect");
      g_protect_real = (FN_Protect)*protect;
      CHECK(set_import(protect, (void *)protect_with_rule), "mirror open refused: VirtualProtect rule installed");
      CHECK(mpp(res2 + PAGE, 3, pfn + 1) == res2 + PAGE, "mirror open refused: map three untouched mirror pages");
      g_protect_rule = PROTECT_REFUSE_RUNS;
      g_protect_refused = 0;
      ZeroMemory(&at, sizeof at);
      ok = ReadFile(fh, res2 + PAGE + 100, sizeof open_bytes, &got, &at);
      err = ok ? 0 : GetLastError();
      g_protect_rule = 0;
      printf("     ReadFile with the run open refused -> %d error=%lu refused=%lu\n", ok, (unsigned long)err, (unsigned long)g_protect_refused);
      CHECK(!ok && g_protect_refused >= 1, "mirror open refused: the refused run fails the read");
      ZeroMemory(&at, sizeof at);
      got = 0;
      ok = ReadFile(fh, res2 + PAGE + 100, sizeof open_bytes, &got, &at);
      err = ok ? 0 : GetLastError();
      printf("     ReadFile after the refused run -> %d got=%lu error=%lu\n", ok, (unsigned long)got, (unsigned long)err);
      for (k = 0; k < 100; k++) if (res2[PAGE + k] != 0x6b) head_ok = 0;
      CHECK(ok && got == sizeof open_bytes && memcmp(res2 + PAGE + 100, open_bytes, sizeof open_bytes) == 0 && head_ok, "mirror open refused: the next read opens the pages again and lands");
      CHECK(mpp(res2 + PAGE, 3, NULL) == res2 + PAGE, "mirror open refused: unmap");
      CHECK(set_import(protect, (void *)g_protect_real), "mirror open refused: VirtualProtect rule removed");
      CloseHandle(fh);
      DeleteFileA(name);
    }
    CHECK(mpp(res2, 1, NULL) == res2, "mirror: unmap the second VA");
  }
  { PVOID sva[1]; ULONG_PTR sp[1]; sva[0] = res + 5 * PAGE; sp[0] = 0;
    CHECK(mps(sva, 1, sp), "scatter entry 0 = unmap page 5");
    CHECK(rs((ULONG_PTR)pfn[5]) != res + 5 * PAGE, "  page 5 pfn is unmapped now");
    sp[0] = pfn[5]; CHECK(mps(sva, 1, sp) && rs((ULONG_PTR)pfn[5]) == res + 5 * PAGE, "  scatter remap page 5"); }
  CHECK(!fpp(64, pfn) && GetLastError() == ERROR_BUSY, "free while mapped -> FALSE ERROR_BUSY");
  CHECK(mpp(res, 32, NULL) == res && mpp(res + 32 * PAGE, 32, NULL) == res + 32 * PAGE, "unmap all");
  CHECK(fpp(64, pfn), "free after unmap -> TRUE");
  CHECK(wcount() == 1 && wof((UINT64)(ULONG_PTR)res, &w), "window stays active (committed) after unmapping");
  if (mirror_mode) {
    static UCHAR open_bytes[2 * 65536];
    char name[MAX_PATH];
    HANDLE fh;
    DWORD got = 0, err = 0;
    OVERLAPPED at;
    BOOL ok;
    void **protect = import_slot(m, "VirtualProtect");
    SIZE_T span = (SIZE_T)(4096ULL << 20) + 2 * PAGE;
    ULONG_PTR ep[2], n2 = 2, k;
    PUCHAR canon, big, edge;
    WIN wb;
    for (k = 0; k < sizeof open_bytes; k++) open_bytes[k] = (UCHAR)(k * 5 + 3);
    fh = temp_file_with(open_bytes, sizeof open_bytes, name);
    CHECK(fh != INVALID_HANDLE_VALUE, "mirror window edge: temp file written");
    CHECK(app(0, &n2, ep) && n2 == 2, "mirror window edge: allocate two pages");
    canon = (PUCHAR)va(NULL, 2 * PAGE, 0x42000, XMEM_32BIT, 0x1);
    CHECK(canon && va(canon, 2 * PAGE, 0x20406000, 0x24, 0x4) == canon && mpp(canon, 2, ep) == canon, "mirror window edge: map the canonical pages");
    memset(canon, 0x6b, (size_t)(2 * PAGE));
    CHECK(protect != NULL, "mirror window edge: xmem.dll imports VirtualProtect");
    g_protect_real = (FN_Protect)*protect;
    CHECK(set_import(protect, (void *)protect_with_rule), "mirror window edge: VirtualProtect rule installed");
    big = (PUCHAR)va(NULL, span, 0x42000, 0, 0x1);
    CHECK(big && va(big, span, 0x20406000, 0x20, 0x4) == big, "mirror window edge: reservation larger than one window");
    CHECK(mpp(big, 1, ep) == big && wof((UINT64)(ULONG_PTR)big, &wb), "mirror window edge: the first window resolves");
    CHECK(mpp(big, 1, NULL) == big, "mirror window edge: unmap the probe page");
    edge = (PUCHAR)(ULONG_PTR)(wb.Base + wb.Size);
    CHECK(edge - PAGE >= big && edge + PAGE <= big + span, "mirror window edge: a window boundary lies inside the reservation");
    CHECK(mpp(edge - PAGE, 2, ep) == edge - PAGE, "mirror window edge: map two untouched mirror pages across the boundary");
    g_protect_rule = PROTECT_ONE_ALLOCATION;
    g_protect_refused = 0;
    ZeroMemory(&at, sizeof at);
    got = 0;
    ok = ReadFile(fh, edge - PAGE, sizeof open_bytes, &got, &at);
    err = ok ? 0 : GetLastError();
    g_protect_rule = 0;
    printf("     ReadFile across a window boundary -> %d got=%lu error=%lu refused=%lu\n", ok, (unsigned long)got, (unsigned long)err, (unsigned long)g_protect_refused);
    CHECK(ok && got == sizeof open_bytes && memcmp(edge - PAGE, open_bytes, sizeof open_bytes) == 0 && g_protect_refused == 0, "mirror window edge: every VirtualProtect stays in one allocation and the read lands");
    CHECK(mpp(edge - PAGE, 2, NULL) == edge - PAGE, "mirror window edge: unmap");
    CHECK(set_import(protect, (void *)g_protect_real), "mirror window edge: VirtualProtect rule removed");
    CHECK(mpp(canon, 2, NULL) == canon && fpp(2, ep), "mirror window edge: unmap and free the canonical pages");
    CloseHandle(fh);
    DeleteFileA(name);
  }
  {
    FN_AllocDefault kad = (FN_AllocDefault)(void (*)(void))GetProcAddress(m, "XMemAllocDefault");
    FN_FreeDefault kfd = (FN_FreeDefault)(void (*)(void))GetProcAddress(m, "XMemFreeDefault");
    FN_IsPhysical ip = (FN_IsPhysical)(void (*)(void))GetProcAddress(m, "xmem_kit_is_physical_address");
    PUCHAR pb, pl;
    ULONG_PTR k;
    int same = 1;
    CHECK(kad != NULL && kfd != NULL && ip != NULL, "physical: default allocator exports resolve");
    pb = (PUCHAR)kad(0x60000, 0xF0814000ULL);
    CHECK(pb != NULL && ((ULONG_PTR)pb & (PAGE - 1)) == 0, "physical: 384 KiB Audio block is served, 64 KiB aligned");
    pb[0] = 0xA5;
    pb[0x5FFFF] = 0x5A;
    CHECK(pb[0] == 0xA5 && pb[0x5FFFF] == 0x5A, "physical: the block reads back at both ends");
    CHECK(ip(pb), "physical: the block is an arena physical address");
    pl = (PUCHAR)kad(0xA00000, 0xF0814000ULL);
    CHECK(pl != NULL && ((ULONG_PTR)pl & (PAGE - 1)) == 0, "physical: 10 MiB Audio block is served");
    for (k = 0; k < 160; k++) pl[k * PAGE] = (UCHAR)(k + 1);
    for (k = 0; k < 160; k++) if (pl[k * PAGE] != (UCHAR)(k + 1)) same = 0;
    CHECK(same, "physical: every page of the 10 MiB block reads back");
    kfd(pl, 0xF0814000ULL);
    pl = (PUCHAR)kad(0xA00000, 0xF0814000ULL);
    CHECK(pl != NULL, "physical: the freed 10 MiB block is reusable at once");
    same = 1;
    for (k = 0; k < 160; k++) if (pl[k * PAGE] != 0) same = 0;
    CHECK(same, "physical: the reused block reads zeroes, not the previous bytes");
    kfd(pl, 0xF0814000ULL);
    kfd(pb, 0xF0814000ULL);
    CHECK(kad(0x1000000000ULL, 0xF0814000ULL) == NULL, "physical: a block beyond the arena is refused with NULL");
    {
      ULONG_PTR cap = 600000, got = 0, n;
      ULONG_PTR *pool = (ULONG_PTR *)malloc(cap * sizeof *pool);
      CHECK(pool != NULL, "physical: pool array for the exhaustion run");
      while (got + 32 <= cap) {
        n = (cap - got) & ~(ULONG_PTR)31;
        if (!app(0x20000000ULL, &n, pool + got) || n == 0) break;
        got += n;
      }
      while (got < cap) {
        n = cap - got;
        if (!app(0, &n, pool + got) || n == 0) break;
        got += n;
      }
      printf("     pool exhausted with %llu pages taken\n", (unsigned long long)got);
      CHECK(got > 0, "physical: pool pages taken for exhaustion");
      pb = (PUCHAR)kad(0x60000, 0xF0814000ULL);
      CHECK(pb == NULL, "physical: allocation with the page pool exhausted returns NULL");
      CHECK(fpp(got, pool), "physical: exhausted pool freed");
      pb = (PUCHAR)kad(0x60000, 0xF0814000ULL);
      CHECK(pb != NULL, "physical: the same block succeeds once the pool is freed");
      if (pb) kfd(pb, 0xF0814000ULL);
      free(pool);
    }
  }
  {
    ULONG_PTR big[65536], nb = 32753, nb2 = 44113, big2[65536];
    PUCHAR r196, piece;
    STATS st;
    printf("--- game replay: alloc without reservation, then GPU heap 196 MiB, then map ---\n");
    RtlZeroMemory(big, sizeof big); RtlZeroMemory(big2, sizeof big2);
    CHECK(app(0, &nb, big), "alloc 32753 pages with no reservation (partial allowed)");
    ((FN_Stats)(void (*)(void))GetProcAddress(m, "xmem_kit_stats"))(&st);
    printf("     got=%llu first=%llu last=%llu\n", (unsigned long long)nb, (unsigned long long)big[0], (unsigned long long)big[nb - 1]);
    r196 = (PUCHAR)va(NULL, 196 * 1024 * 1024, 0x42000, 0x7, 0x1);
    CHECK(r196 && (ULONG_PTR)r196 < 0x100000000ULL, "GPU heap reservation 196 MiB below 4 GiB");
    piece = r196 + 20 * 1024 * 1024;
    CHECK(va(piece, 47 * 1024 * 1024, 0x20406000, 0x27, 0x4) == piece, "REPLACE 0x27 on a 47 MiB piece");
    CHECK(app(0, &nb2, big2), "alloc 44113 pages");
    printf("     got=%llu first=%llu last=%llu\n", (unsigned long long)nb2, (unsigned long long)big2[0], (unsigned long long)big2[nb2 - 1]);
    CHECK(mpp(piece, 752, big2) == piece, "map 752 of them into the piece (pfn from anywhere -> VA in the low window)");
    CHECK(wof((UINT64)(ULONG_PTR)piece, &w), "window_of(piece) TRUE");
    piece[7] = 0x77;
    CHECK(rs((ULONG_PTR)big2[0]) == piece, "resolve(pfn) == piece");
    CHECK(mpp(piece, 752, NULL) == piece && fpp(nb2, big2) && fpp(nb, big), "unmap + free all");
  }
  { char rb[32]; DWORD rn = GetEnvironmentVariableA("XMEM_KIT_BENCH_READ_PAGES", rb, sizeof rb);
    if (rn > 0 && rn < sizeof rb && mirror_mode && !adaptive_mode) {
      ULONG_PTR np = (ULONG_PTR)strtoul(rb, NULL, 10), got = np, *bp, k;
      SIZE_T bytes = (SIZE_T)np * (SIZE_T)PAGE;
      PUCHAR A, B, plain, cold, src;
      LARGE_INTEGER f, t0, t1, t2, t3, t4, t5, t6, t7;
      char dir[MAX_PATH], name[MAX_PATH];
      HANDLE fh;
      DWORD done = 0;
      OVERLAPPED at;
      BOOL ok_a, ok_c, ok_b;
      FN_Flush flush = (FN_Flush)(void (*)(void))GetProcAddress(m, "xmem_kit_alias_flush");
      QueryPerformanceFrequency(&f);
      bp = (ULONG_PTR *)malloc((size_t)np * sizeof bp[0]);
      plain = (PUCHAR)VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      src = (PUCHAR)VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      cold = (PUCHAR)VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      REQUIRE(bp && plain && cold && src && np > 0, "read bench: buffers");
      for (k = 0; k < bytes; k += 4096) src[k] = (UCHAR)(k >> 12), src[k + 7] = 0x3c;
      GetTempPathA(sizeof dir, dir);
      GetTempFileNameA(dir, "xmb", 0, name);
      fh = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      REQUIRE(fh != INVALID_HANDLE_VALUE && WriteFile(fh, src, (DWORD)bytes, &done, NULL) && done == bytes, "read bench: file written");
      CHECK(app(0, &got, bp) && got == np, "read bench: allocate the page pool");
      A = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
      CHECK(A && va(A, np * PAGE, 0x20406000, 0x24, 0x4) == A && mpp(A, np, bp) == A, "read bench: canonical pages mapped");
      for (k = 0; k < np; k++) memset(A + k * PAGE, 0x11, (size_t)PAGE);
      B = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
      CHECK(B && va(B, np * PAGE, 0x20406000, 0x24, 0x4) == B && mpp(B, np, bp) == B, "read bench: mirror pages mapped, untouched");
      ZeroMemory(&at, sizeof at);
      ReadFile(fh, plain, (DWORD)bytes, &done, &at);
      ZeroMemory(&at, sizeof at);
      QueryPerformanceCounter(&t0);
      ok_a = ReadFile(fh, plain, (DWORD)bytes, &done, &at) && done == bytes;
      QueryPerformanceCounter(&t1);
      ZeroMemory(&at, sizeof at);
      QueryPerformanceCounter(&t6);
      ok_a = ok_a && ReadFile(fh, cold, (DWORD)bytes, &done, &at) && done == bytes;
      QueryPerformanceCounter(&t7);
      ZeroMemory(&at, sizeof at);
      QueryPerformanceCounter(&t2);
      ok_c = ReadFile(fh, B, (DWORD)bytes, &done, &at) && done == bytes;
      QueryPerformanceCounter(&t3);
      ZeroMemory(&at, sizeof at);
      QueryPerformanceCounter(&t4);
      ok_b = ReadFile(fh, B, (DWORD)bytes, &done, &at) && done == bytes;
      QueryPerformanceCounter(&t5);
      printf("BENCH_READ plain_first_touch_ms=%.2f (%.0f MB/s)\n", ms(t6, t7, &f), bytes / 1048576.0 / (ms(t6, t7, &f) / 1000.0));
      printf("BENCH_READ pages=%llu bytes=%llu plain_ms=%.2f (%.0f MB/s) mirror_untouched_ms=%.2f (%.0f MB/s) mirror_open_ms=%.2f (%.0f MB/s)\n",
             (unsigned long long)np, (unsigned long long)bytes,
             ms(t0, t1, &f), bytes / 1048576.0 / (ms(t0, t1, &f) / 1000.0),
             ms(t2, t3, &f), bytes / 1048576.0 / (ms(t2, t3, &f) / 1000.0),
             ms(t4, t5, &f), bytes / 1048576.0 / (ms(t4, t5, &f) / 1000.0));
      CHECK(ok_a && ok_c && ok_b, "read bench: all three reads complete");
      CHECK(memcmp(B, src, bytes) == 0, "read bench: mirror pages hold the file bytes");
      CHECK(flush() >= np && memcmp(A, src, bytes) == 0, "read bench: flush carries them to the canonical pages");
      CloseHandle(fh);
      DeleteFileA(name);
      CHECK(mpp(B, np, NULL) == B && mpp(A, np, NULL) == A && fpp(np, bp), "read bench: unmap and free");
      VirtualFree(plain, 0, MEM_RELEASE);
      VirtualFree(cold, 0, MEM_RELEASE);
      VirtualFree(src, 0, MEM_RELEASE);
      free(bp);
    }
  }
  { char bb[32]; DWORD bn = GetEnvironmentVariableA("XMEM_KIT_BENCH_PAGES", bb, sizeof bb);
    if (bn > 0 && bn < sizeof bb && mirror_mode && !adaptive_mode) {
      ULONG_PTR np = (ULONG_PTR)strtoul(bb, NULL, 10), got = np, *bp, k;
      PUCHAR A, B;
      LARGE_INTEGER f, t0, t1, t2, t3, t4, t5;
      UINT64 cb0, cb1, cb2;
      STATS s0, s1, s2;
      FN_Stats fst = (FN_Stats)(void (*)(void))GetProcAddress(m, "xmem_kit_stats");
      FN_Flush flush = (FN_Flush)(void (*)(void))GetProcAddress(m, "xmem_kit_alias_flush");
      FN_CopyBytes cbytes = (FN_CopyBytes)(void (*)(void))GetProcAddress(m, "xmem_kit_copy_bytes");
      ULONG_PTR mismatch = 0, written = 0;
      volatile UCHAR sink = 0;
      QueryPerformanceFrequency(&f);
      bp = (ULONG_PTR *)malloc((size_t)np * sizeof bp[0]);
      REQUIRE(bp != NULL && np > 0, "bench: pfn array");
      CHECK(app(0, &got, bp) && got == np, "bench: allocate the page pool");
      A = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
      CHECK(A && (ULONG_PTR)A < 0x100000000ULL, "bench: canonical reservation");
      CHECK(va(A, np * PAGE, 0x20406000, 0x24, 0x4) == A, "bench: canonical span is mappable");
      QueryPerformanceCounter(&t0);
      CHECK(mpp(A, np, bp) == A, "bench: map canonical pages");
      QueryPerformanceCounter(&t1);
      for (k = 0; k < np; k++) memset(A + k * PAGE, (int)(k & 0xff), (size_t)PAGE);
      B = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
      CHECK(B && (ULONG_PTR)B < 0x100000000ULL, "bench: mirror reservation");
      CHECK(va(B, np * PAGE, 0x20406000, 0x24, 0x4) == B, "bench: mirror span is mappable");
      fst(&s0); cbytes(&cb0);
      QueryPerformanceCounter(&t2);
      CHECK(mpp(B, np, bp) == B, "bench: map the second VA (mirror)");
      QueryPerformanceCounter(&t3);
      fst(&s1); cbytes(&cb1);
      QueryPerformanceCounter(&t4);
      for (k = 0; k < np; k++) sink = (UCHAR)(sink ^ B[k * PAGE]);
      QueryPerformanceCounter(&t5);
      fst(&s2); cbytes(&cb2);
      for (k = 0; k < np; k++) if (memcmp(A + k * PAGE, B + k * PAGE, (size_t)PAGE) != 0) mismatch++;
      printf("BENCH pages=%llu canonical_map_ms=%.2f mirror_map_ms=%.2f touch_ms=%.2f\n",
             (unsigned long long)np, ms(t0, t1, &f), ms(t2, t3, &f), ms(t4, t5, &f));
      printf("BENCH copy_bytes_at_map=%llu copy_bytes_after_touch=%llu\n",
             (unsigned long long)(cb1 - cb0), (unsigned long long)(cb2 - cb0));
      printf("BENCH lazy_arms=%llu lazy_faults=%llu faults_per_page=%.3f\n",
             (unsigned long long)(s2.AliasLazyArms - s0.AliasLazyArms),
             (unsigned long long)(s2.AliasLazyFaults - s0.AliasLazyFaults),
             (double)(s2.AliasLazyFaults - s0.AliasLazyFaults) / (double)np);
      CHECK(mismatch == 0, "bench: every page read back equals its canonical source");
      for (k = 0; k < 40 && k < np; k++) B[k * PAGE + 5] = (UCHAR)(B[k * PAGE + 5] ^ 0x5a);
      written = flush();
      mismatch = 0;
      for (k = 0; k < 40 && k < np; k++) if (A[k * PAGE + 5] != B[k * PAGE + 5]) mismatch++;
      printf("BENCH flush_pages=%llu flushed_mismatch=%llu\n", (unsigned long long)written, (unsigned long long)mismatch);
      CHECK(written == (40 < np ? 40 : np) && mismatch == 0, "bench: flush publishes all 40 dirty mirror pages");
      CHECK(mpp(B, np, NULL) == B, "bench: unmap the mirror");
      {
        PUCHAR C = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
        UINT64 cb3, cb4;
        STATS s3, s4;
        LARGE_INTEGER t6, t7, t8;
        CHECK(C && (ULONG_PTR)C < 0x100000000ULL && va(C, np * PAGE, 0x20406000, 0x24, 0x4) == C, "bench: 40-page mirror reservation");
        fst(&s3); cbytes(&cb3);
        QueryPerformanceCounter(&t6);
        CHECK(mpp(C, np, bp) == C, "bench: map the 40-page case");
        QueryPerformanceCounter(&t7);
        for (k = 0; k < 40; k++) sink = (UCHAR)(sink ^ C[k * PAGE]);
        QueryPerformanceCounter(&t8);
        fst(&s4); cbytes(&cb4);
        printf("BENCH40 pages=6720 touched=40 mirror_map_ms=%.2f touch40_ms=%.2f copy_bytes=%llu lazy_faults=%llu\n",
               ms(t6, t7, &f), ms(t7, t8, &f), (unsigned long long)(cb4 - cb3),
               (unsigned long long)(s4.AliasLazyFaults - s3.AliasLazyFaults));
        CHECK(memcmp(A, C, (size_t)PAGE) == 0, "bench: 40-page case reads the canonical bytes");
        CHECK(mpp(C, np, NULL) == C, "bench: unmap the 40-page case");
      }
      CHECK(mpp(A, np, NULL) == A, "bench: unmap the canonical");
      CHECK(fpp(np, bp), "bench: free the page pool");
      free(bp);
    }
  }
  { char bb[32]; DWORD bn = GetEnvironmentVariableA("XMEM_KIT_BENCH_PAGES", bb, sizeof bb);
    ULONG_PTR np = 6720;
    if (bn > 0 && bn < sizeof bb) { ULONG_PTR v = (ULONG_PTR)strtoul(bb, NULL, 10); if (v) np = v; }
    if (adaptive_mode && np >= 1024) {
      ULONG_PTR *bp, got, k, cycle, mismatch;
      PUCHAR A2, M;
      LARGE_INTEGER f, t0, t1, t2, t3, t4, t5;
      STATS sa, sb, sc;
      UINT64 ca, cb, cc;
      volatile UCHAR sink = 0;
      FN_Stats fst = (FN_Stats)(void (*)(void))GetProcAddress(m, "xmem_kit_stats");
      FN_Flush flush = (FN_Flush)(void (*)(void))GetProcAddress(m, "xmem_kit_alias_flush");
      FN_CopyBytes cbytes = (FN_CopyBytes)(void (*)(void))GetProcAddress(m, "xmem_kit_copy_bytes");
      WIN wa, wb;
      QueryPerformanceFrequency(&f);
      bp = (ULONG_PTR *)malloc((size_t)np * sizeof bp[0]);
      CHECK(bp != NULL, "adaptive: pool array");
      got = np;
      CHECK(app(0, &got, bp) && got == np, "adaptive: allocate the page pool");
      A2 = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
      CHECK(A2 && va(A2, np * PAGE, 0x20406000, 0x24, 0x4) == A2, "adaptive: canonical reservation");
      CHECK(mpp(A2, np, bp) == A2, "adaptive: map the canonical pages");
      for (k = 0; k < np; k++) memset(A2 + k * PAGE, (int)(k & 0xff), (size_t)PAGE);
      M = (PUCHAR)va(NULL, np * PAGE, 0x42000, XMEM_32BIT, 0x1);
      CHECK(M && va(M, np * PAGE, 0x20406000, 0x24, 0x4) == M, "adaptive: mirror reservation");
      CHECK(wof((UINT64)(ULONG_PTR)A2, &wa), "adaptive: canonical window resolves");
      printf("     adaptive window canonical=%u np=%llu\n", wa.Index, (unsigned long long)np);
      for (cycle = 1; cycle <= 3; cycle++) {
        fst(&sa); cbytes(&ca); QueryPerformanceCounter(&t0);
        CHECK(mpp(M, np, bp) == M, "dense: map the mirror");
        if (cycle == 1) {
          CHECK(wof((UINT64)(ULONG_PTR)M, &wb), "adaptive: mirror window resolves after the first map");
          printf("     adaptive window mirror=%u base=0x%llx size=%llu\n",
                 wb.Index, (unsigned long long)wb.Base, (unsigned long long)wb.Size);
        }
        QueryPerformanceCounter(&t1); fst(&sb); cbytes(&cb);
        if (cycle == 1) {
          CHECK(sb.AliasLazyArms - sa.AliasLazyArms == np, "dense cycle 1 arms every page");
          CHECK(cb - ca == 0, "dense cycle 1 copies no bytes at map");
        } else {
          CHECK(sb.AliasLazyArms == sa.AliasLazyArms, "dense later cycle arms no page");
          CHECK(cb - ca == (UINT64)np * PAGE, "dense later cycle copies the whole window at map");
        }
        mismatch = 0;
        for (k = 0; k < np; k++) if (memcmp(A2 + k * PAGE, M + k * PAGE, (size_t)PAGE) != 0) mismatch++;
        CHECK(mismatch == 0, "dense: readback equals the canonical bytes");
        QueryPerformanceCounter(&t2); fst(&sc); cbytes(&cc);
        if (cycle == 1) CHECK(sc.AliasLazyFaults - sa.AliasLazyFaults == np, "dense cycle 1 fills every page lazily");
        else CHECK(sc.AliasLazyFaults == sa.AliasLazyFaults, "dense later cycle faults zero pages");
        for (k = 0; k < np; k++) memset(M + k * PAGE, (int)((cycle * 37 + k) & 0xff), (size_t)PAGE);
        QueryPerformanceCounter(&t3);
        CHECK(flush() == np, "dense: flush publishes the dirty window");
        QueryPerformanceCounter(&t4);
        mismatch = 0;
        for (k = 0; k < np; k++) if (memcmp(A2 + k * PAGE, M + k * PAGE, (size_t)PAGE) != 0) mismatch++;
        CHECK(mismatch == 0, "dense: canonical holds the written bytes after flush");
        CHECK(mpp(M, np, NULL) == M, "dense: unmap the mirror");
        QueryPerformanceCounter(&t5);
        printf("     dense cycle %llu map_ms=%.2f read_ms=%.2f write_ms=%.2f flush_ms=%.2f unmap_ms=%.2f arms=%llu copy_at_map=%llu\n",
               (unsigned long long)cycle, ms(t0, t1, &f), ms(t1, t2, &f), ms(t2, t3, &f), ms(t3, t4, &f), ms(t4, t5, &f),
               (unsigned long long)(sb.AliasLazyArms - sa.AliasLazyArms), (unsigned long long)(cb - ca));
      }
      for (cycle = 4; cycle <= 11; cycle++) {
        CHECK(mpp(M, np, bp) == M, "reprobe: map an eager window");
        CHECK(mpp(M, np, NULL) == M, "reprobe: unmap an eager window");
      }
      for (cycle = 12; cycle <= 14; cycle++) {
        fst(&sa); cbytes(&ca); QueryPerformanceCounter(&t0);
        CHECK(mpp(M, np, bp) == M, "sparse: map the mirror");
        QueryPerformanceCounter(&t1); fst(&sb); cbytes(&cb);
        CHECK(sb.AliasLazyArms - sa.AliasLazyArms == np, "sparse: arms every page");
        CHECK(cb - ca == 0, "sparse: copies no bytes at map");
        for (k = 0; k < 40; k++) { sink = (UCHAR)(sink ^ M[k * PAGE]); M[k * PAGE + 5] = (UCHAR)(M[k * PAGE + 5] ^ 0x5a); }
        QueryPerformanceCounter(&t2); fst(&sc); cbytes(&cc);
        CHECK(sc.AliasLazyFaults - sb.AliasLazyFaults == 40, "sparse: fills exactly the 40 touched pages");
        CHECK(cc - cb == 40ULL * PAGE, "sparse: copies 40 pages");
        CHECK(flush() == 40, "sparse: flush publishes the 40 dirty pages");
        QueryPerformanceCounter(&t3);
        mismatch = 0;
        for (k = 0; k < 40; k++) if (A2[k * PAGE + 5] != M[k * PAGE + 5]) mismatch++;
        CHECK(mismatch == 0, "sparse: canonical holds the 40 written bytes");
        if (cycle < 14) {
          CHECK(mpp(M, np, NULL) == M, "sparse: unmap the mirror");
          QueryPerformanceCounter(&t4);
        }
        printf("     sparse cycle %llu map_ms=%.2f touch_ms=%.2f flush_ms=%.2f arms=%llu copy_at_map=%llu copy_at_touch=%llu\n",
               (unsigned long long)cycle, ms(t0, t1, &f), ms(t1, t2, &f), ms(t2, t3, &f),
               (unsigned long long)(sb.AliasLazyArms - sa.AliasLazyArms), (unsigned long long)(cb - ca), (unsigned long long)(cc - cb));
      }
      {
        ULONG_PTR *bp2 = (ULONG_PTR *)malloc(1024 * sizeof bp2[0]), got2 = 1024, k2;
        PUCHAR A3, M2;
        STATS sd, se;
        UINT64 cd, ce;
        MEMORY_BASIC_INFORMATION mbi;
        CHECK(bp2 != NULL, "flip: pool2 array");
        CHECK(app(0, &got2, bp2) && got2 == 1024, "flip: allocate 1024 pages");
        A3 = (PUCHAR)va(NULL, 1024 * PAGE, 0x42000, XMEM_32BIT, 0x1);
        CHECK(A3 && va(A3, 1024 * PAGE, 0x20406000, 0x24, 0x4) == A3, "flip: canonical2 reservation");
        CHECK(mpp(A3, 1024, bp2) == A3, "flip: map the canonical2 pages");
        for (k2 = 0; k2 < 1024; k2++) memset(A3 + k2 * PAGE, (int)(0x40 + (k2 & 0x3f)), (size_t)PAGE);
        M2 = (PUCHAR)va(NULL, 1024 * PAGE, 0x42000, XMEM_32BIT, 0x1);
        CHECK(M2 && va(M2, 1024 * PAGE, 0x20406000, 0x24, 0x4) == M2, "flip: mirror2 reservation");
        A2[100 * PAGE] = 0x5a;
        CHECK(M[100 * PAGE] == 0x5a, "lazy mirror sees a canonical write made after the map");
        fst(&sd); cbytes(&cd);
        CHECK(mpp(M2, 1024, bp2) == M2, "flip: map 1024 lazy pages");
        for (k2 = 0; k2 < 1024; k2++) sink = (UCHAR)(sink ^ M2[k2 * PAGE]);
        fst(&se); cbytes(&ce);
        CHECK(se.AliasLazyFaults - sd.AliasLazyFaults == 1024, "flip: 1024 dense pages filled lazily");
        CHECK(ce - cd == 1024ULL * PAGE, "flip: 1024 fills copied 64 MiB");
        CHECK(mpp(M2, 1024, NULL) == M2, "flip: unmap 1024 pages, sample 1024/1024");
        CHECK(VirtualQuery(M + 5000 * PAGE, &mbi, sizeof mbi) && mbi.Protect == PAGE_NOACCESS, "installed slot keeps PAGE_NOACCESS after the window switches to eager");
        CHECK(memcmp(M + 5000 * PAGE, A2 + 5000 * PAGE, (size_t)PAGE) == 0, "installed lazy slot still fills from the canonical page");
        mismatch = 0;
        for (k = 0; k < np; k++) if (memcmp(A2 + k * PAGE, M + k * PAGE, (size_t)PAGE) != 0) mismatch++;
        CHECK(mismatch == 0, "sparse: full readback of every page equals the canonical bytes");
        CHECK(mpp(M, np, NULL) == M, "sparse: unmap the mirror");
        fst(&sd); cbytes(&cd);
        CHECK(mpp(M2, 1024, bp2) == M2, "eager: map 1024 pages after the switch");
        { UCHAR old = A3[3]; A3[3] = (UCHAR)~old; CHECK(M2[3] == old, "eager mirror keeps the bytes copied at map"); A3[3] = old; }
        fst(&se); cbytes(&ce);
        CHECK(ce - cd == 1024ULL * PAGE, "eager: copies the whole window at map");
        CHECK(se.AliasLazyArms == sd.AliasLazyArms, "eager: arms nothing");
        CHECK(mpp(M2, 1024, NULL) == M2, "eager: unmap the mirror2");
        CHECK(mpp(A3, 1024, NULL) == A3 && fpp(1024, bp2), "flip: unmap and free the canonical2 pool");
        free(bp2);
      }
      CHECK(mpp(A2, np, NULL) == A2, "adaptive: unmap the canonical pages");
      CHECK(fpp(np, bp), "adaptive: free the page pool");
      free(bp);
    }
  }
  {
    FN_Budget budget = (FN_Budget)(void (*)(void))GetProcAddress(m, "xmem_kit_budget_interval");
    DWORD code = 0;
    char violate_log[MAX_PATH], hold_log[MAX_PATH], alternate_log[MAX_PATH];
    child_log_path(violate_log, sizeof violate_log, "xmem-kit-budget-violate.log");
    child_log_path(hold_log, sizeof hold_log, "xmem-kit-budget-hold.log");
    child_log_path(alternate_log, sizeof alternate_log, "xmem-kit-budget-alternate.log");
    SetEnvironmentVariableA("XMEM_KIT_BUDGET_MB", NULL);
    SetEnvironmentVariableA("XMEM_KIT_BUDGET_INTERVALS", NULL);
    REQUIRE(budget != NULL, "budget: export resolves");
    CHECK(!budget(2048ULL << 20, 1), "budget: off when XMEM_KIT_BUDGET_MB is unset");
    CHECK(!budget(2048ULL << 20, 0), "budget: off ignores frame-less intervals");
    SetEnvironmentVariableA("XMEM_KIT_BUDGET_MB", "1");
    SetEnvironmentVariableA("XMEM_KIT_BUDGET_INTERVALS", "2");
    CHECK(run_child("--budget-violate", violate_log, &code), "budget: spawn violating child");
    CHECK(code == 77, "budget: violation exits 77");
    CHECK(file_count(violate_log, "budget: EXCEEDED copied_per_frame=2097152 limit=1048576 intervals=2") == 1, "budget: one EXCEEDED line carries per-frame, limit, intervals");
    CHECK(run_child("--budget-hold", hold_log, &code), "budget: spawn under-budget child");
    CHECK(code == 0 && file_count(hold_log, "budget: child held") == 1, "budget: under-budget child survives");
    CHECK(file_count(hold_log, "EXCEEDED") == 0, "budget: under-budget child writes no EXCEEDED line");
    CHECK(run_child("--budget-alternate", alternate_log, &code), "budget: spawn alternating child");
    CHECK(code == 0 && file_count(alternate_log, "budget: child held") == 1, "budget: non-consecutive intervals do not trip");
    CHECK(file_count(alternate_log, "EXCEEDED") == 0, "budget: alternating over/under never accumulates");
    SetEnvironmentVariableA("XMEM_KIT_BUDGET_MB", NULL);
    SetEnvironmentVariableA("XMEM_KIT_BUDGET_INTERVALS", NULL);
  }
  {
    UINT32 a0 = acount();
    UINT64 at;
    PVOID piece = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    PVOID held = VirtualAlloc(NULL, 4 * PAGE, MEM_RESERVE, PAGE_READWRITE);
    CHECK(piece && held, "adopt: a committed private region and a reserved-only region exist");
    at = (UINT64)(ULONG_PTR)piece;
    CHECK(acount() == a0, "adopt: the count starts at the current occupancy");
    CHECK(!wadopt(at + PAGE, 4 * PAGE), "adopt: an address inside an allocation but not at its AllocationBase is refused");
    CHECK(wadopt(at, 4 * PAGE), "adopt: a committed private region is accepted");
    CHECK(acount() == a0 + 1, "adopt: the count moves by exactly one");
    CHECK(wof(at, &w) && w.Base == at && w.Size == 4 * PAGE, "adopt: window_of resolves the adopted region base and size");
    CHECK(wadopt(at, 4 * PAGE), "adopt: adopting the same base again reports success");
    CHECK(acount() == a0 + 1, "adopt: the repeat adopt takes no second slot");
    CHECK(!wadopt(at, 64 * PAGE), "adopt: a size beyond the region at the AllocationBase is refused");
    CHECK(!wadopt((UINT64)(ULONG_PTR)held, 4 * PAGE), "adopt: a reserved-only region is refused");
    CHECK(acount() == a0 + 1, "adopt: refused calls leave the count unchanged");
    VirtualFree(held, 0, MEM_RELEASE);
    VirtualFree(piece, 0, MEM_RELEASE);
  }
  {
    UINT32 a0 = acount(), live = 0, regs = 0, wins = 0, rel = 0;
    UINT64 at;
    PVOID piece = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(piece != NULL, "release: a committed private region exists");
    at = (UINT64)(ULONG_PTR)piece;
    g_watch_base = 0; g_watch_size = 0; g_watch_calls = 0;
    CHECK(wwatch(watch_released), "release: a window release watcher registers");
    CHECK(wadopt(at, 4 * PAGE) && acount() == a0 + 1, "release: the region is adopted");
    CHECK(VirtualFree(piece, 0, MEM_RELEASE), "release: the game frees the region with VirtualFree");
    CHECK(acount() == a0, "release: VirtualFree removes the adopted slot");
    CHECK(!wof(at, &w), "release: window_of no longer resolves the freed base");
    CHECK(g_watch_calls == 1 && g_watch_base == at && g_watch_size == 4 * PAGE, "release: the watcher is told the freed window base and size");
    piece = VirtualAlloc((PVOID)(ULONG_PTR)at, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(piece && (UINT64)(ULONG_PTR)piece == at, "release: the same base is allocated again");
    CHECK(wadopt(at, 4 * PAGE) && acount() == a0 + 1, "release: the same base is adopted again after release");
    CHECK(wof(at, &w) && w.Base == at && w.Size == 4 * PAGE, "release: window_of resolves the re-adopted base");
    g_watch_calls = 0;
    CHECK(wrelease(at, 0) && acount() == a0, "release: the explicit release export frees the slot");
    CHECK(g_watch_calls == 1 && g_watch_base == at, "release: the explicit release notifies the watcher");
    CHECK(VirtualFree(piece, 0, MEM_RELEASE), "release: the memory is freed after the explicit release");
    CHECK(astats(&live, &regs, &wins, &rel) && regs >= 1 && wins >= 1 && rel >= 2, "release: stats count regions, windows and releases");
  }
  {
    PVOID one, two;
    UINT32 a0 = acount();
    SetEnvironmentVariableA("XMEM_KIT_ADOPT_CAP", "1");
    one = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    two = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(one && two && acount() == a0, "cap: two committed private regions and an empty table");
    CHECK(wadopt((UINT64)(ULONG_PTR)one, 4 * PAGE), "cap: one adopt fits a one-slot table");
    CHECK(!wadopt((UINT64)(ULONG_PTR)two, 4 * PAGE), "cap: without a release the next adopt is refused (table full)");
    CHECK(acount() == a0 + 1, "cap: the refusal leaves the live slot in place");
    CHECK(VirtualFree(one, 0, MEM_RELEASE) && acount() == a0, "cap: the release frees the only slot");
    CHECK(wadopt((UINT64)(ULONG_PTR)two, 4 * PAGE), "cap: the freed slot is reused by the next adopt");
    CHECK(VirtualFree(two, 0, MEM_RELEASE) && acount() == a0, "cap: the second free releases its slot");
    SetEnvironmentVariableA("XMEM_KIT_ADOPT_CAP", NULL);
  }
  {
    PVOID regions[10];
    UINT32 i, a0 = acount(), live = 0, regs = 0, wins = 0, rel = 0;
    int all = 1;
    for (i = 0; i < 10; i++) regions[i] = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (i = 0; i < 10 && all; i++) all = wadopt((UINT64)(ULONG_PTR)regions[i], 4 * PAGE) != 0;
    CHECK(all, "growth: ten live regions are adopted beyond the initial eight slots");
    CHECK(acount() == a0 + 10, "growth: all ten windows are in the table");
    CHECK(astats(&live, &regs, &wins, &rel) && live == a0 + 10 && wins >= 10, "growth: stats report the live windows");
    for (i = 0; i < 10; i++) VirtualFree(regions[i], 0, MEM_RELEASE);
    CHECK(acount() == a0, "growth: every free removes its slot");
  }
  {
    PVOID wide[40];
    UINT64 lo = 0, hi = 0, base;
    UINT32 i, a0 = acount(), seen = 0;
    int all = 1, j;
    for (i = 0; i < 40; i++) wide[i] = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (i = 0; i < 40 && all; i++) {
      all = wadopt((UINT64)(ULONG_PTR)wide[i], 4 * PAGE) != 0;
      if (!all) break;
      base = (UINT64)(ULONG_PTR)wide[i];
      if (!lo || base < lo) lo = base;
      if (base + 4 * PAGE > hi) hi = base + 4 * PAGE;
    }
    CHECK(all && acount() == a0 + 40, "release range: forty windows are live");
    CHECK(wwatch(watch_released), "release range: the watcher registers");
    g_watch_base = 0; g_watch_size = 0; g_watch_calls = 0; g_watch_seen_n = 0;
    CHECK(wrelease(lo, hi - lo), "release range: one call spans more windows than one notify batch");
    CHECK(acount() == a0, "release range: every window in the range is released");
    CHECK(g_watch_calls == 40, "release range: the watcher is called once per released window");
    for (i = 0; i < 40; i++) {
      base = (UINT64)(ULONG_PTR)wide[i];
      for (j = 0; j < g_watch_seen_n; j++) if (g_watch_seen[j] == base) { seen++; break; }
    }
    CHECK(seen == 40, "release range: every released window reaches the watcher with its own base");
    for (i = 0; i < 40; i++) VirtualFree(wide[i], 0, MEM_RELEASE);
  }
  {
    PVOID many[65];
    UINT32 i, a0 = acount();
    int all = 1;
    for (i = 0; i < 65; i++) many[i] = VirtualAlloc(NULL, 4 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (i = 0; i < 65 && all; i++) all = wadopt((UINT64)(ULONG_PTR)many[i], 4 * PAGE) != 0;
    CHECK(all, "demand: sixty-five live regions are all adopted");
    CHECK(acount() == a0 + 65, "demand: every one of the sixty-five regions holds a window");
    for (i = 0; i < 65; i++) VirtualFree(many[i], 0, MEM_RELEASE);
    CHECK(acount() == a0, "demand: every free removes its slot");
  }
  {
    UINT32 a0 = acount();
    UINT64 at;
    PVOID piece = VirtualAlloc(NULL, 4 * PAGE, MEM_RESERVE, PAGE_READWRITE);
    CHECK(piece != NULL, "grow: a reservation for a partially committed window exists");
    at = (UINT64)(ULONG_PTR)piece;
    CHECK(VirtualAlloc(piece, PAGE, MEM_COMMIT, PAGE_READWRITE) == piece, "grow: only the first 64 KiB is committed");
    CHECK(wadopt(at, PAGE), "grow: the committed part is adopted");
    CHECK(!wof(at + 2 * PAGE, &w), "grow: the uncommitted part is outside the window");
    CHECK(wwatch(watch_released), "grow: a window release watcher registers before the extend");
    g_watch_base = 0; g_watch_size = 0; g_watch_calls = 0;
    CHECK(VirtualAlloc(piece, 4 * PAGE, MEM_COMMIT, PAGE_READWRITE) == piece, "grow: the rest of the allocation is committed");
    CHECK(wadopt(at, 4 * PAGE), "grow: re-adopting the allocation with its full extent reports success");
    CHECK(g_watch_calls == 1 && g_watch_base == at && g_watch_size == PAGE, "grow: the watcher is told the old part base and size");
    CHECK(wof(at + 2 * PAGE, &w) && w.Base == at && w.Size == 4 * PAGE, "grow: the window now covers the whole allocation");
    CHECK(VirtualFree(piece, 0, MEM_RELEASE) && acount() == a0, "grow: the free removes the grown window");
  }
  { PUCHAR res3 = (PUCHAR)va(NULL, 4 * PAGE, 0x42000, XMEM_32BIT, 0x1);
    ULONG_PTR two[2], n2 = 2;
    CHECK(res3 && va(res3, 4 * PAGE, 0x20406000, 0x27, 0x4) == res3, "granule reservation");
    CHECK(app(0, &n2, two) && n2 == 2 && two[1] - two[0] == PFN_STEP, "two page tokens differ by one granule step, not by one");
    CHECK(mpp(res3, 2, two) == res3, "two consecutive pfn tokens map to two VAs");
    res3[5] = 0x11; res3[PAGE + 5] = 0x22;
    CHECK(mpp(res3, 2, NULL) == res3, "  unmap them");
    CHECK(mpp(res3, 2, two) == res3, "  remap them");
    CHECK(res3[5] == 0x11 && res3[PAGE + 5] == 0x22, "  each VA kept its own page: no alias between a token and token+16");
    CHECK(mpp(res3, 2, NULL) == res3, "  unmap again"); }
  { PUCHAR res4 = (PUCHAR)va(NULL, 2 * PAGE, 0x42000, XMEM_32BIT, 0x1);
    ULONG_PTR sw[2], back[2], n4 = 2;
    CHECK(res4 && va(res4, 2 * PAGE, 0x20406000, 0x27, 0x4) == res4, "page token of a mapped page: reservation");
    CHECK(app(0, &n4, sw) && n4 == 2 && sw[0] != sw[1], "page token of a mapped page: two tokens");
    back[0] = sw[1]; back[1] = sw[0];
    CHECK(mpp(res4, 2, back) == res4, "page token of a mapped page: the second token onto slot 0 and the first onto slot 1");
    CHECK(poa(res4) == sw[1] && rs((ULONG_PTR)poa(res4)) == res4, "page_of_address returns the token mapped at the va, not the slot's own token");
    CHECK(poa(res4 + PAGE) == sw[0] && rs((ULONG_PTR)poa(res4 + PAGE)) == res4 + PAGE, "  the next slot reports the other token");
    CHECK(mpp(res4, 1, NULL) == res4 && poa(res4) == 0, "page_of_address of an unmapped slot is 0");
    CHECK(mpp(res4, 2, NULL) == res4, "  unmap the rest"); }
  { PUCHAR plain = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, 0, 0x4);
    FN_Place place = (FN_Place)(void (*)(void))GetProcAddress(m, "xmem_kit_place_pages");
    FN_Unplace unplace = (FN_Unplace)(void (*)(void))GetProcAddress(m, "xmem_kit_unplace_pages");
    ULONG_PTR pp[2], pn = 2;
    CHECK(plain && place && unplace, "place: a non-mappable span and the exports");
    CHECK(app(0, &pn, pp) && pn == 2, "place: two tokens");
    CHECK(mpp(plain, 2, pp) == NULL, "place: XMemMapPhysicalPages refuses a non-mappable span");
    CHECK(place(plain, 2, pp) == plain, "place: the kit export maps into a non-mappable span");
    CHECK(state_of(plain) == MEM_COMMIT, "place: the pages are committed");
    CHECK(unplace(plain, 2), "place: unmap");
    CHECK(state_of(plain) == MEM_RESERVE, "place: back to a placeholder"); }
  { PUCHAR out1 = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    PUCHAR out2 = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    ULONG_PTR oa[6], on = 6;
    CHECK(out1 && out2, "outside span: two 32 GiB placeholders");
    CHECK(app(0, &on, oa) && on == 6, "outside span: six tokens");
    CHECK(mpp(out1, 4, oa) == out1, "outside span: first map");
    CHECK(poa(out1) == oa[0] && poa(out1 + 3 * PAGE) == oa[3], "outside span: page_of_address resolves the mapped pages");
    out1[7] = 0x5A;
    CHECK(mpp(out1 + 8 * PAGE, 2, oa + 4) == out1 + 8 * PAGE, "outside span: a second map in the same span after the first");
    if (mirror_mode) {
      PUCHAR alias = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
      ULONG_PTR one = oa[0];
      int same = 1;
      CHECK(alias && mpp(alias, 1, &one) == alias, "outside span: an already mapped token maps into a second span");
      for (i = 0; i < PAGE; i++) if (alias[i] != out1[i]) { same = 0; break; }
      CHECK(same, "outside span: the alias page equals the canonical page");
      CHECK(poa(alias) == oa[0] && rs((ULONG_PTR)poa(alias)) == out1, "outside span: the alias reports the token and the canonical va");
      CHECK(mpp(alias, 1, NULL) == alias && poa(alias) == 0, "outside span: unmap the alias");
    }
    CHECK(mpp(out1 + 8 * PAGE, 2, NULL) == out1 + 8 * PAGE, "outside span: unmap the second run");
    CHECK(mpp(out1, 4, NULL) == out1, "outside span: unmap the first run");
    CHECK(poa(out1) == 0, "outside span: page_of_address of an unmapped page is 0"); }
  { PUCHAR src = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    PUCHAR dst = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    ULONG_PTR one[1], n = 1;
    int same = 1;
    CHECK(src && dst && app(0, &n, one) && n == 1, "outside move: spans and one token");
    CHECK(mpp(src, 1, one) == src, "outside move: map into the first span");
    for (i = 0; i < PAGE; i++) src[i] = 0x5A;
    CHECK(mpp(src, 1, NULL) == src, "outside move: unmap the first span");
    CHECK(mpp(dst, 1, one) == dst, "outside move: the same token maps into another span after unmap");
    for (i = 0; i < PAGE; i++) if (dst[i] != 0x5A) { same = 0; break; }
    CHECK(same, "outside move: the page content survived the unmap");
    CHECK(mpp(dst, 1, NULL) == dst, "outside move: unmap the second span"); }
  { PUCHAR dead = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    PUCHAR next = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    ULONG_PTR dp[32], dn = 32, one;
    CHECK(dead && next && app(0, &dn, dp) && dn == 32, "span drop: two spans and 32 tokens");
    CHECK(mpp(dead, 32, dp) == dead, "span drop: map 32 pages");
    CHECK(VirtualFree(dead, 0, MEM_RELEASE) && VirtualFree(dead + 32 * PAGE, 0, MEM_RELEASE) && state_of(dead) == MEM_FREE, "span drop: the game frees the span with VirtualFree");
    CHECK(va(dead, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4) == dead, "span drop: the same range is reserved again");
    CHECK(poa(dead) == 0, "span drop: the dropped span's old slot reports no token");
    one = dp[0];
    CHECK(mpp(next, 1, &one) == next && rs((ULONG_PTR)one) == next, "span drop: the dropped span's token maps into another span");
    CHECK(mpp(next, 1, NULL) == next && fpp(32, dp), "span drop: unmap and free"); }
  { PUCHAR live = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    PUCHAR next = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
    ULONG_PTR lp[8], ln = 8, one;
    int kept = 1;
    CHECK(live && next && app(0, &ln, lp) && ln == 8, "span drop, live va: two spans and eight tokens");
    CHECK(mpp(live, 8, lp) == live, "span drop, live va: map the head of the span");
    for (i = 0; i < 8 * PAGE; i++) live[i] = 0x3C;
    CHECK(va(live + 8 * PAGE, 8 * PAGE, 0x20405000, XMEM_MAPPABLE, 0x4) == live + 8 * PAGE, "span drop, live va: commit the next run, replacing the old span");
    one = lp[3];
    CHECK(mpp(next, 1, &one) == next && rs((ULONG_PTR)one) == next, "span drop, live va: the token maps into another span");
    for (i = 0; i < PAGE; i++) if (next[i] != 0x3C) { kept = 0; break; }
    CHECK(kept, "span drop, live va: the page content was kept");
    CHECK(mpp(next, 1, NULL) == next && fpp(8, lp), "span drop, live va: unmap and free"); }
  rc = 0;
fail:
  (void)i; (void)s;
  if (rc) { printf("RESULT: FAILED after %d checks\n", g_checks); return 1; }
  printf("RESULT: ALL PASSED (%d checks)\n", g_checks);
  return 0;
}
