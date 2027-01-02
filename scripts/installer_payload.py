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


PROJECT_LICENSE_FILES = (
    "GPL-3.0.txt",
    "TheAutomatic-Permission.md",
    "DLSSNR-AMD-MIT-LICENSE.txt",
    "ImGui-MIT-LICENSE.txt",
    "MinHook-BSD2-LICENSE.txt",
    "OptiScaler-Plugin-SDK-LICENSE.txt",
)


def stage_project_license_files(root: Path) -> None:
    lic_dir = root / "Licenses"
    lic_dir.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ROOT / "LICENSE", lic_dir / "2RadeonNR-LICENSE.txt")
    shutil.copyfile(ROOT / "THIRD_PARTY_NOTICES.md", lic_dir / "2RadeonNR-THIRD_PARTY_NOTICES.md")
    for name in PROJECT_LICENSE_FILES:
        shutil.copyfile(ROOT / "Licenses" / name, lic_dir / name)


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
    lock_data = json.loads((ROOT / "installer/payload-lock.json").read_bytes())
    expected = lock_data["dual"].copy()
    if not (dual if dual is not None else "nvbackend" in rows):
        del expected["nvbackend"]
        expected.update(lock_data.get("base_overrides", {}))
    if rows.keys() != expected.keys():
        raise ValueError(f"Unexpected or missing groups: {rows.keys() ^ expected.keys()}")
    for group, entries in rows.items():
        if sha256("\n".join(sorted(entries)).encode()).hexdigest() != expected[group]:
            raise ValueError(f"Payload lock mismatch: {group}")
    return sources


def compute_group_hashes(manifest):
    rows = defaultdict(list)
    for item in manifest["Files"]:
        rows[item["Group"]].append("\t".join((item["Source"], item["Target"], item["Hash"].upper())))
    return {group: sha256("\n".join(sorted(entries)).encode()).hexdigest() for group, entries in sorted(rows.items())}


def history(manifest):
    legacy = manifest["Legacy"]
    lock_data = json.loads((ROOT / "installer/payload-lock.json").read_bytes())
    # A loose install of the current release must also be adoptable.
    for row in manifest["Files"]:
        if row["Group"] in ("host", "vkhost", "rehost"):
            keys = [n + ".dll" for n in "dxgi d3d12 OptiScaler version winmm dbghelp wininet winhttp dinput8 xinput1_3 xinput1_4 nvngx".split()]
        elif row["Group"] in ("dx12", "dx11", "vulkan", "vkworker", "reframework", "reotterrr") or row["Target"] == "dlssnr_core.dll":
            keys = [row["Target"]]
        else:
            continue
        for key in keys:
            legacy[key] = sorted(set(legacy.get(key, [])) | {row["Hash"]})
    for target, hashes in lock_data["history"].items():
        legacy[target] = sorted(set(legacy.get(target, [])) | set(hashes))


def verify(root, manifest, dual):
    sources = validate(manifest, dual)
    files = {str(p.relative_to(root)): p for p in (root / "payload").rglob("*") if p.is_file()}
    if sources.keys() != files.keys():
        raise ValueError(f"Missing or unlisted payload: {sorted(sources.keys() ^ files.keys())[:5]}")
    for src, path in files.items():
        if digest(path) != sources[src]:
            raise ValueError(f"Hash mismatch: {src}")
    core = root / next(r["Source"] for r in manifest["Files"] if r["Target"] == "dlssnr_core.dll")
    blob = core.read_bytes()
    for symbol in (b"TwoRadeonNrListOpened011", b"TwoRadeonNrSetLayerExtraV1",
                   b"TwoRadeonNrGetLastLayerNetV1", b"TwoRadeonNrGetBuildProgressV1"):
        if symbol + b"\0" not in blob:
            raise ValueError(f"Incomplete NR core: {symbol.decode()}")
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
    # The upstream archive lacks the validated RDNA3 kernels. Use the pinned
    # 1.1.0 payload for this group only, never its old Vulkan host.
    archive = ROOT / "out/release-20261222-1.1.0/2RadeonNR-2-Base-DX12-Vulkan-base20261222.zip"
    if digest(archive) != "0792248CA9ECBCBCA805312C6333CD36AC682E5B5963DB76388A39939F81707B":
        raise ValueError("Unexpected RDNA3 OtterRR archive")
    prefix = "payload/redotter/dxopenrr/"
    with ZipFile(archive) as z:
        for name in z.namelist():
            if name.startswith(prefix) and not name.endswith("/"):
                yield str(PureWindowsPath(name[len(prefix):])), z.read(name)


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
            if target == r"OptiScaler\amd_fidelityfx_upscaler_vk_2radeonnr.dll":
                skip.add(row["Source"].replace("\\", "/"))
                pkg["Legacy"].setdefault(target, []).append(row["Hash"])
                continue
            if row["Group"] == "vkhost":
                skip.add(row["Source"].replace("\\", "/"))
                row["Hash"] = digest(ROOT / "out/vulkan-decouple-20261220/host-v2/OptiScaler.dll")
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
        if row["Group"] == "vkhost":
            dest = args.root / row["Source"]
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / "out/vulkan-decouple-20261220/host-v2/OptiScaler.dll", dest)
        elif row["Target"] in updates:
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


