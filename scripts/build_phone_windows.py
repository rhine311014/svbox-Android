#!/usr/bin/env python3
"""Build and sign the phoneLocal test HAP + HSP on Windows with DevEco Studio.

Usage: python scripts/build_phone_windows.py --deveco <DevEco Studio dir> [--build-mode debug|release] [--skip-hsp]

Needs automatic signing set up in DevEco for product phoneLocal, and the assets staged
by stage_assets_windows.py + stage-signed-hsp.py. Reuses the package audit of
build-phone-local-2in1.py. Installs nothing."""
import argparse
import importlib.util
import os
import shutil
import subprocess
import sys
from pathlib import Path

ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("--deveco", required=True, type=Path)
ap.add_argument("--build-mode", choices=["release", "debug"], default="debug")
ap.add_argument("--skip-hsp", action="store_true", help="Reuse the built android14_core HSP")
args = ap.parse_args()

REPO = Path(__file__).resolve().parents[1]
HAP_DIR = REPO / "hap"
node = args.deveco / "tools/node/node.exe"
hvigor = args.deveco / "tools/hvigor/bin/hvigorw.js"
java = args.deveco / "jbr/bin"
for need in (node, hvigor, java, HAP_DIR / "entry/libs/arm64-v8a/libsvbox_loader.so",
             HAP_DIR / "entry/libs/arm64-v8a/libsvbox_payload.so",
             HAP_DIR / "entry/src/main/resources/rawfile/svbox_guest.tar.gz",
             HAP_DIR / "android14_core/src/main/resources/rawfile/signed_elf_manifest.tsv"):
    if not need.exists():
        sys.exit(f"Missing {need}")

spec = importlib.util.spec_from_file_location("phone_local", REPO / "scripts/build-phone-local-2in1.py")
phone_local = importlib.util.module_from_spec(spec)
spec.loader.exec_module(phone_local)

env = dict(os.environ, DEVECO_SDK_HOME=str(args.deveco / "sdk"), NODE_HOME=str(node.parent))
env["PATH"] = os.pathsep.join([str(node.parent), str(java), env["PATH"]])


def out(module: str, name: str) -> Path:
    return HAP_DIR / module / "build/phoneLocal/outputs/phone" / name


builds = [("entry", "assembleHap")] + ([] if args.skip_hsp else [("android14_core", "assembleHsp")])
for module, task in builds:
    shutil.rmtree(HAP_DIR / module / "build/phoneLocal/outputs", ignore_errors=True)
    print(f"==> {task} {module}@phone ({args.build_mode})", flush=True)
    subprocess.run([str(node), str(hvigor), task, "--mode", "module", "-p", f"module={module}@phone",
                    "-p", "product=phoneLocal", "-p", f"buildMode={args.build_mode}", "--no-daemon"],
                   cwd=HAP_DIR, env=env, check=True)

signed = [out("entry", "entry-phone-signed.hap"), out("android14_core", "android14_core-phone-signed.hsp")]
for p in signed:
    if not p.is_file():
        sys.exit(f"Not signed: {p.name} is missing. Check signingConfig of phoneLocal in hap/build-profile.json5")
phone_local.audit_packages(*(str(p) for p in signed))
print("\nReady (signed, not installed):")
for p in signed:
    print(f"  {p} ({p.stat().st_size:,} bytes)")
