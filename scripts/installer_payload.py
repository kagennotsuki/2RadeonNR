"""Validate the two supported layouts before archiving. No game directory is used."""
import argparse
from collections import defaultdict
from hashlib import sha256
import json
from pathlib import Path, PureWindowsPath
import shutil
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "installer/payload-lock.json").read_bytes())
V25 = "387B85A6EBB824D06380E0448367BDCCC950E33692AAB62A0F2FB60683E3FEFC"
MODEL = "CDFA6C1EC784867182164C7836F324F087B5C9F374D0C9FE46F54999FEABF3ED"
FORWARDER = "73FF07CF2A7E42A551F1654B0FDB2AD2513D8434337C9E5A44A8EBBE0F48CE81"


def digest(path):
    h = sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def validate(manifest, dual=None):
    rows = defaultdict(list)
    sources, targets = {}, set()
    for item in manifest["Files"]:
        src, dst, group = (item[k] for k in ("Source", "Target", "Group"))
        for name in (src, dst):
            p = PureWindowsPath(name)
            if not p.parts or p.anchor or ".." in p.parts or str(p) != name or ":" in name:
                raise ValueError(f"Invalid relative path: {name}")
        key = (group, dst.casefold())
        if key in targets or src in sources:
            raise ValueError(f"Duplicate payload: {src} -> {dst}")
        targets.add(key)
        sources[src] = item["Hash"].upper()
        rows[group].append("\t".join((src, dst, sources[src])))
    # Host, OptiScaler.ini and eight libraries overlap across mutually exclusive routes.
    # Exact group digests also reject cross-group aliases and extra plugins.
    expected = LOCK["dual"].copy()
    if not (dual if dual is not None else "nvbackend" in rows):
        del expected["nvbackend"]
        expected.update(LOCK["base_overrides"])
    if rows.keys() != expected.keys():
        raise ValueError(f"Unexpected or missing groups: {rows.keys() ^ expected.keys()}")
    for group, entries in rows.items():
        if sha256("\n".join(sorted(entries)).encode()).hexdigest() != expected[group]:
            raise ValueError(f"Payload lock mismatch: {group}")
    return sources


def history(manifest):
    legacy = manifest["Legacy"]
    for target, hashes in LOCK["history"].items():
        legacy[target] = sorted(set(legacy.get(target, [])) | set(hashes))


def verify(root, manifest, dual):
    sources = validate(manifest, dual)
    files = {str(p.relative_to(root)): p for p in (root / "payload").rglob("*") if p.is_file()}
    if sources.keys() != files.keys():
        raise ValueError(f"Missing or unlisted payload: {sorted(sources.keys() ^ files.keys())[:5]}")
    for src, path in files.items():
        if digest(path) != sources[src]:
            raise ValueError(f"Hash mismatch: {src}")
    print(f"Verified {len(files)} payload files")


RE_GROUPS = {"rehost", "rebase", "reoptiini", "reopenrr"}
RE_ZIPS = {
    "OptiScaler-0.7.2-opennr.zip": "93b5a3fd65a13bd9964b6f798fb5fe8182e92d7ada29ad6a2a12898e58ad4c38",
    "openrr-0.2.0.zip": "774f1efb061db03af87530cf3a3b9eb382f02b178a1a8b077b5b801ece71870f",
    "gfx11.zip": "cf1e9c837742a07d878ab0a21eb528e663e7bb925174f9aeafcc27d55b11d82b",
}


def re_files(folder):
    yield "rehost", "OptiScaler.dll", (folder / "OptiScaler.dll").read_bytes()
    for name, expected in RE_ZIPS.items():
        if digest(folder / name).lower() != expected:
            raise ValueError("Unexpected RE archive: " + name)
        with ZipFile(folder / name) as archive:
            for item in archive.namelist():
                if item.endswith("/"):
                    continue
                group = "reopenrr"
                target = item
                if item == "OptiScaler.ini":
                    group = "reoptiini"
                elif item.startswith("OptiScaler/"):
                    group = "rebase"
                elif item.startswith("opennr-rr."):
                    target = item.split("/", 1)[0].replace(".", "/") + "/" + item.split("/", 1)[1]
                elif item != "OpenNrRrRuntime.dll" and not item.startswith("experimental_lighting/"):
                    continue
                yield group, str(PureWindowsPath(target)), archive.read(item)


def stage_re(root, pkg, folder):
    proxies = "dxgi d3d12 OptiScaler version winmm dbghelp wininet winhttp dinput8 xinput1_3 xinput1_4 nvngx".split()
    for group, target, data in re_files(folder):
        src = "payload\\opennr\\" + group + "\\" + target
        dest = root / src
        dest.parent.mkdir(parents=True, exist_ok=True)
        with dest.open("xb") as f:
            f.write(data)
        h = sha256(data).hexdigest().upper()
        pkg["Files"].append(dict(Source=src, Target=target, Group=group, Hash=h))
        if group != "reoptiini":
            for alias in ([p + ".dll" for p in proxies] if group == "rehost" else [target]):
                hashes = pkg["Legacy"].setdefault(alias, [])
                if h not in hashes:
                    hashes.append(h)
        if target.endswith("THEAUTOMATIC-PERMISSION.md"):
            license_dir = root / "Licenses/OpenNR"
            license_dir.mkdir(parents=True, exist_ok=True)
            (license_dir / "THEAUTOMATIC-PERMISSION.md").write_bytes(data)


