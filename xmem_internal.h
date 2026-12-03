#ifndef XMEM_INTERNAL_H
#define XMEM_INTERNAL_H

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
#define KIT_PFN_GRANULE                 16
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
  ULONG_PTR *SlotPfn;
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
#define KIT_SLOT_LAZY_PENDING           3
#define KIT_ALIAS_WATCHED               1
#define KIT_ALIAS_OPEN                  2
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
#define KIT_STATE_UNINITIALIZED    0
#define KIT_STATE_INITIALIZING     1
#define KIT_STATE_READY            2
#define KIT_STATE_FAILED          (-1)

typedef BOOL (WINAPI *KIT_VIRTUAL_FREE)(PVOID, SIZE_T, DWORD);
typedef BOOL (WINAPI *KIT_READ_FILE)(HANDLE, PVOID, DWORD, PDWORD, LPOVERLAPPED);
typedef LONG (WINAPI *KIT_QUERY_FILE)(HANDLE, PVOID, PVOID, ULONG, ULONG);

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

extern HANDLE g_process;
extern CRITICAL_SECTION g_lock;
extern HANDLE g_heap;
extern XMEM_ALLOCATION_HOOKS *g_hooks;
extern BOOL g_lock_ready;
extern KIT_ROOT g_root[KIT_ROOTS];
extern ULONG g_root_count;
extern ULONG_PTR g_total_pages;
extern KIT_SPAN g_spans[KIT_MAX_SPANS];
extern ULONG g_span_count;
extern SIZE_T g_game_used_peak;
extern LONG g_state;
extern int g_alias_mirror;
extern int g_alias_lazy;
extern int g_alias_adaptive;
extern KIT_STATS g_stats;
extern volatile LONG64 g_copy_bytes;
extern LONG g_budget_state;
extern LONG g_budget_tripped;
extern LONG g_budget_streak;
extern UINT64 g_budget_limit;
extern int g_budget_intervals;
extern KIT_ADOPTED *g_adopted;
extern ULONG g_adopted_cap;
extern ULONG g_adopted_live;

