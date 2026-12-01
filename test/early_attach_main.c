#include <windows.h>
#include <stdio.h>

__declspec(dllimport) const char *early_attach_result(void);

int main(void) {
  const char *r = early_attach_result();
  int pass = strstr(r, "xmem_loaded=1;") && strstr(r, "exports=1;") && strstr(r, "arena_base=1;") && strstr(r, "commit_reserve=1;") && strstr(r, "mappable_reserve=1;") && strstr(r, "alloc_pages=1;") && strstr(r, "map_pages=1;") && strstr(r, "unmap_pages=1;") && strstr(r, "free_pages=1;");
  printf("%s\nRESULT: %s\n", r, pass ? "ALL PASSED (xmem.dll used from another DLL's DllMain)" : "FAILED");
  return pass ? 0 : 1;
}
