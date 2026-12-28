#!/usr/bin/env python3
"""Build & v2-sign root_manager/SvboxRootManager.apk.

Reuses ime_bridge/build.py's binary-XML, zip and signing helpers; only the
manifest, sources and stubs differ. Needs javac/java and wm_agent/.tools/r8.jar,
same as the IME bridge.
"""
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "ime_bridge"))
import build as ime_build  # noqa: E402

R8_JAR = os.path.join(REPO, "wm_agent", ".tools", "r8.jar")
BUILD_DIR = os.path.join(HERE, "build")
OUT_APK = os.path.join(HERE, "SvboxRootManager.apk")
PACKAGE = "org.svbox.rootmanager"


def java_files(root):
    out = []
    for dirpath, _, files in os.walk(root):
        for name in files:
            if name.endswith(".java"):
                out.append(os.path.join(dirpath, name))
    return sorted(out)


def build_dex():
    if not os.path.exists(R8_JAR):
        raise FileNotFoundError(f"Missing {R8_JAR}")
    classes_dir = os.path.join(BUILD_DIR, "classes")
    stubs_dir = os.path.join(BUILD_DIR, "stubs_classes")
    dex_out = os.path.join(BUILD_DIR, "dex")
    if os.path.exists(BUILD_DIR):
        shutil.rmtree(BUILD_DIR)
    for d in (classes_dir, stubs_dir, dex_out):
        os.makedirs(d)
    javac = shutil.which("javac") or "/storage/Users/currentUser/.harmonybrew/bin/javac"
    java = shutil.which("java") or "/storage/Users/currentUser/.harmonybrew/bin/java"
    ime_build.run([javac, "--release", "11", "-d", stubs_dir] +
                  java_files(os.path.join(HERE, "stubs")))
    ime_build.run([javac, "--release", "11", "-cp", stubs_dir, "-d", classes_dir] +
                  java_files(os.path.join(HERE, "src")))
    class_files = []
    for dirpath, _, files in os.walk(classes_dir):
        for name in files:
            if name.endswith(".class"):
                class_files.append(os.path.join(dirpath, name))
    ime_build.run([java, "-cp", R8_JAR, "com.android.tools.r8.D8",
                   "--min-api", "29", "--output", dex_out] + sorted(class_files))
    with open(os.path.join(dex_out, "classes.dex"), "rb") as f:
        return f.read()


def main():
    dex_bytes = build_dex()
    ns = ime_build.ANDROID_NS
    manifest_tree = (
        "manifest",
        [
            (None, "package", ime_build.TYPE_STRING, PACKAGE),
            (ns, "versionCode", ime_build.TYPE_INT_DEC, 1),
            (ns, "versionName", ime_build.TYPE_STRING, "1.0"),
        ],
        [
            ("uses-sdk", [
                (ns, "minSdkVersion", ime_build.TYPE_INT_DEC, 29),
                (ns, "targetSdkVersion", ime_build.TYPE_INT_DEC, 34),
            ], []),
            ("application", [
                (ns, "label", ime_build.TYPE_STRING, "ROOT 管理"),
            ], [
                ("activity", [
                    (ns, "name", ime_build.TYPE_STRING, ".MainActivity"),
                    (ns, "label", ime_build.TYPE_STRING, "ROOT 管理"),
                    (ns, "exported", ime_build.TYPE_INT_BOOLEAN, True),
                ], [
                    ("intent-filter", [], [
                        ("action", [(ns, "name", ime_build.TYPE_STRING,
                                     "android.intent.action.MAIN")], []),
                        ("category", [(ns, "name", ime_build.TYPE_STRING,
                                       "android.intent.category.LAUNCHER")], []),
                    ]),
                ]),
            ]),
        ],
    )
    unsigned_apk = ime_build.build_aligned_zip([
        ("AndroidManifest.xml", ime_build.encode_axml(manifest_tree), True),
        ("classes.dex", dex_bytes, True),
    ])
    key_pem, cert_der, pub_der = ime_build.ensure_signing_key()
    signed_apk = ime_build.sign_apk_v2(unsigned_apk, key_pem, cert_der, pub_der)
    with open(OUT_APK, "wb") as f:
        f.write(signed_apk)
    print(f"Built {OUT_APK} ({len(signed_apk)} bytes, APK Signature Scheme v2)")


if __name__ == "__main__":
    main()
