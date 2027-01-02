"""Create a single file-level incremental hot-update ZIP between two verified 2RadeonNR app directories.

Usage:
    python -X utf8 scripts/package_hotupdate_patch.py <old_app_dir> <new_app_dir> <out_dir_or_zip>

The generated ZIP contains ONLY files added or modified between old_app and new_app,
plus part_manifest.json and hotupdate_patch.json (with RemovedFiles list).
Supported natively by 2RadeonNR-Installer.exe >= 1.2.3.
"""
import argparse
import hashlib
import json
import re
import zipfile
from pathlib import Path
from installer_payload import verify

ROOT = Path(__file__).resolve().parents[1]


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest().upper()


def flatten_parts(manifest: dict) -> dict:
    files = {}
    for part_id in ("0", "1", "2", "3"):
        for rel, h in manifest["Parts"].get(part_id, {}).items():
            files[rel.replace("\\", "/")] = h.upper()
    return files


def main():
    p = argparse.ArgumentParser(description="Build single-ZIP file-level incremental hot-update patch.")
    p.add_argument("old_app", type=Path, help="Previous release app directory containing part_manifest.json")
    p.add_argument("new_app", type=Path, help="New release app directory containing part_manifest.json")
    p.add_argument("out", type=Path, help="Output directory or .zip file path")
    a = p.parse_args()

    old_manifest_path = a.old_app / "part_manifest.json"
    new_manifest_path = a.new_app / "part_manifest.json"
    if not old_manifest_path.is_file():
        raise FileNotFoundError(f"Missing old part_manifest.json: {old_manifest_path}")
    if not new_manifest_path.is_file():
        raise FileNotFoundError(f"Missing new part_manifest.json: {new_manifest_path}")

    new_payload = json.loads((a.new_app / "payload.json").read_bytes())
    verify(a.new_app, new_payload, True)

    old_m = json.loads(old_manifest_path.read_text(encoding="utf-8"))
    new_m = json.loads(new_manifest_path.read_text(encoding="utf-8"))

    from_ver, from_code = old_m["AppVersion"], int(old_m["AppVersionCode"])
    to_ver, to_code = new_m["AppVersion"], int(new_m["AppVersionCode"])
    if to_code <= from_code:
        raise ValueError(f"Target AppVersionCode ({to_code}) must be greater than source ({from_code})")

    old_files = flatten_parts(old_m)
    new_files = flatten_parts(new_m)

    changed = sorted(k for k, h in new_files.items() if old_files.get(k) != h)
    removed = sorted(k for k in old_files if k not in new_files)

    # Guard against forbidden weights or screenshots
    re_otter_hash = digest(ROOT / "prebuilt/re-otterrr/nvngx_dlssd.dll")
    for rel in changed:
        f = a.new_app / rel
        if not f.is_file():
            raise FileNotFoundError(f"Changed file missing in new_app: {f}")
        if rel.lower().endswith(".png"):
            raise ValueError(f"Forbidden PNG file in hot-update patch: {rel}")
        actual = digest(f)
        if actual != new_files[rel]:
            raise ValueError(f"Hash mismatch vs part_manifest.json: {rel}")
        if re.search(r"(^|/)(nvngx_dlss[nrgd]+\.dll|CC_[^/]+\.bin)$", rel, re.I):
            if f.name != "nvngx_dlssd.dll" or actual != re_otter_hash:
                raise ValueError(f"Forbidden proprietary weight in hot-update patch: {rel}")

    patch_meta = {
        "SchemaVersion": 1,
        "FromAppVersion": from_ver,
        "FromAppVersionCode": from_code,
        "ToAppVersion": to_ver,
        "ToAppVersionCode": to_code,
        "RemovedFiles": removed,
    }

    if a.out.suffix.lower() == ".zip":
        out_zip = a.out
        out_zip.parent.mkdir(parents=True, exist_ok=True)
    else:
        a.out.mkdir(parents=True, exist_ok=True)
        out_zip = a.out / f"2RadeonNR-HotUpdate-{from_ver}-to-{to_ver}.zip"

    if out_zip.exists():
        out_zip.unlink()

    with zipfile.ZipFile(out_zip, "x", zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        zf.writestr("hotupdate_patch.json", json.dumps(patch_meta, ensure_ascii=False, indent=2) + "\n")
        zf.write(new_manifest_path, "part_manifest.json")
        for rel in changed:
            zf.write(a.new_app / rel, rel)

    with zipfile.ZipFile(out_zip) as zf:
        bad = zf.testzip()
        if bad is not None:
            raise IOError(f"Corrupt entry in {out_zip}: {bad}")

    sha = digest(out_zip)
    sha_file = out_zip.with_name(out_zip.name + ".sha256")
    sha_file.write_text(f"{sha}  {out_zip.name}\n", encoding="ascii", newline="\n")
    print(
        f"HOTUPDATE_PATCH_OK: {out_zip.name} ({out_zip.stat().st_size:,} B, "
        f"changed={len(changed)}, removed={len(removed)}, sha256={sha})"
    )


if __name__ == "__main__":
    main()
