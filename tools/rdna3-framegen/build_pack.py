"""Build the local FSR 4 frame generation payload for RDNA3 (see src/Features/Upscaling/FidelityFX/Rdna3FrameGen.cpp).

Output (a Data-relative folder, install it as its own mod):
    <out>/Shaders/Upscaling/FidelityFX/Rdna3/amd_fidelityfx_framegeneration_dx12.dll   AMD's signed FSR 4.0.2 provider
    <out>/Shaders/Upscaling/FidelityFX/Rdna3/rdna3_framegen.bin                        FP16 shader replacements

The payload is built from AMD's own DLL on this machine. It contains AMD-derived shaders: do not redistribute it.
The generators next to this script are from https://github.com/versodv/noexcuse-fg at tag v1.5.5.1 (MIT, see LICENSE).

Usage: python tools/rdna3-framegen/build_pack.py [--dll path/to/4.0.2.dll] [--out folder]
Needs Visual Studio (C++) and dxc.exe (Windows SDK or PATH).
"""

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

PROVIDER_NAME = "amd_fidelityfx_framegeneration_dx12.dll"
PROVIDER_SHA256 = "e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6"
# FidelityFX SDK v2.4.0
PROVIDER_URL = (
    "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/"
    "v2.4.0/Kits/FidelityFX/signedbin/" + PROVIDER_NAME
)
PAYLOAD_DIR = Path("Shaders/Upscaling/FidelityFX/Rdna3")

# FP8 passes RDNA3 cannot run; every one of them must be replaced.
ISLAND_PASSES = range(156, 187)
GENERATORS = ("transpile_fp8_island", "gen_rdna3_fasternet", "gen_rdna3_wmma")
PACK_MAGIC = 0x47463352  # 'R3FG'


def run(args, **kwargs):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True, **kwargs)
    if result.returncode:
        raise RuntimeError(f"{args[0]} failed ({result.returncode}):\n{result.stdout}\n{result.stderr}")
    return result.stdout


def load_provider(path):
    if path:
        data = Path(path).read_bytes()
    else:
        print(f"Downloading {PROVIDER_URL}")
        with urllib.request.urlopen(PROVIDER_URL, timeout=60) as response:
            data = response.read()
    digest = hashlib.sha256(data).hexdigest()
    if digest != PROVIDER_SHA256:
        sys.exit(f"Not AMD's signed FSR 4.0.2 frame generation DLL (4.0.2.4555): SHA-256 {digest}")
    return data


def find_dxc():
    sdk = Path(os.environ.get("ProgramFiles(x86)", "")) / "Windows Kits/10/bin"
    found = sorted(sdk.glob("*/x64/dxc.exe"), key=lambda p: [int(n) for n in p.parts[-3].split(".")])
    dxc = found[-1] if found else shutil.which("dxc.exe")
    return dxc or sys.exit("dxc.exe not found: install the Windows SDK or put it on PATH")


def build_generators(work):
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    install = run([vswhere, "-latest", "-products", "*", "-property", "installationPath"]).strip()
    vcvars = Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    script = work / "build.bat"
    lines = ["@echo off", f'call "{vcvars}" >nul || exit /b 1']
    lines += [
        f'cl /nologo /O2 /EHsc /std:c++17 /utf-8 /w "{HERE / name}.cpp" /Fe:{name}.exe || exit /b 1' for name in GENERATORS
    ]
    script.write_text("\n".join(lines))
    run(["cmd", "/c", script], cwd=work)


def extract_shaders(dll, out):
    """Write every mlfi_4k_pass<N> DXIL container found in the DLL."""
    count = 0
    pos = dll.find(b"DXBC")
    while pos != -1:
        size, chunks = struct.unpack_from("<II", dll, pos + 24)
        if 64 < size < 20_000_000 and 1 <= chunks <= 32 and pos + size <= len(dll):
            blob = dll[pos : pos + size]
            name = blob.find(b"mlfi_4k_pass")
            if name != -1:
                end = name + 12
                while blob[end : end + 1].isdigit():
                    end += 1
                (out / f"{blob[name:end].decode()}.dxbc").write_bytes(blob)
                count += 1
            pos += size - 1
        pos = dll.find(b"DXBC", pos + 1)
    return count


def compile_all(dxc, sources):
    """Compile {pass: hlsl path} in parallel, returning {pass: bytecode}."""

    def compile_one(item):
        pass_id, source = item
        target = source.with_suffix(".out")
        run([dxc, "-T", "cs_6_6", "-E", f"mlfi_4k_pass{pass_id}", "-enable-16bit-types", "-O3", "-Fo", target, source])
        return pass_id, target.read_bytes()

    with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        return dict(pool.map(compile_one, sources.items()))


def build_pack(dll, work):
    dxc = find_dxc()
    build_generators(work)

    stock, listings, island, tuned = (work / name for name in ("stock", "ll", "island", "tuned"))
    for folder in (stock, listings, island, tuned):
        folder.mkdir()

    extracted = extract_shaders(dll, stock)
    if extracted < 180:
        sys.exit(f"Expected about 191 frame generation shaders in the DLL, found {extracted}")

    def disassemble(pass_id):
        (listings / f"mlfi_4k_pass{pass_id}.ll").write_text(run([dxc, "-dumpbin", stock / f"mlfi_4k_pass{pass_id}.dxbc"]))

    with ThreadPoolExecutor(8) as pool:
        list(pool.map(disassemble, ISLAND_PASSES))

    run([work / "transpile_fp8_island.exe", listings, island])
    run([work / "gen_rdna3_fasternet.exe", island, "1", "4"])
    run([work / "gen_rdna3_wmma.exe", tuned])

    sources = {p: island / f"mlfi_4k_pass{p}_fp16.hlsl" for p in ISLAND_PASSES}
    # The hand-tuned kernels win where both exist.
    sources.update({int(f.stem.split("pass")[1].split("_")[0]): f for f in tuned.glob("*_r3opt.hlsl")})
    shaders = compile_all(dxc, sources)

    missing = [p for p in ISLAND_PASSES if p not in shaders]
    assert not missing, f"FP8 passes without a replacement: {missing}"

    # Header { magic, count }, then { pass, offset, size } entries, then the bytecode; offsets are from the file start.
    offset = 8 + 12 * len(shaders)
    table, payload = b"", b""
    for pass_id, code in sorted(shaders.items()):
        table += struct.pack("<III", pass_id, offset + len(payload), len(code))
        payload += code + b"\0" * (-len(code) % 4)
    return struct.pack("<II", PACK_MAGIC, len(shaders)) + table + payload, len(shaders)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dll", help="local copy of AMD's 4.0.2 frame generation DLL (downloaded from AMD's repo if omitted)")
    parser.add_argument("--out", type=Path, default=REPO / "build/rdna3-framegen")
    args = parser.parse_args()

    dll = load_provider(args.dll)
    with tempfile.TemporaryDirectory(prefix="rdna3-framegen-") as work:
        pack, count = build_pack(dll, Path(work))

    target = args.out / PAYLOAD_DIR
    target.mkdir(parents=True, exist_ok=True)
    (target / PROVIDER_NAME).write_bytes(dll)
    (target / "rdna3_framegen.bin").write_bytes(pack)
    print(f"{count} shaders, {len(pack)} bytes -> {target}")


if __name__ == "__main__":
    main()
