"""Exercise hot-block no-mprotect sync logic and state transitions offline."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class HotSyncTest(unittest.TestCase):
    def test_hot_block_promotion_probe_and_cooldown(self):
        cc = shutil.which('cc') or shutil.which('clang')
        if not cc:
            self.skipTest('a host C compiler is required')
        src = (ROOT / 'nxnative/dm/android/gfx_vk_core.c').read_text(encoding='utf8')
        hot_fn_start = src.index('static int hot_sync_on(void) {')
        sync_fn_start = src.index('static void vk_pools_sync_(VkCommandBuffer cb) {')
        end_sync = src.index('\n// Copied pools after a submission:', sync_fn_start)
        snippet = src[hot_fn_start:sync_fn_start] + src[sync_fn_start:end_sync]
        code = r'''
#define DM_RELEASE 1
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>

static void VKLOG(const char *fmt, ...) { (void)fmt; }
typedef void *VkCommandBuffer;
typedef struct { uint64_t lo, hi; uint8_t *shadow; int synced; uint64_t stamp, stamp0; const void *span; uint8_t *hot; size_t nhot; } vkpool_t;
static vkpool_t *g_pool[4];
static int g_npool;
static pthread_rwlock_t g_pool_mu = PTHREAD_RWLOCK_INITIALIZER;
static uint64_t g_now_val = 10;
static int g_dirty_blocks[8];
static int g_protect_calls, g_release_calls, g_since_calls;

static uint64_t g_sync_bytes, g_sync_full;
static uint64_t nvn_dirty_now(void) { return g_now_val; }
static const void *nvn_dirty_span(const void *a, size_t l) { (void)l; return a; }
static void nvn_dirty_protect(const void *a, size_t l) { (void)a; (void)l; g_protect_calls++; }
static void nvn_dirty_release(const void *a, size_t l) { (void)a; (void)l; g_release_calls++; }
static int nvn_dirty_since_span(const void *span, const void *a, size_t l, uint64_t stamp) {
    (void)span; (void)l; (void)stamp;
    g_since_calls++;
    uintptr_t off = (uintptr_t)a - g_pool[0]->lo;
    return g_dirty_blocks[off >> 16] != 0;
}
''' + snippet + r'''
int main(void) {
    enum { BLK = 64 << 10, NBLK = 3 };
    uint8_t *guest = calloc(NBLK, BLK);
    uint8_t *shadow = calloc(NBLK, BLK);
    vkpool_t p = {(uint64_t)(uintptr_t)guest, (uint64_t)(uintptr_t)guest + NBLK * BLK, shadow, 1, 5, 4, guest, NULL, 0};
    g_pool[0] = &p; g_npool = 1;
#ifdef _WIN32
    _putenv_s("DM_VK_HOT_SYNC", "1");
#else
    setenv("DM_VK_HOT_SYNC", "1", 1);
#endif

    // Block 0 stays dirty; block 1 is dirty once then cold; block 2 stays cold.
    g_dirty_blocks[0] = 1; g_dirty_blocks[1] = 1; g_dirty_blocks[2] = 0;
    guest[0] = 0x11; guest[BLK] = 0x22;
    vk_pools_sync_(NULL);
    assert(p.hot && p.hot[0] == 1 && p.hot[1] == 1 && p.hot[2] == 0);
    assert(g_protect_calls == 2 && g_release_calls == 0);
    assert(shadow[0] == 0x11 && shadow[BLK] == 0x22);

    // Second sync: block 0 promotes to hot (calls release once, no protect); block 1 goes cold.
    g_dirty_blocks[0] = 1; g_dirty_blocks[1] = 0;
    guest[0] = 0x33;
    g_protect_calls = g_release_calls = g_since_calls = 0;
    vk_pools_sync_(NULL);
    assert(p.hot[0] >= 2 && p.hot[0] < 130 && p.hot[1] == 0 && p.hot[2] == 0);
    assert(g_protect_calls == 0 && g_release_calls == 1);
    assert(shadow[0] == 0x33);

    // While block 0 is hot, even with g_dirty_blocks[0]=0 it copies without calling nvn_dirty_since_span or mprotect!
    g_dirty_blocks[0] = 0;
    guest[0] = 0x44;
    g_protect_calls = g_release_calls = g_since_calls = 0;
    vk_pools_sync_(NULL);
    assert(shadow[0] == 0x44);
    assert(g_protect_calls == 0 && g_release_calls == 0);
    assert(g_since_calls == 2);   // only blocks 1 and 2 checked!

    // Advance until block 0 probes (reaches 130 -> resets to 1 and protects).
    int probed = 0;
    for (int s = 0; s < 140; s++) {
        g_protect_calls = 0;
        vk_pools_sync_(NULL);
        if (g_protect_calls == 1) { probed = 1; assert(p.hot[0] == 1); break; }
    }
    assert(probed);

    // Next sync with block 0 cold -> demotes back to 0!
    vk_pools_sync_(NULL);
    assert(p.hot[0] == 0);

    free(p.hot); free(guest); free(shadow);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='hot-sync-') as directory:
            folder = Path(directory)
            c = folder / 'test.c'
            exe = folder / 'test.exe'
            c.write_text(code, encoding='utf8')
            r = subprocess.run([cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', str(c), '-o', str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
