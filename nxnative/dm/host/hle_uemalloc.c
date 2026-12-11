// Unreal Engine's allocator on a host malloc zone. Octopath Traveler 0's engine allocator is an FMallocBinned3 constructed in place in nninitStartup; its constructor reserves 37 GB of
// address space (74 pools of 512 MB), which an iPhone cannot give (about 5 GB without the extended virtual addressing entitlement), and its pools are too uneven to shrink (CUTS in
// the game's patches.py: the constructor call is cut). The host puts this vtable in the object instead: every FMemory allocation reaches it through the object (FPlatformMemory::BaseAllocator returns it,
// and the thread-local storage allocator calls its Malloc / Free slots), and the guest's own trivial functions stay in the slots that do nothing.
// The FMalloc slots (the engine's FMalloc interface, measured from the vtable and the thread-local callbacks): 0-1 destructors, 2-5 FExec, 6 Malloc, 7 TryMalloc, 8 Realloc, 9 TryRealloc, 10 Free, 11 QuantizeSize, 12 GetAllocationSize, 13 Trim, 14 SetupTLSCachesOnCurrentThread,
// 15 ClearAndDisableTLSCachesOnCurrentThread, 16 InitializeStatsMetadata, 17 UpdateStats, 18 GetAllocatorStats, 19 DumpAllocatorStats, 20 IsInternallyThreadSafe, 21 ValidateHeap,
// 22 GetDescriptiveName, 23-25 OnMallocInitialized / OnPreFork / OnPostFork (the thread-local callbacks main+0x12e80 / main+0x12ec0 call +0x30 and +0x50).
// Unreal Engine 4.27 (DRAGON QUEST VII Reimagined) has one FExec slot and no fork callbacks: 0-1 destructors, 2 Exec, 3 Malloc, 4 TryMalloc, 5 Realloc, 6 TryRealloc, 7 Free, 8 QuantizeSize,
// 9 GetAllocationSize, 10 Trim, 11 SetupTLSCachesOnCurrentThread, 12 ClearAndDisableTLSCachesOnCurrentThread, 13 InitializeStatsMetadata, 14 UpdateStats, 15 GetAllocatorStats,
// 16 DumpAllocatorStats, 17 IsInternallyThreadSafe, 18 ValidateHeap, 19 GetDescriptiveName, 20 OnMallocInitialized (main+0x5e4c0e8: TryMalloc / TryRealloc call +0x18 / +0x28, GCreateMalloc
// calls +0x88 and +0xa0; Free is main+0x10, which reads the pool base as GetAllocationSize does). Its allocator object is made at run time (GCreateMalloc mallocs it), so the host puts the
// vtable in at an observation gate right after the cut constructor call (OBS in the game's patches.py, OBS_UE_MALLOC: x19 = the object)
// Unreal Engine 5.6 (FINAL FANTASY RESONANCE) adds MallocZeroed / TryMallocZeroed after Free and two TLS cache calls after the setup, and two cached-memory queries at the end: 0-1 destructors,
// 2-5 FExec, 6 Malloc, 7 TryMalloc, 8 Realloc, 9 TryRealloc, 10 Free, 11 MallocZeroed, 12 TryMallocZeroed, 13 QuantizeSize, 14 GetAllocationSize, 15 Trim, 16 SetupTLSCachesOnCurrentThread,
// 17 MarkTLSCachesAsUsedOnCurrentThread, 18 MarkTLSCachesAsUnusedOnCurrentThread, 19 ClearAndDisableTLSCachesOnCurrentThread, 20 InitializeStatsMetadata, 21 UpdateStats, 22 GetAllocatorStats,
// 23 DumpAllocatorStats, 24 IsInternallyThreadSafe, 25 ValidateHeap, 26 GetDescriptiveName, 27-29 OnMallocInitialized / OnPreFork / OnPostFork, 30-31 the free cached memory sizes (main+0x67df800;
// the base FMalloc vtable main+0x67dff48 has 0 for the three pure slots 6 / 8 / 10, its 7 / 9 call +0x30 / +0x40, and its 11 and 12 are one function: +0x30, then memset). The zeroed slots
// keep the guest's function, which calls Malloc through the vtable
// Fixed addresses: each row runs only on the main build it was found in (AGENTS.md)
#include "hle.h"
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdatomic.h>

