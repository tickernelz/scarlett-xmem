#include <windows.h>

typedef PVOID (WINAPI *FN_VIRTUAL_ALLOC)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
typedef BOOL (WINAPI *FN_ALLOC_PAGES)(ULONGLONG, PULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_MAP_PAGES)(PVOID, ULONG_PTR, PULONG_PTR);
typedef BOOL (WINAPI *FN_FREE_PAGES)(ULONG_PTR, PULONG_PTR);
typedef PVOID (WINAPI *FN_ARENA_BASE)(VOID);

static HMODULE g_xmem;
static char g_result[256];

__declspec(dllexport) const char *early_attach_result(void) {
  return g_result;
}

static VOID note(const char *tag, long ok) {
  char line[96];
  int n = wsprintfA(line, "%s=%ld;", tag, ok);
  (void)n;
  lstrcatA(g_result, line);
}

static BOOL early_attach(void) {
  FN_VIRTUAL_ALLOC va;
  FN_ALLOC_PAGES app;
  FN_MAP_PAGES mpp;
  FN_FREE_PAGES fpp;
  FN_ARENA_BASE arena_base;
  ULONG_PTR pages[4];
  ULONG_PTR count = 4;
  PVOID reserve;
  g_result[0] = 0;
  note("kernelbase_loaded_before", GetModuleHandleA("kernelbase") != NULL);
  g_xmem = LoadLibraryA("xmem.dll");
  note("xmem_loaded", g_xmem != NULL);
  if (!g_xmem) return FALSE;
  arena_base = (FN_ARENA_BASE)(void (*)(void))GetProcAddress(g_xmem, "xmem_kit_arena_base");
  va = (FN_VIRTUAL_ALLOC)(void (*)(void))GetProcAddress(g_xmem, "XMemVirtualAlloc");
  app = (FN_ALLOC_PAGES)(void (*)(void))GetProcAddress(g_xmem, "XMemAllocatePhysicalPages");
  mpp = (FN_MAP_PAGES)(void (*)(void))GetProcAddress(g_xmem, "XMemMapPhysicalPages");
  fpp = (FN_FREE_PAGES)(void (*)(void))GetProcAddress(g_xmem, "XMemFreePhysicalPages");
  note("exports", arena_base && va && app && mpp && fpp);
  note("arena_base", arena_base() != NULL);
  note("commit_reserve", va(NULL, 1 << 20, 0x20403000, 0x1, 0x4) != NULL);
  reserve = va(NULL, 4 * 0x10000, 0x20402000, 0x21, 0x4);
  note("mappable_reserve", reserve != NULL);
  note("alloc_pages", app(0, &count, pages) && count == 4);
  note("map_pages", mpp(reserve, 4, pages) == reserve);
  note("unmap_pages", mpp(reserve, 4, NULL) == reserve);
  note("free_pages", fpp(4, pages));
  return TRUE;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    early_attach();
  }
  return TRUE;
}
