"""A pool removed while its pages are being protected must not leave read-only pages that no live range owns.

The real nvn_dirty.c is compiled on the host with mprotect, the Mach clock and the host hooks stubbed. A hook placed on the protect's first
page-state compare-and-swap (after its range lookup) runs nvn_dirty_remove_range on another thread: with protection and removal serialized the
removal waits and then unprotects; the previous code (negative control) let the removal finish in that window and left the pages read-only.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DIRTY = ROOT / 'nxnative/dm/gfx/nvn/nvn_dirty.c'
HEADER = ROOT / 'nxnative/dm/gfx/nvn/nvn_dirty.h'

DM_H = r'''
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LOG(...) do { fprintf(stderr, "[dm] " __VA_ARGS__); fputc('\n', stderr); } while (0)
void die(const char *fmt, ...);
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc));
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len));
'''
MMAN_H = r'''
#pragma once
#include <stddef.h>
#define PROT_READ 1
#define PROT_WRITE 2
int mprotect(void *addr, size_t len, int prot);
'''
MACH_H = r'''
#pragma once
#include <stdint.h>
#include <time.h>
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t, *mach_timebase_info_t;
static inline int mach_timebase_info(mach_timebase_info_t tb) { tb->numer = 1; tb->denom = 1; return 0; }
static inline uint64_t mach_absolute_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
'''
HARNESS = r'''
#include <stdatomic.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static pthread_t armed_thread; static _Atomic int armed; static void cas_hook(void);
#undef atomic_compare_exchange_strong
#define atomic_compare_exchange_strong(o, e, d) (cas_hook(), atomic_compare_exchange_strong_explicit((o), (e), (d), memory_order_seq_cst, memory_order_seq_cst))
#define getpagesize test_getpagesize
static int test_getpagesize(void);
#include "gfx/nvn/nvn_dirty.c"
enum { PG = 16384, NP = 16 };
static uint8_t storage[(NP + 1) * PG], *mem;   // (mem: page-aligned inside storage; PE objects align to 8 KB at most)
static _Atomic int prot_of[NP];   // 1 = read-only, as the mock mprotect left it
static int test_getpagesize(void) { return PG; }
int mprotect(void *a, size_t n, int prot) {
    size_t p0 = (size_t)((uint8_t *)a - mem) / PG, np = n / PG;
    if (p0 + np > NP) { fprintf(stderr, "mprotect outside the buffer\n"); abort(); }
    for (size_t i = 0; i < np; i++) atomic_store(&prot_of[p0 + i], prot == PROT_READ);
    return 0;
}
void die(const char *fmt, ...) { fprintf(stderr, "die: %s\n", fmt); abort(); }
void dm_fault_hook_register(int (*fn)(void *, int, void *)) { (void)fn; }
void dm_guest_write_prep_register(void (*fn)(void *, size_t)) { (void)fn; }
static _Atomic int removed;
static void *remover(void *unused) { (void)unused; nvn_dirty_remove_range(mem); atomic_store(&removed, 1); return NULL; }
static int removed_while_protecting = -1;
static void cas_hook(void) {   // the protecting thread, right before its first page-state change: a pool finalize on another thread now
    if (!atomic_load(&armed) || !pthread_equal(pthread_self(), armed_thread)) return;
    atomic_store(&armed, 0);
    pthread_t t; if (pthread_create(&t, NULL, remover, NULL)) abort(); pthread_detach(t);
    for (int i = 0; i < 300 && !atomic_load(&removed); i++) { struct timespec s = {0, 1000000}; nanosleep(&s, NULL); }
    removed_while_protecting = atomic_load(&removed);
}
static range_t *busy_range; static _Atomic int busy_released;
static void *unprotect_lands(void *unused) {   // another thread's unprotect of page 3 finishing: BUSY -> NONE (writable)
    (void)unused; struct timespec s = {0, 20000000}; nanosleep(&s, NULL);
    atomic_store(&prot_of[3], 0); atomic_store(&busy_range->state[3], PG_NONE); atomic_store(&busy_released, 1); return NULL;
}
static int busy_mode(void) {   // a BUSY page inside the span is waited out and protected, not skipped
    nvn_dirty_add_range(mem, NP * PG);
    busy_range = find_span((uintptr_t)mem, PG); if (!busy_range) return 10;
    atomic_store(&busy_range->state[3], PG_BUSY); atomic_store(&prot_of[3], 1);
    pthread_t t; if (pthread_create(&t, NULL, unprotect_lands, NULL)) return 11;
    nvn_dirty_protect(mem + 2 * PG, 3 * PG);
    pthread_join(t, NULL);
    printf("busy: released=%d page3_state=%d page3_read_only=%d page2=%d page4=%d\n", atomic_load(&busy_released), atomic_load(&busy_range->state[3]),
           atomic_load(&prot_of[3]), atomic_load(&prot_of[2]), atomic_load(&prot_of[4]));
    return atomic_load(&busy_range->state[3]) == PG_PROT && atomic_load(&prot_of[3]) && atomic_load(&prot_of[2]) && atomic_load(&prot_of[4]) ? 0 : 12;
}
int main(int argc, char **argv) {
    mem = (uint8_t *)(((uintptr_t)storage + PG - 1) & ~(uintptr_t)(PG - 1));
    if (argc > 1 && !strcmp(argv[1], "busy")) return busy_mode();
    nvn_dirty_add_range(mem, NP * PG);
    if (!nvn_dirty_tracked(mem, 4 * PG)) { fprintf(stderr, "range not registered\n"); return 2; }
    armed_thread = pthread_self(); atomic_store(&armed, 1);
    nvn_dirty_protect(mem + 2 * PG, 3 * PG);   // as a copied-pool sync or a texture upload does
    for (int i = 0; i < 2000 && !atomic_load(&removed); i++) { struct timespec s = {0, 1000000}; nanosleep(&s, NULL); }
    int stale = 0; for (int i = 0; i < NP; i++) stale += atomic_load(&prot_of[i]);
    printf("removed_while_protecting=%d removed=%d tracked=%d read_only_pages=%d\n", removed_while_protecting, atomic_load(&removed),
           nvn_dirty_tracked(mem, 4 * PG), stale);
    if (removed_while_protecting != 0 || !atomic_load(&removed) || nvn_dirty_tracked(mem, 4 * PG) || stale) return 1;
    // after removal nothing is protected any more, and a new pool over the same memory starts clean
    nvn_dirty_protect(mem, 4 * PG); for (int i = 0; i < NP; i++) if (atomic_load(&prot_of[i])) return 3;
    nvn_dirty_add_range(mem, NP * PG); nvn_dirty_protect(mem, PG); if (!atomic_load(&prot_of[0])) return 4;
    return 0;
}
'''


def build_and_run(cc, source_text, mode=None):
    with tempfile.TemporaryDirectory(prefix='dirty-race-') as directory:
        root = Path(directory)
        (root / 'gfx/nvn').mkdir(parents=True); (root / 'host').mkdir(); (root / 'inc/sys').mkdir(parents=True); (root / 'inc/mach').mkdir(parents=True)
        (root / 'gfx/nvn/nvn_dirty.c').write_text(source_text, encoding='utf-8')
        (root / 'gfx/nvn/nvn_dirty.h').write_text(HEADER.read_text(encoding='utf-8'), encoding='utf-8')
        (root / 'host/dm.h').write_text(DM_H, encoding='utf-8')
        (root / 'inc/sys/mman.h').write_text(MMAN_H, encoding='utf-8')
        (root / 'inc/mach/mach_time.h').write_text(MACH_H, encoding='utf-8')
        (root / 'harness.c').write_text(HARNESS, encoding='utf-8')
        exe = root / 'check.exe'
        built = subprocess.run([cc, '-std=gnu11', '-O1', '-pthread', '-w', '-I', str(root), '-I', str(root / 'inc'), str(root / 'harness.c'), '-o', str(exe)],
                               capture_output=True, text=True, timeout=120)
        if built.returncode:
            return None, built.stdout + built.stderr
        run = subprocess.run([str(exe)] + ([mode] if mode else []), capture_output=True, text=True, timeout=60)
        return run.returncode, run.stdout + run.stderr


class DirtyRemoveRace(unittest.TestCase):
    def setUp(self):
        self.cc = shutil.which('cc') or shutil.which('clang')
        if not self.cc:
            self.skipTest('a host C compiler is required')

    def test_protect_and_removal_are_serialized(self):
        code, output = build_and_run(self.cc, DIRTY.read_text(encoding='utf-8'))
        self.assertEqual(code, 0, output)
        self.assertIn('removed_while_protecting=0', output)

    def test_busy_page_is_waited_out_and_protected(self):
        code, output = build_and_run(self.cc, DIRTY.read_text(encoding='utf-8'), 'busy')
        self.assertEqual(code, 0, output)
        source = DIRTY.read_text(encoding='utf-8')
        skipped = source.replace('        if (!took && i <= q && st == PG_BUSY && busy_wait(r, i)) i--;   // this page again\n', '')
        self.assertNotEqual(skipped, source)
        code, output = build_and_run(self.cc, skipped, 'busy')   # negative control: the page is skipped and stays writable
        self.assertEqual(code, 12, output)

    def test_negative_control_previous_protect(self):
        source = DIRTY.read_text(encoding='utf-8')
        start = source.index('void nvn_dirty_protect(const void *addr, size_t len) {')
        end = source.index('uint64_t nvn_dirty_now(void)', start)
        body = source[start:end].replace('pthread_mutex_lock(&g_slot_mu);', '').replace('pthread_mutex_unlock(&g_slot_mu);', '')
        self.assertNotEqual(body, source[start:end])
        unlocked = source[:start] + body + source[end:]
        code, output = build_and_run(self.cc, unlocked)
        self.assertIsNotNone(code, output)
        self.assertNotEqual(code, 0, 'the race was not reproduced without the lock: ' + output)
        self.assertIn('removed_while_protecting=1', output)
        self.assertIn('tracked=0 read_only_pages=3', output)   # the crash's precondition: read-only pages no live range owns


if __name__ == '__main__':
    unittest.main()
