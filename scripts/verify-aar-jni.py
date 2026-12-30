#!/usr/bin/env python3
"""Check that every Java native method in an AAR has a JNI export.

For each class in the AAR's classes.jar that declares native methods, this
computes the JNI symbol the VM looks up (Java_<class>_<method>, or the long
form with the mangled argument signature for overloads) and requires it to be
exported by one of the AAR's jni/<abi>/*.so files, for every ABI checked.
A native method with no export throws UnsatisfiedLinkError the first time it
is called, which a build does not otherwise catch. The renderer registers no
natives through RegisterNatives, so exported symbols are the whole story.

Usage: verify-aar-jni.py --ndk <ndk dir> [--abi arm64-v8a ...]
                         [--package com.viro.] artifact.aar
Needs javap (JDK) and llvm-nm from the NDK. Exit 0 when every native method
resolves, 1 when any is missing, 2 on a usage error.
"""
import argparse
import pathlib
import re
import subprocess
import sys
import tempfile
import zipfile


def mangle(text):
    out = []
    for ch in text:
        if ch == "/" or ch == ".":
            out.append("_")
        elif ch == "_":
            out.append("_1")
        elif ch == ";":
            out.append("_2")
        elif ch == "[":
            out.append("_3")
        elif ch.isascii() and ch.isalnum():
            out.append(ch)
        else:
            out.append("_0%04x" % ord(ch))
    return "".join(out)


def native_methods(jar, prefix):
    """Yield (class_name, method_name, arg_descriptor) for native methods."""
    with zipfile.ZipFile(jar) as zf:
        classes = [n[:-6].replace("/", ".") for n in zf.namelist()
                   if n.endswith(".class") and n.replace("/", ".").startswith(prefix)]
    for i in range(0, len(classes), 200):
        out = subprocess.run(["javap", "-p", "-s", "-cp", str(jar), *classes[i:i + 200]],
                             check=True, capture_output=True, text=True).stdout
        current, pending = None, None
        for line in out.splitlines():
            m = re.match(r"^(?:public |final |abstract |)*(?:class|interface|enum) ([\w.$]+)", line.strip())
            if m and not line.startswith(" "):
                current = m.group(1)
                continue
            if pending is not None:
                d = re.match(r"\s*descriptor: \((.*)\)", line)
                if d:
                    yield current, pending, d.group(1)
                pending = None
                continue
            if re.search(r"\bnative\b", line) and "(" in line:
                pending = re.search(r"([\w$]+)\(", line).group(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("artifact")
    ap.add_argument("--ndk", required=True)
    ap.add_argument("--abi", action="append")
    ap.add_argument("--package", default="com.viro.")
    args = ap.parse_args()
    prebuilt = next((pathlib.Path(args.ndk) / "toolchains/llvm/prebuilt").iterdir())
    nm = prebuilt / "bin/llvm-nm"

    failures = []
    with tempfile.TemporaryDirectory() as tmp, zipfile.ZipFile(args.artifact) as zf:
        jar = pathlib.Path(tmp) / "classes.jar"
        jar.write_bytes(zf.read("classes.jar"))
        methods = list(native_methods(jar, args.package))
        overloaded = {(c, m) for c, m, _ in methods
                      if sum(1 for c2, m2, _ in methods if (c2, m2) == (c, m)) > 1}
        libs = [n for n in zf.namelist() if re.fullmatch(r"jni/[^/]+/[^/]+\.so", n)]
        abis = sorted({n.split("/")[1] for n in libs if n.endswith("/libviro_renderer.so")})
        if args.abi:
            abis = [a for a in abis if a in args.abi]
        if not abis:
            print("no ABI with libviro_renderer.so to check", file=sys.stderr)
            return 2
        for abi in abis:
            exported = set()
            for n in libs:
                if n.split("/")[1] != abi:
                    continue
                path = pathlib.Path(tmp) / n
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(zf.read(n))
                out = subprocess.run([str(nm), "-D", "--defined-only", str(path)],
                                     check=True, capture_output=True, text=True).stdout
                exported |= {l.split()[-1] for l in out.splitlines() if " T " in l or " W " in l}
            missing = []
            for cls, name, desc in methods:
                short = "Java_" + mangle(cls) + "_" + mangle(name)
                full = short + "__" + mangle(desc)
                if short in exported or full in exported:
                    continue
                if (cls, name) in overloaded and full in exported:
                    continue
                missing.append(f"{cls}.{name}({desc})")
            print(f"{abi}: {len(methods)} native methods, {len(methods) - len(missing)} exported")
            for m in missing:
                failures.append(f"{abi}: no JNI export for {m}")
    for f in failures:
        print("FAIL " + f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
