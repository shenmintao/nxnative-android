import hashlib
import os
import re
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / 'nxnative' / 'dm' / 'tools'
GFX_TOOLS = ROOT / 'nxnative' / 'dm' / 'gfx' / 'tools'
ANDROID_TOOLS = ROOT / 'nxnative' / 'dm' / 'android' / 'tools'
GAMES = ROOT / 'nxnative' / 'dm' / 'games'
SCRIPTS = ROOT / 'nxnative' / 'scripts'
for p in (TOOLS, GFX_TOOLS, ANDROID_TOOLS, GAMES, SCRIPTS):
    if str(p) not in sys.path:
        sys.path.insert(0, str(p))

import dmsh_ampere
import fps_target
import game as dm_game
import nso
import pack_nup
import romfs_image
import zbic


def _make_nso(text: bytes, ro: bytes, data: bytes, *, zstd: bool = False) -> bytes:
    """Build a minimal valid NSO0 binary (uncompressed or ZBIC-compressed)."""
    text_mo = 0
    ro_mo = (len(text) + 0xFFF) & ~0xFFF
    data_mo = (ro_mo + len(ro) + 0xFFF) & ~0xFFF
    segs = [(text_mo, text), (ro_mo, ro), (data_mo, data)]
    flags = 0x38  # check hashes for all 3 segments
    if zstd:
        flags |= nso.NSO_ZSTD | 0x7  # compressed + ZBIC bit
        blobs = [zbic.compress(raw) for _, raw in segs]
    else:
        blobs = [raw for _, raw in segs]
    hdr = bytearray(0x100)
    hdr[0:4] = b'NSO0'
    struct.pack_into('<I', hdr, 0x0C, flags)
    fo = 0x100
    for i, ((mo, raw), blob) in enumerate(zip(segs, blobs)):
        struct.pack_into('<III', hdr, 0x10 + i * 0x10, fo, mo, len(raw))
        struct.pack_into('<I', hdr, 0x60 + i * 4, len(blob))
        hdr[0xA0 + i * 0x20 : 0xA0 + (i + 1) * 0x20] = hashlib.sha256(raw).digest()
        fo += len(blob)
    hdr[0x40:0x50] = bytes.fromhex('0123456789abcdef0123456789abcdef')
    return bytes(hdr) + b''.join(blobs)


def _make_nup(title_id: int, exefs_files: dict[str, bytes], romfs_files: dict[str, bytes]) -> bytes:
    """Build a minimal valid NUP v1 container with one base package (exefs + romfs)."""
    pool = bytearray()

    def add_name(s: str) -> tuple[int, int]:
        b = s.encode('utf-8')
        off = len(pool)
        pool.extend(b)
        return off, len(b)

    # Dirs: 0=root, 1=exefs, 2=romfs
    # Files: exefs_files..., romfs_files...
    n_dirs = 3
    file_items = list(exefs_files.items()) + list(romfs_files.items())
    n_exefs = len(exefs_files)
    n_files = len(file_items)

    # Child slots: root -> [1, 2]; exefs -> [3..3+n_exefs); romfs -> [3+n_exefs..3+n_files)
    slots = [1, 2] + list(range(3, 3 + n_exefs)) + list(range(3 + n_exefs, 3 + n_files))
    dir_specs = [
        (add_name(''), 0, 2),
        (add_name('exefs'), 2, n_exefs),
        (add_name('romfs'), 2 + n_exefs, len(romfs_files)),
    ]
    file_name_specs = [add_name(k) for k, _ in file_items]

    # Compute TOC size and blob start (16-byte aligned)
    toc_hdr_and_recs = (
        pack_nup.TOC.size
        + pack_nup.PKG.size
        + n_dirs * pack_nup.DIR.size
        + n_files * pack_nup.FILE.size
    )
    slots_bytes = struct.pack(f'<{len(slots)}I', *slots)
    pool_off = toc_hdr_and_recs + len(slots_bytes)
    toc_size = pool_off + len(pool)
    toc_off = pack_nup.SUPER.size
    blob_off = (toc_off + toc_size + 15) & ~15

    # Lay out file blobs (16-byte aligned)
    blobs = bytearray()
    file_recs = []
    for (noff, nlen), (_, payload) in zip(file_name_specs, file_items):
        if payload:
            while len(blobs) % 16:
                blobs.append(0)
            eoff = blob_off + len(blobs)
            blobs.extend(payload)
            esz = len(payload)
        else:
            eoff = 0
            esz = 0
        sha = hashlib.sha256(payload).digest()
        file_recs.append(pack_nup.FILE.pack(noff, nlen, len(payload), eoff, esz, sha, 0, 0, 0))

    pkg_rec = pack_nup.PKG.pack(title_id, 0, 1, 2, 0, pack_nup.BASE, 0, 0, 0, 0, 0)
    dir_recs = [pack_nup.DIR.pack(noff, nlen, first, count, 0) for (noff, nlen), first, count in dir_specs]
    toc_hdr = pack_nup.TOC.pack(b'TOC\x01', 1, n_dirs, n_files, pool_off, len(pool), 0)
    toc = toc_hdr + pkg_rec + b''.join(dir_recs) + b''.join(file_recs) + slots_bytes + bytes(pool)
    assert len(toc) == toc_size

    pad_before_blob = b'\x00' * (blob_off - (toc_off + toc_size))
    total_size = blob_off + len(blobs)
    super_hdr = pack_nup.SUPER.pack(
        b'NUP\x01',
        pack_nup.SUPER.size,
        0,
        toc_off,
        toc_size,
        hashlib.sha256(toc).digest(),
        blob_off,
        total_size,
        1,
        0,
        b'\x11' * 16,
        b'\x00' * 32,
    )
    return super_hdr + toc + pad_before_blob + bytes(blobs)