// Slot layouts: which slots the host fills, which drain the thread's freed ring, and which do nothing (0 ends either list); the others keep the guest's own functions
enum { UE5, UE4_27, UE5_6 };
// The builds and their offsets are the profile's ue_malloc.tsv (dm/games/game.py writes them into game_profile.h as DM_GAME_UE_MALLOC)
static const struct { int nslot, malloc_, try_malloc, realloc_, try_realloc, free_, quantize, get_size, trim[2], nothing[5]; } k_lay[] = {
    [UE5] = { 26, 6, 7, 8, 9, 10, 11, 12, { 13, 15 }, { 14, 19 } },             // trim: Trim, ClearAndDisableTLSCaches; nothing: SetupTLSCaches, DumpAllocatorStats
    [UE4_27] = { 21, 3, 4, 5, 6, 7, 8, 9, { 10, 12 }, { 11, 16 } },
    [UE5_6] = { 32, 6, 7, 8, 9, 10, 13, 14, { 15, 19 }, { 16, 17, 18, 23 } },   // trim: Trim, ClearAndDisableTLSCaches; nothing: Setup/Mark TLS caches, DumpAllocatorStats
};
static const struct { const char *build, *what; int layout; uint64_t obj, vtable, cut, pub_global, pub_ptr; } k_ue[] = {
#ifdef DM_GAME_UE_MALLOC
    DM_GAME_UE_MALLOC   // the profile's ue_malloc.tsv (dm/games/game.py)
#else
    { NULL }
#endif
};
#ifdef DM_GAME_UE_MALLOC
#define NUE DM_GAME_UE_MALLOC_N
#else
#define NUE 0
#endif
enum { NSLOT = 32 };