def stage_dual_from_dir(args):
    base_dir = args.from_dual
    pkg = json.loads((base_dir / "payload.json").read_bytes())
    redotter_host = args.redotter_host or (ROOT / "out/vk-hud-auto/host/OptiScaler.dll")
    if not redotter_host.is_file():
        raise FileNotFoundError(f"Missing host binary: {redotter_host}")

    updates_by_target = {
        "dlssnr_core.dll": ROOT / "prebuilt/dlssnr_core.dll",
        r"OptiScaler\plugins\2radeonnr.asi": ROOT / "prebuilt/OptiScaler/plugins/2radeonnr.asi",
        r"reframework\plugins\2radeonnr.dll": ROOT / "prebuilt/reframework/plugins/2radeonnr.dll",
        "2radeonnr_vulkan_worker.dll": ROOT / "prebuilt/vulkan/2radeonnr_vulkan_worker.dll",
        r"OptiScaler\plugins\2radeonnr_vk.asi": ROOT / "prebuilt/vulkan/2radeonnr_vk.asi",
        "dlssnr-amd.ini": ROOT / "configs/dlssnr-amd.ini",
        "xess_proxy.gpu.txt": ROOT / "configs/xess_proxy.gpu.txt",
        "2radeonnr.backend.ini": ROOT / "configs/2radeonnr.backend.ini",
    }
    dx11_asi = ROOT / "prebuilt/dx11/2radeonnr_dx11.asi"
    re_otter_dll = ROOT / "prebuilt/re-otterrr/nvngx_dlssd.dll"
    for p in list(updates_by_target.values()) + [dx11_asi, re_otter_dll]:
        if not p.is_file():
            raise FileNotFoundError(f"Missing required payload binary: {p}")

    args.root.mkdir(parents=True, exist_ok=False)
    for item in base_dir.iterdir():
        if item.name in ("payload.json", "2RadeonNR-Installer.exe", "2RadeonNR-Installer.exe.config",
                         "目录说明.md", "来源目录说明.md", "使用帮助.txt"):
            continue
        dest = args.root / item.name
        if item.is_dir():
            shutil.copytree(item, dest)
        else:
            shutil.copy2(item, dest)

    # Remove deprecated OpenNR base payload and license directory (keep REFramework relocated under payload\2radeonnr\).
    old_opennr_dir = args.root / "payload/opennr"
    old_refw_dir = old_opennr_dir / "reframework_fw"
    new_refw_dir = args.root / "payload/2radeonnr/reframework_fw"
    if old_refw_dir.is_dir():
        new_refw_dir.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(old_refw_dir, new_refw_dir)
    if old_opennr_dir.is_dir():
        shutil.rmtree(old_opennr_dir)
    old_opennr_lic = args.root / "Licenses/OpenNR"
    if old_opennr_lic.is_dir():
        ref_lic = old_opennr_lic / "REFramework-LICENSE.txt"
        if ref_lic.is_file():
            new_ref_lic = args.root / "Licenses/REFramework/REFramework-LICENSE.txt"
            new_ref_lic.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ref_lic, new_ref_lic)
        shutil.rmtree(old_opennr_lic)

    lock_path = ROOT / "installer/payload-lock.json"
    lock_data = json.loads(lock_path.read_bytes())
    hist = lock_data["history"]
    proxies = [n + ".dll" for n in "dxgi d3d12 OptiScaler version winmm dbghelp wininet winhttp dinput8 xinput1_3 xinput1_4 nvngx".split()]

    def record_old_hash(row):
        h = row["Hash"].upper()
        if row["Group"] in ("host", "vkhost", "rehost"):
            for px in proxies:
                hist[px] = sorted(set(hist.get(px, [])) | {h})
        else:
            t = row["Target"]
            hist[t] = sorted(set(hist.get(t, [])) | {h})

    new_files = []
    for row in pkg["Files"]:
        grp = row["Group"]
        tgt = row["Target"]
        src_rel = row["Source"]
        if grp in RE_GROUPS:
            # Preserve historical hashes for seamless legacy upgrade/uninstall cleanup, then drop from active payload.
            if grp != "reoptiini":
                record_old_hash(row)
            continue
        if grp == "reframework_fw":
            row["Source"] = r"payload\2radeonnr\reframework_fw\\" + tgt
            row["Source"] = row["Source"].replace("\\\\", "\\")
            src_rel = row["Source"]
        dest = args.root / src_rel
        if grp in ("host", "vkhost"):
            record_old_hash(row)
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(redotter_host, dest)
            row["Hash"] = digest(dest)
        elif tgt in updates_by_target:
            record_old_hash(row)
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(updates_by_target[tgt], dest)
            row["Hash"] = digest(dest)
            if tgt == "2radeonnr_vulkan_worker.dll":
                row["Group"] = "vkworker"
        elif grp in ("dx11", "reotterrr"):
            continue
        new_files.append(row)

    def add_new(path, src_rel, target, group):
        dest = args.root / src_rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, dest)
        new_files.append(dict(Source=src_rel, Target=target, Hash=digest(dest), Group=group))

    add_new(dx11_asi, r"payload\2radeonnr\dx11\OptiScaler\plugins\2radeonnr_dx11.asi",
            r"OptiScaler\plugins\2radeonnr_dx11.asi", "dx11")
    add_new(re_otter_dll, r"payload\2radeonnr\reotterrr\OptiScaler\custom\OtterRR\dlssd\nvngx_dlssd.dll",
            r"OptiScaler\custom\OtterRR\dlssd\nvngx_dlssd.dll", "reotterrr")

    # Verify NVIDIA forwarder integrity (never ship proprietary NVIDIA model weights).
    fwd_path = args.root / r"payload\2radeonnr\nr\2radeonnr-nvidia\nvngx.dll_dlssnr.dll"
    if not fwd_path.is_file() or digest(fwd_path) != FORWARDER:
        raise ValueError("NVIDIA forwarder missing or hash mismatch")

    pkg["Files"] = new_files
    pkg["Version"] = args.version or "2RadeonNR 1.2.0 · Dual Backend (DX12 / RE / Vulkan / DX11)"

    patches = args.root / "Licenses/Vulkan-Host-Patches"
    patches.mkdir(exist_ok=True, parents=True)
    for pf in sorted((ROOT / "src/optiscaler_host").glob("*.patch")):
        if pf.name == "re_opennr_dlssg_hudless.patch":
            continue
        shutil.copyfile(pf, patches / pf.name)
    stage_project_license_files(args.root)

    if args.update_lock:
        lock_data["dual"] = compute_group_hashes(pkg)
        lock_path.write_text(json.dumps(lock_data, indent=2, ensure_ascii=False) + "\n", encoding="utf8")
    return pkg


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("root", type=Path)
    for name in ("template", "nvidia", "assets", "build", "from-dual", "redotter-host", "re-host"):
        cli.add_argument("--" + name, type=Path)
    cli.add_argument("--version", type=str, default=None)
    cli.add_argument("--update-lock", action="store_true")
    args = cli.parse_args()
    path = args.root / "payload.json"
    if args.from_dual:
        pkg = stage_dual_from_dir(args)
        history(pkg)
        verify(args.root, pkg, True)
        path.write_text(json.dumps(pkg, ensure_ascii=False), encoding="utf8")
    else:
        pkg = stage_dual(args) if args.template else json.loads(path.read_bytes())
        stage_re(args.root, pkg, ROOT / "out/re6-20261220")
        stage_otter(args.root, pkg)
        patches = args.root / "Licenses/Vulkan-Host-Patches"
        patches.mkdir(exist_ok=True, parents=True)
        for filename in ("cross_gpu_present.patch", "vulkan_nr_frame_limit.patch", "vulkan_upscaler_decouple.patch"):
            shutil.copyfile(ROOT / "src/optiscaler_host" / filename, patches / filename)
        stage_project_license_files(args.root)
        history(pkg)
        verify(args.root, pkg, bool(args.template))
        path.write_text(json.dumps(pkg, ensure_ascii=False), encoding="utf8")