class TestSwitch2Support(unittest.TestCase):
    def test_nso_zbic_roundtrip(self):
        text = b'\x1f\x20\x03\xd5' * 256  # NOPs
        ro = b'spec: Ounce\x00' + b'A' * 100
        data = b'\xde\xad\xbe\xef' * 64
        blob = _make_nso(text, ro, data, zstd=True)
        mod = nso.load(blob, 'test_zbic')
        self.assertEqual(bytes(mod.image[: len(text)]), text)
        ro_off = mod.segments[1][0]
        data_off = mod.segments[2][0]
        self.assertEqual(bytes(mod.image[ro_off : ro_off + len(ro)]), ro)
        self.assertEqual(bytes(mod.image[data_off : data_off + len(data)]), data)

    def test_romfs_image_roundtrip(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / 'romfs'
            (src / 'Shaders').mkdir(parents=True)
            (src / 'Fs.bin.zst').write_bytes(b'hello-romfs')
            (src / 'Shaders' / 'a.bfsha.zst').write_bytes(b'\x00\x01\x02\x03' * 32)
            (src / '.listing').write_bytes(b'ftp-artifact-ignored')
            out = Path(td) / 'RomFS.img'
            romfs_image.pack(str(src), str(out))
            raw = out.read_bytes()
            magic, idx_off, idx_sz, count = romfs_image.HEAD.unpack_from(raw, 0)
            self.assertEqual(magic, b'DMROMFS1')
            self.assertEqual(idx_off + idx_sz, len(raw))
            # root + Fs.bin.zst + Shaders + a.bfsha.zst = 4 (.listing excluded)
            self.assertEqual(count, 4)
            names_off = idx_off + count * romfs_image.ENT.size
            found = {}
            for i in range(count):
                a, b, noff, nlen, kind, fl = romfs_image.ENT.unpack_from(raw, idx_off + i * romfs_image.ENT.size)
                name = raw[names_off + noff : names_off + noff + nlen].decode()
                if kind == 1:
                    found[name] = raw[a : a + b]
            self.assertEqual(found['Fs.bin.zst'], b'hello-romfs')
            self.assertEqual(found['a.bfsha.zst'], b'\x00\x01\x02\x03' * 32)
            self.assertNotIn('.listing', found)

    def test_nup_parse_and_inspect(self):
        from porter import pipeline

        with tempfile.TemporaryDirectory() as td:
            main_nso = _make_nso(b'\x1f\x20\x03\xd5' * 16, b'spec: Ounce\x00', b'\x00' * 16, zstd=True)
            npdm = bytearray(0x100)
            npdm[0:4] = b'META'
            struct.pack_into('<II', npdm, 0x70, 0x80, 0x40)
            npdm[0x80:0x84] = b'ACI0'
            struct.pack_into('<Q', npdm, 0x90, 0x04007EF01F8AE000)
            nup_path = Path(td) / 'fe_test.nup'
            nup_path.write_bytes(
                _make_nup(
                    0x04007EF01F8AE000,
                    {'main': main_nso, 'main.npdm': bytes(npdm)},
                    {'Fs.bin.zst': b'payload-bytes'},
                )
            )
            nup = pack_nup.Nup(nup_path)
            try:
                self.assertEqual(len(nup.packages), 1)
                self.assertEqual(nup.packages[0].title_id, 0x04007EF01F8AE000)
            finally:
                nup.close()

            meta = pipeline.inspect(nup_path)
            self.assertEqual(meta['title_id'], '04007EF01F8AE000')

    def test_nvn2_shader_key_hash_and_constants_sync(self):
        # Verify NVN2 72-byte shader control header hashing zeroes bytes 0x30..0x34 consistently
        ctl1 = bytearray(0x60)
        struct.pack_into('<II', ctl1, 0x00, dmsh_ampere.CTL_MAGIC, dmsh_ampere.CTL_VERSION)
        struct.pack_into('<I', ctl1, 0x30, 0x11223344)
        struct.pack_into('<I', ctl1, 0x38, 0x200)
        struct.pack_into('<II', ctl1, 0x40, 0x200, 0x300)
        ctl1[dmsh_ampere.EARLY_FRAGMENT_TESTS] = 1

        ctl2 = bytearray(ctl1)
        struct.pack_into('<I', ctl2, 0x30, 0xAABBCCDD)

        self.assertTrue(dmsh_ampere.is_nvn2(bytes(ctl1)))
        self.assertEqual(dmsh_ampere.inst_len(bytes(ctl1)), 0x200)
        self.assertEqual(dmsh_ampere.code_len(bytes(ctl1)), 0x300)
        self.assertTrue(dmsh_ampere.early_fragment_tests(bytes(ctl1)))
        self.assertEqual(dmsh_ampere.c1_segment(bytes(ctl1), b'\xaa' * 0x200 + b'\xbb' * 0x100), b'\xbb' * 0x100)

        with mock.patch.dict(os.environ, {'DM_GAME': '04007EF01F8AE000'}):
            import shader_split

            k1 = shader_split.key_ctl(bytes(ctl1))
            k2 = shader_split.key_ctl(bytes(ctl2))
        self.assertEqual(k1, k2)
        self.assertEqual(len(k1), 0x48)
        self.assertEqual(k1[0x30:0x34], b'\x00\x00\x00\x00')

        # Cross-check C header constants vs Python shader_vk constants
        gfx_vk_h = (ROOT / 'nxnative' / 'dm' / 'android' / 'gfx_vk.h').read_text(encoding='utf-8')
        nvn_obj_h = (ROOT / 'nxnative' / 'dm' / 'gfx' / 'nvn' / 'nvn_obj.h').read_text(encoding='utf-8')
        shader_vk_py = (ANDROID_TOOLS / 'shader_vk.py').read_text(encoding='utf-8')
        m_rk = re.search(r'enum\s*\{\s*(RK_SUPPORT[^}]+)\};', gfx_vk_h)
        self.assertIsNotNone(m_rk)
        rk_names = [tok.split('=')[0].strip() for tok in m_rk.group(1).split(',') if tok.strip()]
        self.assertEqual(rk_names.index('RK_SBUF_PUSH'), 17)
        self.assertIn("'sbuf_push': 17", shader_vk_py)
        self.assertRegex(nvn_obj_h, r'#define\s+DMSH_PUSH_BANK\s+24\b')
        self.assertRegex(nvn_obj_h, r'#define\s+DMSH_C0_DISPATCH_NVN2\s+4\b')

    def test_fe_fortunes_weave_profile_and_nvn_nops_disjoint(self):
        cfg = dm_game.load('04007EF01F8AE000')
        self.assertEqual(cfg.title_id, 0x04007EF01F8AE000)
        self.assertEqual(cfg.get('fps_target'), '60')
        self.assertEqual(cfg.get('depth_mode'), 'zero')
        self.assertEqual(cfg.get('modules').split(), ['main', 'subsdk2', 'sdk'])
        self.assertEqual(int(cfg.get('app_pool'), 0), 0x240000000)
        self.assertTrue(callable(fps_target.find))

        # Verify g_nops[] in hle_nvn.c never duplicates any registered NVN_H / NVN_NOPROTO / HLE_FORCE
        hle_nvn = (ROOT / 'nxnative' / 'dm' / 'gfx' / 'nvn' / 'hle_nvn.c').read_text(encoding='utf-8')
        implemented = set(re.findall(r'\bNVN_(?:H|NOPROTO)\s*\(\s*([A-Za-z0-9_]+)', hle_nvn))
        implemented |= set(re.findall(r'\bHLE_FORCE\s*\(\s*"([^"]+)"', hle_nvn))
        m = re.search(r'static\s+const\s+char\s*\*\s*const\s+g_nops\s*\[\]\s*=\s*\{(.*?)\};', hle_nvn, re.S)
        self.assertIsNotNone(m, 'g_nops[] table not found in hle_nvn.c')
        nops = set(re.findall(r'"([^"]+)"', m.group(1)))
        overlap = implemented & nops
        self.assertEqual(overlap, set(), f'g_nops overlaps implemented hooks: {sorted(overlap)}')


if __name__ == '__main__':
    unittest.main()
