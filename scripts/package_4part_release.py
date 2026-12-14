#!/usr/bin/env python3
"""
2RadeonNR 4-Part Release & 3-Second Incremental App-Only Packager
=================================================================
Splits the release into:
  - Part 0 (App & Plugins, ~8 MB):
      2RadeonNR-0-App-Core-<ver>.zip
      Contains installer, payload.json, part_manifest.json, docs, and frequently updated
      2radeonnr.asi / 2radeonnr.dll / 2radeonnr_vulkan_worker.dll / 2radeonnr_vk.asi / configs.
  - Part 1 (Shared Static Base, ~183 MB):
      2RadeonNR-1-Base-Shared-base<base_ver>.zip
  - Part 2 (DX12 / Vulkan Static Base, ~211 MB):
      2RadeonNR-2-Base-DX12-Vulkan-base<base_ver>.zip
  - Part 3 (RE Engine Static Base, ~168 MB):
      2RadeonNR-3-Base-RE-Engine-base<base_ver>.zip

Modes:
  --mode full     : Build all 4 parts (Part 0 + Part 1/2/3) from a template full ZIP + latest prebuilt.
  --mode app-only : 3-second incremental update! Rebuilds ONLY Part 0 (~8 MB) using an existing
                    Part 0 ZIP's payload.json & part_manifest.json + latest prebuilt binaries.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import time
import zipfile
from hashlib import sha256
from pathlib import Path

FORBIDDEN_PAT = re.compile(
    r"(^|/)(nvngx_dlssnr\.dll|nvngx_dlssd\.dll|nvngx_dlssg\.dll|CC_[^/]+\.bin)$",
    re.IGNORECASE,
)

PART2_GROUPS = {"base", "host", "vkhost", "vkbase", "dxopenrr", "optiini"}
PART3_GROUPS = {"rehost", "rebase", "reopenrr", "reframework_fw", "reoptiini"}

# Exact set of fast-changing files that live in Part 0 (~8 MB compressed)
PART0_FIXED_FILES = {
    "2RadeonNR-Installer.exe",
    "2RadeonNR-Installer.exe.config",
    "payload.json",
    "part_manifest.json",
    "使用帮助.txt",
    "目录说明.md",
    "来源目录说明.md",
    "Licenses/2RadeonNR-THIRD_PARTY_NOTICES.md",
    "payload/2radeonnr/dx12/OptiScaler/plugins/2radeonnr.asi",
    "payload/2radeonnr/reframework/reframework/plugins/2radeonnr.dll",
    "payload/2radeonnr/vulkan/2radeonnr_vulkan_worker.dll",
    "payload/2radeonnr/vulkan/OptiScaler/plugins/2radeonnr_vk.asi",
    "payload/2radeonnr/nr/xess_proxy.gpu.txt",
    "payload/2radeonnr/nr/2radeonnr.backend.ini",
}


def sha256_bytes(data: bytes) -> str:
    return sha256(data).hexdigest().upper()


def sha256_stream(binary) -> str:
    dig = sha256()
    for block in iter(lambda: binary.read(1 << 20), b""):
        dig.update(block)
    return dig.hexdigest().upper()


def read_hash(path: Path) -> str:
    with path.open("rb") as f:
        return sha256_stream(f)


def build_replacements(repo: Path, installer_dir: Path | None) -> dict[str, Path]:
    rep: dict[str, Path] = {
        "Licenses/2RadeonNR-THIRD_PARTY_NOTICES.md": repo / "THIRD_PARTY_NOTICES.md",
        "payload/2radeonnr/dx12/OptiScaler/plugins/2radeonnr.asi": repo / "prebuilt" / "OptiScaler" / "plugins" / "2radeonnr.asi",
        "payload/2radeonnr/reframework/reframework/plugins/2radeonnr.dll": repo / "prebuilt" / "reframework" / "plugins" / "2radeonnr.dll",
        "payload/2radeonnr/vulkan/2radeonnr_vulkan_worker.dll": repo / "prebuilt" / "vulkan" / "2radeonnr_vulkan_worker.dll",
        "payload/2radeonnr/vulkan/OptiScaler/plugins/2radeonnr_vk.asi": repo / "prebuilt" / "vulkan" / "2radeonnr_vk.asi",
        "payload/2radeonnr/nr/xess_proxy.gpu.txt": repo / "configs" / "xess_proxy.gpu.txt",
        "payload/2radeonnr/nr/2radeonnr.backend.ini": repo / "configs" / "2radeonnr.backend.ini",
    }
    if installer_dir is not None:
        exe = installer_dir / "2RadeonNR-Installer.exe"
        cfg = installer_dir / "2RadeonNR-Installer.exe.config"
        if exe.is_file():
            rep["2RadeonNR-Installer.exe"] = exe
        if cfg.is_file():
            rep["2RadeonNR-Installer.exe.config"] = cfg
    for k, p in rep.items():
        if not p.is_file():
            raise FileNotFoundError(f"Missing replacement for {k}: {p}")
    return rep


def patch_manifest(
    manifest: dict,
    replacements: dict[str, Path],
    version_title: str,
) -> tuple[dict[str, str], list[str]]:
    manifest["Version"] = version_title
    patched_payload_hashes = {
        k: read_hash(p) for k, p in replacements.items() if k.startswith("payload/")
    }
    entries: dict[str, str] = {}
    patch_rows: list[str] = []
    for entry in manifest["Files"]:
        rel = entry["Source"].replace("\\", "/")
        target = entry["Target"]
        if rel in patched_payload_hashes:
            old_hash = entry["Hash"].upper()
            new_hash = patched_payload_hashes[rel]
            legacy = manifest["Legacy"].setdefault(target, [])
            legacy[:] = sorted(set(h.upper() for h in legacy) | {old_hash, new_hash})
            if old_hash != new_hash:
                patch_rows.append(f"{rel}\t{old_hash}\t{new_hash}")
            entry["Hash"] = new_hash
        entries[rel] = entry["Hash"].upper()
    return entries, patch_rows


def build_docs(repo: Path, version_tag: str, base_ver: str, release_note: str, prev_origin: str) -> dict[str, bytes]:
    help_raw = (repo / "installer" / "使用帮助.txt").read_text(encoding="utf-8-sig")
    help_4part = help_raw.replace(
        "1. 把下载的压缩包（共三块，按需解压合并到同一个普通文件夹：Part 1 跨卡 NR 与安装器、Part 2 DX12/Vulkan RedOtter、Part 3 RE 引擎 OpenNR）解压后双击 2RadeonNR-Installer.exe。",
        "1. 把下载好的压缩包（0号程序核心包 + 1号公共底包 + 按游戏类型选 2号 DX12/Vulkan 底包或 3号 RE 引擎底包）和「2RadeonNR-OneClick-Extract.cmd」放到同一个文件夹里，双击脚本即可自动校验并合并解压，随后运行 2RadeonNR-Installer.exe。",
    )
    readme_4part = f"""# 2RadeonNR {version_tag} 四分包离线安装包