VOID kit_count_copy(VOID);
VOID kit_note_alias_summary(const char *tag);
VOID kit_report_failure(const char *what, DWORD error);
VOID kit_trace_map(DWORD kind, PVOID va, ULONG_PTR n, PVOID result);
VOID kit_note(const char *what, ULONGLONG a, ULONGLONG b);
VOID kit_budget_configure(VOID);
VOID kit_budget_emit(const char *text);
SIZE_T kit_align_up(SIZE_T v, SIZE_T a);
VOID kit_bind_kernelbase(void);
VOID kit_resolve_title_hooks(void);
void kit_note_free_low(const char *tag);
BOOL kit_bind_arena(void);
KIT_ROOT *kit_root_of_addr(const void *at);
KIT_ROOT *kit_root_of_pfn(ULONG_PTR pfn);
ULONG_PTR kit_slot_of(KIT_ROOT *r, PUCHAR at);
ULONG_PTR kit_window_of_slot(KIT_ROOT *r, ULONG_PTR slot);
ULONG_PTR kit_allocated_pages(void);
KIT_SPAN *kit_span_find(PUCHAR at);
BOOL kit_window_activate(KIT_ROOT *r, ULONG_PTR window);
BOOL kit_placeholder_at(PUCHAR at, SIZE_T size);
PVOID kit_virtual_alloc2(PVOID base, SIZE_T size, DWORD allocation_type, DWORD protection, const MEM_ADDRESS_REQUIREMENTS *req);
BOOL kit_commit_placeholder_range(PUCHAR at, SIZE_T size, DWORD protection);
BOOL kit_outside_resolve(PUCHAR page, ULONG_PTR *pfn_out);
VOID kit_outside_forget_span(KIT_SPAN *span);
__declspec(dllexport) PVOID WINAPI XMemVirtualAlloc(PVOID base_address, SIZE_T size, DWORD allocation_type, ULONGLONG xmem_flags, DWORD page_protection);
BOOL kit_pfn_valid(ULONG_PTR pfn);
ULONG_PTR kit_pfn_index(ULONG_PTR pfn);
__declspec(dllexport) BOOL WINAPI XMemAllocatePhysicalPages(ULONGLONG xmem_flags, PULONG_PTR number_of_pages, PULONG_PTR page_array);
__declspec(dllexport) BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR number_of_pages, PULONG_PTR page_array);
__declspec(dllexport) PVOID WINAPI XMemMapPhysicalPages(PVOID virtual_address, ULONG_PTR number_of_pages, PULONG_PTR page_array);
__declspec(dllexport) BOOL WINAPI XMemMapPhysicalPagesScatter(PVOID *virtual_address_array, ULONG_PTR number_of_pages, PULONG_PTR page_array);
BOOL kit_alias_slot_lazy(KIT_ROOT *r, ULONG_PTR window);
VOID kit_alias_evaluate(VOID);
BOOL kit_alias_write_back(KIT_ROOT *r, ULONG_PTR slot);
BOOL kit_alias_guard(PUCHAR page);
BOOL kit_alias_fill(PUCHAR page, KIT_ROOT *owner, ULONG_PTR i);
LONG CALLBACK kit_alias_veh(EXCEPTION_POINTERS *info);
BOOL kit_unmap_slot(KIT_ROOT *r, ULONG_PTR slot);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_adopt(UINT64 allocation_base, UINT64 region_size);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_release(UINT64 base, UINT64 size);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_release_watch(KIT_WINDOW_RELEASED cb);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_adopt_stats(UINT32 *live, UINT32 *regions, UINT32 *windows, UINT32 *released);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_at(UINT32 index, KIT_WINDOW *out);
__declspec(dllexport) UINT32 WINAPI xmem_kit_window_count(VOID);
__declspec(dllexport) UINT32 WINAPI xmem_kit_window_adopted_count(VOID);
__declspec(dllexport) BOOL WINAPI xmem_kit_window_of(UINT64 address, KIT_WINDOW *out);
BOOL kit_hook_title_virtual_free(VOID);
VOID kit_adopt_init_note(VOID);
extern volatile LONG g_xmem_free_calls;
extern volatile LONG g_xmem_free_default_calls;
extern volatile LONG g_xmem_free_physical_calls;
BOOL kit_hook_title_read_file(VOID);
BOOL kit_alias_touches(PVOID at, SIZE_T bytes);
ULONG_PTR kit_alias_prepare_write(PVOID at, SIZE_T bytes, BOOL skip_covered);
VOID kit_alias_finish_write(PVOID at, SIZE_T bytes, SIZE_T written);
__declspec(dllexport) PVOID WINAPI xmem_kit_arena_base(VOID);
__declspec(dllexport) SIZE_T WINAPI xmem_kit_arena_size(VOID);
__declspec(dllexport) BOOL WINAPI xmem_kit_is_physical_address(PVOID address);
__declspec(dllexport) ULONG_PTR WINAPI xmem_kit_page_of_address(PVOID address);
__declspec(dllexport) SIZE_T WINAPI xmem_kit_page_size(VOID);
__declspec(dllexport) PVOID WINAPI xmem_kit_resolve(ULONG_PTR page_number);
__declspec(dllexport) VOID WINAPI xmem_kit_stats(KIT_STATS *stats);
__declspec(dllexport) BOOL WINAPI xmem_kit_copy_bytes(UINT64 *out);
__declspec(dllexport) BOOL WINAPI xmem_kit_span_of(UINT64 address, KIT_SPAN_INFO *out);
__declspec(dllexport) BOOL WINAPI xmem_kit_budget_interval(UINT64 copied_bytes, UINT64 frames);
__declspec(dllexport) ULONG_PTR WINAPI xmem_kit_alias_flush(VOID);
__declspec(dllexport) BOOL WINAPI XMemTransferMemory(DWORD transfer_type, SIZE_T transfer_size);
__declspec(dllexport) BOOL WINAPI XMemIsToolsMemAvailable(VOID);
__declspec(dllexport) BOOL WINAPI XMemGetWorkingSetStatistics(DWORD working_set_flags, XMEM_WORKING_SET_STATISTICS *statistics);
__declspec(dllexport) PVOID WINAPI XMemAllocDefault(SIZE_T size, ULONGLONG attributes);
__declspec(dllexport) VOID WINAPI XMemFreeDefault(PVOID address, ULONGLONG attributes);
__declspec(dllexport) PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes);
__declspec(dllexport) VOID WINAPI XMemFree(PVOID address, ULONGLONG attributes);
PVOID kit_phys_alloc(SIZE_T size, SIZE_T alignment);
BOOL kit_phys_free(PVOID address);
VOID kit_phys_shutdown(void);
BOOL kit_ready(void);
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved);

#endif
