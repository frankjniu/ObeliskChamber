# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of Set up's exefs patch handling (fefw_build.py) on a synthetic NSO: patches inside a segment, code caves in the padding
after text, mods left out instead of failing Set up, and the pchtxt rules. No game files needed.

    python -I game-build/release/tests/test_exefs_patches.py
"""
import hashlib
import io
import importlib.util
import json
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.append(os.path.join(ROOT, 'tools', 'nso'))   # nso_unpack: next to fefw_build.py in the release
spec = importlib.util.spec_from_file_location('fefw_build', os.path.join(HERE, '..', 'fefw_build.py'))
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)

BID = 'ab' * 20                          # a made-up build ID (the 20 bytes dump_hashes.json keeps)
TEXT = (0x0000, 0x12F0)                  # memory offset, size: the padding after text runs to 0x2000
RO = (0x2000, 0x100)
DATA = (0x3000, 0x80)

_BUILD = None


def setUpModule():
    """The tests' main is a build dump_hashes.json does not know: its mods are in <game>/mods (mods_dir)."""
    global _BUILD
    _BUILD = fb.MAIN_BUILD
    fb.select_build(BID)


def tearDownModule():
    fb.select_build(_BUILD)


def make_nso():
    """A plain NSO: header, then text, rodata and data back to back in the file, each filled with its own byte."""
    segs = [(TEXT, 0x11), (RO, 0x22), (DATA, 0x33)]
    hdr = bytearray(0x100)
    hdr[0:4] = b'NSO0'
    body = bytearray()
    fo = 0x100
    for i, ((mo, sz), fill) in enumerate(segs):
        raw = bytes([fill]) * sz
        hdr[0x10 + 0x10 * i:0x1C + 0x10 * i] = fo.to_bytes(4, 'little') + mo.to_bytes(4, 'little') + sz.to_bytes(4, 'little')
        hdr[0x60 + 4 * i:0x64 + 4 * i] = sz.to_bytes(4, 'little')
        hdr[0xA0 + 0x20 * i:0xC0 + 0x20 * i] = hashlib.sha256(raw).digest()
        body += raw
        fo += sz
    hdr[0x3C:0x40] = (0x40).to_bytes(4, 'little')
    hdr[0x40:0x54] = bytes.fromhex(BID)
    return bytes(hdr + body)


def read_nso(data):
    """[(memory offset, bytes)] per segment, checking the header's file sizes and hashes against the bytes."""
    out = []
    for i in range(3):
        fo, mo, sz = (int.from_bytes(data[0x10 + 0x10 * i + k:0x14 + 0x10 * i + k], 'little') for k in (0, 4, 8))
        assert int.from_bytes(data[0x60 + 4 * i:0x64 + 4 * i], 'little') == sz, 'file size of segment %d' % i
        raw = data[fo:fo + sz]
        assert len(raw) == sz, 'segment %d cut short' % i
        assert hashlib.sha256(raw).digest() == data[0xA0 + 0x20 * i:0xC0 + 0x20 * i], 'hash of segment %d' % i
        out.append((mo, raw))
    return out