## 极简使用方法（推荐小白使用）
1. 把下载的压缩包（**不用手动解压**）全部放进**同一个文件夹**，并把 `2RadeonNR-OneClick-Extract.cmd` 也放进该文件夹：
   - **必放**：`0号-程序核心包`（约 8 MB）+ `1号-公共基础底包`（要求底包版本 `>= {base_ver}`）
   - **普通 DX12 / Vulkan 游戏**（如 2077、终末地、控制等）：再放 `2号-DX12与Vulkan底包`
   - **RE 引擎游戏**（如生化危机等）：再放 `3号-RE引擎底包`
2. 双击 `2RadeonNR-OneClick-Extract.cmd`，脚本会自动检查缺包/旧包并合并解压到 `2RadeonNR-安装包/`，完成后自动启动 `2RadeonNR-Installer.exe`。
3. 以后如果只发布了新版 **0 号程序核心包（~8 MB）**，只需把新包放进同一个文件夹再次双击脚本，3 秒即可增量更新，无需重新下载几百 MB 的大底包。

## 本版（{version_tag}）更新要点
{release_note}

[使用帮助](使用帮助.txt) · [组件来源与许可](来源目录说明.md) · [第三方开源声明](Licenses/2RadeonNR-THIRD_PARTY_NOTICES.md)
"""
    origin_text = prev_origin
    marker = f"## {version_tag} 更新"
    if marker not in origin_text:
        origin_text = origin_text.rstrip() + f"\n\n{marker}\n\n{release_note}\n"
    return {
        "使用帮助.txt": help_4part.encode("utf-8"),
        "目录说明.md": readme_4part.encode("utf-8"),
        "来源目录说明.md": origin_text.encode("utf-8"),
    }


def make_part_manifest(version_tag: str, version_num: int, base_ver: str) -> bytes:
    obj = {
        "SchemaVersion": 1,
        "Part": 0,
        "AppVersion": version_tag,
        "AppVersionCode": version_num,
        "MinBaseVersion": {
            "1": base_ver,
            "2": base_ver,
            "3": base_ver,
        },
        "Notes": "每次更新程序核心包时，脚本会自动校验同目录的 1/2/3 号底包是否满足 MinBaseVersion。",
    }
    return json.dumps(obj, ensure_ascii=False, indent=2).encode("utf-8")


def make_base_info(part: int, base_ver: str) -> bytes:
    names = {
        1: "1号-公共基础底包（着色器/模型工具/核心运行时）",
        2: "2号-DX12与Vulkan底包（RedOtter/OptiScaler）",
        3: "3号-RE引擎底包（OpenNR/REFramework）",
    }
    obj = {
        "SchemaVersion": 1,
        "Part": part,
        "BaseVersion": base_ver,
        "DisplayName": names[part],
    }
    return json.dumps(obj, ensure_ascii=False, indent=2).encode("utf-8")


def copy_merge_script(repo: Path, out_dir: Path) -> Path:
    src = repo / "scripts" / "merge_extract_template.cmd"
    if not src.is_file():
        raise FileNotFoundError(f"Missing merge script template: {src}")
    dst = out_dir / "2RadeonNR-OneClick-Extract.cmd"
    shutil.copy2(src, dst)
    return dst


def run_full_mode(args: argparse.Namespace, repo: Path) -> None:
    t0 = time.perf_counter()
    template_zip = Path(args.template_full_zip)
    if not template_zip.is_file():
        raise FileNotFoundError(f"Missing template full ZIP: {template_zip}")

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    installer_dir = Path(args.installer_dir) if args.installer_dir else None
    replacements = build_replacements(repo, installer_dir)

    with zipfile.ZipFile(template_zip) as ztpl:
        tpl_names = ztpl.namelist()
        leaked = [n for n in tpl_names if FORBIDDEN_PAT.search(n)]
        if leaked:
            raise RuntimeError(f"FORBIDDEN proprietary weight files detected: {leaked}")
        manifest = json.loads(ztpl.read("payload.json").decode("utf-8-sig"))
        prev_origin = ztpl.read("来源目录说明.md").decode("utf-8-sig")

    entries, patch_rows = patch_manifest(manifest, replacements, args.version_title)
    docs = build_docs(repo, args.version_tag, args.base_ver, args.release_note, prev_origin)
    part_manifest_bytes = make_part_manifest(args.version_tag, args.version_code, args.base_ver)
    payload_json_bytes = json.dumps(manifest, ensure_ascii=False, indent=2).encode("utf-8")

    # Classify every file into Part 0, 1, 2, or 3
    items_by_src = {f["Source"].replace("\\", "/"): f for f in manifest["Files"]}
    part_files: dict[int, list[str]] = {0: [], 1: [], 2: [], 3: []}
    for n in sorted(tpl_names):
        if n in PART0_FIXED_FILES:
            part_files[0].append(n)
            continue
        g = items_by_src.get(n, {}).get("Group")
        if g in PART2_GROUPS:
            part_files[2].append(n)
        elif g in PART3_GROUPS:
            part_files[3].append(n)
        else:
            part_files[1].append(n)

    p0_path = out_dir / f"2RadeonNR-0-App-Core-{args.version_tag}.zip"
    p1_path = out_dir / f"2RadeonNR-1-Base-Shared-base{args.base_ver}.zip"
    p2_path = out_dir / f"2RadeonNR-2-Base-DX12-Vulkan-base{args.base_ver}.zip"
    p3_path = out_dir / f"2RadeonNR-3-Base-RE-Engine-base{args.base_ver}.zip"
    part_paths = {0: p0_path, 1: p1_path, 2: p2_path, 3: p3_path}

    with zipfile.ZipFile(template_zip) as ztpl:
        for pid in (0, 1, 2, 3):
            target = part_paths[pid]
            tmp = target.with_suffix(".zip.tmp")
            if tmp.exists():
                tmp.unlink()
            print(f"[pack-full] Writing Part {pid}: {target.name} ({len(part_files[pid])} files) ...")
            with zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=4) as zout:
                for n in part_files[pid]:
                    if n == "payload.json":
                        zout.writestr(n, payload_json_bytes)
                    elif n in docs:
                        zout.writestr(n, docs[n])
                    elif n in replacements:
                        zout.write(replacements[n], n)
                    else:
                        zout.writestr(n, ztpl.read(n))
                if pid == 0:
                    zout.writestr("part_manifest.json", part_manifest_bytes)
                else:
                    zout.writestr(f"base_info_part{pid}.json", make_base_info(pid, args.base_ver))
            with zipfile.ZipFile(tmp) as zchk:
                bad = zchk.testzip()
                if bad:
                    raise RuntimeError(f"Corrupt entry in {target.name}: {bad}")
            tmp.replace(target)

    # Copy user-facing one-click merge script
    script_dst = copy_merge_script(repo, out_dir)

    # Write SHA256SUMS
    sha_lines = []
    for pid in (0, 1, 2, 3):
        p = part_paths[pid]
        sha_lines.append(f"{read_hash(p)}  {p.name}")
    sha_lines.append(f"{read_hash(script_dst)}  {script_dst.name}")
    (out_dir / "SHA256SUMS-4parts.txt").write_text("\n".join(sha_lines) + "\n", encoding="utf-8")

    dt = time.perf_counter() - t0
    print(f"\n[pack-full] DONE in {dt:.1f}s (0 proprietary weights, {len(entries)} payload SHA-256 entries):")
    for pid in (0, 1, 2, 3):
        p = part_paths[pid]
        print(f"  Part {pid}: {p.name}  ({p.stat().st_size / (1024*1024):.2f} MB)  SHA256={read_hash(p)[:12]}...")
    print(f"  Script: {script_dst.name}")
    if patch_rows:
        print("  Updated payload binaries:")
        for row in patch_rows:
            print(f"    {row}")


def run_app_only_mode(args: argparse.Namespace, repo: Path) -> None:
    t0 = time.perf_counter()
    prev_p0 = Path(args.prev_part0_zip)
    if not prev_p0.is_file():
        raise FileNotFoundError(f"Missing previous Part 0 ZIP: {prev_p0}")

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    installer_dir = Path(args.installer_dir) if args.installer_dir else None
    replacements = build_replacements(repo, installer_dir)

    with zipfile.ZipFile(prev_p0) as zp0:
        p0_names = zp0.namelist()
        manifest = json.loads(zp0.read("payload.json").decode("utf-8-sig"))
        prev_origin = zp0.read("来源目录说明.md").decode("utf-8-sig")
        prev_pm = json.loads(zp0.read("part_manifest.json").decode("utf-8-sig"))

    base_ver = args.base_ver or prev_pm["MinBaseVersion"]["1"]
    entries, patch_rows = patch_manifest(manifest, replacements, args.version_title)
    docs = build_docs(repo, args.version_tag, base_ver, args.release_note, prev_origin)
    part_manifest_bytes = make_part_manifest(args.version_tag, args.version_code, base_ver)
    payload_json_bytes = json.dumps(manifest, ensure_ascii=False, indent=2).encode("utf-8")

    p0_path = out_dir / f"2RadeonNR-0-App-Core-{args.version_tag}.zip"
    tmp = p0_path.with_suffix(".zip.tmp")
    if tmp.exists():
        tmp.unlink()

    with zipfile.ZipFile(prev_p0) as zp0, zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=4) as zout:
        for n in sorted(p0_names):
            if n == "payload.json":
                zout.writestr(n, payload_json_bytes)
            elif n == "part_manifest.json":
                zout.writestr(n, part_manifest_bytes)
            elif n in docs:
                zout.writestr(n, docs[n])
            elif n in replacements:
                zout.write(replacements[n], n)
            else:
                zout.writestr(n, zp0.read(n))

    with zipfile.ZipFile(tmp) as zchk:
        bad = zchk.testzip()
        if bad:
            raise RuntimeError(f"Corrupt entry in {p0_path.name}: {bad}")
    tmp.replace(p0_path)

    script_dst = copy_merge_script(repo, out_dir)
    sha_lines = [
        f"{read_hash(p0_path)}  {p0_path.name}",
        f"{read_hash(script_dst)}  {script_dst.name}",
    ]
    (out_dir / "SHA256SUMS-app.txt").write_text("\n".join(sha_lines) + "\n", encoding="utf-8")

    dt = time.perf_counter() - t0
    print(f"[pack-app-only] DONE in {dt:.2f}s -> {p0_path.name} ({p0_path.stat().st_size / (1024*1024):.2f} MB)")
    print(f"  Requires BaseVersion >= {base_ver} | Total payload entries: {len(entries)}")
    if patch_rows:
        print("  Updated payload binaries:")
        for row in patch_rows:
            print(f"    {row}")


def main() -> None:
    parser = argparse.ArgumentParser(description="2RadeonNR 4-Part & Incremental App-Only Packager")
    parser.add_argument("--mode", choices=["full", "app-only"], required=True)
    parser.add_argument("--repo", default=str(Path(__file__).resolve().parent.parent))
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--version-tag", required=True, help="e.g. v26.4-20261215")
    parser.add_argument("--version-code", type=int, required=True, help="Monotonic integer, e.g. 2604")
    parser.add_argument("--version-title", required=True, help="Shown in installer manifest")
    parser.add_argument("--base-ver", default="", help="Base version string, e.g. 20261215")
    parser.add_argument("--release-note", required=True, help="Markdown bullets for this version")
    parser.add_argument("--template-full-zip", default="", help="Required for --mode full")
    parser.add_argument("--prev-part0-zip", default="", help="Required for --mode app-only")
    parser.add_argument("--installer-dir", default="", help="Optional dir containing 2RadeonNR-Installer.exe")
    args = parser.parse_args()

    repo = Path(args.repo).resolve()
    if args.mode == "full":
        if not args.base_ver:
            raise ValueError("--base-ver is required in full mode")
        run_full_mode(args, repo)
    else:
        run_app_only_mode(args, repo)


if __name__ == "__main__":
    main()
