#!/usr/bin/env python3
"""A link whose target has the same basename must not redirect its directory.

Android's /system/lib64/libc.so -> /apex/.../bionic/libc.so once made the parent
dentry cache map all of /system/lib64 to the bionic directory."""
import subprocess
import sys
import tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import lib  # noqa: E402

here = Path(__file__).resolve().parent
with tempfile.TemporaryDirectory(prefix='samename-', dir=lib.BUILD) as temp:
    root = Path(temp)
    lib.build_probe(here / 'samename_link_probe.c', root / 'probe')
    for name in ('lib64', 'apex'):
        (root / name).mkdir()
    (root / 'apex/x.so').write_text('X')
    (root / 'apex/z.so').write_text('W')  # the wrong z.so
    (root / 'lib64/x.so').symlink_to('/apex/x.so')
    (root / 'lib64/y.so').write_text('Y')
    (root / 'lib64/z.so').write_text('Z')
    p = subprocess.run([str(lib.loader()), '--root', str(root), '--', './probe'],
                       capture_output=True, text=True, timeout=15)
    assert (p.returncode, p.stdout) == (0, 'XYZY\n'), (p.returncode, p.stdout, p.stderr)
print('PASS: same-name link keeps its directory')
