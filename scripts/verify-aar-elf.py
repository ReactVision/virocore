#!/usr/bin/env python3
"""Check the native libraries packaged in a renderer AAR.

For every jni/<abi>/*.so in each AAR given, this prints the SONAME and DT_NEEDED
entries and fails when:

- a library has no SONAME, or its SONAME differs from its file name;
- an ABI directory carries more than one copy of a library (for example two
  libc++_shared.so under different names is impossible, but a library listed
  twice in the zip is not);
- a DT_NEEDED entry is neither packaged in the AAR, an NDK system library for
  the ABI at --api, nor named with --external (libraries a consumer provides,
  such as libc++_shared.so from React Native or libopenxr_loader.so from the
  OpenXR loader AAR);
- a non-weak undefined dynamic symbol is not defined by any library it can see.
  Android's linker resolves a library's symbols in the local group of the
  library that was dlopen()ed (the root and its DT_NEEDED closure), so a
  library can see the closure of every packaged library that pulls it in, plus
  the NDK system stubs and the --external libraries (found in --external-dir or
  the NDK). libreactvisioncca.so relies on this: it calls renderer symbols and
  is only ever loaded as a dependency of libviro_renderer.so.

Usage:
  verify-aar-elf.py --ndk <ndk dir> [--api 24] [--abi arm64-v8a ...]
                    [--external libc++_shared.so ...] [--external-dir DIR ...]
                    [--json OUT] artifact.aar [...]

Needs llvm-readelf from the NDK. Exit 0 on success, 1 on a failed check,
2 on a usage error.
"""
import argparse
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import zipfile

TRIPLES = {
    "arm64-v8a": "aarch64-linux-android",
    "armeabi-v7a": "arm-linux-androideabi",
    "x86_64": "x86_64-linux-android",
    "x86": "i686-linux-android",
}


def readelf(tool, *args):
    return subprocess.run([str(tool), *args], check=True, capture_output=True, text=True).stdout


def dynamic_info(tool, path):
    out = readelf(tool, "-dW", str(path))
    soname = None
    needed = []
    for line in out.splitlines():
        m = re.search(r"\((SONAME|NEEDED)\)\s+\S+\s*(?:name|library|soname)?:?\s*\[([^\]]+)\]", line)
        if not m:
            continue
        if m.group(1) == "SONAME":
            soname = m.group(2)
        else:
            needed.append(m.group(2))
    return soname, needed


def dyn_symbols(tool, path):
    """Return (defined, strong_undefined) symbol-name sets."""
    out = readelf(tool, "--dyn-syms", "-W", str(path))
    defined, undefined = set(), set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 8 or not parts[0].rstrip(":").isdigit():
            continue
        bind, ndx, name = parts[4], parts[6], parts[7]
        name = name.split("@")[0]
        if not name:
            continue
        if ndx == "UND":
            if bind != "WEAK":
                undefined.add(name)
        else:
            defined.add(name)
    return defined, undefined


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("artifacts", nargs="+")
    ap.add_argument("--ndk", required=True)
    ap.add_argument("--api", type=int, default=24)
    ap.add_argument("--abi", action="append")
    ap.add_argument("--external", action="append", default=[])
    ap.add_argument("--external-dir", action="append", default=[])
    ap.add_argument("--json")
    args = ap.parse_args()

    ndk = pathlib.Path(args.ndk)
    prebuilt = next((ndk / "toolchains/llvm/prebuilt").iterdir(), None)
    if prebuilt is None:
        print(f"no LLVM prebuilt under {ndk}", file=sys.stderr)
        return 2
    tool = prebuilt / "bin/llvm-readelf"
    sysroot = prebuilt / "sysroot/usr/lib"

    report, failures = {}, []
    for artifact in args.artifacts:
        with tempfile.TemporaryDirectory() as tmp, zipfile.ZipFile(artifact) as zf:
            names = [n for n in zf.namelist() if re.fullmatch(r"jni/[^/]+/[^/]+\.so", n)]
            abis = sorted({n.split("/")[1] for n in names})
            if args.abi:
                abis = [a for a in abis if a in args.abi]
            report[artifact] = {}
            for abi in abis:
                entries = [n for n in names if n.split("/")[1] == abi]
                files = [n.split("/")[2] for n in entries]
                for dup in sorted({f for f in files if files.count(f) > 1}):
                    failures.append(f"{artifact}: {abi}: {dup} packaged more than once")
                libs = {}
                for n in entries:
                    dest = pathlib.Path(tmp) / n
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes(zf.read(n))
                    libs[dest.name] = dest
                stub_dir = sysroot / TRIPLES[abi] / str(args.api)
                system = {p.name: p for p in stub_dir.glob("*.so")}
                ext = {}
                for name in args.external:
                    for d in [*args.external_dir, sysroot / TRIPLES[abi]]:
                        for cand in (pathlib.Path(d) / abi / name, pathlib.Path(d) / name):
                            if cand.is_file():
                                ext.setdefault(name, cand)
                info = {}
                symbols = {}
                for name, path in sorted(libs.items()):
                    soname, needed = dynamic_info(tool, path)
                    info[name] = {"soname": soname, "needed": needed}
                    if soname is None:
                        failures.append(f"{artifact}: {abi}/{name}: no DT_SONAME")
                    elif soname != name:
                        failures.append(f"{artifact}: {abi}/{name}: SONAME is {soname}")
                    for dep in needed:
                        if dep not in libs and dep not in system and dep not in args.external:
                            failures.append(f"{artifact}: {abi}/{name}: DT_NEEDED {dep} is not packaged, "
                                            f"not an NDK system library at API {args.api}, and not --external")

                def defs(name):
                    if name not in symbols:
                        path = libs.get(name) or system.get(name) or ext.get(name)
                        symbols[name] = dyn_symbols(tool, path)[0] if path else None
                    return symbols[name]

                def closure(root):
                    seen, queue = set(), [root]
                    while queue:
                        lib = queue.pop()
                        if lib in seen:
                            continue
                        seen.add(lib)
                        if lib in info:
                            queue.extend(info[lib]["needed"])
                    return seen

                closures = {name: closure(name) for name in libs}
                for name, path in sorted(libs.items()):
                    _, undefined = dyn_symbols(tool, path)
                    visible = set()
                    for root, members in closures.items():
                        if name in members:
                            visible |= members
                    available, unknown = set(), []
                    for dep in sorted(visible - {name}):
                        d = defs(dep)
                        if d is None:
                            unknown.append(dep)
                            continue
                        available |= d
                    missing = sorted(undefined - available)
                    info[name]["unresolved"] = missing
                    info[name]["unchecked_needed"] = sorted(unknown)
                    if missing and not unknown:
                        failures.append(f"{artifact}: {abi}/{name}: {len(missing)} unresolved symbols, "
                                        f"first: {', '.join(missing[:5])}")
                    elif unknown:
                        print(f"note: {abi}/{name}: symbols not checked against {', '.join(sorted(unknown))} "
                              f"(pass --external-dir with a copy)")
                report[artifact][abi] = info
                for name in sorted(info):
                    i = info[name]
                    print(f"{abi}/{name}: SONAME={i['soname']} NEEDED={','.join(i['needed'])} "
                          f"unresolved={len(i['unresolved'])}")
                print(f"{abi}: libc++_shared.so packaged: {'libc++_shared.so' in libs}")

    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(report, indent=2) + "\n")
    for f in failures:
        print("FAIL " + f)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
