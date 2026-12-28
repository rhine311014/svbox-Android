#!/usr/bin/env python3
"""Guest root-manager channel: identity checks and restricted commands.

Runs the real broker on a Linux host. Peer identity is faked the same way
svbox publishes it: a .pid_ids/<pid> file holding {r,e,s,fs uid, r,e,s,fs gid}
for the connecting process.
"""
import json
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
MANAGER = 'org.svbox.rootmanager'
MGR_UID = 10100
APP_UID = 10123


class ManagerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bin = tempfile.TemporaryDirectory(prefix='su-mgr-bin-')
        cls.cli = Path(cls.bin.name) / 'broker'
        cxx = shutil.which('clang++') or shutil.which('g++')
        subprocess.run([cxx, '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined',
                        '-pthread', '-Wall', '-Wextra', '-Werror',
                        str(REPO / 'tests/su_broker_cli.cpp'),
                        str(REPO / 'su/su_broker.cpp'), '-o', str(cls.cli)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.bin.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='su-mgr-')
        t = self.t = Path(self.tmp.name)
        (t / 'sock').mkdir()
        (t / '.pid_ids').mkdir()
        (t / 'packages.list').write_text(
            f'{MANAGER} {MGR_UID} 0 /data/user/0/{MANAGER} default:targetSdkVersion=34 none 0 1\n'
            f'com.example.app {APP_UID} 0 /data/user/0/com.example.app default:targetSdkVersion=34 none 0 1\n')
        (t / 'policy.tsv').write_text(
            f'svbox-su-policy-v1\n{APP_UID}\tcom.example.app\tallow\t1\n')
        self.broker = subprocess.Popen(
            [str(self.cli), str(t / 'sock/svbox_su'), str(t / '.pid_ids'),
             str(t / 'packages.list'), str(t / 'policy.tsv'), '30000', '0',
             str(t / 'sock/svbox_su_mgr'), MANAGER],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.assertEqual(self.broker.stdout.readline(), 'ready\n')

    def tearDown(self):
        self.broker.stdin.close()
        self.assertEqual(self.broker.wait(20), 0)
        self.broker.stdout.close()
        self.tmp.cleanup()

    def publish_ids(self, ruid, euid=None):
        euid = ruid if euid is None else euid
        (self.t / '.pid_ids' / str(os.getpid())).write_bytes(
            struct.pack('<8I', ruid, euid, ruid, ruid, ruid, ruid, ruid, ruid))

    def mgr(self, *commands, ruid=MGR_UID, euid=None):
        self.publish_ids(ruid, euid)
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(str(self.t / 'sock/svbox_su_mgr'))
            out = []
            buf = b''
            for cmd in commands:
                s.sendall(cmd.encode() + b'\n')
                while b'\n' not in buf:
                    chunk = s.recv(65536)
                    if not chunk:
                        raise AssertionError('manager connection closed')
                    buf += chunk
                line, buf = buf.split(b'\n', 1)
                out.append(json.loads(line))
            return out

    def test_manager_reads_state_and_changes_policy(self):
        state, changed, state2 = self.mgr('state', f'policy {APP_UID} deny', 'state')
        self.assertTrue(state['ok'])
        self.assertEqual(state['policies'][0]['allow'], True)
        self.assertEqual(changed, {'ok': True})
        self.assertEqual(state2['policies'][0]['allow'], False)

    def test_manager_cannot_decide_live_prompt(self):
        (answer,) = self.mgr('decide 1 allow always')
        self.assertEqual(answer, {'ok': False, 'error': 'forbidden'})

    def test_ordinary_app_is_refused(self):
        self.publish_ids(APP_UID)
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(str(self.t / 'sock/svbox_su_mgr'))
            s.sendall(b'state\n')
            try:
                self.assertEqual(s.recv(65536), b'')
            except ConnectionResetError:
                pass  # refused on accept

    def test_setuid_identity_is_refused(self):
        self.publish_ids(MGR_UID, euid=0)
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(str(self.t / 'sock/svbox_su_mgr'))
            s.sendall(b'state\n')
            try:
                self.assertEqual(s.recv(65536), b'')
            except ConnectionResetError:
                pass  # refused on accept

    def test_wrong_package_for_uid_is_refused(self):
        (self.t / 'packages.list').write_text(
            f'com.other.app {MGR_UID} 0 /data/user/0/com.other.app default:targetSdkVersion=34 none 0 1\n')
        self.publish_ids(MGR_UID)
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(str(self.t / 'sock/svbox_su_mgr'))
            s.sendall(b'state\n')
            try:
                self.assertEqual(s.recv(65536), b'')
            except ConnectionResetError:
                pass  # refused on accept


if __name__ == '__main__':
    unittest.main(verbosity=2)
