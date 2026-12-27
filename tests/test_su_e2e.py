#!/usr/bin/env python3
"""App-level root end to end: the real guest `su` inside a real svbox
container against the real broker. Needs an aarch64 Linux host with clang,
clang++, python3 and dash; run it as an ordinary user, as on HarmonyOS.

    [SU_MODE=map|trap] python3 tests/test_su_e2e.py /path/to/svbox/build/svbox

The two modes split what the phone runtime (Tier 1S) combines, because svbox
cannot run Debian's dynamic programs with both at once:
  map   `su` code comes from a separate file through --ro-file-map, while the
        set-user-ID mode comes from the staged copy at the guest path;
  trap  no inline patching, syscalls intercepted by seccomp alone."""
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SVBOX = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 else Path('../svbox/build/svbox').resolve()
APP = 10123
MODE = os.environ.get('SU_MODE', 'map')
assert MODE in ('map', 'trap')
PYTHON = str(Path(sys.executable).resolve())

# Drops to an app uid the way zygote does, then runs argv.
AS_APP = ('import os,sys\n'
          'u=int(sys.argv[1])\n'
          'os.setgroups([u,3003]); os.setresgid(u,u,u); os.setresuid(u,u,u)\n'
          'os.execvp(sys.argv[2],sys.argv[2:])\n')


class SuTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bin = tempfile.TemporaryDirectory(prefix='su-bin-')
        b = Path(cls.bin.name)
        cls.su = b / 'libsvbox_su.so'
        subprocess.run(['clang', '-O2', '-Wall', '-Wextra', '-Werror', '-fPIE', '-fno-stack-protector',
                        '-ffreestanding', '-fno-builtin', '-nostdlib', '-pie', '-Wl,--no-dynamic-linker',
                        '-Wl,-e,_start', '-Wl,-z,max-page-size=4096', str(REPO / 'su/svbox_su.c'),
                        '-o', str(cls.su)], check=True)
        cls.su.chmod(0o755)
        cls.cli = b / 'broker'
        subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-pthread',
                        '-Wall', '-Wextra', '-Werror', str(REPO / 'tests/su_broker_cli.cpp'),
                        str(REPO / 'su/su_broker.cpp'), '-o', str(cls.cli)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.bin.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='su-e2e-')
        t = self.t = Path(self.tmp.name)
        for d in ('system/xbin', 'system/bin', 'sock', 'scratch', 'glue', 'data'):
            (t / d).mkdir(parents=True)
        shutil.copy('/bin/dash', t / 'system/bin/sh')
        staged = self.su.read_bytes()
        if MODE == 'map': # Recognizable should it ever run instead of the mapped file
            staged = staged.replace(b'1.0:SVBOXSU', b'1.0:STAGED!')
        (t / 'system/xbin/su').write_bytes(staged)
        (t / 'system/xbin/su').chmod(0o4755)
        (t / 'map.tsv').write_text(f'/system/xbin/su\t{self.su}\n')
        # An empty owner database, as the runtime's EnsureOwnerDb() creates it.
        (t / 'owner.db').write_bytes(struct.pack('<8s4I40x', b'ELFOWN1\0', 4096, 0, 0, 0) + bytes(4096 * 32))
        self.packages({'com.example.app': APP})
        self.broker = None
        self.procs = []
        self.start_broker()

    def tearDown(self):
        for p in self.procs:
            if p.poll() is None:
                p.kill()
            p.communicate()
        self.stop_broker()
        self.tmp.cleanup()

    def packages(self, items):
        (self.t / 'packages.list').write_text(''.join(
            f'{p} {u} 0 /data/user/0/{p} default:targetSdkVersion=34 none 0 1\n' for p, u in items.items()))

    def start_broker(self, prompt_ms=30000, cooldown_ms=0):
        self.stop_broker()
        t = self.t
        self.broker = subprocess.Popen(
            [str(self.cli), str(t / 'sock/svbox_su'), str(t / 'scratch/.pid_ids'), str(t / 'packages.list'),
             str(t / 'policy.tsv'), str(prompt_ms), str(cooldown_ms)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.assertEqual(self.broker.stdout.readline(), 'ready\n')

    def stop_broker(self):
        if self.broker:
            self.broker.stdin.close()
            self.assertEqual(self.broker.wait(20), 0, 'broker failed (sanitizer?)')
            self.broker.stdout.close()
            self.broker = None

    def ctl(self, cmd):
        self.broker.stdin.write(cmd + '\n')
        self.broker.stdin.flush()
        return json.loads(self.broker.stdout.readline())

    def guest(self, *argv, uid=APP, env=(), stdin=subprocess.DEVNULL):
        t = self.t
        args = [str(SVBOX), '--root', '/', '-u', '0:0', '--cap-add', 'ALL',
                *(['--ro-file-map', str(t / 'map.tsv')] if MODE == 'map' else
                  ['--seccomp-backstop', '--trap-sigsys', '--no-inline-patch']),
                '-e', 'PATH=/usr/bin:/bin', '--kernel-sysname', 'Linux', '--emulate-mounts', '--mount-scratch', str(t / 'scratch'),
                '--glue-dir', str(t / 'glue'), '--owner-db', str(t / 'owner.db'),
                '-v', f'{t}/system:/system', '-v', f'{t}/sock:/dev/socket', '-v', f'{t}/data:/data']
        for e in env:
            args += ['-e', e]
        args += ['--', PYTHON.lstrip('/'), '-B', '-c', AS_APP, str(uid), *argv]
        p = subprocess.Popen(args, stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True, start_new_session=True, cwd='/')
        self.procs.append(p)
        return p

    def app_su(self, *argv, **kw):
        return self.guest('/system/xbin/su', *argv, **kw)

    def prompt(self, count=1):
        for _ in range(600):
            if self.ctl('pending') >= count:
                return self.ctl('state')['pending']
            if self.procs[-1].poll() is not None:
                self.fail(('guest exited', self.procs[-1].returncode, *self.procs[-1].communicate()))
            time.sleep(0.05)
        self.fail('no prompt; ' + json.dumps(self.ctl('state')))

    def done(self, p, code=0, stdin=None):
        out, err = p.communicate(stdin, timeout=60)
        self.assertEqual(p.returncode, code, (out, err))
        return out

    def allow_always(self):
        p = self.app_su('-c', 'true')
        r = self.prompt()[0]
        self.assertEqual(self.ctl(f'decide {r["id"]} allow always'), {'ok': True, 'remembered': True})
        self.done(p)

    def last(self):
        return self.ctl('state')['log'][0]

    def test_prompt_names_the_app_and_deny_runs_nothing(self):
        p = self.app_su('-c', 'echo ran; id')
        r = self.prompt()[0]
        self.assertEqual([r['uid'], r['pkg'], r['toUid'], r['cmd']], [APP, 'com.example.app', 0, 'echo ran; id'])
        self.assertTrue(self.ctl(f'decide {r["id"]} deny once')['ok'])
        self.assertEqual(self.done(p, 1), '')
        self.assertEqual(self.ctl('state')['policies'], [])

    def test_allow_once_asks_again(self):
        for _ in range(2):
            p = self.app_su('-c', 'id')
            self.ctl(f'decide {self.prompt()[0]["id"]} allow once')
            self.assertTrue(self.done(p).startswith('uid=0(root) gid=0(root) groups=0(root)'))

    def test_always_survives_restart_and_can_be_changed(self):
        self.allow_always()
        self.start_broker()
        self.assertEqual(self.done(self.app_su('-c', 'id -u')), '0\n')
        self.assertEqual(self.last()['reason'], 'policy')
        self.assertTrue(self.ctl(f'policy {APP} deny')['ok'])
        self.done(self.app_su('-c', 'id -u'), 1)
        self.assertTrue(self.ctl(f'policy {APP} forget')['ok'])
        self.app_su('-c', 'id -u')
        self.prompt()

    def test_reused_uid_does_not_inherit(self):
        self.allow_always()
        self.packages({'com.other.app': APP})
        self.app_su('-c', 'id')
        self.assertEqual(self.prompt()[0]['pkg'], 'com.other.app')
        self.assertEqual(self.ctl('state')['policies'], [])

    def test_unknown_package_is_never_remembered(self):
        self.packages({})
        p = self.app_su('-c', 'id -u')
        r = self.prompt()[0]
        self.assertEqual(r['pkg'], '')
        self.assertEqual(self.ctl(f'decide {r["id"]} allow always'), {'ok': True, 'remembered': False})
        self.assertEqual(self.done(p), '0\n')

    def test_other_uids_are_denied_without_prompt(self):
        for uid in (99001, 1000):
            self.done(self.app_su('-c', 'id', uid=uid), 1)
            self.assertEqual(self.last()['reason'], 'unsupported-uid')

    def test_container_root_needs_no_broker(self):
        self.stop_broker()
        self.assertEqual(self.done(self.app_su('-c', 'id -u', uid=0)), '0\n')
        self.done(self.app_su('-c', 'id -u'), 1)

    def test_command_forms(self):
        self.allow_always()
        for args, code, out in (
                (('-c', 'exit 7'), 7, ''),
                (('-c', 'echo', 'a', 'b'), 0, 'a b\n'),
                (('0', 'printf', '%s|', 'a b', '$HOME'), 0, 'a b|$HOME|'),
                (('root', '-c', 'id -u'), 0, '0\n'),
                (('2000', '-c', 'echo $(id -u) $(id -g) $(id -G)'), 0, '2000 2000 2000\n'),
                (('--mount-master', '-g', '5', '-G', '6', '-c', 'echo $(id -g) $(id -G)'), 0, '5 5 6\n'),
                (('-v',), 0, '1.0:SVBOXSU\n'), (('-V',), 0, '1\n'),
                (('--bogus',), 2, ''), (('nobody-here',), 1, ''), (('-c',), 1, '')):
            with self.subTest(args=args):
                self.assertEqual(self.done(self.app_su(*args), code), out)

    def test_interactive_shell_reads_stdin(self):
        self.allow_always()
        p = self.app_su(stdin=subprocess.PIPE)
        self.assertEqual(self.done(p, 3, 'id -u\ncd /data && pwd\nexit 3\n'), '0\n/data\n')
        self.assertEqual(self.last()['cmd'], '')

    def test_environment(self):
        self.allow_always()
        p = self.app_su('-c', 'echo "[$LD_PRELOAD][$HOME][$USER][$SHELL][$KEEP]"',
                        env=('LD_PRELOAD=/nonexistent.so', 'HOME=/x', 'KEEP=1'))
        self.assertEqual(self.done(p), '[][/][root][/system/bin/sh][1]\n')

    def test_root_can_do_what_the_app_cannot(self):
        # Not a read of a 0600 file: svbox does not check permissions on open().
        self.done(self.app_su('-c', 'echo x >/data/f', uid=0))
        self.done(self.guest('/bin/chown', '1000:1000', '/data/f'), 1)
        self.allow_always()
        self.assertEqual(self.done(self.app_su('-c', 'chown 1000:1000 /data/f && stat -c %u:%g /data/f')),
                         '1000:1000\n')

    def test_rewriting_su_does_not_give_root(self):
        code = ('import os,shutil,subprocess,sys\n'
                'su="/system/xbin/su"\n'
                'if sys.argv[1]=="write":\n'
                ' with open("/usr/bin/id","rb") as i, open(su,"r+b") as o: o.write(i.read())\n'
                'else:\n'
                ' shutil.copy("/usr/bin/id",su+"2"); os.chmod(su+"2",0o4755); os.rename(su+"2",su)\n'
                'r=subprocess.run([su,"-u"],capture_output=True,text=True)\n'
                'print("root" if r.stdout.strip()=="0" else "no root")\n')
        for how in ('write', 'replace'):
            with self.subTest(how=how):
                (self.t / 'system/xbin/su').chmod(0o4755)
                self.assertEqual(self.done(self.guest(PYTHON, '-B', '-c', code, how)), 'no root\n')
        self.assertEqual(self.ctl('pending'), 0)

    def test_app_cannot_talk_to_the_broker(self):
        code = ('import socket,struct\n'
                's=socket.socket(socket.AF_UNIX)\n'
                'try:\n'
                ' s.connect("/dev/socket/svbox_su"); s.sendall(struct.pack("<4I480s",0x55535653,1,0,0,b""))\n'
                ' print("reply" if s.recv(8) else "refused")\n'
                'except OSError: print("refused")\n')
        self.assertEqual(self.done(self.guest(PYTHON, '-B', '-c', code)), 'refused\n')
        self.assertEqual(self.ctl('pending'), 0)

    def test_without_set_user_id_it_refuses(self):
        (self.t / 'system/xbin/su').chmod(0o755)
        p = self.app_su('-c', 'id')
        _, err = p.communicate(timeout=60)
        self.assertEqual((p.returncode, err), (1, 'su: not installed set-user-ID root\n'))

    def test_killed_su_withdraws_its_prompt(self):
        p = self.app_su('-c', 'id')
        r = self.prompt()[0]
        os.killpg(p.pid, signal.SIGKILL)
        for _ in range(100):
            if self.ctl('pending') == 0:
                break
            time.sleep(0.05)
        self.assertEqual(self.ctl('pending'), 0)
        self.assertEqual(self.ctl(f'decide {r["id"]} allow always')['error'], 'expired')
        self.assertEqual(self.ctl('state')['policies'], [])

    def test_timeout_then_cooldown_deny(self):
        self.start_broker(prompt_ms=1500, cooldown_ms=60000)
        self.done(self.app_su('-c', 'id'), 1)
        self.assertEqual(self.last()['reason'], 'timeout')
        self.done(self.app_su('-c', 'id'), 1)
        self.assertEqual(self.last()['reason'], 'cooldown')

    def test_same_app_shares_one_prompt(self):
        ps = [self.app_su('-c', 'id -u') for _ in range(2)]
        r = self.prompt()[0]
        # Both must be waiting before the answer: the second has no own prompt.
        time.sleep(8)
        self.assertEqual(self.ctl('pending'), 1)
        self.ctl(f'decide {r["id"]} allow once')
        for p in ps:
            self.assertEqual(self.done(p), '0\n')

    def test_command_text_cannot_disguise_itself(self):
        self.app_su('-c', 'rm x\n\u202eevil\u200b "q" 中文')
        self.assertEqual(self.prompt()[0]['cmd'], 'rm x ?evil? "q" 中文')
        self.app_su('-c', 'x' * 5000, uid=2000)
        r = [x for x in self.prompt(2) if x['uid'] == 2000][0]
        self.assertEqual((r['pkg'], r['cmd']), ('com.android.shell', 'x' * 200 + '...'))


if __name__ == '__main__':
    unittest.main(verbosity=2)
