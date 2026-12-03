#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

typedef PVOID (WINAPI *FN_VirtualAlloc)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
typedef BOOL (WINAPI *FN_AllocatePhysicalPages)(ULONGLONG, PULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_MapPhysicalPages)(PVOID, ULONG_PTR, PULONG_PTR);
typedef BOOL (WINAPI *FN_SpanOf)(UINT64, void *);

typedef struct { UINT64 Base, Size; ULONG XboxProtection; BOOL Mappable, InArena, Placeholder; } SPAN_INFO;

#define PAGE 0x10000ULL
#define XMEM_MAPPABLE 0x20ULL
#define BENCH_SPANS 32
#define BENCH_PAGES 99776

int main(int argc, char **argv) {
  const char *dll = argc > 1 ? argv[1] : "xmem.dll";
  HMODULE m = LoadLibraryA(dll);
  FN_VirtualAlloc va;
  FN_AllocatePhysicalPages app;
  FN_MapPhysicalPages mpp;
  FN_SpanOf spanof;
  SPAN_INFO info;
  PUCHAR *keep;
  PUCHAR big;
  ULONG_PTR *pfn;
  ULONG_PTR n = BENCH_PAGES;
  LARGE_INTEGER freq, c0, c1;
  int spans = BENCH_SPANS;
  int i;
  {
    char buf[16];
    DWORD len = GetEnvironmentVariableA("XMEM_KIT_BENCH_SPANS", buf, sizeof buf);
    if (len && len < sizeof buf) spans = atoi(buf);
    if (spans < 0) spans = 0;
    if (spans > 4000) spans = 4000;
  }
  keep = (PUCHAR *)malloc((size_t)(spans ? spans : 1) * sizeof *keep);
  if (!keep) { printf("bench: span array failed\n"); return 3; }
  if (!m) { printf("bench: no %s error=%lu\n", dll, (unsigned long)GetLastError()); return 3; }
  va = (FN_VirtualAlloc)(void (*)(void))GetProcAddress(m, "XMemVirtualAlloc");
  app = (FN_AllocatePhysicalPages)(void (*)(void))GetProcAddress(m, "XMemAllocatePhysicalPages");
  mpp = (FN_MapPhysicalPages)(void (*)(void))GetProcAddress(m, "XMemMapPhysicalPages");
  spanof = (FN_SpanOf)(void (*)(void))GetProcAddress(m, "xmem_kit_span_of");
  if (!va || !app || !mpp || !spanof) { printf("bench: exports missing\n"); return 3; }
  for (i = 0; i < spans; i++) {
    keep[i] = (PUCHAR)va(NULL, PAGE, 0x20402000, XMEM_MAPPABLE, 0x4);
    if (!keep[i]) { printf("bench: span %d failed error=%lu\n", i, (unsigned long)GetLastError()); return 3; }
  }
  big = (PUCHAR)va(NULL, (SIZE_T)32768 << 20, 0x20402000, XMEM_MAPPABLE, 0x4);
  pfn = (ULONG_PTR *)malloc((size_t)BENCH_PAGES * sizeof *pfn);
  if (!big || !pfn) { printf("bench: reservation failed error=%lu\n", (unsigned long)GetLastError()); return 3; }
  if (!app(0, &n, pfn) || n != BENCH_PAGES) { printf("bench: tokens failed n=%lu error=%lu\n", (unsigned long)n, (unsigned long)GetLastError()); return 3; }
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&c0);
  if (mpp(big, BENCH_PAGES, pfn) != big) { printf("bench: map failed error=%lu\n", (unsigned long)GetLastError()); return 3; }
  QueryPerformanceCounter(&c1);
  printf("bench outside map: pages=%lu spans=%d ms=%.1f\n", (unsigned long)BENCH_PAGES, spans + 1,
    (double)(c1.QuadPart - c0.QuadPart) * 1000.0 / (double)freq.QuadPart);
  QueryPerformanceCounter(&c0);
  for (n = 0; n < 2 * BENCH_PAGES; n++) spanof((UINT64)(ULONG_PTR)big, &info);
  QueryPerformanceCounter(&c1);
  printf("bench span lookup: lookups=%lu spans=%d ms=%.1f\n", (unsigned long)(2 * BENCH_PAGES), spans + 1,
    (double)(c1.QuadPart - c0.QuadPart) * 1000.0 / (double)freq.QuadPart);
  return 0;
}
