"""Create versioned, independently verifiable 2RadeonNR distribution parts from a verified dual build."""
import argparse
import hashlib
import json
import re
import shutil
import zipfile
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from installer_payload import verify

ROOT = Path(__file__).resolve().parents[1]
LABELS = ["App-Core", "Base-Shared", "Base-DX12-Vulkan-DX11", "Base-RE-Engine"]
MARKERS = ["part_manifest.json"] + [f"base_info_part{i}.json" for i in (1, 2, 3)]


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest().upper()


def group(row):
    g, target = row["Group"], row["Target"]
    if g in ("vkbase", "vkhost") or (g == "dxopenrr" and target.lower().endswith("otterrr.asi")):
        return 2
    if g == "reframework_fw":
        return 3
    if g in ("dx12", "dx11", "vulkan", "vkworker", "reframework", "reotterrr", "nrini", "nvbackend") or target in (
        "dlssnr_core.dll", "xess_proxy.gpu.txt", "2radeonnr.backend.ini"
    ):
        return 0
    # RE also installs the DX host, base libraries, OtterRR.ini and shared shaders.
    return 1


def main():
    p = argparse.ArgumentParser()
    p.add_argument("app", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("--version", required=True)
    p.add_argument("--code", required=True, type=int)
    p.add_argument("--min-code", default=0, type=int)
    p.add_argument("--min-version", default="")
    p.add_argument("--bases", nargs=3, required=True)
    a = p.parse_args()
    if not re.fullmatch(r"[\w.-]+", a.version) or a.code <= 0 or a.min_code < 0 or a.min_code > a.code or (
        a.min_version and not re.fullmatch(r"[\w.-]+", a.min_version)
    ) or not all(
        re.fullmatch(r"\d+(\.\d+){0,3}", v) for v in a.bases
    ):
        p.error("Invalid release identifiers")
    app, out = a.app, a.out
    out.mkdir(parents=True, exist_ok=True)
    package = json.loads((app / "payload.json").read_bytes())
    verify(app, package, True)
    if a.version not in package["Version"]:
        raise ValueError("Check payload version")
    files = {r["Source"].replace("\\", "/"): group(r) for r in package["Files"]}
    for name in ["payload.json", "使用帮助.txt", "来源目录说明.md", "2RadeonNR-Installer.exe", "2RadeonNR-Installer.exe.config"]:
        files[name] = 0
    for folder in ("Licenses", "Sources"):
        for f in (app / folder).rglob("*"):
            if f.is_file():
                files[f.relative_to(app).as_posix()] = 0
    versions = {str(i): v for i, v in enumerate(a.bases, 1)}
    for i in range(1, 4):
        files[MARKERS[i]] = i
        (app / MARKERS[i]).write_text(json.dumps(dict(SchemaVersion=2, Part=i,
            BaseVersion=versions[str(i)], DisplayName=LABELS[i]), indent=2), encoding="utf8")
    inventory = {str(i): {} for i in range(4)}
    for name, i in sorted(files.items()):
        f = app / name
        h = digest(f)
        if re.search(r"(^|/)(nvngx_dlss[nrgd]+\.dll|CC_[^/]+\.bin)$", name, re.I):
            if f.name != "nvngx_dlssd.dll" or h != digest(ROOT / "prebuilt/re-otterrr/nvngx_dlssd.dll"):
                raise ValueError("Unexpected weights: " + name)
        inventory[str(i)][name] = h
    manifest = dict(SchemaVersion=2, Part=0, AppVersion=a.version, AppVersionCode=a.code,
                    MinBaseVersion=versions, Parts=inventory)
    if a.min_code > 0:
        manifest["MinAppVersionCode"] = a.min_code
    if a.min_version:
        manifest["MinAppVersion"] = a.min_version
    (app / MARKERS[0]).write_text(json.dumps(manifest, ensure_ascii=False, indent=1), encoding="utf8")
    files[MARKERS[0]] = 0
    names = [out / f"2RadeonNR-{i}-{label}-{a.version if not i else 'base'+versions[str(i)]}.zip"
             for i, label in enumerate(LABELS)]

    def pack(i):
        with zipfile.ZipFile(names[i], "x", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for name in sorted(k for k, v in files.items() if v == i):
                z.write(app / name, name)
        with zipfile.ZipFile(names[i]) as z:
            if z.testzip() is not None:
                raise IOError(names[i])
        print(names[i].name, names[i].stat().st_size, flush=True)

    with ThreadPoolExecutor(4) as pool:
        list(pool.map(pack, range(4)))
    cmd = out / "2RadeonNR-OneClick-Extract.cmd"
    shutil.copyfile(ROOT / "scripts/merge_ota_template.cmd", cmd)
    full = out / f"2RadeonNR-{a.version}-Full.zip"
    with zipfile.ZipFile(full, "x", zipfile.ZIP_STORED) as z:
        for f in names + [cmd]:
            z.write(f, f.name)
    with zipfile.ZipFile(full) as z:
        if z.testzip() is not None:
            raise IOError(full)
    (out / "SHA256SUMS.txt").write_text("".join(f"{digest(f)}  {f.name}\n" for f in names+[cmd,full]),
                                       encoding="ascii", newline="\n")
    print(full.name, full.stat().st_size)


if __name__ == "__main__":
    main()
