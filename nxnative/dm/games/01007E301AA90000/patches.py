# Professor Layton and the New World of Steam (01007E301AA90000): per-build patches for 1.0.1 (v65536).
# Ported from upstream seedds/nxnative (ue_malloc.py tls_virtual_calls + FMallocBinned3 constructor cut).
from nso_asm import B

CUTS = {
  # 1.0.1 (v65536) main: cut nninitStartup's FMallocBinned3 constructor call (main+0x21c4e8 -> main+0x8eaf0, 37 GiB pools);
  # hle_uemalloc.c installs the host malloc zone vtable into static object main+0x9b1a6c8 before guest code runs.
  'cfeb7d84b13a6ab5c49ad4eb4ab2ce3a': [
    (0x21c4e8, '82c9f997', '1f2003d5', 'nninitStartup: bl 0x8eaf0 (FMallocBinned3 constructor) -> nop; host allocator installed (hle_uemalloc.c)'),
  ],
}


def _tls_vtable_stubs(ctx):
  # Right after constructing static FMallocBinned3, nninitStartup registers two nn::os::SetMemoryAllocatorForThreadLocal
  # callbacks (main+0x21c520 and main+0x21c550) whose tail calls were devirtualized directly to FMallocBinned3::MallocExternal
  # (main+0x8fb60) and FreeExternal (main+0x905d0), bypassing the host vtable on main+0x9b1a6c8. Redirect each tail branch
  # through a 3-instruction vtable-dispatch thunk to UE5_6 slots 6 (Malloc) and 10 (Free).
  for off, orig, slot, label in (
    (0x21c548, '86cdf917', 6, 'TLS Malloc callback -> vtable slot 6 (Malloc)'),
    (0x21c57c, '15d0f917', 10, 'TLS Free callback -> vtable slot 10 (Free)'),
  ):
    ctx.site(off, orig)
    dst = ctx.here()
    ctx.emit(0xF9400010)                      # ldr x16, [x0]
    ctx.emit(0xF9400210 | (slot << 10))       # ldr x16, [x16, #slot*8]
    ctx.emit(0xD61F0200)                      # br x16
    ctx.put(off, [B(off, dst)], label)


STUBS = {
  'cfeb7d84b13a6ab5c49ad4eb4ab2ce3a': _tls_vtable_stubs,
}
