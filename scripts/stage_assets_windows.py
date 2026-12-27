#!/usr/bin/env python3
"""Windows counterpart of `make stage-assets`, plus the svbox loader and payload.

Usage: python scripts/stage_assets_windows.py --sdk <.../sdk/default/openharmony/native>

Runs scripts/stage_bundle_assets.py unmodified with the HarmonyOS SDK clang, then
copies the libraries that ship inside the entry HAP. All components must already be
built. Afterwards run scripts/stage-signed-hsp.py again (on Linux)."""
import argparse
import os
import runpy
import shutil
import subprocess
import sys
from pathlib import Path

ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("--sdk", required=True, type=Path)
args = ap.parse_args()

REPO = Path(__file__).resolve().parents[1]
SVBOX_BUILD = REPO.parent / "svbox" / "build"
LIBS = REPO / "hap/entry/libs/arm64-v8a"
TARGET = ["--target=aarch64-linux-ohos", "-mno-outline-atomics"]
llvm_bin = args.sdk / "llvm" / "bin"

GUEST = REPO / "gpu/build_guest/out/lib64"
HAP_LIBS = {  # source -> (name in the HAP, strip)
    REPO / "codec2_hal/svbox-codec2-service": ("libsvbox_codec2_service.so", False),
    GUEST / "hw/gralloc.ranchu.so": ("libsvbox_gralloc_ranchu.so", False),
    GUEST / "lib_renderControl_enc.so": ("libsvbox_renderControl_enc.so", False),
    REPO / "gpu/build_host/libgfxstream_host.so": ("libgfxstream_host.so", True),
    SVBOX_BUILD / "svbox": ("libsvbox_loader.so", False),
    SVBOX_BUILD / "payload.bin": ("libsvbox_payload.so", False),
}
# Optional in the Makefile, but the phone build is useless without them.
tools = [llvm_bin / f"{t}.exe" for t in ("clang", "llvm-strip", "llvm-readelf")]
missing = [str(p) for p in [*tools, *HAP_LIBS] if not p.is_file()]
if missing:
    sys.exit("Missing:\n  " + "\n  ".join(missing))

os.environ["PATH"] = str(llvm_bin) + os.pathsep + os.environ["PATH"]
real_run = subprocess.run


def run(cmd, **kw):
    if Path(cmd[0]).stem.lower() == "clang":
        cmd = [cmd[0], *TARGET, *cmd[1:]]
    return real_run(cmd, **kw)


subprocess.run = run
script = REPO / "scripts/stage_bundle_assets.py"
sys.argv = [str(script), str(SVBOX_BUILD / "svbox")]
runpy.run_path(str(script), run_name="__main__")

LIBS.mkdir(parents=True, exist_ok=True)
for old in LIBS.glob("libsvbox*.so"):
    old.unlink()
for src, (name, strip) in HAP_LIBS.items():
    dst = LIBS / name
    shutil.copyfile(src, dst)
    if strip:
        run([str(llvm_bin / "llvm-strip.exe"), "--strip-unneeded", str(dst)], check=True)
    print(f"Staged {name} ({dst.stat().st_size:,} bytes)")
