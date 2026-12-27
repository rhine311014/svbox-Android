#!/usr/bin/env python3
"""Run ../svbox/tools/build.py on Windows with the HarmonyOS SDK clang.

Usage: python scripts/build_svbox_windows.py --sdk <.../sdk/default/openharmony/native> --make <make.exe>
Needs a POSIX sh.exe on PATH (Git for Windows). svbox itself stays unmodified:
only the commands build.py starts are adapted (compiler target, path separators)."""
import argparse
import os
import runpy
import shutil
import subprocess
import sys
from pathlib import Path

ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("--sdk", required=True, type=Path)
ap.add_argument("--make", required=True, type=Path)
args = ap.parse_args()

TARGET = ["--target=aarch64-linux-ohos", "-mno-outline-atomics"]
tools = Path(__file__).resolve().parents[2] / "svbox" / "tools"
llvm_bin = args.sdk / "llvm" / "bin"
for need in (tools / "build.py", llvm_bin / "clang.exe", args.make):
    if not need.exists():
        sys.exit(f"Missing {need}")
if not shutil.which("sh"):
    sys.exit("Missing sh.exe on PATH (install Git for Windows)")
os.environ["PATH"] = str(llvm_bin) + os.pathsep + os.environ["PATH"]
os.environ["MSYS2_ARG_CONV_EXCL"] = "*"

real_run = subprocess.run


def run(cmd, **kw):
    cmd = [str(c).replace("\\", "/") for c in cmd]
    if cmd[0] == "make":
        cmd = [str(args.make), "-j8"] + [
            "CC=clang " + " ".join(TARGET) if c == "CC=clang" else c for c in cmd[1:]]
    elif cmd[0] == "clang":
        cmd = [str(llvm_bin / "clang.exe")] + TARGET + cmd[1:]
    return real_run(cmd, **kw)


subprocess.run = run
sys.path.insert(0, str(tools))
sys.argv = [str(tools / "build.py")]
runpy.run_path(sys.argv[0], run_name="__main__")