def otter_files():
    archive = ROOT / "out/otter7-20261220/v2.3.3.zip"
    if digest(archive) != "C1993C306C498559D627AEC6A7CC18B5C14E39C9BDF7DCC958F13D40A826AB91":
        raise ValueError("Unexpected RedOtter 2.3.3 archive")
    with ZipFile(archive) as z:
        if json.loads(z.read("bundled-versions.json"))["openrr"] != "2.0.1":
            raise ValueError("Unexpected OtterRR version")
        for name in z.namelist():
            if name.endswith("/"):
                continue
            if name in ("OptiScaler/plugins/OtterRR.asi", "OtterRR.ini") or name.startswith("OtterRR/"):
                yield str(PureWindowsPath(name)), z.read(name)
        font = "lang/fonts/NotoSansCJKsc-Regular.ttf"
        yield str(PureWindowsPath("OtterRR", font)), z.read("dlssnr-amd/" + font)


def stage_otter(root, pkg):
    for target, data in otter_files():
        src = "payload\\redotter\\dxopenrr\\" + target
        dest = root / src
        dest.parent.mkdir(parents=True, exist_ok=True)
        with dest.open("xb") as f:
            f.write(data)
        h = sha256(data).hexdigest().upper()
        pkg["Files"].append(dict(Source=src, Target=target, Group="dxopenrr", Hash=h))
        if target != "OtterRR.ini":
            pkg["Legacy"].setdefault(target, []).append(h)


def stage_dual(args):
    if digest(args.template) != V25:
        raise ValueError("Unexpected v25 template")
    forwarder = args.nvidia / "nvngx.dll_dlssnr.dll"
    if digest(args.nvidia / "nvngx_dlssnr.dll") != MODEL or digest(forwarder) != FORWARDER:
        raise ValueError("NVIDIA model or forwarder mismatch")
    # The installer requests the model from the user. Only the forwarder ships.
    build = args.build
    def binary(prebuilt, custom):
        return build / custom if build else ROOT / "prebuilt" / prebuilt
    updates = {
        "dlssnr_core.dll": binary("dlssnr_core.dll", "core/dlssnr_core.dll"),
        r"OptiScaler\plugins\2radeonnr.asi": binary("OptiScaler/plugins/2radeonnr.asi", "2radeonnr_asi/2radeonnr.asi"),
        r"reframework\plugins\2radeonnr.dll": binary("reframework/plugins/2radeonnr.dll", "2radeonnr_asi/2radeonnr.dll"),
        "2radeonnr_vulkan_worker.dll": binary("vulkan/2radeonnr_vulkan_worker.dll", "vulkan_worker/2radeonnr_vulkan_worker.dll"),
        r"OptiScaler\plugins\2radeonnr_vk.asi": binary("vulkan/2radeonnr_vk.asi", "vulkan_provider/2radeonnr_vk.asi"),
        "dlssnr-amd.ini": ROOT / "configs/dlssnr-amd.ini",
        "xess_proxy.gpu.txt": ROOT / "configs/xess_proxy.gpu.txt",
    }
    with ZipFile(args.template) as z:
        pkg = json.loads(z.read("payload.json"))
        keep, skip = [], set()
        for row in pkg["Files"]:
            if row["Group"] in RE_GROUPS or row["Group"] == "dxopenrr":
                skip.add(row["Source"].replace("\\", "/"))
                continue
            target = row["Target"]
            if target.startswith("dlssnr-amd\\") or target in updates:
                skip.add(row["Source"].replace("\\", "/"))
                pkg["Legacy"].setdefault(target, []).append(row["Hash"])
                if target not in updates:
                    continue
                row["Hash"] = digest(updates[target])
            keep.append(row)
        args.root.mkdir(parents=True, exist_ok=False)
        for name in z.namelist():
            if name not in skip and name != "payload.json":
                z.extract(name, args.root)
    for row in keep:
        if row["Target"] in updates:
            dest = args.root / row["Source"]
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(updates[row["Target"]], dest)

    def add(path, target, group):
        src = "payload\\2radeonnr\\nr\\" + target
        dest = args.root / src
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, dest)
        keep.append(dict(Source=src, Target=target, Hash=digest(dest), Group=group))
    for f in sorted((args.assets / "dlssnr-amd").rglob("*")):
        if f.is_file() and not f.match("CC_*.bin"):
            add(f, str(f.relative_to(args.assets)), "nr")
    add(ROOT / "configs/2radeonnr.backend.ini", "2radeonnr.backend.ini", "nvbackend")
    add(forwarder, "2radeonnr-nvidia\\" + forwarder.name, "nvbackend")
    pkg["Files"] = keep
    pkg["Version"] = "2RadeonNR Dual Backend DEV (0.1.1 m4)"
    return pkg


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("root", type=Path)
    for name in ("template", "nvidia", "assets", "build"):
        cli.add_argument("--" + name, type=Path)
    args = cli.parse_args()
    path = args.root / "payload.json"
    pkg = stage_dual(args) if args.template else json.loads(path.read_bytes())
    stage_re(args.root, pkg, ROOT / "out/re6-20261220")
    stage_otter(args.root, pkg)
    history(pkg)
    verify(args.root, pkg, bool(args.template))
    path.write_text(json.dumps(pkg, ensure_ascii=False), encoding="utf8")
