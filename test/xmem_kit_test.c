#include <windows.h>
#include <memoryapi.h>
#include <stdio.h>
#include <string.h>

typedef PVOID (WINAPI *FN_VirtualAlloc)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
typedef BOOL (WINAPI *FN_AllocatePhysicalPages)(ULONGLONG, PULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_MapPhysicalPages)(PVOID, ULONG_PTR, PULONG_PTR);
typedef BOOL (WINAPI *FN_MapScatter)(PVOID *, ULONG_PTR, PULONG_PTR);
typedef BOOL (WINAPI *FN_FreePhysicalPages)(ULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_Resolve)(ULONG_PTR);
typedef BOOL (WINAPI *FN_WindowOf)(UINT64, void *);
typedef BOOL (WINAPI *FN_WindowAt)(UINT32, void *);
typedef UINT32 (WINAPI *FN_WindowCount)(VOID);
typedef PVOID (WINAPI *FN_ArenaBase)(VOID);
typedef SIZE_T (WINAPI *FN_ArenaSize)(VOID);
typedef VOID (WINAPI *FN_Stats)(void *);

#define PAGE 0x10000ULL
#define XMEM_MAPPABLE 0x20ULL
#define XMEM_32BIT 0x4ULL

typedef struct { UINT64 Base, Size; UINT32 Index, Reserved; } WIN;
typedef struct { ULONG_PTR Maps, Fills, Unmaps, AliasRefused, OutsideArena, PagesFromReserve, PagesFromPool, WindowsActivated; } STATS;

static int g_checks;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL %s (line %d, err=%lu)\n", msg, __LINE__, GetLastError()); goto fail; } g_checks++; printf("ok   %s\n", msg); } while (0)
#define REQUIRE(c, msg) do { if (!(c)) { printf("FAIL %s (line %d)\n", msg, __LINE__); return 2; } } while (0)

static DWORD state_of(PVOID p) { MEMORY_BASIC_INFORMATION m; return VirtualQuery(p, &m, sizeof m) ? m.State : 0; }

static BOOL one_region(PVOID base, SIZE_T size) {
  MEMORY_BASIC_INFORMATION a, b;
  if (!VirtualQuery(base, &a, sizeof a)) return FALSE;
  if (!VirtualQuery((PUCHAR)base + size, &b, sizeof b)) return FALSE;
  return a.State == MEM_COMMIT && a.Type == MEM_PRIVATE && a.Protect == PAGE_READWRITE && a.AllocationBase == base && a.RegionSize == size && b.AllocationBase != base;
}

int main(int argc, char **argv) {
  const char *dll = argc > 1 ? argv[1] : "xmem.dll";
  HMODULE m = LoadLibraryA(dll);
  FN_VirtualAlloc va; FN_AllocatePhysicalPages app; FN_MapPhysicalPages mpp; FN_MapScatter mps; FN_FreePhysicalPages fpp; FN_Resolve rs;
  FN_WindowOf wof; FN_WindowAt wat; FN_WindowCount wcount;
  PUCHAR res = NULL, res2 = NULL;
  ULONG_PTR pfn[300], n, i;
  WIN w;
  STATS s;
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
  REQUIRE(va && app && mpp && mps && fpp && rs && wof && wat && wcount, "all exports resolve");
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
  CHECK(!wof((UINT64)(ULONG_PTR)res, &w) && wcount() == 0, "window_of is FALSE while the reservation is still a placeholder");
  CHECK(mpp(res + 32 * PAGE, 32, pfn + 32) == res + 32 * PAGE, "map 32 pages into the second half (any pfn to any VA)");
  CHECK(state_of(res + 32 * PAGE) == MEM_COMMIT, "  the VA is committed now");
  CHECK(wof((UINT64)(ULONG_PTR)res + 32 * PAGE, &w) && wcount() == 1, "window_of is TRUE after the first map");
  CHECK(w.Base <= (UINT64)(ULONG_PTR)res && (UINT64)(ULONG_PTR)res + 64 * PAGE <= w.Base + w.Size, "  window covers the reservation");
  CHECK(w.Size <= 4294967292ULL && one_region((PVOID)(ULONG_PTR)w.Base, (SIZE_T)w.Size), "  window: Base == AllocationBase, one MEM_COMMIT PAGE_READWRITE region, <= maxMemoryAllocationSize");
  CHECK(wat(0, &w) && w.Index == 0, "window_at(0)");
  res[32 * PAGE + 7] = 0x5A;
  CHECK(rs((ULONG_PTR)pfn[32]) == res + 32 * PAGE, "resolve(pfn) == the VA it is mapped to (token, not identity)");
  CHECK(mpp(res + 32 * PAGE, 1, NULL) == res + 32 * PAGE, "unmap page 32");
  CHECK(state_of(res + 32 * PAGE) == MEM_COMMIT, "  VA stays committed (window is one region)");
  { ULONG_PTR one[1]; one[0] = pfn[32];
    CHECK(mpp(res + 32 * PAGE, 1, one) == res + 32 * PAGE && res[32 * PAGE + 7] == 0x5A, "remap page 32: content followed the pfn through unmap/remap"); }
  CHECK(mpp(res, 32, pfn) == res, "map 32 pages into the first half");
  CHECK(rs((ULONG_PTR)pfn[0]) == res, "resolve(pfn[0]) == first half");
  res2 = (PUCHAR)va(NULL, 16 * PAGE, 0x42000, XMEM_32BIT, 0x1);
  CHECK(res2 && (ULONG_PTR)res2 < 0x100000000ULL, "second 32-bit reservation");
  CHECK(va(res2, 16 * PAGE, 0x20406000, 0x27, 0x4) == res2, "  replace placeholder (0x27)");
  CHECK(mpp(res2, 1, pfn) == NULL && GetLastError() == ERROR_NOT_SUPPORTED, "mapping a pfn that is already mapped elsewhere -> NULL ERROR_NOT_SUPPORTED (real alias refused)");
  { PVOID sva[1]; ULONG_PTR sp[1]; sva[0] = res + 5 * PAGE; sp[0] = 0;
    CHECK(mps(sva, 1, sp), "scatter entry 0 = unmap page 5");
    CHECK(rs((ULONG_PTR)pfn[5]) != res + 5 * PAGE, "  page 5 pfn is unmapped now");
    sp[0] = pfn[5]; CHECK(mps(sva, 1, sp) && rs((ULONG_PTR)pfn[5]) == res + 5 * PAGE, "  scatter remap page 5"); }
  CHECK(!fpp(64, pfn) && GetLastError() == ERROR_BUSY, "free while mapped -> FALSE ERROR_BUSY");
  CHECK(mpp(res, 32, NULL) == res && mpp(res + 32 * PAGE, 32, NULL) == res + 32 * PAGE, "unmap all");
  CHECK(fpp(64, pfn), "free after unmap -> TRUE");
  CHECK(wcount() == 1 && wof((UINT64)(ULONG_PTR)res, &w), "window stays active (committed) after unmapping");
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
  rc = 0;
fail:
  (void)i; (void)s;
  if (rc) { printf("RESULT: FAILED after %d checks\n", g_checks); return 1; }
  printf("RESULT: ALL PASSED (%d checks)\n", g_checks);
  return 0;
}
