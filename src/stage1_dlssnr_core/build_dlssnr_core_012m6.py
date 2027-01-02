"""Build the m6 headless worker using the pinned A1 source and dependency archives."""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
COMMIT = "04b0d973e711b1150b49615d1858b5a0cc675df7"
VULKAN = "Vulkan-Headers-6802bb4733b63ed5efd3adb308a6c885ef180ea1"
FEEDER = "DLSS5-Feeder-76a08db83652617cfe4192eeecf9e46bfc008382"
CORE = "nr_runtime nr_native_plan nr_frame_reuse nr_wilsjo2 nr_renodx".split()
PE = """
nr_pe_interop nr_vram_ledger nr_pe_renodx_route nr_pe_log nr_pe_config nr_screenshot
nr_pe_vkdevice nr_pe_crash nr_pe_bridge nr_pe_d3d12split nr_pe_session nr_dlssnr_model
nr_ngx_core nr_d3d12_passthrough nr_d3d12_direct_state nr_d3d12_passthrough_backend
nr_d3d12_passthrough_net nr_renodx_d3d12 nr_frame_reuse_d3d12 nr_clean_ngx_stubs
""".split()


def extract(archive, digest, prefix, destination):
    with archive.open("rb") as stream:
        checksum = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            checksum.update(block)
        if checksum.hexdigest() != digest:
            raise ValueError(f"Unexpected archive: {archive}")
        with zipfile.ZipFile(stream) as package:
            for member in package.namelist():
                if member.startswith(prefix) and not member.endswith("/"):
                    target = destination / member[len(prefix):]
                    target.parent.mkdir(exist_ok=True, parents=True)
                    target.write_bytes(package.read(member))


def build(args, work):
    def run(*command):
        subprocess.run(command, cwd=work, env=env, check=True)

    env = os.environ.copy()
    env["PATH"] = str(args.mingw_bin.resolve()) + os.pathsep + env["PATH"]
    env["NR_MINGW_CC"] = "gcc"
    cxx = args.mingw_bin.resolve() / "g++.exe"
    cc = cxx.with_name("gcc.exe")
    bash = Path(shutil.which("git.exe")).parents[1] / "bin/bash.exe"
    extract(args.inputs / "source.zip",
            "7dfc4316db266b3ddb817c1aed1897c54d32ecdb19f809ba0a46bb6bea6cf35f",
            f"DLSSNR-AMD-{COMMIT}/windows/", work)
    extract(args.inputs / "vk.zip",
            "3760505ffbd3589de77e1b9f5ba11eaac13d3c86869588e19f3df3e0fac7e69c",
            VULKAN + "/", work / "vk")
    extract(args.inputs / "feed.zip",
            "38c6f96a74c694ffde944b1f03b438db40f1961b61357702974c325466fc1119",
            FEEDER + "/external/minhook/", work / "minhook")
    stubs = "nr_clean_ngx_stubs.cpp"
    (work / "src/pe" / stubs).write_bytes((HERE / stubs).read_text(encoding="utf8").encode())
    run("git", "apply", "--no-index", "--directory=src", "--whitespace=nowarn", HERE / "headless_012m6.patch")
    run(sys.executable, "build/generate_device_chain.py", "vk", "nr_device_chain_sizes.hpp")
    defines = re.findall(r"-DNR_\w+=\d+", (work / "build/arch/rdna4.sh").read_text(encoding="utf8"))
    common = ["-std=c++17", "-O2", "-DNDEBUG", "-DNR_INT4=1", '-DNR_BUILD_STAMP="0.1.2m6-2radeonnr"',
              "-Isrc", "-Isrc/core", "-Isrc/pe", "-I" + str(HERE), "-I" + str(PROJECT / "src"),
              "-Ivk/include", "-Iminhook/include", "-I."]
    units = [f"src/core/{name}.cpp" for name in CORE] + [f"src/pe/{name}.cpp" for name in PE]
    units.extend(f"minhook/src/{name}.c" for name in ("hook", "buffer", "trampoline", "hde/hde64"))

    def compile_unit(unit):
        obj = Path(unit).stem + ".o"
        if unit.endswith(".c"):
            run(cc, "-O2", "-Iminhook/include", "-Iminhook/src", "-c", unit, "-o", obj)
        else:
            flags = defines if unit == "src/core/nr_runtime.cpp" else []
            run(cxx, *common, *flags, "-c", unit, "-o", obj)
        return obj

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        objects = list(pool.map(compile_unit, units))
    link = ["-shared", *objects, "-ld3d12", "-ldxgi", "-lole32", "-lversion",
            "-static", "-static-libgcc", "-static-libstdc++"]
    run(bash, "build/vulkan_lazy.sh", ".", "g++", *link)
    dll = work / "dlssnr_core.dll"
    run(cxx, *link, "vulkan_lazy_s.o", "vulkan_lazy_c.o", "-o", dll)
    table = subprocess.check_output([cxx.with_name("objdump.exe"), "-p", dll], env=env).decode(errors="replace")
    caller = (PROJECT / "src/ngx_f18_backend.cpp").read_text(encoding="utf8")
    required = set(re.findall(r'"(TwoRadeonNr\w+|NVSDK_NGX_D3D12_\w+)"', caller))
    required.discard("TwoRadeonNrSetTraceR3")  # Optional diagnostic build only.
    missing = required - set(re.findall(r"\b(?:TwoRadeonNr|NVSDK_NGX_D3D12_)\w+", table))
    if missing or len(required) < 19:
        raise RuntimeError(f"Check worker ABI: {len(required)} expected, missing {sorted(missing)}")
    with tempfile.NamedTemporaryFile(dir=args.out, delete=False) as staging:
        staged = Path(staging.name)
    try:
        shutil.copyfile(dll, staged)
        staged.replace(args.out / dll.name)
    finally:
        staged.unlink(missing_ok=True)
    print(f"Verified {len(required)} exports: {args.out / dll.name}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inputs", type=Path, default=PROJECT / "out/core012-m6-reference")
    parser.add_argument("--mingw-bin", type=Path, default=PROJECT.parent / "工具链/mingw64/bin")
    parser.add_argument("--out", type=Path, default=PROJECT / "out/core012-m6-worker/bin")
    parser.add_argument("--jobs", type=int, default=5)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="m6-worker-") as directory:
        build(args, Path(directory))