def bl(frm, to):
    return (0x94000000 | (((to - frm) // 4) & 0x3FFFFFF)).to_bytes(4, 'little')


def b(frm, to):
    return (0x14000000 | (((to - frm) // 4) & 0x3FFFFFF)).to_bytes(4, 'little')


class Base(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.main = os.path.join(self.dir, 'main')
        with open(self.main, 'wb') as f:
            f.write(make_nso())
        self.notes = []
        self._say, self._sites = fb.say, fb.site_addresses
        fb.say = lambda kind, *parts: self.notes.append(' '.join(str(p) for p in parts))
        fb.site_addresses = lambda *a: {}

    def tearDown(self):
        fb.say, fb.site_addresses = self._say, self._sites
        shutil.rmtree(self.dir, ignore_errors=True)

    def apply(self, patches, mod_sites=()):
        applied, left = fb.apply_exefs_patches(self.main, patches, mod_sites)
        with open(self.main, 'rb') as f:
            return applied, left, read_nso(f.read())


class RendererSites(Base):
    def setUp(self):
        super().setUp()
        fb.site_addresses = self._sites
        self.addCleanup(fb.select_build, BID)
        self.enterContext(patch.object(fb, 'RECOMP', os.path.join(ROOT, 'recomp')))
        self.enterContext(patch.object(fb, 'PATCH_BLOCKERS', set()))

    def test_patches_replace_only_the_renderer_rows(self):
        checker = fb.renderer_checker()
        for bid, functions in checker.BUILDS.items():
            fb.select_build(bid)
            required = checker.required(functions)
            hard = fb.site_addresses()
            self.assertTrue(hard)
            for kind, pc in required:
                off = pc - fb.MODULES[0][2]
                self.assertNotIn(off, hard)
                # Put our small synthetic text at this hook. A partial write followed by
                # a second mod restoring the original byte still owns the instruction.
                image = bytearray(make_nso())
                for i, (start, _) in enumerate((TEXT, RO, DATA)):
                    pos = 0x14 + 16 * i
                    image[pos:pos + 4] = (off + start).to_bytes(4, 'little')
                Path(self.main).write_bytes(image)
                mods = [('a', 'a/exefs/a.ips', [(off + 3, b'X'), (off + 9, b'Y')]),
                        ('b', 'b/exefs/b.ips', [(off + 3, bytes([0x11]))])]
                replaced = set()
                self.assertEqual(fb.apply_exefs_patches(self.main, mods, replaced=replaced), (['a', 'b'], {}))
                self.assertEqual(replaced, {('a', pc), ('b', pc)})
                self.assertEqual(read_nso(Path(self.main).read_bytes())[0][1][9], ord('Y'))
                path = fb.write_sites(self.main, [], self.dir, {pc})
                rows = [line.split('#')[0].split() for line in Path(path).read_text('utf8').splitlines()]
                for k, a in required:
                    self.assertEqual([k, hex(a)] in rows, a != pc)
                self.assertEqual(fb.write_sites(self.main, [], self.dir), os.path.join(fb.RECOMP, *fb.SITES.split('/')))

                dll = [('hook/exefs/h.sites:1', kind, pc)]
                fb.write_lifted_sites(self.dir, path, bid)
                self.assertFalse(fb.mod_sites_lifted(self.dir, dll, bid, mods))
                self.assertTrue(fb.mod_sites_lifted(self.dir, [], bid, mods))
                fb.write_lifted_sites(self.dir, fb.write_sites(self.main, [], self.dir), bid)
                self.assertTrue(fb.mod_sites_lifted(self.dir, dll, bid, mods))
                self.assertFalse(fb.mod_sites_lifted(self.dir, [], bid, mods))
                replaced.clear()
                applied, left = fb.apply_exefs_patches(self.main, mods, dll, replaced=replaced)
                self.assertEqual((applied, sorted(left), replaced), ([], ['a', 'b'], set()))
                self.assertIn(pc, fb.PATCH_BLOCKERS)
                self.assertEqual(fb.sites_for_patches(dll, mods, {'a': 'recomp'}), [])
                self.assertEqual(fb.sites_for_patches(dll, mods, {'hook': 'recomp'}), dll)

    def test_other_owner_and_incomplete_tags(self):
        fb.select_build(fb.FIRST_BUILD)
        kind, pc = fb.renderer_checker().required(fb.renderer_checker().BUILDS[fb.MAIN_BUILD])[0]
        off = pc - fb.MODULES[0][2]
        text = (Path(fb.RECOMP) / fb.SITES).read_text('utf8')
        with patch.object(fb, 'RECOMP', self.dir), patch.object(fb, 'SITES', 'own.sites'):
            path = Path(self.dir) / fb.SITES
            path.write_text(text + f'\n{kind} {pc:#x}\n', 'utf8')
            self.assertEqual(fb.site_addresses()[off], kind)
            path.write_text(text.replace('# tessera-only', '', 1), 'utf8')
            with self.assertRaises(fb.Fail):
                fb.site_addresses()

    def test_checked_functions_only_track_accepted_main_writes(self):
        fb.select_build(fb.FIRST_BUILD)
        checker = fb.renderer_checker()
        pc = fb.MODULES[0][2] + 0x110
        with patch.dict(checker.BUILDS, {fb.MAIN_BUILD: [(0x110, 0x20, '')]}), \
                patch.object(checker, 'required', return_value=[('inline', pc)]), \
                patch.object(fb, 'RECOMP', self.dir), patch.object(fb, 'SITES', 'own.sites'):
            Path(self.dir, fb.SITES).write_text(f'inline {pc:#x} # tessera-only\n', 'utf8')
            patches = [('first', 'first/a.ips', [(0x117, b'A'), (0x118, b'B')]),
                       ('last', 'last/exefs/main', [(0x12f, b'CD')]),
                       ('edge', 'edge/a.ips', [(0x130, b'E'), (0x10f, b'F')]),
                       ('retry', 'retry/a.ips', [(0x120, b'G')])]
            Path(self.dir, 'sdk').write_bytes(make_nso())
            modules = {'sdk': ([('retry', 'retry/s.ips', [(0x5000, b'X')]),
                                ('sdk', 'sdk/s.ips', [(0x118, b'X')])], {}, {})}
            replaced, checked = set(), {}
            applied, left, _ = fb.apply_mod_patches(self.dir, os.path.join(self.dir, 'plain'), self.dir,
                                                    patches, {}, {}, modules, [], [], False,
                                                    replaced=replaced, checked_writes=checked)
            self.assertCountEqual(applied, ['first', 'last', 'edge', 'sdk'])
            self.assertIn('retry', left)
            self.assertEqual(checked, {'first': 0x117, 'last': 0x12f})
            self.assertFalse(replaced)

    def test_layered_and_rejected_writes(self):
        fb.select_build(fb.FIRST_BUILD)
        checker = fb.renderer_checker()
        pc = fb.MODULES[0][2] + 0x100
        with patch.object(checker, 'required', return_value=[('inline', pc)]), \
                patch.object(fb, 'RECOMP', self.dir), patch.object(fb, 'SITES', 'own.sites'):
            Path(self.dir, fb.SITES).write_text(f'inline {pc:#x} # tessera-only\npatch {pc+4:#x}\n', 'utf8')
            other = bytearray(make_nso())
            other[0x201] = 0
            records, why = fb.layered_records(make_nso(), bytes(other))
            self.assertFalse(why)
            replaced = set()
            applied, left = fb.apply_exefs_patches(self.main, [('layer', 'layer/exefs/main', records)],
                                                    rules='emulator', replaced=replaced)
            self.assertEqual((applied, left, replaced), (['layer'], {}, {('layer', pc)}))
            Path(self.dir, 'sdk').write_bytes(make_nso())
            plain = os.path.join(self.dir, 'plain')
            patches = [('bad', 'bad/a.ips', [(0x100, b'A'), (0x104, b'B')]),
                       ('retry', 'retry/a.ips', [(0x103, b'C')])]
            modules = {'sdk': ([('retry', 'retry/s.ips', [(0x5000, b'X')])], {}, {})}
            applied, left, _ = fb.apply_mod_patches(self.dir, plain, self.dir, patches, {}, {}, modules,
                                                    [], [], False, replaced=replaced)
            self.assertEqual((applied, sorted(left), replaced), ([], ['bad', 'retry'], set()))


class Segments(Base):
    def test_patch_inside_text(self):
        applied, left, segs = self.apply([('m', 'm/exefs/a.ips', [(0x10, b'\xAA\xBB')])])
        self.assertEqual((applied, left), (['m'], {}))
        self.assertEqual(segs[0][1][0x10:0x12], b'\xAA\xBB')
        self.assertEqual(len(segs[0][1]), TEXT[1])
        self.assertEqual(segs[1][1], b'\x22' * RO[1])

    def test_record_across_a_segment_start_is_split(self):
        # 0x1FFE..0x2002: two bytes at the end of the padding after text, two at the start of rodata. Eden patches one image, so
        # all four apply; here the record is cut where rodata starts.
        applied, left, segs = self.apply([('m', 'm/exefs/a.ips', [(0x40, b(0x40, 0x1FFC)), (RO[0] - 2, b'\xAA\xBB\xCC\xDD')])])
        self.assertEqual((applied, left), (['m'], {}))
        self.assertEqual(segs[0][1][RO[0] - 2 - TEXT[0]:RO[0] - TEXT[0]], b'\xAA\xBB')
        self.assertEqual(segs[1][1][0:2], b'\xCC\xDD')
        self.assertEqual(len(segs[1][1]), RO[1])

    def test_split_keeps_order_and_empty_records(self):
        segs = [(0, 0x0, 0x10), (0x10, 0x10, 0x10), (0x20, 0x20, 0x10)]
        self.assertEqual(fb.split_at_segments([(0x0E, b'abcd'), (0x05, b''), (0x0F, bytes(0x13))], segs),
                         [(0x0E, b'ab'), (0x10, b'cd'), (0x05, b''), (0x0F, bytes(1)), (0x10, bytes(0x10)), (0x20, bytes(2))])

    def test_short_cave_ends_on_an_instruction_boundary(self):
        sys.path.insert(0, os.path.join(ROOT, 'recomp'))
        try:
            from nxrecomp import funcs
            from nxrecomp.image import Image
        finally:
            sys.path.pop(0)
        for size in (5, 6, 7):
            nso = bytearray(make_nso())
            nso[0x104:0x108] = (0x20).to_bytes(4, 'little')
            nso[0x120:0x124] = b'MOD0'
            Path(self.main).write_bytes(nso)
            cave = bytes.fromhex('c0035fd6') + b'x' * (size - 4)
            written = []
            fb.apply_exefs_patches(self.main, [('A', 'A/exefs/c.ips', [(TEXT[1], cave)])], module=1, written=written)
            text = read_nso(Path(self.main).read_bytes())[0][1]
            img = Image('sdk', fb.MODULES[1][2], text, (0, len(text)))
            img.mod0 = 0x20
            funcs.analyse(img)
            self.assertEqual(text[TEXT[1]:], cave.ljust(8, b'\0'))
            self.assertEqual(written, [(TEXT[1], size)])

    def test_code_cave_after_text_grows_it(self):
        cave = TEXT[1]                       # the first byte after main's code
        code = bytes(0x20)
        applied, left, segs = self.apply([('cave', 'cave/exefs/c.ips', [(0x40, bl(0x40, cave)), (cave, code)])])
        self.assertEqual((applied, left), (['cave'], {}))
        self.assertEqual(len(segs[0][1]), TEXT[1] + 0x20)
        self.assertEqual(segs[0][1][cave:cave + 0x20], code)
        self.assertEqual(segs[1], (RO[0], b'\x22' * RO[1]))       # rodata and data moved in the file, unchanged
        self.assertEqual(segs[2], (DATA[0], b'\x33' * DATA[1]))
        self.assertFalse([n for n in self.notes if 'no B or BL' in n], self.notes)

    def test_cave_without_a_branch_into_it_is_noted(self):
        applied, _, _ = self.apply([('cave', 'cave/exefs/c.ips', [(TEXT[1] + 8, b'\x01\x02\x03\x04')])])
        self.assertEqual(applied, ['cave'])
        self.assertTrue([n for n in self.notes if 'no B or BL' in n], self.notes)

    def test_cave_reached_by_a_pointer_in_data(self):
        cave = TEXT[1] + 0x10                       # the lifter takes it from the relocated pointer (program.mod_code_refs)
        self.apply([('cave', 'cave/exefs/c.ips', [(cave, bytes.fromhex('c0035fd6')), (DATA[0] + 8, cave.to_bytes(8, 'little'))])])
        self.assertFalse([n for n in self.notes if 'no B or BL' in n], self.notes)

    def test_cave_reached_by_adrp_add(self):
        cave = TEXT[1] + 0x10
        adrp = 0x90000002 | ((((cave & ~0xFFF) - (0x100 & ~0xFFF)) >> 12 & 3) << 29) | ((((cave & ~0xFFF) - (0x100 & ~0xFFF)) >> 14) << 5)
        add = 0x91000042 | ((cave & 0xFFF) << 10)   # add x2, x2, #lo12
        self.apply([('cave', 'cave/exefs/c.ips', [(0x100, adrp.to_bytes(4, 'little') + add.to_bytes(4, 'little')),
                                                   (cave, bytes.fromhex('c0035fd6'))])])
        self.assertFalse([n for n in self.notes if 'no B or BL' in n], self.notes)

    def test_address_targets_reads_every_add_of_one_adrp(self):
        # adrp x9, page 1; add x0, x9, #0x10; add x1, x9, #0x40; add x9, x9, #0x80 (x9 no longer the page); add x2, x9, #0x20
        adrp = 0x90000009 | (1 << 29)
        words = [adrp, 0x91000000 | (0x10 << 10) | (9 << 5), 0x91000001 | (0x40 << 10) | (9 << 5),
                 0x91000129 | (0x80 << 10), 0x91000002 | (0x20 << 10) | (9 << 5)]
        text = b''.join(w.to_bytes(4, 'little') for w in words)
        self.assertEqual(fb.address_targets(text, 0, 0), [0x1010, 0x1040, 0x1080])
        self.assertEqual(fb.address_targets(text, 0, 4), [])
        # ldr x9, [x9] (the usual ADRP + LDR) or a ret ends it too
        for stop in (0xF9400129, 0xD65F03C0, 0xA94027E0, 0xF8408D20):     # ... ldp x0, x9, [sp] / ldr x0, [x9, #8]!
            t2 = text[:8] + stop.to_bytes(4, 'little') + text[8:]
            self.assertEqual(fb.address_targets(t2, 0, 0), [0x1010], hex(stop))
        t3 = text[:8] + (0xB9401122).to_bytes(4, 'little') + text[8:]       # ldr w2, [x9, #0x10]: x9 still the page
        self.assertEqual(fb.address_targets(t3, 0, 0), [0x1010, 0x1040, 0x1080])
        self.assertTrue(fb.may_write_reg(0x48287C40, 9) and fb.may_write_reg(0xD4000001, 0))   # casp x8, x9 / svc
        # the same words as recomp/tests/mod_code_refs_test.py, so the lifter's copy and this one stay alike
        for w, want in ((0xA90027E0, False), (0xF90007E9, False), (0xB9401122, False), (0xF9000120, False), (0xF94007E9, True),
                        (0xA94027E0, True), (0xC85F7C49, True), (0xC8097C40, True), (0xAA0003E9, True), (0xF8408D20, True)):
            self.assertEqual(fb.may_write_reg(w, 9), want, hex(w))

    def test_cave_reached_by_a_tail_branch(self):
        cave = TEXT[1]
        self.apply([('cave', 'cave/exefs/c.ips', [(0x80, b(0x80, cave)), (cave, bytes(8))])])
        self.assertFalse([n for n in self.notes if 'no B or BL' in n], self.notes)

    def test_past_the_end_is_left_out_and_others_apply(self):
        # (a record from text's padding into rodata is split and applies: test_record_across_a_segment_start_is_split)
        applied, left, segs = self.apply([('a-bad', 'a-bad/exefs/x.ips', [(DATA[0] + DATA[1] - 2, b'\x00\x00\x00\x00')]),
                                          ('b-good', 'b-good/exefs/y.ips', [(0x20, b'\x55')])])
        self.assertEqual(applied, ['b-good'])
        self.assertIn('a-bad', left)
        self.assertEqual(len(segs[0][1]), TEXT[1])
        self.assertEqual(segs[0][1][0x20], 0x55)

    def test_past_data_is_left_out(self):
        applied, left, _ = self.apply([('d', 'd/exefs/x.ips', [(DATA[0] + DATA[1], b'\x00')])])
        self.assertEqual((applied, list(left)), ([], ['d']))

    def test_two_mods_in_the_same_padding(self):
        applied, left, _ = self.apply([('a', 'a/exefs/x.ips', [(TEXT[1], b'\x01' * 8)]),
                                       ('b', 'b/exefs/y.ips', [(TEXT[1] + 4, b'\x02' * 8)])])
        self.assertEqual(applied, ['a'])
        self.assertIn('a/exefs/x.ips', left['b'])

    def test_one_bad_record_leaves_the_whole_mod_out(self):
        applied, left, segs = self.apply([('m', 'm/exefs/x.ips', [(0x10, b'\x77'), (0x5000, b'\x00')])])
        self.assertEqual((applied, list(left)), ([], ['m']))
        self.assertEqual(segs[0][1][0x10], 0x11)

    def test_whole_main_clashing_with_a_hook_needs_the_hook_moved(self):
        _, left, _ = self.apply([('whole', 'whole/exefs/main', [(16, b'A')])],
                                [('_hooks/exefs/h.sites:1', 'inline', fb.MODULES[0][2] + 16)])
        self.assertIn('move the hook mod out', left['whole'])
        self.assertIn('Rebuild the game code', left['whole'])
        self.assertNotIn('turn off', left['whole'].lower())

    def test_site_clash_leaves_the_mod_out(self):
        fb.site_addresses = lambda *a: {0x40: 'patch'}
        applied, left, _ = self.apply([('m', 'm/exefs/x.ips', [(0x41, b'\x00')]), ('n', 'n/exefs/y.ips', [(0x80, b'\x00')])])
        self.assertEqual(applied, ['n'])
        self.assertIn('main.sites', left['m'])

    def test_rodata_padding(self):
        applied, _, segs = self.apply([('r', 'r/exefs/x.ips', [(RO[0] + RO[1], b'\x99' * 4)])])
        self.assertEqual(applied, ['r'])
        self.assertEqual(len(segs[1][1]), RO[1] + 4)
        self.assertEqual(segs[2], (DATA[0], b'\x33' * DATA[1]))


class Pchtxt(unittest.TestCase):
    def parse(self, text):
        return fb.parse_pchtxt(text, 'm/exefs/p.pchtxt', BID)

    def test_title_lines_are_not_patches(self):
        recs = self.parse('@nsobid-%s\n\n@flag offset_shift 0x100\n\n// Add 60 FPS\n@enabled\nAdd 60 FPS\n00001000 1F2003D5\n@stop\n' % BID)
        self.assertEqual(recs, [(0x1100, bytes.fromhex('1F2003D5'))])

    def test_short_and_0x_offsets_apply(self):
        # EmblemWeave (patches.rs parse_offset) takes an offset of any length, with or without 0x
        self.assertEqual(self.parse('@nsobid-%s\n@enabled\n1000 1F2003D5\n0x2000 AA BB\n' % BID),
                         [(0x1000, bytes.fromhex('1F2003D5')), (0x2000, b'\xAA\xBB')])

    def test_lines_before_any_section_apply(self):
        # EmblemWeave starts enabled; a file with no @enabled line is patches, not nothing
        self.assertEqual(self.parse('@nsobid-%s\n00001000 00\n@disabled\n00002000 11\n@enabled\n00003000 22\n' % BID),
                         [(0x1000, b'\x00'), (0x3000, b'\x22')])

    def test_last_record_before_next_section_applies(self):
        recs = self.parse('@nsobid-%s\n@enabled\n00001000 01\n00001004 02\n@disabled\n00002000 03\n' % BID)
        self.assertEqual(recs, [(0x1000, b'\x01'), (0x1004, b'\x02')])

    def test_offset_shift_is_hex(self):
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift 100\n00001000 01\n' % BID), [(0x1100, b'\x01')])
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift -0x100\n00001000 01\n' % BID), [(0xF00, b'\x01')])
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift\n00001000 01\n' % BID), [(0x1000, b'\x01')])

    def test_comments_and_strings(self):
        recs = self.parse('@nsobid-%s\n; note\n# note\n00001000 "a//b\\n" // tail\n' % BID)
        self.assertEqual(recs, [(0x1000, b'a//b\n')])

    def test_bad_bytes_on_a_full_offset_name_the_line(self):
        with self.assertRaises(fb.Fail) as e:
            self.parse('@nsobid-%s\n00001000 1F2\n' % BID)
        self.assertIn('p.pchtxt:2', str(e.exception))

    def test_bad_offset_shift_names_the_line(self):
        with self.assertRaises(fb.Fail) as e:
            self.parse('@nsobid-%s\n@flag offset_shift 0xZZ\n' % BID)
        self.assertIn('p.pchtxt:2', str(e.exception))


class Collect(unittest.TestCase):
    def setUp(self):
        self.game = tempfile.mkdtemp()
        for name, fname, data in (('a-bad', 'x.pchtxt', b'@enabled\n00001000 00\n'),            # no @nsobid: left out
                                  ('b-good', BID + '.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF'),
                                  ('c-other', 'cd' * 20 + '.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')):
            d = os.path.join(self.game, 'mods', name, 'exefs')
            os.makedirs(d)
            with open(os.path.join(d, fname), 'wb') as f:
                f.write(data)

    def tearDown(self):
        shutil.rmtree(self.game, ignore_errors=True)

    def test_ips32_and_subfolders(self):
        d = os.path.join(self.game, 'mods', 'd-deep', 'exefs', 'Sub', 'More')
        os.makedirs(d)
        with open(os.path.join(d, BID + '.ips32'), 'wb') as f:
            f.write(b'IPS32\x00\x00\x01\x20\x00\x01\xBBEEOF')
        h = os.path.join(self.game, 'mods', 'd-deep', 'exefs', '.git')
        os.makedirs(h)
        with open(os.path.join(h, BID + '.ips'), 'wb') as f:
            f.write(b'not a patch')
        found, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertIn(('d-deep', 'd-deep/exefs/Sub/More/%s.ips32' % BID, [(0x20, b'\xBB')]), found)
        self.assertNotIn('d-deep', left)

    def test_left_out_used_and_unused(self):
        found, left, unused = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual([(n, m) for n, _, m in found], [('b-good', [(0x10, b'\xAA')])])
        self.assertEqual(list(left), ['a-bad'])
        self.assertEqual(unused, ['c-other'])
        self.assertNotEqual(fb.exefs_patch_stamp(found, left), fb.exefs_patch_stamp(found, {}))

    def test_record_file(self):
        fb.write_exefs_record(self.game, ['b-good'], {'a-bad': 'why\tnot'}, ['c-other'])
        lines = open(os.path.join(self.game, fb.EXEFS_RECORD), encoding='utf-8').read().splitlines()
        self.assertEqual(lines[1:], ['applied\tb-good', 'left out\ta-bad\twhy not', 'not used\tc-other'])
        fb.write_exefs_record(self.game, [], {}, [])
        self.assertFalse(os.path.exists(os.path.join(self.game, fb.EXEFS_RECORD)))


class LiftedSites(unittest.TestCase):
    def setUp(self):
        self.game = tempfile.mkdtemp()
        with open(os.path.join(self.game, 'ObeliskChamber.sites'), 'w', encoding='utf-8') as f:
            f.write('# written by Set up\n@nsobid %s\npatch 0x7100001000\ninline 0x7100002000   # a/exefs/a.sites:3 (é)\n'
                    'midhook 0x7100003000   # b/exefs/b.sites:2\n' % BID)

    def tearDown(self):
        shutil.rmtree(self.game, ignore_errors=True)

    def test_subset_is_current(self):
        self.assertTrue(fb.mod_sites_lifted(self.game, [('a:3', 'inline', 0x7100002000)], BID))
        self.assertTrue(fb.mod_sites_lifted(self.game, [], BID))

    def test_new_site_or_other_build_is_not(self):
        self.assertFalse(fb.mod_sites_lifted(self.game, [('c:1', 'inline', 0x7100004000)], BID))
        self.assertFalse(fb.mod_sites_lifted(self.game, [('b:2', 'inline', 0x7100003000)], BID))   # same address, other kind
        self.assertFalse(fb.mod_sites_lifted(self.game, [], 'cd' * 20))
        os.remove(os.path.join(self.game, 'ObeliskChamber.sites'))
        self.assertFalse(fb.mod_sites_lifted(self.game, [], BID))


class ModSites(unittest.TestCase):
    def setUp(self):
        self.game = tempfile.mkdtemp()
        for name, addr in (('on', 0x7100002000), ('_off', 0x7100003000), ('.hidden', 0x7100004000)):
            d = os.path.join(self.game, 'mods', name, 'exefs')
            os.makedirs(d)
            with open(os.path.join(d, 'm.sites'), 'w', encoding='utf-8') as f:
                f.write('@nsobid %s\ninline 0x%x\n' % (BID, addr))

    def tearDown(self):
        shutil.rmtree(self.game, ignore_errors=True)

    def test_patch_across_instructions_keeps_enabled_duplicates(self):
        base = fb.MODULES[0][2]
        sites = [('_off/exefs/h.sites:2', 'inline', base + i) for i in (0, 4, 8, 12)]
        sites.append(('on/exefs/h.sites:2', 'inline', base + 4))
        patches = [('p', 'p/exefs/p.ips', [(7, b'ab')])]
        self.assertEqual(fb.sites_for_patches(sites, patches, {'on': 'recomp'}), [sites[0], sites[3], sites[4]])

    def test_switched_off_mods_keep_their_sites(self):
        # as EmblemWeave's sites.rs: a switched-off mod's sites stay, so switching it back on needs no Set up
        self.assertEqual(sorted(a for _, _, a in fb.collect_mod_sites(self.game, BID)), [0x7100002000, 0x7100003000])
        self.assertEqual([n for n, _ in fb.find_mod_dirs(os.path.join(self.game, 'mods'))], ['on'])

    def bad(self, text, name='on'):
        """The sites left when `name` gets another file with this text, and why it was left out (None: it was not)."""
        with open(os.path.join(self.game, 'mods', name, 'exefs', 'n.sites'), 'w', encoding='utf-8') as f:
            f.write(text)
        left = {}
        got = sorted(a for _, _, a in fb.collect_mod_sites(self.game, BID, (0, 0x5000), left))
        self.assertLessEqual(set(left), {name})
        return got, left.get(name)

    def test_a_bad_file_leaves_only_its_own_mod_out(self):
        us, other = '@nsobid %s\n' % BID, '@nsobid %s\n' % ('CD' * 20)
        for text, why in ((us + 'inline zz\n', ':2: expected "<kind>'), (us + 'inline\n', ':2: expected'), (us + 'inline 0x71_0000_1000\n', ':2: expected'), ('inline zz\n' + us, ':1: expected'),
                          ('inline 0x7100001000\n', 'has no @nsobid line'), ('@nsobid\n', ':1: @nsobid takes one build ID'),
                          (us + 'inline 0x7100001002\n', 'is not an instruction address'), (us + 'inline 0x10\n', 'is not an instruction address'),
                          (us + 'inline 0x7100005000\n', "outside main's code")):
            got, left = self.bad(text)
            self.assertEqual(got, [0x7100003000], text)
            self.assertIn('on/exefs/n.sites', left)
            self.assertIn(why, left)
            os.remove(os.path.join(self.game, 'mods', 'on', 'exefs', 'n.sites'))
            got, left = self.bad(text, '_off')               # a switched-off mod too
            self.assertEqual(got, [0x7100002000], text)
            os.remove(os.path.join(self.game, 'mods', '_off', 'exefs', 'n.sites'))
        # a file for another version of the game is not judged, wherever its @nsobid stands; an unknown kind is skipped
        for text in (other + 'inline zz\n', 'inline zz\n' + other, other + 'inline 0x7100005000\n', us + 'dynimm zz\n'):
            self.assertEqual(self.bad(text), ([0x7100002000, 0x7100003000], None), text)

    def test_unreadable_file_leaves_its_mod_out(self):
        from unittest import mock
        real = open

        def refuse(path, *a, **k):
            if '_off' in str(path):
                raise PermissionError(13, 'Permission denied')
            return real(path, *a, **k)
        left = {}
        with mock.patch.object(fb, 'open', refuse, create=True):
            self.assertEqual([a for _, _, a in fb.collect_mod_sites(self.game, BID, None, left)], [0x7100002000])
        self.assertIn('cannot read _off/exefs', left['_off'])

    def test_code_range(self):
        main = os.path.join(self.game, 'main')
        with open(main, 'wb') as f:
            f.write(make_nso())
        self.assertEqual(fb.code_range(main), (TEXT[0], TEXT[0] + TEXT[1]))
        self.assertEqual(fb.code_range(main, True), (TEXT[0], (TEXT[0] + TEXT[1] + 0xFFF) & ~0xFFF))
        self.assertIsNone(fb.code_range(main + '.none'))
        with open(main, 'wb') as f:
            f.write(b'text')
        self.assertIsNone(fb.code_range(main))

    def test_the_check_and_set_up_leave_out_the_same_sites(self):
        """A mod with a site outside main's code: --check must agree with the stamp Set up wrote, or Play never gets past Set up."""
        self.bad('@nsobid %s\ninline 0x7100005000\n' % BID)
        main = os.path.join(self.game, 'exefs', 'main')
        os.makedirs(os.path.dirname(main))
        with open(main, 'wb') as f:
            f.write(make_nso())
        code = fb.code_range(main)
        first = fb.collect_mod_sites(self.game, BID, fb.code_range(main, True))
        self.assertEqual(fb.mod_sites_stamp(fb.drop_sites_outside(first, code)), fb.mod_sites_stamp(fb.collect_mod_sites(self.game, BID, code)))


class HookNotes(Base):
    def test_a_patch_on_another_mods_hook_names_that_mod(self):
        applied, left, _ = self.apply([('good', 'good/exefs/a.ips', [(0x10, b'\xAA')])], [('_hooks/exefs/h.sites:2', 'inline', 0x7100000010)])
        self.assertEqual(applied, [])
        self.assertIn('the mod _hooks has a hook (inline, _hooks/exefs/h.sites:2)', left['good'])
        self.assertIn('turn off', left['good'])
        self.assertNotIn('delete', left['good'])
        _, left, _ = self.apply([('own', 'own/exefs/a.ips', [(0x10, b'\xAA')])], [('own/exefs/h.sites:2', 'inline', 0x7100000010)])
        self.assertIn('the same mod has a hook', left['own'])
        self.assertNotIn('delete', left['own'])


    def test_removing_the_hook_that_kept_a_patch_out_needs_a_build(self):
        """A build is current when hook sites were only taken away, but not when one of them had kept a mod's patch out."""
        from unittest import mock
        game = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, game, True)
        for f in ('ObeliskChamber.exe', os.path.join('build', 'done.json')):
            os.makedirs(os.path.dirname(os.path.join(game, f)), exist_ok=True)
            open(os.path.join(game, f), 'w').close()
        tools = {'mod_sites': 'sites of before'}
        done = {'format': fb.FORMAT, 'main_build_id': BID, 'tools': tools, 'outputs': {}}
        stale = 'the hook sites of mods changed (Set up lifts the game with them)'
        for blockers, sites, want in (([], [], False), ([0x7100000010], [], True),
                                      ([0x7100000010], [('h/exefs/h.sites:2', 'inline', 0x7100000010)], False)):
            with open(os.path.join(game, 'build', 'done.json'), 'w') as f:
                json.dump(dict(done, patch_blockers=blockers), f)
            with mock.patch.object(fb, 'collect_mod_sites', lambda *a: sites), mock.patch.object(fb, 'mod_sites_lifted', lambda *a: True), \
                    mock.patch.object(fb, 'hash_build', lambda b: {'version': 'x'}), mock.patch.object(fb, 'select_build', lambda b: None), \
                    mock.patch.object(fb, 'tool_stamp', lambda v, p, s: {'mod_sites': s}):
                reason = fb.check(game, 'fma')[1]
                self.assertEqual(reason == stale, want, (blockers, sites, reason))
        fb.PATCH_BLOCKERS.clear()
        self.apply([('good', 'good/exefs/a.ips', [(0x10, b'\xAA')])], [('h/exefs/h.sites:2', 'inline', 0x7100000010)])
        self.assertEqual(fb.PATCH_BLOCKERS, {0x7100000010})


class ExefsOrder(Base):
    """[mods] exefs_order: with `case_sensitive`, mods are applied in name-byte order as on Fortune's Eden (patch_manager.cpp
    PatchExeFS), so of mods `B` and `a` writing the same byte, `a` (applied last) wins; by default (`ignore_case`) `B` wins."""
    def setUp(self):
        super().setUp()
        self.game = tempfile.mkdtemp()
        for name, val in (('B', 0x0B), ('a', 0x0A)):
            d = os.path.join(self.game, 'mods', name, 'exefs')
            os.makedirs(d)
            ips = b'PATCH' + (0x100 + 0x10).to_bytes(3, 'big') + (1).to_bytes(2, 'big') + bytes([val]) + b'EOF'
            with open(os.path.join(d, BID.upper() + '.ips'), 'wb') as f:
                f.write(ips)
        self._env = os.environ.pop('NXRT_MODS_EXEFS_ORDER', None)

    def tearDown(self):
        os.environ.pop('NXRT_MODS_EXEFS_ORDER', None)
        if self._env is not None:
            os.environ['NXRT_MODS_EXEFS_ORDER'] = self._env
        shutil.rmtree(self.game, ignore_errors=True)
        super().tearDown()

    def winner(self):
        patches, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual(left, {})
        _, _, segs = self.apply(patches)
        return segs[0][1][0x10]

    def test_default_is_ignoring_case(self):
        self.assertEqual([n for n, _ in fb.find_mod_dirs(os.path.join(self.game, 'mods'))], ['a', 'B'])
        self.assertEqual(self.winner(), 0x0B)

    def test_disable_reenable_remove_and_reorder(self):
        """A hook used to keep both IPS patches out even after it was switched off or removed."""
        from unittest import mock
        hooks = os.path.join(self.game, 'mods', 'Pack', 'Hooks')
        os.makedirs(os.path.join(hooks, 'exefs'))
        os.makedirs(os.path.join(self.game, 'build'))
        open(os.path.join(self.game, 'ObeliskChamber.exe'), 'wb').close()
        base = fb.MODULES[0][2]
        with open(os.path.join(hooks, 'exefs', 'h.sites'), 'w') as f:
            f.write('@nsobid %s\nentryhook %x\ninline %x\n' % (BID, base + 16, base + 20))

        def stamp(variant, patches, sites):
            return {k: v for k, v in [('exefs_patches', patches), ('mod_sites', sites)] if v}

        def current():
            return fb.check(self.game, 'fma')[0]

        def build(winner):
            rules = {}
            patches, left, _ = fb.collect_exefs_patches(self.game, BID, None, rules)
            sites = fb.sites_for_patches(fb.collect_mod_sites(self.game, BID), patches, rules)
            with open(self.main, 'wb') as f:
                f.write(make_nso())
            _, refused, segs = self.apply(patches, sites)
            self.assertEqual(len(refused), 2 if winner is None else 0)
            self.assertEqual(segs[0][1][16], 0x11 if winner is None else winner)
            self.assertIn(base + 20, [a for _, _, a in sites])  # unrelated sites stay
            with open(os.path.join(self.game, 'ObeliskChamber.sites'), 'w') as f:
                f.write('@nsobid %s\n' % BID)
                for _, kind, a in sites:
                    f.write('%s %x\n' % (kind, a))
            tools = stamp('fma', fb.exefs_patch_stamp(patches, left, rules), fb.mod_sites_stamp(sites))
            with open(os.path.join(self.game, 'build', 'done.json'), 'w') as f:
                json.dump(dict(format=fb.FORMAT, main_build_id=BID, tools=tools, outputs={}), f)
            self.assertTrue(current())

        with mock.patch.object(fb, 'hash_builds', return_value=[dict(main_build_id=BID)]), mock.patch.object(fb, 'tool_stamp', stamp), \
                mock.patch.object(fb, 'check_outputs', return_value=None):
            build(None)
            ini = os.path.join(hooks, 'mod.ini')
            for value, winner in [('off', 11), ('on', None), ('off', 11)]:
                with open(ini, 'w') as f:
                    f.write('exefs = ' + value)
                self.assertFalse(current())
                build(winner)
            os.environ['NXRT_MODS_EXEFS_ORDER'] = 'case_sensitive'
            self.assertFalse(current())
            build(10)
            os.remove(ini)
            self.assertFalse(current())
            build(None)
            os.rename(hooks, hooks + '-renamed')
            self.assertTrue(current())
            os.rename(hooks + '-renamed', os.path.join(os.path.dirname(hooks), '_Hooks'))
            self.assertFalse(current())
            build(10)
            os.rename(os.path.join(os.path.dirname(hooks), '_Hooks'), hooks)
            build(None)
            shutil.rmtree(hooks)
            self.assertFalse(current())
            fb.site_addresses = lambda *args: {16: 'entryhook'}
            self.assertTrue(current())  # a built-in hook there would still block both patches

    def test_case_sensitive_is_name_bytes(self):
        os.environ['NXRT_MODS_EXEFS_ORDER'] = 'case_sensitive'
        self.assertEqual([n for n, _ in fb.find_mod_dirs(os.path.join(self.game, 'mods'))], ['B', 'a'])
        self.assertEqual(self.winner(), 0x0A)

    def test_a_mod_in_a_title_folder_sorts_by_its_own_name(self):
        # mods/contents/<id>/Alpha sorts as Alpha (Eden's load/<id>/Alpha), so it comes before a top-level Zebra
        d = os.path.join(self.game, 'mods', 'contents', '%016X' % fb.PROGRAM_ID, 'Alpha', 'exefs')
        os.makedirs(d)
        os.makedirs(os.path.join(self.game, 'mods', 'Zebra', 'exefs'))
        names = [n for n, _ in fb.find_mod_dirs(os.path.join(self.game, 'mods'))]
        self.assertLess(names.index('contents/%016X/Alpha' % fb.PROGRAM_ID), names.index('Zebra'))
        os.environ['NXRT_MODS_EXEFS_ORDER'] = 'case_sensitive'
        names = [n for n, _ in fb.find_mod_dirs(os.path.join(self.game, 'mods'))]
        self.assertLess(names.index('contents/%016X/Alpha' % fb.PROGRAM_ID), names.index('Zebra'))

    def write_ini(self, text):
        with open(os.path.join(self.game, 'ObeliskChamber.ini'), 'w', encoding='utf-8') as f:
            f.write(text)

    def test_case_sensitive_from_the_ini(self):
        self.write_ini('[mods]\nexefs_order = case_sensitive ; as Eden\n')
        self.assertEqual([n for n, _ in fb.find_mod_dirs(os.path.join(self.game, 'mods'))], ['B', 'a'])
        self.assertEqual(self.winner(), 0x0A)

    def test_ini_read_as_the_runtime_reads_it(self):
        for text in ('\ufeff[Mods]\nExefs_Order = case_sensitive\n', 'stray line\nx = 1\n[mods]\nexefs_order = "case_sensitive"\n',
                     '[mods]\nexefs_order = ignore_case\nexefs_order = case_sensitive # the last wins\n'):
            self.write_ini(text)
            self.assertEqual(fb.exefs_order(self.game), 'case_sensitive', text)
        self.write_ini('[fs]\nexefs_order = case_sensitive\n')                  # another section
        self.assertEqual(fb.exefs_order(self.game), 'ignore_case')

    def test_values_from_before_still_work(self):
        for old, now in (('eden', 'case_sensitive'), ('lower', 'ignore_case'), ('EDEN', 'case_sensitive')):
            self.write_ini('[mods]\nexefs_order = %s\n' % old)
            self.assertEqual(fb.exefs_order(self.game), now, old)

    def test_environment_beats_the_ini(self):
        self.write_ini('[mods]\nexefs_order = case_sensitive\n')
        os.environ['NXRT_MODS_EXEFS_ORDER'] = 'ignore_case'
        self.assertEqual(fb.exefs_order(self.game), 'ignore_case')


class PchtxtBytes(unittest.TestCase):
    def test_little_endian_writes_bytes_as_typed(self):
        """@little-endian is the usual header of a pchtxt; Eden, Ryujinx and EmblemWeave write the bytes as typed either way."""
        self.assertEqual(fb.pchtxt_bytes('1F2003D5', True), bytes.fromhex('1F2003D5'))
        self.assertEqual(fb.pchtxt_bytes('1F2003D5', False), bytes.fromhex('1F2003D5'))


class PlainRanges(unittest.TestCase):
    def test_merged_word_aligned_ranges_of_what_was_written(self):
        d = tempfile.mkdtemp()
        p = os.path.join(d, 'mod_patched.txt')
        written = [(0x101, 2), (0x104, 4), (0x200, 8), (0x300, 0)]
        self.assertEqual(fb.write_plain_ranges(p, written), p)
        lines = [l for l in open(p).read().splitlines() if not l.startswith('#')]
        self.assertEqual(lines, ['100 108', '200 208'])
        self.assertIsNone(fb.write_plain_ranges(p, []))
        self.assertFalse(os.path.exists(p))
        shutil.rmtree(d)


class EmulatorPatchRules(Base):
    """[mods] patch_rules = emulator (the default for Set up): pchtxt read as Eden's IPSwitchCompiler and records outside main handled as
    Eden's PatchIPS / PatchNSO handle them (src/core/file_sys/ips_layer.cpp, patch_manager.cpp; rules only)."""
    def parse(self, text, notes=None):
        return fb.parse_pchtxt(text, 'm/exefs/p.pchtxt', BID, 'emulator', notes)

    def test_offset_shift_is_a_c_number(self):
        n = []
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift 100\n@enabled\n00001000 01\n' % BID, n), [(0x1000 + 100, b'\x01')])
        self.assertTrue(any('read as 100' in x for x in n))
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift 0x100\n@enabled\n00001000 01\n' % BID), [(0x1100, b'\x01')])
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift 0100\n@enabled\n00001000 01\n' % BID), [(0x1000 + 0o100, b'\x01')])
        self.assertEqual(self.parse('@nsobid-%s\n@flag offset_shift -0x100\n@enabled\n00001000 01\n' % BID), [(0xF00, b'\x01')])

    def test_spaced_value_writes_its_last_group(self):
        n = []
        self.assertEqual(self.parse('@nsobid-%s\n@enabled\n00001000 1F 20 03 D5\n00002000 1F2003D5\n' % BID, n),
                         [(0x1000, b'\xD5'), (0x2000, bytes.fromhex('1F2003D5'))])
        self.assertTrue(any('last group' in x for x in n))

    def test_lines_before_any_block_are_not_applied(self):
        n = []
        self.assertEqual(self.parse('@nsobid-%s\n00001000 00\n@disabled\n00002000 11\n@enabled\n00003000 22\n' % BID, n),
                         [(0x3000, b'\x22')])
        self.assertTrue(any('before the first @enabled' in x for x in n))

    def test_strings_comments_and_escapes(self):
        recs = self.parse('@nsobid-%s\n@enabled\n00001000 \'a\\x41\\e\' / tail\n00002000 "x#y/z" # c\n00003000 01 // c\n' % BID)
        self.assertEqual(recs, [(0x1000, b'ax41\x1b'), (0x2000, b'x#y/z'), (0x3000, b'\x01')])

    def test_last_nsobid_counts(self):
        self.assertEqual(self.parse('@nsobid-%s\n@nsobid-%s\n@enabled\n1000 01\n' % ('cd' * 20, BID)), [(0x1000, b'\x01')])
        self.assertIsNone(self.parse('@nsobid-%s\n@nsobid-%s\n@enabled\n1000 01\n' % (BID, 'cd' * 20)))

    def test_title_lines_are_still_passed_over(self):
        recs = self.parse('@nsobid-%s\n@enabled\nAdd 60 FPS\n00001000 1F2003D5\n' % BID)
        self.assertEqual(recs, [(0x1000, bytes.fromhex('1F2003D5'))])

    def test_record_past_the_image_is_skipped_or_drops_its_ips_file(self):
        # image end = data end 0x3080 + bss 0x40, to the page = 0x4000
        applied, left, segs = self.apply([('m', 'm/exefs/x.ips', [(0x10, b'\x77'), (0x5000, b'\x00')]),
                                          ('m', 'm/exefs/y.pchtxt', [(0x14, b'\x66'), (0x5000, b'\x00')])], rules='emulator')
        self.assertEqual((applied, left), (['m'], {}))
        self.assertEqual(segs[0][1][0x10], 0x11)          # the IPS file is dropped whole
        self.assertEqual(segs[0][1][0x14], 0x66)          # the pchtxt record before it still applies
        self.assertTrue(any('whole file is not applied' in x for x in self.notes))

    def test_only_written_records_count_as_mod_bytes(self):
        # the dropped IPS file (0x10) and the skipped pchtxt record (0x5000) were never written, so they are not mod bytes for the
        # lifter (--plain): only the pchtxt record at 0x14 is
        written = []
        self.apply([('m', 'm/exefs/x.ips', [(0x10, b'\x77'), (0x5000, b'\x00')]),
                    ('m', 'm/exefs/y.pchtxt', [(0x14, b'\x66'), (0x5000, b'\x00\x00\x00\x00')])], rules='emulator', written=written)
        self.assertEqual(written, [(0x14, 1)])
        d = tempfile.mkdtemp()
        p = fb.write_plain_ranges(os.path.join(d, 'r.txt'), written)
        self.assertEqual([l for l in open(p).read().splitlines() if not l.startswith('#')], ['14 18'])
        shutil.rmtree(d)
        # a mod left out writes nothing either
        written = []
        self.apply([('m', 'm/exefs/x.ips', [(0x10, b'\x77'), (0x5000, b'\x00')])], rules='recomp', written=written)
        self.assertEqual(written, [])

    def test_rle_and_plain_records_stamp_apart(self):
        plain = [('m', 'm/exefs/x.ips', [(0x3FFF, b'\xAA\xAA')])]
        rle = [('m', 'm/exefs/x.ips', [(0x3FFF, fb.RleBytes(b'\xAA\xAA'))])]
        self.assertNotEqual(fb.exefs_patch_stamp(plain, {}, 'emulator'), fb.exefs_patch_stamp(rle, {}, 'emulator'))


    def test_long_or_wrapping_address_is_read_as_eden_on_windows(self):
        # Eden: strtoul (32-bit unsigned long on Windows: saturates) + offset_shift, kept as a u32 (wraps)
        n = []
        out = self.parse('@nsobid-%s\n@flag offset_shift 0x100\n@enabled\n10000000000000100 AA\nFFFFFF80 BB\n00001000 CC\n' % BID, n)
        self.assertEqual(out, [(0xFF, b'\xAA'), (0x80, b'\xBB'), (0x1100, b'\xCC')])
        self.assertEqual(len([x for x in n if 'as on Eden (32-bit offsets)' in x]), 2, n)
        self.assertTrue(fb.exefs_patch_stamp([('m', 'm/exefs/p.pchtxt', out)], {}, 'emulator'))   # no OverflowError
        with self.assertRaises(fb.Fail):
            fb.parse_pchtxt('@nsobid-%s\n@enabled\n10000000000000100 AA\n' % BID, 'm/exefs/p.pchtxt', BID, 'recomp')

    def test_offset_shift_past_64_bits_is_clamped_as_strtoll(self):
        out = self.parse('@nsobid-%s\n@flag offset_shift 0x8000000000000000\n@enabled\n00000200 AA\n' % BID)
        self.assertEqual(out, [(0x1FF, b'\xAA')])               # LLONG_MAX + 0x200, as a u32
        self.assertEqual(fb.c_strtoll('-0x9000000000000000'), -(1 << 63))

    def test_title_ending_in_hex_is_written_with_a_note(self):
        # Eden's IPSwitchCompiler reads every line in a block as a patch (strtoul of the line, the last group as the value)
        n = []
        out = self.parse('@nsobid-%s\n@enabled\n00001000 1F2003D5\nAdd Money 50\nAdd 60 FPS\n' % BID, n)
        self.assertEqual(out, [(0x1000, bytes.fromhex('1F2003D5')), (0xADD, b'\x50')])
        self.assertEqual(len([x for x in n if 'looks like a title' in x and 'Add Money 50' in x]), 1, n)
        self.assertFalse([x for x in n if 'm/exefs/p.pchtxt: m/exefs' in x], n)       # the file is named once
        n = []
        self.parse('@nsobid-%s\n@enabled\n4A10 00 00 80 52\n' % BID, n)       # a short address with spaced bytes is a patch line
        self.assertFalse([x for x in n if 'looks like a title' in x], n)

    def test_other_version_is_never_refused(self):
        n = []
        self.assertIsNone(self.parse('@nsobid-%s\n@flag offset_shift 100\n@enabled\n00001000 1F2003ZZ\n' % ('cd' * 20), n))
        self.assertEqual(n, [])
        with self.assertRaises(fb.Fail):
            self.parse('@nsobid-%s\n@enabled\n00001000 1F2003ZZ\n' % BID)

    def test_plain_ips_record_over_the_end_drops_the_file_rle_is_cut(self):
        _, _, segs = self.apply([('m', 'm/exefs/x.ips', [(0x10, b'\x77'), (0x3FFF, b'\x00\x00')])], rules='emulator')
        self.assertEqual(segs[0][1][0x10], 0x11)
        files, notes = fb.clip_patches_to_image_end([('n/exefs/y.ips', [(0x14, b'\x66'), (0x3FFF, fb.RleBytes(b'\x00\x00'))])], 0x4000)
        self.assertEqual(files, [('n/exefs/y.ips', [(0x14, b'\x66'), (0x3FFF, b'\x00')])])
        self.assertEqual(len(notes), 1)

    def test_lenient_still_leaves_the_mod_out(self):
        applied, left, _ = self.apply([('m', 'm/exefs/x.ips', [(0x10, b'\x77'), (0x5000, b'\x00')])], rules='recomp')
        self.assertEqual((applied, list(left)), ([], ['m']))

    def apply(self, patches, mod_sites=(), rules='recomp', written=None):
        applied, left = fb.apply_exefs_patches(self.main, patches, mod_sites, rules, None, written=written)
        with open(self.main, 'rb') as f:
            return applied, left, read_nso(f.read())


class EmulatorCollect(unittest.TestCase):
    def setUp(self):
        self.game = tempfile.mkdtemp()
        self.env = os.environ.pop('NXRT_MODS_PATCH_RULES', None)

    def tearDown(self):
        shutil.rmtree(self.game, ignore_errors=True)
        os.environ.pop('NXRT_MODS_PATCH_RULES', None)
        if self.env is not None:
            os.environ['NXRT_MODS_PATCH_RULES'] = self.env

    def mod(self, name, fname, data):
        d = os.path.join(self.game, 'mods', name, 'exefs')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, fname), 'wb') as f:
            f.write(data)

    def test_ips_name_ends_at_the_first_dot(self):
        self.mod('a', BID + '.v2.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')
        found, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual((found, left), ([('a', 'a/exefs/%s.v2.ips' % BID, [(0x10, b'\xAA')])], {}))

    def test_header_bytes_are_dropped_with_a_note(self):
        self.mod('a', BID + '.ips', b'PATCH\x00\x00\xFE\x00\x04\x01\x02\x03\x04EOF')     # 0xFE..0x102
        notes = []
        found, left, _ = fb.collect_exefs_patches(self.game, BID, notes)
        self.assertEqual((found, left), ([('a', 'a/exefs/%s.ips' % BID, [(0x0, b'\x03\x04')])], {}))
        self.assertTrue(notes)

    def test_lenient_from_the_environment(self):
        os.environ['NXRT_MODS_PATCH_RULES'] = 'recomp'
        self.mod('a', BID + '.ips', b'PATCH\x00\x00\xFE\x00\x04\x01\x02\x03\x04EOF')
        self.mod('b', 'p.pchtxt', ('@nsobid-%s\n1000 01\n' % BID).encode())
        found, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual(list(left), ['a'])
        self.assertEqual(found, [('b', 'b/exefs/p.pchtxt', [(0x1000 - 0x100, b'\x01')])])
        self.assertNotEqual(fb.exefs_patch_stamp(found, left, 'recomp'), fb.exefs_patch_stamp(found, left, 'emulator'))

    def test_lenient_name_ends_at_the_last_dot(self):
        os.environ['NXRT_MODS_PATCH_RULES'] = 'recomp'
        self.mod('a', BID + '.v2.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')
        found, left, unused = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual((found, left, unused), ([], {}, ['a']))

    def test_notes_reach_the_record(self):
        fb.write_exefs_record(self.game, ['a', 'b'], {}, [], ['a/exefs/p.pchtxt: note one', 'a/exefs/q.pchtxt: note two'])
        with open(os.path.join(self.game, fb.EXEFS_RECORD), encoding='utf-8') as f:
            lines = [l for l in f.read().splitlines() if not l.startswith('#')]
        self.assertEqual(lines, ['applied\ta\ta/exefs/p.pchtxt: note one; a/exefs/q.pchtxt: note two', 'applied\tb'])

    def ini(self, name, text):
        with open(os.path.join(self.game, 'mods', name, 'mod.ini'), 'w', encoding='utf-8') as f:
            f.write(text)

    def test_mod_ini_chooses_the_rules_for_that_mod_alone(self):
        spaced = ('@nsobid-%s\n1000 01\n@enabled\n1004 AA BB\n' % BID).encode()
        self.mod('a', 'p.pchtxt', spaced)
        self.mod('b', 'p.pchtxt', spaced)
        self.ini('a', 'romfs = on\nexefs = on\npatch_rules = Recomp   # made for EmblemWeave\n')
        notes, rules = [], {}
        found, left, _ = fb.collect_exefs_patches(self.game, BID, notes, rules)
        self.assertEqual(rules, {'a': 'recomp', 'b': 'emulator'})
        self.assertEqual(found, [('a', 'a/exefs/p.pchtxt', [(0xF00, b'\x01'), (0xF04, b'\xAA\xBB')]),
                                 ('b', 'b/exefs/p.pchtxt', [(0xF04, b'\xBB')])])
        hint = [n for n in notes if 'patch_rules = recomp' in n]
        self.assertEqual(len(hint), 1)
        self.assertTrue(hint[0].startswith('b:'))
        # changing the line in mod.ini builds again (the build record's stamp changes)
        stamp = fb.exefs_patch_stamp(found, left, rules)
        self.ini('a', 'patch_rules = emulator\n')
        rules2 = {}
        found2, left2, _ = fb.collect_exefs_patches(self.game, BID, None, rules2)
        self.assertNotEqual(fb.exefs_patch_stamp(found2, left2, rules2), stamp)

    def test_mod_ini_emulator_beats_a_lenient_default_and_bad_values_are_noted(self):
        os.environ['NXRT_MODS_PATCH_RULES'] = 'recomp'
        self.mod('a', BID + '.ips', b'PATCH\x00\x00\xFE\x00\x04\x01\x02\x03\x04EOF')
        self.mod('b', BID + '.ips', b'PATCH\x00\x00\xFE\x00\x04\x01\x02\x03\x04EOF')
        self.ini('a', 'patch_rules = emulator\n')
        self.ini('b', 'patch_rules = yuzu\n')
        self.ini('a', 'patch_rules = "emulator"\n')
        notes, rules = [], {}
        found, left, _ = fb.collect_exefs_patches(self.game, BID, notes, rules)
        self.assertEqual(rules, {'a': 'emulator', 'b': 'recomp'})
        self.assertEqual(list(left), ['b'])
        self.assertEqual(found, [('a', 'a/exefs/%s.ips' % BID, [(0x0, b'\x03\x04')])])
        self.assertTrue(any(n.startswith('b/mod.ini: patch_rules = yuzu') for n in notes))

    def test_a_pchtxt_with_no_block_is_unused_and_its_hint_reaches_the_record(self):
        self.mod('a', 'p.pchtxt', ('@nsobid-%s\n1000 01\n' % BID).encode())
        notes = []
        found, left, unused = fb.collect_exefs_patches(self.game, BID, notes)
        self.assertEqual((found, left, unused), ([], {}, ['a']))
        fb.write_exefs_record(self.game, [], left, unused, notes)
        with open(os.path.join(self.game, fb.EXEFS_RECORD), encoding='utf-8') as f:
            lines = [l for l in f.read().splitlines() if not l.startswith('#')]
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith('not used\ta\t') and 'patch_rules = recomp' in lines[0], lines)

    def test_notes_of_nested_mods_reach_their_own_line(self):
        fb.write_exefs_record(self.game, ['Pack', 'Pack/A'], {}, [], ['Pack/A: hint', 'Pack/mod.ini: bad', 'Pack/A/exefs/p.pchtxt: n'])
        with open(os.path.join(self.game, fb.EXEFS_RECORD), encoding='utf-8') as f:
            lines = [l for l in f.read().splitlines() if not l.startswith('#')]
        self.assertEqual(lines, ['applied\tPack\tPack/mod.ini: bad', 'applied\tPack/A\tPack/A: hint; Pack/A/exefs/p.pchtxt: n'])


class BssPatches(Base):
    """[mods] bss_patches: under the emulator rules a record in .bss (0x3080..0x30C0 here, image end 0x4000) gives it an initial value."""
    def run_apply(self, patches, rules='emulator', bss=True):
        applied, left = fb.apply_exefs_patches(self.main, patches, (), rules, None, bss)
        with open(self.main, 'rb') as f:
            data = f.read()
        return applied, left, read_nso(data), int.from_bytes(data[0x3C:0x40], 'little')

    def test_bss_write_grows_data_and_shrinks_bss(self):
        applied, left, segs, bss = self.run_apply([('m', 'm/exefs/p.pchtxt', [(0x30A0, b'\x01\x02')])])
        self.assertEqual((applied, left), (['m'], {}))
        mo, raw = segs[2]
        self.assertEqual((mo, len(raw)), (0x3000, 0xA2))
        self.assertEqual(raw[0x80:0xA0], bytes(0x20))         # the .bss bytes before the record stay zero
        self.assertEqual(raw[0xA0:], b'\x01\x02')
        self.assertEqual(bss, 0x30C0 - 0x30A2)                # same end of data + bss
        self.assertTrue(any('grows by' in n and '.bss' in n for n in self.notes))
        notes = []
        self.tearDown(); self.setUp()
        fb.apply_exefs_patches(self.main, [('m', 'm/exefs/p.pchtxt', [(0x307E, b'\x01\x02\x03\x04')])], (), 'emulator', notes, True)
        self.assertEqual(notes, ['m/exefs/p.pchtxt writes 2 byte(s) of .bss: they start with its values, as on Eden'])

    def test_past_bss_up_to_the_page_and_later_mod_wins(self):
        applied, left, segs, bss = self.run_apply([('a', 'a/exefs/p.pchtxt', [(0x3100, b'\xAA')]),
                                                   ('b', 'b/exefs/p.pchtxt', [(0x3100, b'\xBB')])])
        self.assertEqual((applied, left), (['a', 'b'], {}))
        self.assertEqual(segs[2][1][0x100], 0xBB)
        self.assertEqual(bss, 0)

    def test_off_or_recomp_rules_leave_the_mod_out(self):
        for rules, bss in (('emulator', False), ('recomp', True)):
            self.tearDown(); self.setUp()
            applied, left, segs, size = self.run_apply([('m', 'm/exefs/p.pchtxt', [(0x30A0, b'\x01')])], rules, bss)
            self.assertEqual(list(left), ['m'], (rules, bss))
            self.assertEqual((len(segs[2][1]), size), (0x80, 0x40))

    def test_stamp_names_the_switch_only_when_off(self):
        p = [('m', 'm/exefs/p.pchtxt', [(0x30A0, b'\x01')])]
        self.assertEqual(fb.exefs_patch_stamp(p, {}, 'emulator'), fb.exefs_patch_stamp(p, {}, 'emulator', True))
        self.assertNotEqual(fb.exefs_patch_stamp(p, {}, 'emulator'), fb.exefs_patch_stamp(p, {}, 'emulator', False))


class SetupInputs(unittest.TestCase):
    """Run the builder and check with real patch inputs and only the compiler and dump checks replaced."""
    def setUp(self):
        self.game = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.game)
        self.dump = self.game / 'dump'
        self.dump.mkdir()
        self.ids = {}
        for i, (name, *_) in enumerate(fb.MODULES):
            nso = bytearray(make_nso())
            bid = BID if not i else ('%02x' % i) * 20
            nso[0x40:0x54] = bytes.fromhex(bid)
            self.ids[name] = bid
            (self.dump / name).write_bytes(nso)
        (self.dump / 'main.npdm').touch()
        sites = self.game / 'games/fefw/builds' / BID.upper() / 'main.sites'
        sites.parent.mkdir(parents=True)
        sites.touch()
        want = dict(main_build_id=BID, sha256={}, files={}, version='test')

        def link(runner, objects, obj, game, env, variant, before_replace, before_retry):
            exe = self.game / 'ObeliskChamber.exe'
            before_replace(exe)
            exe.touch()
            return exe

        def tools(cpu, patches=None, sites=None):
            return {k: v for k, v in [('exefs_patches', patches), ('mod_sites', sites)] if v}

        from unittest.mock import Mock
        self.real_lift = fb.lift
        for p in [patch.object(sys, 'argv', ['setup', '--game', str(self.game), '--exefs', str(self.dump)]),
                  patch.multiple(fb, RECOMP=str(self.game), ZIG=__file__, hash_build=Mock(return_value=want),
                                 hash_builds=Mock(return_value=[want]), verify=Mock(return_value=want),
                                 pick_variant=Mock(return_value=('fma', '')), tool_stamp=tools, progress=Mock(), say=Mock(),
                                 compile_inputs=Mock(return_value=['zig']), lift=Mock(), compile_all=Mock(return_value={}),
                                 link=link, prune_objects=Mock(), write_units=Mock())]:
            p.start()
            self.addCleanup(p.stop)
        self.done = self.game / 'build/done.json'

    def put(self, name, file, text):
        path = self.game / 'mods' / name / 'exefs' / file
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def build(self):
        self.assertEqual(fb.main(), 0, fb.say.call_args)
        return fb.read_json(self.done)

    def current(self):
        return fb.check(str(self.game), 'fma')[0]

    def test_rolled_back_publication_preserves_the_finished_build(self):
        self.build()
        marker = self.done.with_name('publishing')
        replace = fb.replace_retry
        shelve = fb.shelve_other

        def held(src, dst):
            if Path(src).name == 'exefs':
                raise PermissionError('held')
            replace(src, dst)

        with patch.object(fb, 'replace_retry', held), patch.object(fb, 'shelve_other', lambda game, bid: shelve(game, 'cd' * 20)):
            self.assertEqual(fb.main(), 1)
            self.assertIn('Could not set aside', fb.say.call_args.args[1])
        self.assertTrue(self.current())
        prev = self.done.with_name('done.json.prev')
        self.done.rename(prev)
        with patch.object(fb, 'shelve_other', side_effect=fb.Cancelled):
            self.assertEqual(fb.main(), 2)
            self.assertFalse(marker.exists())
            prev.rename(self.done)
            self.assertTrue(self.current())
            (self.game / 'exefs/main').write_bytes(b'changed')
            self.assertEqual(fb.main(), 2)
            self.assertTrue(marker.exists())

    def test_publication_marker_can_be_missing_or_held_briefly(self):
        marker = self.game / 'build/publishing'
        marker.parent.mkdir()
        fb.end_publication(self.game)
        fb.begin_publication(self.game)
        remove = os.unlink
        attempts = []

        def held(path):
            attempts.append(path)
            if len(attempts) == 1:
                raise PermissionError('held')
            remove(path)

        with patch.object(os, 'unlink', held), patch.object(fb.time, 'sleep') as sleep:
            fb.end_publication(self.game)
            sleep.assert_called_once_with(0.1)
        self.assertFalse(marker.exists())

    def test_denied_subfolders_do_not_change_the_stamp(self):
        mods = self.game / 'mods'
        self.build()
        for name in ('Locked', '-Locked', '_Off', 'Pack/Hidden'):
            (mods / name).mkdir(parents=True)
        listing, is_dir = os.listdir, fb.is_mod_dir

        def denied(path):
            if Path(path).name in ('Locked', '-Locked'):
                raise PermissionError('offline')
            return listing(path)

        def stat_denied(path):
            if Path(path).name in ('Hidden', '_Off'):
                raise PermissionError('denied')
            return is_dir(path)

        with patch.object(os, 'listdir', denied), patch.object(fb, 'is_mod_dir', stat_denied):
            self.assertTrue(self.current())
            self.assertEqual(self.build()['tools'], {})
            self.put('Good', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000110 AB\n' % BID)
            self.build()
            self.assertTrue(self.current())
            rows = fb.read_json(self.game / 'build/mod_results.json')['results']
            self.assertEqual({r['mod']: r['status'] for r in rows},
                             {'Locked': 'left_out', 'Pack/Hidden': 'left_out', 'Good': 'applied'})
            self.assertTrue(all(Path(r['mod']).name in r['reason'] for r in rows if r['status'] == 'left_out'))
        self.assertTrue(self.current())
        self.put('Locked', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000114 CD\n' % BID)
        self.assertFalse(self.current())
        with patch.object(os, 'listdir', side_effect=PermissionError('root')):
            with self.assertRaisesRegex(fb.Fail, 'Cannot list the mods'):
                fb.find_mod_dirs(str(mods))

    def test_no_retry_without_sites_and_repeat_until_stable(self):
        with patch.object(fb, 'apply_mod_patches', wraps=fb.apply_mod_patches) as apply:
            self.build()
            self.assertEqual(apply.call_count, 1)
        base = fb.MODULES[0][2]
        for name, off in [('A', 4), ('B', 8)]:
            self.put(name, 'hook.sites', '@nsobid %s\ninline %x\n' % (BID, base + TEXT[1] + off))
        bounds = [(0, 0x2000), (0, TEXT[1] + 8), (0, TEXT[1])]
        with patch.object(fb, 'code_range', side_effect=bounds), patch.object(fb, 'apply_mod_patches', wraps=fb.apply_mod_patches) as apply:
            done = self.build()
            self.assertEqual(apply.call_count, 3)
            self.assertEqual(set(done['dropped_sites']), {'A', 'B'})
        self.assertTrue(self.current())
        rows = fb.read_json(self.game / 'build/mod_results.json')['results']
        self.assertEqual([(r['mod'], r['status']) for r in rows], [('A', 'left_out'), ('B', 'left_out')])

    def test_removing_a_hook_releases_a_whole_file_with_larger_bss(self):
        main = bytearray(make_nso())
        main[0x110] = 0xab
        main[0x3c:0x40] = (0x2000).to_bytes(4, 'little')
        self.put('Whole', 'main', '').write_bytes(main)
        hook = self.put('Hooks', 'h.sites', '@nsobid %s\ninline %x\n' % (BID, fb.MODULES[0][2] + 16))
        self.build()
        self.assertTrue(self.current())
        hook.unlink()
        self.assertFalse(self.current())
        self.build()
        self.assertEqual((self.game / 'exefs/main').read_bytes()[0x110], 0xab)
        self.assertTrue(self.current())

    def test_late_site_refusal_releases_patch_once(self):
        base = fb.MODULES[0][2]
        sites = '@nsobid %s\ninline %x\ninline %x\n' % (BID, base + 16, base + TEXT[1])
        hook = self.put('H', 'h.sites', sites)
        self.put('P', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000110 AB\n' % BID)
        done = self.build()
        self.assertEqual((self.game / 'exefs/main').read_bytes()[0x110], 0xab)
        self.assertFalse(done.get('patch_blockers'))
        self.assertTrue(self.current() and self.current())
        hook.write_text(sites.splitlines(True)[0] + sites.splitlines(True)[1])
        self.assertFalse(self.current())
        self.build()
        self.assertEqual((self.game / 'exefs/main').read_bytes()[0x110], 0x11)
        self.assertTrue(self.current())
        hook.unlink()
        self.assertFalse(self.current())

    def test_padding_site_and_write_in_same_mod_are_stable(self):
        pc = fb.MODULES[0][2] + TEXT[1]
        for name in ('A', '_H'):
            self.put(name, 'h.sites', '@nsobid %s\ninline %x\n' % (BID, pc))
        self.put('A', 'p.pchtxt', '@nsobid-%s\n@enabled\n%08X AB\n' % (BID, TEXT[1] + 0x100))
        self.build()
        self.assertTrue(self.current() and self.current())
        self.assertEqual((self.game / 'exefs/main').read_bytes()[0x100 + TEXT[1]], 0xab)
        self.build()
        self.assertTrue(self.current())

    def test_older_record_without_output_hashes_explains_update(self):
        done = self.build()
        del done['outputs']
        fb.write_json(str(self.done), done)
        current, why = fb.check(str(self.game), 'fma')
        self.assertFalse(current)
        self.assertIn('updated', why)

    def test_version_two_build_needs_one_refresh(self):
        with patch.object(fb, 'FORMAT', 2):
            self.build()
        self.assertFalse(self.current())
        self.build()
        self.assertTrue(self.current())

    def test_results_follow_skipped_inputs_without_rebuilding(self):
        self.build()
        path = self.game / 'build/mod_results.json'
        self.assertEqual(fb.read_json(path), {'main_build_id': BID, 'results': []})
        self.put('Pack/A', 'unused.pchtxt', '@nsobid-%s\n00000120 AB\n' % BID)
        self.put('Other', 'ff1234567890.ips', 'PATCH')
        self.put('Other', 'h.sites', '@nsobid %s\ninline 10\n' % ('dd' * 20))
        self.assertTrue(self.current())
        report = fb.read_json(path)
        rows = {(r['mod'], r['part']): r for r in report['results']}
        self.assertEqual(len(rows), 3)
        self.assertEqual(rows['Other', 'patches']['status'], 'wrong_version')
        self.assertEqual(rows['Other', 'sites']['status'], 'wrong_version')
        row = rows['Pack/A', 'patches']
        self.assertEqual(row['status'], 'unused')
        self.assertTrue(row['reason'])
        self.assertIn('patch_rules', ' '.join(row['notes']))
        with patch.object(fb, 'write_json', side_effect=AssertionError('unchanged report rewritten')):
            self.assertTrue(self.current())
        path.unlink()
        with patch.object(fb, 'write_json', side_effect=PermissionError('held')):
            self.assertTrue(self.current())
        with patch.object(sys, 'argv', ['setup', '--check', '--game', str(self.game)]), patch('sys.stdout', new_callable=io.StringIO) as stdout:
            self.assertEqual(fb.main(), 0)
            self.assertEqual(json.loads(stdout.getvalue()), dict(report, current=True, reason='ObeliskChamber.exe matches this release'))

    def test_shelf_restore_refreshes_the_report(self):
        self.build()
        fb.shelve_other(str(self.game), 'ff' * 20)
        self.put('A', 'unused.pchtxt', '@nsobid-%s\n00000120 AB\n' % BID)
        fb.lift.reset_mock()
        self.build()
        fb.lift.assert_not_called()
        self.assertEqual(fb.read_json(self.game / 'build/mod_results.json')['results'][0]['status'], 'unused')

    def test_whole_file_conflict_names_the_winner_even_when_another_patch_applies(self):
        main = bytearray(make_nso())
        main[0x110] = 0xab
        self.put('First', 'main', '').write_bytes(main)
        self.build()
        self.put('Second', 'main', '').write_bytes(main)
        report = self.game / 'build/mod_results.json'
        self.assertTrue(self.current())
        first, second = fb.read_json(report)['results']
        self.assertEqual((first['status'], second['status']), ('applied', 'unused'))
        self.assertIn('First', second['reason'])
        self.assertIn('Second/exefs/main', second['reason'])
        self.put('Second', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000120 CD\n' % BID)
        self.build()
        rows = fb.read_json(report)['results']
        self.assertEqual(rows[1]['status'], 'applied')
        self.assertIn(second['reason'], rows[1]['notes'])
        self.assertTrue(self.current())
        self.assertEqual(rows, fb.read_json(report)['results'])

    def test_rules_can_skip_a_patch_for_an_installed_module(self):
        self.build()
        p = self.put('Strict', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000110 AB\n' % self.ids['sdk'])
        (p.parent.parent / 'mod.ini').write_text('patch_rules = recomp\n')
        report = self.game / 'build/mod_results.json'
        self.assertTrue(self.current())
        row, = fb.read_json(report)['results']
        self.assertEqual(row['status'], 'unused')
        self.assertIn('patch_rules', row['reason'])
        with patch.dict(os.environ, NXRT_MODS_MODULE_PATCHES='off'):
            self.put('IPS', self.ids['rtld'] + '.ips', 'not read')
            self.put('Text', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000110 AB\n' % self.ids['sdk'])
            self.put('Other', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000110 AB\n' % ('ff' * 20))
            self.assertTrue(self.current())
            rows = {r['mod']: r for r in fb.read_json(report)['results']}
            self.assertEqual(rows['Other']['status'], 'wrong_version')
            for name in ('IPS', 'Text', 'Strict'):
                self.assertEqual(rows[name]['status'], 'unused')
                self.assertIn('module_patches', rows[name]['reason'])
            self.build()
            self.assertTrue(self.current())
            self.assertEqual(rows, {r['mod']: r for r in fb.read_json(report)['results']})

    def test_skipped_hook_lines_are_reported_on_each_check(self):
        self.put('Mixed', 'h.sites', '@nsobid %s\ninline %x\nretaddr 123\n' % (BID, fb.MODULES[0][2] + 16))
        self.put('Skipped', 'h.sites', '@nsobid %s\nretaddr 123\n' % BID)
        self.build()
        report = self.game / 'build/mod_results.json'
        mixed, skipped = fb.read_json(report)['results']
        self.assertEqual((mixed['status'], skipped['status']), ('applied', 'unused'))
        for row, line in [(mixed, 3), (skipped, 2)]:
            note, = row['notes']
            self.assertIn('h.sites:%d' % line, note)
            self.assertIn('retaddr', note)
        self.assertTrue(self.current())
        self.assertEqual([mixed, skipped], fb.read_json(report)['results'])

    def test_results_per_part_and_module(self):
        self.put('A', 'sdk.pchtxt', '@nsobid-%s\n@enabled\n00000120 AB CD\n' % self.ids['sdk'])
        self.put('A', 'older.pchtxt', '@nsobid-%s\n@enabled\n00000120 11\n' % ('dd' * 20))
        self.put('B', 'bad.pchtxt', '@nsobid-%s\n@enabled\n00000120 ZZ\n' % BID)
        self.put('B', 'good.sites', '@nsobid %s\ninline %x\n' % (BID, fb.MODULES[0][2] + 16))
        self.build()
        path = self.game / 'build/mod_results.json'
        report = fb.read_json(path)
        self.assertTrue(self.current())
        self.assertEqual(report, fb.read_json(path))
        self.assertEqual(len(report['results']), 3)
        rows = {(r['mod'], r['part']): r for r in report['results']}
        self.assertEqual(rows['A', 'patches']['status'], 'applied')
        self.assertIn('spaced groups', ' '.join(rows['A', 'patches']['notes']))
        self.assertEqual(rows['B', 'patches']['status'], 'left_out')
        self.assertIn('bad.pchtxt', rows['B', 'patches']['reason'])
        self.assertEqual(rows['B', 'sites']['status'], 'applied')
        for row in rows.values():
            self.assertEqual(set(row), {'mod', 'part', 'status', 'reason', 'notes'})

    def test_hook_notes_distinguish_one_mod_and_required_port_hooks(self):
        (self.game / 'build').mkdir()
        inputs = fb.ModInputs(str(self.game), BID)
        inputs.site_files.add('One')
        base = fb.MODULES[0][2]
        sites = [('One/exefs/hooks.sites:2', 'midhook', base + 32)]
        for bid in fb.renderer_checker().BUILDS:
            with patch.multiple(fb, MAIN_BUILD=bid, RECOMP=os.path.join(ROOT, 'recomp'),
                                SITES='games/fefw/builds/%s/main.sites' % bid):
                optional = set()
                required = fb.site_addresses(optional=optional)
                port = next(base + off for off, kind in required.items() if kind == 'midhook')
                tessera = next(pc for kind, pc in fb.renderer_checker().required(fb.renderer_checker().BUILDS[bid])
                               if kind == 'midhook' and pc in optional)
                built = dict(applied=['One'], hooks=[[pc, base, 'One'] for pc in (base + 32, port, tessera)])
                fb.progress.reset_mock()
                report = fb.mod_results(str(self.game), bid, inputs, built, [], [], sites, {}, announce=True)
                patches, hooks = report['results']
                self.assertIn('own patch', hooks['notes'][0])
                self.assertIn('author', hooks['notes'][0])
                self.assertNotIn('one of the two', hooks['notes'][0])
                self.assertEqual(len(patches['notes']), 1)
                self.assertIn('0x%x' % port, patches['notes'][0])
                self.assertEqual(fb.progress.call_count, 2)
                self.assertNotIn('0x%x' % tessera, str(fb.progress.call_args_list))

    def test_hook_note_survives_resume_and_disappears_with_site(self):
        base = fb.MODULES[0][2]
        hook = self.put('Hooks', 'h.sites', '@nsobid %s\nmidhook %x\n' % (BID, base + 32))
        self.put('Patch', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000110 AB\n' % BID)
        line = 'hook not called on every path: midhook 0x%x in the function at 0x%x, which a mod patches as well' % (base + 32, base)
        expected = ('Hooks: its hook at 0x%x may not run every time, because Patch changes the same function (0x%x). '
                    'If something from Hooks is missing in the game, turn one of the two off.' % (base + 32, base))

        def translate(cmd, on_line=None, **kw):
            if on_line and 'main' in cmd[-1]:
                on_line(line)
                on_line(line)
            return 0, ''

        report = self.game / 'build/mod_results.json'
        with patch.object(fb, 'lift', self.real_lift), patch.object(fb.Runner, 'run', side_effect=translate) as run, \
                patch.object(sys, 'argv', sys.argv + ['--keep']):
            for count in (6, 0):
                self.build()
                self.assertEqual(run.call_count, count)
                run.reset_mock()
                rows = fb.read_json(report)['results']
                site, = [r for r in rows if r['part'] == 'sites']
                self.assertEqual((site['status'], site['notes']), ('applied', [expected]))
                self.assertEqual(sum(expected in str(c) for c in fb.progress.call_args_list), 1)
                fb.progress.reset_mock()
                self.assertTrue(self.current())
                self.assertEqual(fb.read_json(report)['results'], rows)
            hook.unlink()
            self.assertTrue(self.current())
            self.assertEqual([r['part'] for r in fb.read_json(report)['results']], ['patches'])

    def test_failure_names_only_mods_in_the_build(self):
        for stage in (fb.lift, fb.compile_all):
            stage.side_effect = fb.Fail('tool stopped')
            self.assertEqual(fb.main(), 1)
            self.assertEqual(fb.say.call_args.args, ('error', 'tool stopped'))
            self.put('Patch', 'p.pchtxt', '@nsobid-%s\n@enabled\n00000120 AB\n' % BID)
            self.put('Hooks', 'h.sites', '@nsobid %s\ninline %x\n' % (BID, fb.MODULES[0][2] + 16))
            self.put('Skipped', 'ff1234567890.ips', 'PATCH')
            self.assertEqual(fb.main(), 1)
            error = fb.say.call_args.args[1]
            for word in ('tool stopped', 'Patch', 'Hooks', 'switch', 'Set up again'):
                self.assertIn(word, error)
            self.assertNotIn('Skipped', error)
            stage.side_effect = None
            shutil.rmtree(self.game / 'mods')

    def test_changing_only_the_target_module(self):
        last = None
        for name, bid in self.ids.items():
            self.put('A', 'one.pchtxt', '@nsobid-%s\n@enabled\n00000120 AB\n' % bid)
            if last:
                self.assertFalse(self.current(), name)
            stamp = self.build()['tools']['exefs_patches']
            self.assertTrue(self.current(), name)
            if not last:
                rows = [('A', 'A/exefs/one.pchtxt', [(0x20, b'\xab')])]
                self.assertEqual(stamp, fb.exefs_patch_stamp(rows, {}, {'A': 'emulator'}))
            self.assertNotEqual(stamp, last)
            last = stamp
            for target in self.ids:
                self.assertEqual((self.game / 'exefs' / target).read_bytes()[0x120], 0xab if name == target else 0x11)


class ModulePatches(unittest.TestCase):
    """[mods] module_patches: patches for sdk / subsdk / rtld are found by those NSOs' build IDs, as Eden applies them per module."""
    def setUp(self):
        self.game = tempfile.mkdtemp()
        self.exefs = os.path.join(self.game, 'exefs')
        os.makedirs(self.exefs)
        self.sdk_bid = 'cd' * 20
        nso = bytearray(make_nso())
        nso[0x40:0x60] = bytes.fromhex(self.sdk_bid) + bytes(12)
        with open(os.path.join(self.exefs, 'sdk'), 'wb') as f:
            f.write(nso)

    def tearDown(self):
        shutil.rmtree(self.game, ignore_errors=True)

    def mod(self, name, fname, data):
        d = os.path.join(self.game, 'mods', name, 'exefs')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, fname), 'wb') as f:
            f.write(data)

    def test_sdk_patch_found_by_its_build_id_and_main_unaffected(self):
        self.mod('a', self.sdk_bid + '.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')
        self.mod('a', BID + '.ips', b'PATCH\x00\x01\x20\x00\x01\xBBEOF')
        self.assertEqual(fb.module_build_id(os.path.join(self.exefs, 'sdk')), self.sdk_bid + '00' * 12)
        got = fb.collect_module_patches(self.game, self.exefs)
        self.assertEqual(list(got), ['sdk'])
        found, left, rules = got['sdk']
        self.assertEqual((found, left, rules), ([('a', 'a/exefs/%s.ips' % self.sdk_bid, [(0x10, b'\xAA')])], {}, {'a': 'emulator'}))
        main_found, _, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual(main_found, [('a', 'a/exefs/%s.ips' % BID, [(0x20, b'\xBB')])])

    def test_plain_module_is_left_as_it_is(self):
        path = os.path.join(self.exefs, 'sdk')
        with open(path, 'rb') as f:
            before = f.read()
        fb.unpack_nso(path)
        with open(path, 'rb') as f:
            self.assertEqual(f.read(), before)

    @unittest.skipUnless(importlib.util.find_spec('lz4'), 'needs the lz4 package (bundled with the release)')
    def test_compressed_module_is_unpacked_before_patching(self):
        import lz4.block
        path = os.path.join(self.exefs, 'sdk')
        with open(path, 'rb') as f:
            plain = f.read()
        hdr, body, fo = bytearray(plain[:0x100]), b'', 0x100
        for i in range(3):
            sfo, _, sz = (int.from_bytes(plain[0x10 + 0x10 * i + k:0x14 + 0x10 * i + k], 'little') for k in (0, 4, 8))
            z = lz4.block.compress(plain[sfo:sfo + sz], store_size=False)
            hdr[0x10 + 0x10 * i:0x14 + 0x10 * i] = fo.to_bytes(4, 'little')
            hdr[0x60 + 4 * i:0x64 + 4 * i] = len(z).to_bytes(4, 'little')
            body += z
            fo += len(z)
        hdr[12:16] = (7 | 0x38).to_bytes(4, 'little')      # text, rodata and data compressed, hashes present
        with open(path, 'wb') as f:
            f.write(bytes(hdr) + body)
        old_path = list(sys.path)
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'nso'))
        try:
            fb.unpack_nso(path)
        finally:
            sys.path[:] = old_path
        with open(path, 'rb') as f:
            data = f.read()
        self.assertEqual(int.from_bytes(data[12:16], 'little') & 7, 0)
        self.assertEqual([seg for _, seg in read_nso(data)], [seg for _, seg in read_nso(plain)])

    def test_recomp_rules_keep_patches_to_main(self):
        self.mod('a', self.sdk_bid + '.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')
        with open(os.path.join(self.game, 'mods', 'a', 'mod.ini'), 'w') as f:
            f.write('patch_rules = recomp\n')
        self.assertEqual(fb.collect_module_patches(self.game, self.exefs), {})

    def test_mod_left_out_of_main_is_left_out_of_sdk(self):
        dump = os.path.join(self.game, 'dump')
        os.makedirs(dump)
        shutil.copyfile(os.path.join(self.exefs, 'sdk'), os.path.join(dump, 'sdk'))
        with open(os.path.join(dump, 'main'), 'wb') as f:
            f.write(make_nso())
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        sdk_patch = [('a', 'a/exefs/s.ips', [(0x110, b'\xAA')])]
        main_patch = [('a', 'a/exefs/m.ips', [(0x140, b'\xBB')])]
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {0x140: 'patch'} if module == 0 else {}
        fb.say = lambda *a: None
        try:
            notes = []
            applied, left, ranges = fb.apply_mod_patches(dump, plain, build, main_patch, {}, {'a': 'emulator'},
                                                         {'sdk': (sdk_patch, {}, {'a': 'emulator'})}, (), notes, False)
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual(applied, [])
        self.assertIn('a', left)
        with open(os.path.join(plain, 'sdk'), 'rb') as f, open(os.path.join(dump, 'sdk'), 'rb') as g:
            self.assertEqual(f.read(), g.read())             # written again without the mod
        self.assertEqual(ranges.get('sdk'), None)

    def test_mod_refused_in_sdk_is_taken_out_of_main_again(self):
        dump = os.path.join(self.game, 'dump')
        os.makedirs(dump)
        shutil.copyfile(os.path.join(self.exefs, 'sdk'), os.path.join(dump, 'sdk'))
        with open(os.path.join(dump, 'main'), 'wb') as f:
            f.write(make_nso())
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {0x110: 'patch'} if module == 1 else {}
        fb.say = lambda *a: None
        try:
            applied, left, ranges = fb.apply_mod_patches(
                dump, plain, build, [('a', 'a/exefs/m.ips', [(0x140, b'\xBB')]), ('b', 'b/exefs/m.ips', [(0x150, b'\xCC')])],
                {}, {'a': 'emulator', 'b': 'emulator'}, {'sdk': ([('a', 'a/exefs/s.ips', [(0x110, b'\xAA')])], {}, {'a': 'emulator'})},
                (), [], False)
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((applied, list(left)), (['b'], ['a']))
        with open(os.path.join(plain, 'main'), 'rb') as f:
            text = read_nso(f.read())[0][1]
        self.assertEqual((text[0x140], text[0x150]), (0x11, 0xCC))   # a's main byte written again from the dump, b kept

    def test_mod_with_main_and_sdk_patches_applies_both(self):
        dump = os.path.join(self.game, 'dump')
        os.makedirs(dump)
        shutil.copyfile(os.path.join(self.exefs, 'sdk'), os.path.join(dump, 'sdk'))
        with open(os.path.join(dump, 'main'), 'wb') as f:
            f.write(make_nso())
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {}
        fb.say = lambda *a: None
        try:
            applied, left, ranges = fb.apply_mod_patches(
                dump, plain, build, [('a', 'a/exefs/m.ips', [(0x140, b'\xBB')])], {}, {'a': 'emulator'},
                {'sdk': ([('a', 'a/exefs/s.ips', [(0x110, b'\xAA')])], {}, {'a': 'emulator'})}, (), [], False)
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((applied, left), (['a'], {}))
        with open(os.path.join(plain, 'sdk'), 'rb') as f:
            self.assertEqual(read_nso(f.read())[0][1][0x110], 0xAA)
        with open(os.path.join(plain, 'main'), 'rb') as f:
            self.assertEqual(read_nso(f.read())[0][1][0x140], 0xBB)
        self.assertTrue(ranges['sdk'].endswith('mod_patched_sdk.txt'))

    def test_sites_are_per_module(self):
        lines = 'patch 7100000010\ninline 7500000020\nnoinline 7500000030\n'
        import builtins; orig = builtins.open
        try:
            fb.open = lambda p, *a, **k: io.StringIO(lines) if str(p).endswith('main.sites') else orig(p, *a, **k)
            self.assertEqual(fb.site_addresses(), {0x10: 'patch'})
            self.assertEqual(fb.site_addresses(1), {0x20: 'inline'})
        finally:
            del fb.open

class LayeredExeFS(unittest.TestCase):
    """[mods] layered_exefs: whole exefs files in mods, the first mod in order winning (Eden's LayeredExeFS), used when they are the
    same build as the game's file (their changed bytes become patch records)."""
    def setUp(self):
        self.game = tempfile.mkdtemp()
        self.dump = os.path.join(self.game, 'dump')
        os.makedirs(self.dump)
        with open(os.path.join(self.dump, 'main'), 'wb') as f:
            f.write(make_nso())

    def tearDown(self):
        shutil.rmtree(self.game, ignore_errors=True)

    def put(self, mod, fname, data, ini=None):
        d = os.path.join(self.game, 'mods', mod, 'exefs')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, fname), 'wb') as f:
            f.write(data)
        if ini:
            with open(os.path.join(self.game, 'mods', mod, 'mod.ini'), 'w') as f:
                f.write(ini)

    def collect(self):
        rules = {}
        fb.collect_exefs_patches(self.game, BID, None, rules)
        notes = []
        out, left, stamp, _ = fb.collect_layered(self.game, self.dump, rules, notes)
        return out, left, stamp, notes

    def changed_main(self, at=0x140, val=0xBB):
        nso = bytearray(make_nso())
        nso[0x100 + at] = val
        return bytes(nso)

    def test_expansion_limit_counts_overlaps_and_files_per_mod(self):
        run = b'\x00\x01\x20\x00\x00\x00\x04\xab'
        self.put('Big', BID + '.a.ips', b'PATCH' + run * 2 + b'EOF')
        self.put('Big', BID + '.b.ips', b'PATCH' + run + b'EOF')
        self.put('Good', BID + '.ips', b'PATCH' + run + b'EOF')
        with patch.object(fb, 'MAX_PATCH_BYTES', 10, create=True):
            found, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual([m for m, _, _ in found], ['Good'])
        self.assertIn('Big/exefs/', left['Big'])
        self.assertIn('limit', left['Big'])

    def test_declared_image_limit_before_unpacking(self):
        for field in (0x18, 0x3c):
            data = bytearray(make_nso())
            data[field:field + 4] = (0x50000000).to_bytes(4, 'little')
            data[12] = int(field == 0x18)
            self.put('Big', 'main', data)
            with patch('nso_unpack.unpack') as unpack:
                out, left, _, _ = self.collect()
                unpack.assert_not_called()
            self.assertFalse(out)
            self.assertIn('Big/exefs/main', left['Big'])
            self.assertIn('limit', left['Big'])

    def test_short_or_locked_whole_file(self):
        self.put('Good', BID + '.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')
        short = bytearray(self.changed_main()) + b'x'
        short[0x38:0x3c] = (DATA[1] + 16).to_bytes(4, 'little')
        for data in (self.changed_main()[:-1], short):
            self.put('Bad', 'main', data)
            out, left, _, _ = self.collect()
            self.assertFalse(out)
            self.assertIn('Bad/exefs/main', left['Bad'])
        self.put('Bad', 'main', self.changed_main())
        path = Path(self.game, 'mods/Bad/exefs/main')
        calls = []

        def locked(p, *args, **kwargs):
            if Path(p) == path:
                calls.append(p)
                if len(calls) == 1:
                    raise PermissionError('held')
            return open(p, *args, **kwargs)

        with patch.object(fb, 'open', locked, create=True):
            out, left, stamp, _ = self.collect()
        self.assertEqual(len(calls), 1)
        self.assertIn('Bad/exefs/main', left['Bad'])
        self.assertFalse(out)
        self.assertNotEqual(self.collect()[2], stamp)
        self.assertEqual(fb.collect_exefs_patches(self.game, BID)[0][0][0], 'Good')

    def test_unreadable_folder_or_switch_is_not_an_enabled_subset(self):
        for name in ('Bad', 'Good'):
            self.put(name, BID + '.ips', b'PATCH\x00\x01\x10\x00\x01\xAAEOF')
        folder = Path(self.game, 'mods/Bad')
        (folder / 'exefs/sub').mkdir()
        scan = os.scandir

        def denied(path):
            if Path(path) == folder / 'exefs/sub':
                raise PermissionError(13, 'held', path)
            return scan(path)

        with patch.object(os, 'scandir', denied):
            found, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual([m for m, _, _ in found], ['Good'])
        self.assertIn('sub', left['Bad'])
        (folder / 'mod.ini').mkdir()
        found, left, _ = fb.collect_exefs_patches(self.game, BID)
        self.assertEqual([m for m, _, _ in found], ['Good'])
        self.assertIn('mod.ini', left['Bad'])
        (folder / 'mod.ini').rmdir()
        (folder / 'mod.ini').write_text('exe fs = off')
        self.assertEqual([m for m, _, _ in fb.collect_exefs_patches(self.game, BID)[0]], ['Good'])

    def test_missing_shipped_list_stops_patching(self):
        with patch.object(fb, 'RECOMP', self.game), self.assertRaisesRegex(fb.Fail, 'main.sites'):
            fb.site_addresses()

    def test_same_build_file_becomes_records_first_mod_wins(self):
        self.put('a', 'MAIN', self.changed_main(0x140, 0xBB))       # names matched case-insensitively
        self.put('b', 'main', self.changed_main(0x150, 0xCC))
        out, left, stamp, notes = self.collect()
        self.assertEqual((out, left), ({'main': [('a', 'a/exefs/MAIN', [(0x140, b'\xBB')])]}, {}))
        self.assertEqual([m for m, _, _ in stamp], ['a'])
        self.assertTrue(any('replaces main' in n for n in notes))

    def test_runs_join_over_small_gaps_and_longer_segments_become_caves(self):
        nso = bytearray(make_nso())
        nso[0x100 + 0x10] = 0x01
        nso[0x100 + 0x14] = 0x02                                     # 3 unchanged bytes between: one run
        nso[0x100 + 0x40] = 0x03                                     # far away: its own run
        recs, why = fb.layered_records(make_nso(), bytes(nso))
        self.assertIsNone(why)
        self.assertEqual(recs, [(0x10, b'\x01\x11\x11\x11\x02'), (0x40, b'\x03')])
        dump = make_nso()
        segs = fb.nso_segments(dump)
        longer = bytearray(dump)
        longer[0x18:0x1C] = (TEXT[1] + 4).to_bytes(4, 'little')      # text 4 bytes longer: a cave
        longer = bytes(longer[:0x100 + TEXT[1]]) + b'\xAA' * 4 + bytes(longer[0x100 + TEXT[1]:])
        for i in (1, 2):                                             # later segments move up in the file
            fo = int.from_bytes(longer[0x10 + 0x10 * i:0x14 + 0x10 * i], 'little') + 4
            longer = longer[:0x10 + 0x10 * i] + fo.to_bytes(4, 'little') + longer[0x14 + 0x10 * i:]
        recs, why = fb.layered_records(dump, longer)
        self.assertEqual((recs, why), ([(segs[0][1] + TEXT[1], b'\xAA' * 4)], None))
        shorter = bytearray(dump)
        shorter[0x18:0x1C] = (TEXT[1] - 4).to_bytes(4, 'little')
        recs, why = fb.layered_records(dump, bytes(shorter))
        self.assertIsNone(recs)
        self.assertIn('shorter', why)

    def test_other_build_new_module_and_npdm(self):
        other = bytearray(self.changed_main())
        other[0x40] ^= 0xFF
        self.put('a', 'main', bytes(other))
        self.put('b', 'subsdk9', b'NSO0' + bytes(0x200))
        self.put('c', 'main.npdm', b'META')
        out, left, stamp, notes = self.collect()
        self.assertEqual(out, {})
        self.assertIn('another build', left['a'])
        self.assertIn('subsdk9', left['b'])
        self.assertNotIn('c', left)
        self.assertTrue(any('main.npdm' in n for n in notes))
        self.assertEqual(sorted(m for m, _, _ in stamp), ['a', 'b'])                 # main.npdm is never read: not stamped

    def test_recomp_rules_and_switched_off_mods_skip_whole_files(self):
        self.put('a', 'main', self.changed_main(), 'patch_rules = recomp\n')
        self.put('b', 'main', self.changed_main(), 'exefs = off\n')
        out, left, stamp, _ = self.collect()
        self.assertEqual((out, left, stamp), ({}, {}, []))

    def test_whole_file_is_the_base_and_earlier_mods_patches_go_on_top(self):
        self.put('b', 'main', self.changed_main(0x140, 0xBB))
        out, _, _, _ = self.collect()
        main = os.path.join(self.game, 'plain_main')
        shutil.copyfile(os.path.join(self.dump, 'main'), main)
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {}
        fb.say = lambda *a: None
        try:
            applied, left = fb.apply_exefs_patches(main, out['main'] + [('a', 'a/exefs/x.ips', [(0x140, b'\xAA')])],
                                                   (), {'a': 'emulator', 'b': 'emulator'})
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((sorted(applied), left), (['a', 'b'], {}))
        with open(main, 'rb') as f:
            self.assertEqual(read_nso(f.read())[0][1][0x140], 0xAA)

    def test_patches_go_on_top_of_a_whole_files_cave(self):
        main = os.path.join(self.game, 'plain_main')
        shutil.copyfile(os.path.join(self.dump, 'main'), main)
        cave = TEXT[1]
        lay = [('b', 'b/exefs/main', [(cave, b'\x1F\x20\x03\xD5')])]
        ips = [('a', 'a/exefs/x.ips', [(cave, b'\xAA')]), ('b', 'b/exefs/y.ips', [(cave + 1, b'\xBB')])]
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {}
        fb.say = lambda *a: None
        try:
            applied, left = fb.apply_exefs_patches(main, lay + ips, (), {'a': 'emulator', 'b': 'emulator'})
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((sorted(applied), left), (['a', 'b'], {}))

    def test_module_switch_changes_the_stamp_of_a_whole_sdk(self):
        self.put('a', 'sdk', self.changed_main())
        picks = fb.layered_picks(self.game, {'a': 'emulator'})
        self.assertNotEqual(fb.layered_stamp(picks, True), fb.layered_stamp(picks, False))

    def test_refusal_in_one_group_takes_the_whole_file_out_again(self):
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        lay = [('b', 'b/exefs/main', [(0x140, b'\xBB')])]
        ips = [('a', 'a/exefs/x.ips', [(0x150, b'\xAA')]), ('b', 'b/exefs/y.ips', [(0x160, b'\xCC')])]
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {0x160: 'patch'}
        fb.say = lambda *a: None
        try:
            applied, left, _ = fb.apply_mod_patches(self.dump, plain, build, lay + ips, {}, {'a': 'emulator', 'b': 'emulator'}, {}, (), [],
                                                    False)
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((applied, list(left)), (['a'], ['b']))
        with open(os.path.join(plain, 'main'), 'rb') as f:
            text = read_nso(f.read())[0][1]
        self.assertEqual((text[0x140], text[0x150]), (0x11, 0xAA))

    def test_smaller_bss_gives_the_module_the_whole_files_end(self):
        # the game's main has a big .bss (image end 0x7000); the mod's same-build main has a small one (0x4000): Eden loads the mod's
        # file with its own size, so the patched NSO ends at 0x4000 too and later modules move up in Eden's layout
        big = bytearray(make_nso())
        big[0x3C:0x40] = (0x40 + 0x3000).to_bytes(4, 'little')
        with open(os.path.join(self.dump, 'main'), 'wb') as f:
            f.write(big)
        self.put('a', 'main', make_nso())
        rules, notes = {}, []
        fb.collect_exefs_patches(self.game, BID, None, rules)
        out, left, _, grows = fb.collect_layered(self.game, self.dump, rules, notes)
        self.assertEqual((out, left), ({}, {}))                      # no changed bytes
        self.assertEqual(grows, {'main': ('a', 0x4000)})
        self.assertTrue(any('image 0x4000 bytes long' in n for n in notes))
        self.assertFalse(any('is the same as' in n for n in notes))   # it changes the module's size
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        say = fb.say
        fb.say = lambda *a: None
        try:
            applied, _, _ = fb.apply_mod_patches(self.dump, plain, build, [], {}, rules, {}, (), [], False, grows)
            self.assertEqual(applied, ['a'])
            with open(os.path.join(plain, 'main'), 'rb') as f:
                data = f.read()
            self.assertEqual(fb.nso_image_end(data, fb.nso_segments(data)), 0x4000)
            # a mod left out keeps the game's size
            fb.apply_mod_patches(self.dump, plain, build, [], {'a': 'left out'}, rules, {}, (), [], False, grows)
            with open(os.path.join(plain, 'main'), 'rb') as f:
                data = f.read()
            self.assertEqual(fb.nso_image_end(data, fb.nso_segments(data)), 0x7000)
        finally:
            fb.say = say

    def test_whole_file_pick_sorts_by_the_mods_own_name(self):
        # Eden's LayeredExeFS sorts load/<id>/<name> by name: contents/<id>/Alpha is "Alpha" and beats a top-level Beta
        self.put('Beta', 'main', self.changed_main(0x150, 0xCC))
        self.put(os.path.join('contents', '%016X' % fb.PROGRAM_ID, 'Alpha'), 'main', self.changed_main(0x140, 0xBB))
        picks = fb.layered_picks(self.game, {})
        self.assertEqual(picks['main'][0], 'contents/%016X/Alpha' % fb.PROGRAM_ID)

    def test_runs_split_at_an_unchanged_word(self):
        nso = bytearray(make_nso())
        nso[0x100 + 0x10] = 0x01
        nso[0x100 + 0x18] = 0x02                                     # word 0x14 unchanged between: two runs
        recs, _ = fb.layered_records(make_nso(), bytes(nso))
        self.assertEqual(recs, [(0x10, b'\x01'), (0x18, b'\x02')])

    def test_bigger_image_grows_bss_first(self):
        big = bytearray(make_nso())                                  # data 0x80 bytes longer and 0x2000 more .bss: a bigger image
        segs = fb.nso_segments(big)
        big[0x38:0x3C] = (DATA[1] + 0x80).to_bytes(4, 'little')
        big[0x3C:0x40] = (0x2000).to_bytes(4, 'little')
        big = bytes(big[:segs[2][0] + DATA[1]]) + b'\x5A' * 0x80
        self.put('a', 'main', big)
        out, left, _, grows = fb.collect_layered(self.game, self.dump, {'a': 'emulator'}, [])
        self.assertEqual(left, {})
        self.assertEqual(grows, {'main': ('a', fb.nso_image_end(big, fb.nso_segments(big)))})
        self.assertEqual(out['main'][0][2], [(DATA[0] + DATA[1], b'\x5A' * 0x80)])
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {}
        fb.say = lambda *a: None
        try:
            applied, left, _ = fb.apply_mod_patches(self.dump, plain, build, out['main'], {}, {'a': 'emulator'}, {}, (), [], True, grows)
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((applied, left), (['a'], {}))
        with open(os.path.join(plain, 'main'), 'rb') as f:
            data = f.read()
        self.assertEqual(fb.nso_image_end(data, fb.nso_segments(data)), grows['main'][1])

    def test_refused_mod_takes_its_growth_back(self):
        plain, build = os.path.join(self.game, 'plain'), os.path.join(self.game, 'build')
        os.makedirs(build)
        grows = {'main': ('a', 0x6000)}
        sites, say = fb.site_addresses, fb.say
        fb.site_addresses = lambda module=0: {0x140: 'patch'}
        fb.say = lambda *a: None
        try:
            applied, left, _ = fb.apply_mod_patches(self.dump, plain, build, [('a', 'a/exefs/main', [(0x140, b'\xBB')])], {},
                                                    {'a': 'emulator'}, {}, (), [], True, grows)
        finally:
            fb.site_addresses, fb.say = sites, say
        self.assertEqual((applied, list(left)), ([], ['a']))
        with open(os.path.join(plain, 'main'), 'rb') as f:
            data = f.read()
        self.assertEqual(fb.nso_image_end(data, fb.nso_segments(data)), fb.nso_image_end(make_nso(), fb.nso_segments(make_nso())))

    def test_module_switch_off_leaves_a_whole_sdk_out(self):
        sdk = os.path.join(self.dump, 'sdk')
        shutil.copyfile(os.path.join(self.dump, 'main'), sdk)
        self.put('a', 'sdk', self.changed_main())
        rules = {}
        fb.collect_exefs_patches(self.game, BID, None, rules)
        out, left, _, _ = fb.collect_layered(self.game, self.dump, rules, [], modules_on=False)
        self.assertEqual(out, {})
        self.assertIn('module_patches', left['a'])
        self.put('c', 'main.npdm', b'META')
        self.assertNotIn('c', [m for m, _, _ in fb.layered_stamp(fb.layered_picks(self.game, {'c': 'emulator', 'a': 'emulator'}))])

    def test_broken_compressed_file_leaves_the_mod_out(self):
        bad = bytearray(make_nso())
        bad[12:16] = (1).to_bytes(4, 'little')                       # text "compressed", but it isn't lz4
        self.put('a', 'main', bytes(bad))
        old = list(sys.path)
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'nso'))
        try:
            out, left, _, _ = self.collect()
        finally:
            sys.path[:] = old
        self.assertEqual(out, {})
        self.assertIn('cannot be read', left['a'])


class CrossFileJumps(unittest.TestCase):
    """[mods] cross_file_jumps: Eden's back-to-back module layout, and the entries mod code reaches across modules or in .data."""
    MAIN, SDK = 0x7100000000, 0x7500000000

    def setUp(self):
        self.plain = tempfile.mkdtemp()
        with open(os.path.join(self.plain, 'main'), 'wb') as f:
            f.write(make_nso())
        with open(os.path.join(self.plain, 'sdk'), 'wb') as f:
            f.write(make_nso())

    def tearDown(self):
        shutil.rmtree(self.plain, ignore_errors=True)

    def poke(self, nso, off, word):
        p = os.path.join(self.plain, nso)
        with open(p, 'rb') as f:
            data = bytearray(f.read())
        fo = next(f for f, m, z in fb.nso_segments(data) if m <= off < m + z) + off - next(m for f, m, z in fb.nso_segments(data) if m <= off < m + z)
        data[fo:fo + 4] = word.to_bytes(4, 'little')
        with open(p, 'wb') as f:
            f.write(data)

    @staticmethod
    def bl(pc, target):
        return 0x94000000 | (((target - pc) >> 2) & 0x3FFFFFF)

    def test_layout_is_back_to_back_in_load_order(self):
        size = fb.nso_image_end(make_nso(), fb.nso_segments(make_nso()))
        self.assertEqual(fb.emulator_file_layout(self.plain), [('main', self.MAIN, 0, size), ('sdk', self.SDK, size, size)])

    def test_branch_into_another_module_and_into_mod_code_in_data(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        pc = self.MAIN + 0x100
        self.poke('main', 0x100, self.bl(pc, self.MAIN + size + 0x10))                 # Eden: sdk text +0x10
        self.poke('main', 0x104, self.bl(pc + 4, self.MAIN + size + DATA[0] + 0x10))   # Eden: sdk .data +0x10 (mod code there)
        self.poke('sdk', DATA[0] + 0x10, self.bl(self.SDK + DATA[0] + 0x10, self.SDK - size + 0x200))   # back into main +0x200
        ranges = {'main': [(0x100, 0x108)], 'sdk': [(DATA[0] + 0x10, DATA[0] + 0x20)]}
        got = fb.mod_code_entries(self.plain, layout, ranges)
        self.assertEqual(got, {'sdk': [(self.SDK + 0x10, 0), (self.SDK + DATA[0] + 0x10, self.SDK + DATA[0] + 0x20)],
                               'main': [(self.MAIN + 0x200, 0)]})

    def test_code_in_data_is_read_to_its_first_return(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        pc = self.MAIN + 0x100
        self.poke('main', 0x100, self.bl(pc, self.MAIN + size + DATA[0] + 0x10))
        self.poke('sdk', DATA[0] + 0x10, 0xD65F03C0)                                    # ret
        self.poke('sdk', DATA[0] + 0x14, self.bl(self.SDK + DATA[0] + 0x14, self.SDK - size + 0x200))   # data after it
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(DATA[0] + 0x10, DATA[0] + 0x20)]})
        self.assertEqual(got, {'sdk': [(self.SDK + DATA[0] + 0x10, self.SDK + DATA[0] + 0x14)]})   # ends after the ret

    def test_return_point_of_a_hand_made_call_is_an_entry(self):
        # adr x15, ret_point; b routine ... routine: br x15 (the Chore-less mod's pattern): the return point is reached by a BR
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x1000006F)                                          # adr x15, +12 (-> d + 0x1c)
        self.poke('sdk', d + 0x14, 0x14000003)                                          # b +12 (-> d + 0x20)
        self.poke('sdk', d + 0x1c, 0xD65F03C0)                                          # return point: ret
        self.poke('sdk', d + 0x20, 0xD61F01E0)                                          # routine: br x15
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x30)]})
        S = self.SDK + d
        self.assertEqual(got, {'sdk': [(S + 0x10, S + 0x18), (S + 0x1c, S + 0x20), (S + 0x20, S + 0x24)]})

    def test_adr_not_followed_by_a_branch_adds_no_data_entry(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x1000006F)                                          # adr x15, +12: a table, not a return point
        self.poke('sdk', d + 0x14, 0xD65F03C0)                                          # ret
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x30)]})
        self.assertEqual(got, {'sdk': [(self.SDK + d + 0x10, self.SDK + d + 0x18)]})

    def test_return_point_of_a_br_call_is_an_entry(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x1000004D)                                          # adr x13, +8 (-> d + 0x18)
        self.poke('sdk', d + 0x14, 0xD61F0200)                                          # br x16
        self.poke('sdk', d + 0x18, 0xD65F03C0)                                          # return point: ret
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x30)]})
        S = self.SDK + d
        self.assertEqual(got, {'sdk': [(S + 0x10, S + 0x18), (S + 0x18, S + 0x1c)]})

    def test_routine_with_an_inner_hand_made_call(self):
        # adr x15, r1; b routine ... routine: adr x13, r2; br x16; r2: br x15 (Chore-less sdk+0x1104108): r1 is still an entry
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x1000006F)                                          # adr x15, +12 (-> d + 0x1c)
        self.poke('sdk', d + 0x14, 0x14000003)                                          # b +12 (-> d + 0x20)
        self.poke('sdk', d + 0x1c, 0xD65F03C0)                                          # r1: ret
        self.poke('sdk', d + 0x20, 0x1000004D)                                          # adr x13, +8 (-> d + 0x28)
        self.poke('sdk', d + 0x24, 0xD61F0200)                                          # br x16
        self.poke('sdk', d + 0x28, 0xD61F01E0)                                          # r2: br x15
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x30)]})
        S = self.SDK + d
        self.assertIn((S + 0x1c, S + 0x20), got['sdk'])
        self.assertIn((S + 0x28, S + 0x2c), got['sdk'])

    def test_inner_return_point_further_on_and_inner_call_reusing_rd(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        S = self.SDK + d
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x1000006F)                                          # adr x15, +12 (-> d + 0x1c)
        self.poke('sdk', d + 0x14, 0x14000003)                                          # b +12 (-> d + 0x20)
        self.poke('sdk', d + 0x1c, 0xD65F03C0)                                          # r1: ret
        self.poke('sdk', d + 0x20, 0x1000008D)                                          # adr x13, +16 (-> d + 0x30)
        self.poke('sdk', d + 0x24, 0xD61F0200)                                          # br x16
        self.poke('sdk', d + 0x28, 0xD65F03C0)                                          # ret (not on the path)
        self.poke('sdk', d + 0x30, 0xD61F01E0)                                          # r2: br x15
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x40)]})
        self.assertIn((S + 0x1c, S + 0x20), got['sdk'])
        self.poke('sdk', d + 0x20, 0x1000008F)                                          # adr x15, +16: overwrites the return
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x40)]})
        self.assertNotIn(S + 0x1c, [a for a, _ in got['sdk']])

    def test_routine_ending_in_another_register_is_no_hand_call(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x1000006F)                                          # adr x15, +12 (-> d + 0x1c)
        self.poke('sdk', d + 0x14, 0x14000003)                                          # b +12 (-> d + 0x20)
        self.poke('sdk', d + 0x20, 0xD61F0200)                                          # br x16, no ADR before it
        self.poke('sdk', d + 0x24, 0xD61F01E0)                                          # br x15 after it: not read
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x30)]})
        self.assertNotIn(self.SDK + d + 0x1c, [a for a, _ in got['sdk']])

    def test_tail_call_passing_an_address_adds_no_entry(self):
        layout = fb.emulator_file_layout(self.plain)
        size = layout[0][3]
        d = DATA[0]
        self.poke('main', 0x100, self.bl(self.MAIN + 0x100, self.MAIN + size + d + 0x10))
        self.poke('sdk', d + 0x10, 0x10000060)                                          # adr x0, +12 (-> d + 0x1c: a table)
        self.poke('sdk', d + 0x14, 0x14000003)                                          # b +12 (-> d + 0x20)
        self.poke('sdk', d + 0x20, 0xD65F03C0)                                          # helper: ret
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(d + 0x10, d + 0x30)]})
        S = self.SDK + d
        self.assertEqual(got, {'sdk': [(S + 0x10, S + 0x18), (S + 0x20, S + 0x24)]})

    def test_return_point_in_the_same_text_is_an_entry(self):
        layout = fb.emulator_file_layout(self.plain)
        self.poke('main', 0x100, 0x1000006F)                                            # adr x15, +12 (-> 0x10c)
        self.poke('main', 0x104, 0x14000000 | ((0x200 - 0x104) >> 2))                  # b 0x200
        self.poke('main', 0x200, 0xD61F01E0)                                            # br x15
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x108)]})
        self.assertEqual(got, {'main': [(self.MAIN + 0x10c, 0)]})

    def test_adrp_pairing_stops_at_another_write(self):
        self.assertEqual(fb.pcrel_targets(0x90000001, 0x1000, [0xD2800021, 0x91004021]), [])    # mov x1, #1 between: no pair
        # adrp x9, +1 page; add x0, x9, #0x10; add x1, x9, #0x40: both addresses; a ret ends the run
        adds = [0x91000000 | (0x10 << 10) | (9 << 5), 0x91000001 | (0x40 << 10) | (9 << 5)]
        self.assertEqual(fb.pcrel_targets(0x90000009 | (1 << 29), 0x1000, adds), [('addr', 0x2010), ('addr', 0x2040)])
        self.assertEqual(fb.pcrel_targets(0x90000009 | (1 << 29), 0x1000, [adds[0], 0xD65F03C0, adds[1]]), [('addr', 0x2010)])
        self.assertEqual(fb.pcrel_targets(0x90000009 | (1 << 29), 0x1000, [0xA94027E0, adds[1]]), [])   # ldp x0, x9, [sp]

    def test_own_text_branches_and_data_tables_add_nothing(self):
        layout = fb.emulator_file_layout(self.plain)
        pc = self.MAIN + 0x100
        self.poke('main', 0x100, self.bl(pc, self.MAIN + 0x400))                       # inside main: the lifter finds it
        self.poke('sdk', DATA[0] + 0x10, self.bl(self.SDK + DATA[0] + 0x10, self.SDK + 0x40))   # a .data word nothing branches to
        got = fb.mod_code_entries(self.plain, layout, {'main': [(0x100, 0x104)], 'sdk': [(DATA[0] + 0x10, DATA[0] + 0x14)]})
        self.assertEqual(got, {})

    def test_pcrel_targets_and_map(self):
        pc = 0x1000
        self.assertEqual(fb.pcrel_targets(0x54000040, pc), [('branch', pc + 8)])                  # b.eq +8
        self.assertEqual(fb.pcrel_targets(0xB4000060, pc), [('branch', pc + 12)])                 # cbz x0, +12
        self.assertEqual(fb.pcrel_targets(0x10000080, pc), [('addr', pc + 16)])                   # adr x0, +16
        self.assertEqual(fb.pcrel_targets(0x90000001, pc, [0x91004021]), [('addr', 0x1010)])     # adrp x1 / add x1, x1, #0x10
        layout = [('main', self.MAIN, 0, 0x4000), ('sdk', self.SDK, 0x4000, 0x4000)]
        self.assertEqual(fb.map_cross_file_target(layout, self.MAIN, self.MAIN, self.MAIN + 0x4008), ('sdk', self.SDK + 8))
        self.assertEqual(fb.map_cross_file_target(layout, self.MAIN, self.MAIN, self.MAIN + 0x10), ('main', self.MAIN + 0x10))
        self.assertEqual(fb.map_cross_file_target(layout, self.MAIN, self.MAIN, self.MAIN + 0x9000), (None, self.MAIN + 0x9000))

    def test_stamp_names_the_switch_only_when_off(self):
        p = [('m', 'm/exefs/p.ips', [(0x10, b'\x01')])]
        self.assertEqual(fb.exefs_patch_stamp(p, {}, 'emulator'), fb.exefs_patch_stamp(p, {}, 'emulator', True, True))
        self.assertNotEqual(fb.exefs_patch_stamp(p, {}, 'emulator'), fb.exefs_patch_stamp(p, {}, 'emulator', True, False))


class ModIniSwitches(unittest.TestCase):
    """The exefs switch of mod.ini, on the cases the game (common.cpp read_mod_state) and the launcher (mods.rs read_state) are
    tested against too: runtime/tests/data/mod_ini_switches.txt."""

    def test_shared_cases(self):
        with open(os.path.join(ROOT, 'runtime', 'tests', 'data', 'mod_ini_switches.txt'), encoding='utf-8') as f:
            cases = [l.rstrip('\n').split('\t', 2) for l in f if l.strip() and not l.startswith('#')]
        self.assertGreaterEqual(len(cases), 10)
        d = tempfile.mkdtemp()
        try:
            for _romfs, exefs, line in cases:
                with open(os.path.join(d, 'mod.ini'), 'w', encoding='utf-8') as f:
                    f.write(line + '\n')
                self.assertEqual(fb.mod_exefs_on(d), exefs == 'on', line)
        finally:
            shutil.rmtree(d, ignore_errors=True)


if __name__ == '__main__':
    unittest.main(verbosity=1)

