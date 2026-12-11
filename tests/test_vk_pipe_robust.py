"""Exercise VK_EXT_pipeline_robustness bitmask and device gate logic."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from porter.toolchain import find_ndk

ROOT = Path(__file__).resolve().parents[1]


class PipeRobustTest(unittest.TestCase):
    def test_robust_mask_mapping(self):
        cc = shutil.which('cc') or shutil.which('clang')
        ndk, _ = find_ndk()
        headers = next(ndk.glob('toolchains/llvm/prebuilt/*/sysroot/usr/include'), None) if ndk else None
        if not cc or not headers:
            self.skipTest('host compiler and Vulkan headers required')
        src = (ROOT / 'nxnative/dm/android/gfx_vk_exec_pipelines.inc').read_text(encoding='utf8')
        start = src.index('static uint32_t pipe_robust_mask(void) {')
        end = src.index('\nstatic VkPipeline build_pipeline(', start)
        snippet = src[start:end]
        code = r'''
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
static void VKLOG(const char *fmt, ...) { (void)fmt; }
''' + snippet + r'''
int main(int argc, char **argv) {
    assert(argc == 2);
#ifdef _WIN32
    if (argv[1][0] != '-') _putenv_s("DM_VK_ROBUST_MASK", argv[1]);
    else _putenv("DM_VK_ROBUST_MASK=");
#else
    if (argv[1][0] != '-') setenv("DM_VK_ROBUST_MASK", argv[1], 1);
    else unsetenv("DM_VK_ROBUST_MASK");
#endif
    VkPipelineRobustnessCreateInfoEXT pr;
    int sentinel = 42;
    uint32_t m = pipe_robust_mask();
    fill_pipe_robust(&pr, &sentinel, 0);
    assert(pr.sType == VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT && pr.pNext == &sentinel);
    assert(pr.images == VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT);
    assert(pr.vertexInputs == ((m & 1) ? VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT : VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT));
    assert(pr.uniformBuffers == ((m & 2) ? VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT : VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT));
    assert(pr.storageBuffers == ((m & 4) ? VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT : VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT));
    fill_pipe_robust(&pr, NULL, 1);
    assert(pr.vertexInputs == VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT);
    assert(pr.uniformBuffers == ((m & 8) ? VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT : VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT));
    assert(pr.storageBuffers == ((m & 8) ? VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT : VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT));
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='pipe-robust-') as directory:
            folder = Path(directory)
            c = folder / 'test.c'
            exe = folder / 'test.exe'
            c.write_text(code, encoding='utf8')
            r = subprocess.run([cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                                '-idirafter', str(headers), str(c), '-o', str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            for arg in ('-', '0', '1', '2', '4', '8', '0xf'):
                r = subprocess.run([str(exe), arg], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, f'mask={arg}: ' + r.stdout + r.stderr)