static malloc_zone_t *g_zone;
static _Atomic int64_t g_used, g_peak;   // bytes in use (usable sizes) and their high-water mark, for the [mem] line (one per 256 MB of new peak)
static void used(int64_t d) {
    int64_t after = atomic_fetch_add(&g_used, d) + d, peak = atomic_load(&g_peak);
    while (after > peak && !atomic_compare_exchange_weak(&g_peak, &peak, after)) {}
    if (after > peak && after >> 28 != peak >> 28) LOG("[mem] Unreal heap (host malloc zone) up to %.2f GB in use", after / 1073741824.0);
}
// Unreal's virtual allocator provides a 64 KiB-aligned base for span-sized blocks. Wwise masks an
// interior pointer to that boundary to find its header, even though it requests only 4 KiB alignment.
static size_t align_of(size_t n, uint32_t a) {
    size_t minimum = n >= 0x10000 ? 0x10000 : 16;
    return a > minimum ? a : minimum;
}
static bool zone_alignment_suffices(size_t alignment, size_t n) {
#ifdef __ANDROID__
    // Bionic can return an 8-byte aligned block for requests below 16 bytes.
    return alignment == 16 && n >= 16;
#else
    (void)n;
    return alignment == 16;
#endif
}
static void *alloc(size_t n, uint32_t a) {
    size_t alignment = align_of(n, a);
    void *p = zone_alignment_suffices(alignment, n) ? malloc_zone_malloc(g_zone, n ? n : 1) : malloc_zone_memalign(g_zone, alignment, n ? n : 1);
    if (p) used((int64_t)malloc_size(p));
    return p;
}
// FMallocBinned3 leaves a freed small block untouched in a per-thread, per-size-class cache until it is reused, and games depend on it: TMap::Add(Key, *Found) grows the map, freeing the
// block Found points into, and only then copies from it (SHIN MEGAMI TENSEI V: Vengeance's battle tasks), and XSAPI/Xal in Grounded reads a 16-byte XTaskQueue handle after closing it across
// intervening allocations. Each thread keeps power-of-two size-class rings up to FREED_MAX intact (8 KiB per class for 16..512 B, 16 slots for 1..4 KiB, 8 slots for 8..32 KiB: at most
// 608 KiB of blocks per allocating thread), and really frees the displaced block. Thread exit, Trim and TLS-cache teardown drain every ring (ported from seedds/nxnative b2961806).
enum { FREED_MAX = 32 << 10, FREED_CLASSES = 12, FREED_SLOTS = 1080 };
static const struct { uint16_t off, mask; } k_freed_ring[FREED_CLASSES] = {
    {    0, 511 },   // <= 16 B   (8 KiB)
    {  512, 255 },   // <= 32 B   (8 KiB)
    {  768, 127 },   // <= 64 B   (8 KiB)
    {  896,  63 },   // <= 128 B  (8 KiB)
    {  960,  31 },   // <= 256 B  (8 KiB)
    {  992,  15 },   // <= 512 B  (8 KiB)
    { 1008,  15 },   // <= 1 KiB  (16 KiB)
    { 1024,  15 },   // <= 2 KiB  (32 KiB)
    { 1040,  15 },   // <= 4 KiB  (64 KiB)
    { 1056,   7 },   // <= 8 KiB  (64 KiB)
    { 1064,   7 },   // <= 16 KiB (128 KiB)
    { 1072,   7 },   // <= 32 KiB (256 KiB)
};
typedef struct { void *slots[FREED_SLOTS]; uint32_t next[FREED_CLASSES]; } ue_freed_ring_t;
static unsigned freed_class(size_t n) {
    if (n <= 16) return 0;
    return (unsigned)(sizeof(unsigned) * 8 - 4 - (size_t)__builtin_clz((unsigned)(n - 1)));
}
static pthread_key_t g_freed_key;
static pthread_once_t g_freed_once = PTHREAD_ONCE_INIT;
static int g_freed_key_ready;
static void freed_ring_destroy(void *arg) {
    ue_freed_ring_t *r = arg;
    if (g_zone) {
        for (unsigned i = 0; i < FREED_SLOTS; i++) if (r->slots[i]) malloc_zone_free(g_zone, r->slots[i]);
    }
    free(r);
}
static void freed_key_init(void) { g_freed_key_ready = pthread_key_create(&g_freed_key, freed_ring_destroy) == 0; }
static ue_freed_ring_t *freed_ring_get(bool create) {
    pthread_once(&g_freed_once, freed_key_init);
    if (!g_freed_key_ready) return NULL;
    ue_freed_ring_t *r = pthread_getspecific(g_freed_key);
    if (!r && create) {
        r = calloc(1, sizeof *r);
        if (r && pthread_setspecific(g_freed_key, r) != 0) { free(r); r = NULL; }
    }
    return r;
}
static void ue_freed_drain_thread(void) {
    ue_freed_ring_t *r = freed_ring_get(false);
    if (!r) return;
    pthread_setspecific(g_freed_key, NULL);
    freed_ring_destroy(r);
}
static void release(void *p) {
    if (!p) return;
    size_t n = malloc_size(p);
    used(-(int64_t)n);
    if (n <= FREED_MAX) {
        ue_freed_ring_t *r = freed_ring_get(true);
        if (r) {
            unsigned c = freed_class(n);
            unsigned i = k_freed_ring[c].off + (r->next[c]++ & k_freed_ring[c].mask);
            void *old = r->slots[i];
            r->slots[i] = p;
            p = old;
        }
    }
    if (p) malloc_zone_free(g_zone, p);
}
static void *realloc_aligned(void *p, size_t n, uint32_t a) {
    if (!p) return alloc(n, a);
    if (!n) { release(p); return NULL; }
    size_t old = malloc_size(p);
    size_t alignment = align_of(n, a);
    if (old <= FREED_MAX) {
        if (n <= old && (n > old / 2 || malloc_good_size(n) >= old) && !((uintptr_t)p & (alignment - 1))) return p;
        void *moved = alloc(n, a); if (!moved) return NULL;
        memcpy(moved, p, old < n ? old : n); release(p); return moved;
    }
    if (zone_alignment_suffices(alignment, n)) { void *q = malloc_zone_realloc(g_zone, p, n); if (q) used((int64_t)malloc_size(q) - (int64_t)old); return q; }
    if (!((uintptr_t)p & (alignment - 1)) && old >= n) return p;
    void *q = alloc(n, a); if (!q) return NULL;
    memcpy(q, p, old < n ? old : n); release(p); return q;
}

