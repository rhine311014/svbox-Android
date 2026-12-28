#!/usr/bin/env python3
"""Module packages: validation, state, boot application and recovery (Linux host)."""
import json
import os
import shutil
import stat
import subprocess
import tempfile
import unittest
import warnings
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PROP = 'id=demo\nname=Demo\nversion=1.0\nauthor=me\ndescription=test\n'


class ModuleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bin = tempfile.TemporaryDirectory(prefix='mod-bin-')
        cls.cli = Path(cls.bin.name) / 'cli'
        cxx = shutil.which('clang++') or shutil.which('g++')
        subprocess.run([cxx, '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Wall', '-Wextra', '-Werror', *os.environ.get('MODULE_TEST_CXXFLAGS', '').split(),
                        str(REPO / 'tests/module_store_cli.cpp'), str(REPO / 'modules/module_store.cpp'),
                        '-o', str(cls.cli), os.environ.get('MODULE_TEST_ZLIB', '-lz')], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.bin.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='mod-')
        self.t = Path(self.tmp.name)
        self.base = self.t / 'device'
        self.base.mkdir()
        self.layer = self.t / 'layer'

    def tearDown(self):
        self.tmp.cleanup()

    def raw(self, *args):
        r = subprocess.run([str(self.cli), str(self.base), *map(str, args)], stdout=subprocess.PIPE, text=True)
        self.assertEqual(r.returncode, 0)
        return r.stdout

    def ctl(self, verb, arg=''):
        return json.loads(self.raw(verb, arg))

    def zip(self, files, name='m.zip', prop=PROP):
        p = self.t / name
        with warnings.catch_warnings():
            warnings.simplefilter('ignore')  # duplicate names on purpose
            with zipfile.ZipFile(p, 'w', zipfile.ZIP_DEFLATED) as z:
                for n, data in ([('module.prop', prop)] if prop is not None else []) + list(files):
                    z.writestr(n, data)
        return p

    def install(self, files, prop=PROP):
        r = self.ctl('install', self.zip(files, prop=prop))
        self.assertTrue(r['ok'], r)
        return r

    def boot(self, *managed):
        shutil.rmtree(self.layer, ignore_errors=True)
        self.layer.mkdir()
        return self.raw('boot', self.layer, *managed)

    def test_off_by_default_then_applied(self):
        self.assertTrue(self.install([('system/etc/hosts', '127.0.0.1 x\n'), ('system.prop', 'a.b=1\n')])['enabled'])
        self.assertIn('note off', self.boot())
        self.assertFalse((self.layer / 'system').exists())
        self.ctl('master', 'on')
        out = self.boot()
        self.assertIn('\na.b=1\n', out)
        f = self.layer / 'system/etc/hosts'
        self.assertEqual(f.read_text(), '127.0.0.1 x\n')
        self.assertEqual(stat.S_IMODE(f.stat().st_mode), 0o644)
        self.raw('booted')
        self.ctl('disable', 'demo')
        self.boot()
        self.assertFalse((self.layer / 'system').exists())
        self.ctl('remove', 'demo')
        self.assertFalse((self.base / 'modules/demo').exists())
        self.assertEqual(self.ctl('list')['modules'], [])

    def test_bad_packages_are_refused_and_leave_nothing(self):
        link = zipfile.ZipInfo('system/etc/l')
        link.create_system = 3
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        cases = {
            'up': [('system/../../x', 'x')], 'abs': [('/x', 'x')], 'back': [('a\\..\\x', 'x')], 'link': [(link, '/data')],
            'dup': [('a', '1'), ('a', '2')], 'filedir': [('a', '1'), ('a/b', '2')], 'wh': [('system/bin/.wh.sh', '')],
            'dot': [('a/./b', '1')], 'empty': [('a//b', '1')], 'ctl': [('a\nb', '1')],
        }
        for name, files in cases.items():
            for verb in ('inspect', 'install'):
                with self.subTest(name=name, verb=verb):
                    self.assertFalse(self.ctl(verb, self.zip(files))['ok'])
        for prop in (None, 'name=x\n', 'id=../x\n', 'id=.new\n', 'id=a/b\n', 'id=1ab\n'):
            with self.subTest(prop=prop):
                self.assertFalse(self.ctl('install', self.zip([], prop=prop))['ok'])
        self.assertEqual(sorted(p.name for p in self.t.iterdir()), ['device', 'm.zip'])
        self.assertEqual([p for p in (self.base / 'modules').rglob('*')] if (self.base / 'modules').exists() else [], [])

    def test_damaged_package_keeps_the_installed_version(self):
        self.install([('system/etc/a', 'old')])
        p = self.zip([('system/etc/a', os.urandom(5000))])
        raw = bytearray(p.read_bytes())
        raw[len(raw) // 2] ^= 0xff
        p.write_bytes(raw)
        self.assertFalse(self.ctl('install', p)['ok'])
        self.assertEqual((self.base / 'modules/demo/system/etc/a').read_text(), 'old')
        for n in (0, 10, 21, 22, len(raw) // 2, len(raw) - 5):
            p.write_bytes(raw[:n])
            self.assertFalse(self.ctl('install', p)['ok'])

    def test_unsupported_parts_start_disabled(self):
        for f, flag in (('zygisk/arm64-v8a.so', 'zygisk'), ('sepolicy.rule', 'sepolicy'), ('customize.sh', 'customize'),
                        ('system/lib64/x.so', 'native'), ('system/bin/x', 'native'), ('system/product/app/x', 'product')):
            with self.subTest(f=f):
                seen = self.ctl('inspect', self.zip([(f, 'x')]))
                self.assertIn(flag, seen['flags'])
                self.assertFalse(seen['willEnable'])
                self.assertFalse(self.install([(f, 'x')])['enabled'])
        self.install([('zygisk/a.so', 'x'), ('service.sh', 'x'), ('system/product/app/x', 'x')])
        self.ctl('enable', 'demo')
        self.ctl('master', 'on')
        self.assertIn('unsupported=1', self.boot())
        self.assertEqual([str(p.relative_to(self.layer)) for p in sorted(self.layer.rglob('*')) if p.is_file()],
                         ['svbox_modules/demo/module.prop', 'svbox_modules/demo/service.sh'])

    def test_svbox_files_and_properties_win(self):
        self.install([('system/xbin/su', 'evil'), ('system/build.prop', 'x'), ('system/vendor/lib64/a', 'x'),
                      ('system/etc/new', 'x'), ('system.prop', 'ro.debuggable=1\nok.key=2\n# c\nbad key=1\nk=' + 'v' * 92 + '\n')])
        self.ctl('enable', 'demo')
        self.ctl('master', 'on')
        shutil.rmtree(self.layer, ignore_errors=True)
        for f, s in (('system/xbin/.wh.su', ''), ('system/build.prop', 'mine'), ('vendor/lib64/b', 'mine')):
            (self.layer / f).parent.mkdir(parents=True, exist_ok=True)
            (self.layer / f).write_text(s)
        out = self.raw('boot', self.layer, 'ro.debuggable')
        self.assertFalse((self.layer / 'system/xbin/su').exists())
        self.assertEqual((self.layer / 'system/build.prop').read_text(), 'mine')
        self.assertTrue((self.layer / 'vendor/lib64/a').exists())
        self.assertIn('keptSvbox=2', out)
        lines = [x for x in out.splitlines() if '=' in x and not x.startswith('log ')]
        self.assertEqual(lines, ['ok.key=2'])

    def test_order_and_replace(self):
        for i in ('bbb', 'aaa'):
            self.install([('system/etc/f', i), ('system.prop', f'k={i}\n'), (f'system/fonts/{i}/.replace', '')],
                         prop=f'id={i}\n')
        self.ctl('master', 'on')
        self.assertIn('\nk=bbb\n', self.boot())
        self.assertEqual((self.layer / 'system/etc/f').read_text(), 'bbb')
        self.assertTrue((self.layer / 'system/fonts/aaa/.wh..wh..opq').exists())
        self.assertFalse((self.layer / 'system/fonts/aaa/.replace').exists())

    def test_two_failed_boots_enter_safe_mode(self):
        self.install([('system/etc/f', 'x')])
        self.ctl('master', 'on')
        self.boot()
        self.raw('booted')
        for _ in range(2):
            self.assertIn('note 1 enabled', self.boot())
        for _ in range(2):
            self.assertIn('note safe mode', self.boot())
            self.assertFalse((self.layer / 'system').exists())
        st = self.ctl('list')
        self.assertTrue(st['safe'] and st['autoSafe'])
        self.ctl('safe', 'off')
        self.assertIn('note 1 enabled', self.boot())
        self.ctl('safe', 'on')
        self.assertIn('note safe mode', self.boot())

    def test_text_shown_to_the_user_is_cleaned(self):
        r = self.ctl('inspect', self.zip([], prop='id=demo\nname=a\u202eb"\\\x01\r\n'))
        self.assertEqual(r['name'], 'a?b"\\ ')


if __name__ == '__main__':
    unittest.main(verbosity=2)