static void *m_Malloc(void *self, size_t n, uint32_t a) {
    (void)self; void *p = alloc(n, a);
    if (!p) die("Unreal heap: out of memory (%zu bytes, alignment %u, %.2f GB in use)", n, a, atomic_load(&g_used) / 1073741824.0);
    return p;
}
static void *m_TryMalloc(void *self, size_t n, uint32_t a) { (void)self; return alloc(n, a); }
static void *m_Realloc(void *self, void *p, size_t n, uint32_t a) {
    (void)self; void *q = realloc_aligned(p, n, a);
    if (!q && n) die("Unreal heap: out of memory in Realloc (%zu bytes, alignment %u, %.2f GB in use)", n, a, atomic_load(&g_used) / 1073741824.0);
    return q;
}
static void *m_TryRealloc(void *self, void *p, size_t n, uint32_t a) { (void)self; return realloc_aligned(p, n, a); }
static void m_Free(void *self, void *p) { (void)self; release(p); }
static size_t m_QuantizeSize(void *self, size_t n, uint32_t a) { (void)self; (void)a; return malloc_good_size(n); }
static bool m_GetAllocationSize(void *self, void *p, size_t *out) { (void)self; if (!p) return false; *out = malloc_size(p); return true; }
static void m_Trim(void *self) { (void)self; ue_freed_drain_thread(); }
static void m_Nothing(void *self) { (void)self; }   // Setup/Mark TLS caches, DumpAllocatorStats
static void *g_vt[NSLOT];
static const char *g_what;

// Observation gate OBS_UE_MALLOC: the allocator object GCreateMalloc just made (x19), before anything calls it
static void obj_made(const uint64_t *regs) {
    *(void **)(uintptr_t)regs[19] = g_vt;
    static int once; if (!once++) LOG("%s: Unreal's allocator (FMallocBinned3, made at run time at %#llx) runs on a host malloc zone", g_what, (unsigned long long)regs[19]);
}

// Called once the modules are loaded and relocated, before any guest code runs
void dm_ue_malloc_install(void) {
    for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "main"))
        for (int k = 0; k < NUE; k++) if (!strcmp(g_mod[i].build_id, k_ue[k].build)) {
            uint8_t *b = g_mod[i].base; int L = k_ue[k].layout;
            if (*(uint32_t *)(b + k_ue[k].cut) != 0xd503201f) { LOG("[RED] %s: main is rewritten without the allocator cut (its patches.py): Unreal's own FMallocBinned3 runs", k_ue[k].what); return; }
            if (!k_ue[k].obj && !gate_obs_present(OBS_UE_MALLOC)) { LOG("[RED] %s: main is rewritten without the allocator gate (OBS of its patches.py): the allocator would have no vtable", k_ue[k].what); return; }
            memcpy(g_vt, b + k_ue[k].vtable, sizeof g_vt[0] * k_lay[L].nslot);   // the relocated vtable: the trivial slots stay the guest's
            g_vt[k_lay[L].malloc_] = (void *)m_Malloc; g_vt[k_lay[L].try_malloc] = (void *)m_TryMalloc; g_vt[k_lay[L].realloc_] = (void *)m_Realloc;
            g_vt[k_lay[L].try_realloc] = (void *)m_TryRealloc; g_vt[k_lay[L].free_] = (void *)m_Free;
            g_vt[k_lay[L].quantize] = (void *)m_QuantizeSize; g_vt[k_lay[L].get_size] = (void *)m_GetAllocationSize;
            for (int s = 0; s < 2 && k_lay[L].trim[s]; s++) g_vt[k_lay[L].trim[s]] = (void *)m_Trim;
            for (int s = 0; s < 5 && k_lay[L].nothing[s]; s++) g_vt[k_lay[L].nothing[s]] = (void *)m_Nothing;
            g_zone = malloc_create_zone(0, 0); malloc_set_zone_name(g_zone, "guest Unreal heap"); g_what = k_ue[k].what;
            if (!k_ue[k].obj) { gate_obs_set(OBS_UE_MALLOC, obj_made); continue; }
            *(void **)(b + k_ue[k].obj) = g_vt;
            if (k_ue[k].pub_global) {
                *(void **)(b + k_ue[k].pub_global) = b + k_ue[k].obj;
                if (k_ue[k].pub_ptr) *(void **)(b + k_ue[k].pub_ptr) = b + k_ue[k].pub_global;
            }
            LOG("%s: Unreal's allocator (FMallocBinned3 at main+%#llx) runs on a host malloc zone", k_ue[k].what, (unsigned long long)k_ue[k].obj);
        }
}
