"""Extract a clean RDNA3-only (aco/rdna3) overlay for Silver & Small ultra-new."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import zlib

PROJECT = Path(__file__).resolve().parents[1]
WORKSPACE = PROJECT.parent


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_checked(path: Path, expected: str) -> bytes:
    if not path.is_file():
        raise FileNotFoundError(f"Missing required file: {path}")
    data = path.read_bytes()
    actual = sha256_bytes(data)
    if actual != expected:
        raise ValueError(f"SHA-256 mismatch for {path}: got {actual}, expected {expected}")
    return data


def model_entries(path: Path) -> dict[str, bytes]:
    blob = path.read_bytes()
    if blob[:8] != b"NRMODEL1":
        raise ValueError(f"Unexpected model format: {path}")
    count, flags = struct.unpack_from("<II", blob, 8)
    if flags != 0:
        raise ValueError(f"Unexpected flags {flags} in {path}")
    pos = 16
    entries: dict[str, bytes] = {}
    for _ in range(count):
        (length,) = struct.unpack_from("<I", blob, pos)
        pos += 4
        name = blob[pos : pos + length].decode("utf-8")
        pos += length
        offset, size = struct.unpack_from("<QQ", blob, pos)
        pos += 16
        if offset + size > len(blob) or name in entries:
            raise ValueError(f"Corrupt NRMODEL1 index in {path}")
        entries[name] = blob[offset : offset + size]
    return entries


def extract_silver_attention(stock_bin: Path, xor_payload: Path, plan: dict) -> dict[str, bytes]:
    read_checked(stock_bin, plan["stock_sha256"])
    masks = zlib.decompress(read_checked(xor_payload, plan["payload_sha256"]))
    entries = model_entries(stock_bin)
    offset = 0
    patched: dict[str, bytes] = {}
    for name in plan["entries"]:
        old = entries[name]
        patch = masks[offset : offset + len(old)]
        if len(patch) != len(old):
            raise ValueError(f"Incomplete XOR mask for {name}")
        patched[name] = bytes(a ^ b for a, b in zip(old, patch))
        offset += len(old)
    if offset != len(masks):
        raise ValueError("Unexpected trailing XOR mask bytes")
    return patched


def copy_entry(src: Path, dst: Path, digest: str) -> None:
    data = read_checked(src, digest)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(data)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--bundle",
        type=Path,
        default=WORKSPACE / "模型优化/上游分享/20261204-ultra-new/bundle",
    )
    parser.add_argument(
        "--release",
        type=Path,
        default=PROJECT / "out/dlssnr-010-migration/assets",
    )
    parser.add_argument(
        "--weights",
        type=Path,
        default=PROJECT / "out/dlssnr-010-migration/assets/dlssnr-amd",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=PROJECT / "assets/rdna3-ultra-new/dlssnr-amd",
    )
    args = parser.parse_args()

    bundle = args.bundle.resolve()
    release = args.release.resolve()
    weights = args.weights.resolve()
    out = args.out.resolve()

    manifest = json.loads((bundle / "manifest.json").read_text(encoding="utf-8"))
    sources = {"payload": bundle, "release": release, "weights": weights}

    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True, exist_ok=True)

    copied = 0

    def place(src_kind: str, rel_src: str, rel_dst: str, digest: str) -> None:
        nonlocal copied
        copy_entry(sources[src_kind] / rel_src, out / rel_dst, digest)
        copied += 1

    # 1. Silver Experimental Ultra Performance -> aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED-experimental/
    silver_dst = "aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED-experimental"
    for target, kind, source, digest in manifest["cases"]["silver"]["files"]:
        if target == "runtime/dlssnr-amd/aco/rdna3/shell-aliases.txt":
            place(kind, source, "aco/rdna3/shell-aliases.txt", digest)
        elif target == "runtime/dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED-performance/settings.txt":
            place(kind, source, f"{silver_dst}/settings.txt", digest)
        elif target == "width128.bin":
            place(kind, source, f"{silver_dst}/width128.bin", digest)
        elif target.startswith("runtime/dlssnr-amd/aco/rdna3/CC_SILVER_AARDWOLD_OPTIMIZED-performance/shaders/"):
            sub = target.split("CC_SILVER_AARDWOLD_OPTIMIZED-performance/", 1)[1]
            place(kind, source, f"{silver_dst}/{sub}", digest)
        elif (
            target.startswith("runtime/dlssnr-amd/aco/rdna3/records/")
            or target.startswith("runtime/dlssnr-amd/aco/rdna3/int4/records/")
            or target.startswith("runtime/dlssnr-amd/aco/rdna3/shells/")
        ):
            rel = target.split("runtime/dlssnr-amd/", 1)[1]
            if kind == "payload" or not (sources["release"] / "dlssnr-amd" / rel).is_file():
                place(kind, source, rel, digest)

    # Extract Silver block62/63 attention position bias files without mutating stock .bin
    silver_plan = manifest["silver_model_diff"]
    attn_entries = extract_silver_attention(
        weights / "CC_SILVER_AARDWOLD_OPTIMIZED.bin",
        bundle / silver_plan["payload"],
        silver_plan,
    )
    for entry_name, raw_bytes in attn_entries.items():
        leaf = entry_name.split("/")[-1]
        dst_file = out / silver_dst / leaf
        dst_file.parent.mkdir(parents=True, exist_ok=True)
        dst_file.write_bytes(raw_bytes)
        copied += 1

    # 2. Upstream Small Ultra (RDNA3 port contrast) + Small Performance -> aco/rdna3/CC_SMALL_FP8_OPTIMIZED-{performance,ultra}/
    for target, kind, source, digest in manifest["cases"]["small-ultra-rdna3"]["files"]:
        if target.startswith("runtime/dlssnr-amd/aco/rdna3/CC_SMALL_FP8_OPTIMIZED-performance/shaders/") or target.startswith(
            "runtime/dlssnr-amd/aco/rdna3/CC_SMALL_FP8_OPTIMIZED-ultra/shaders/"
        ):
            rel = target.split("runtime/dlssnr-amd/", 1)[1]
            place(kind, source, rel, digest)
        elif (
            target.startswith("runtime/dlssnr-amd/aco/rdna3/records/")
            or target.startswith("runtime/dlssnr-amd/aco/rdna3/int4/records/")
            or target.startswith("runtime/dlssnr-amd/aco/rdna3/shells/")
        ):
            rel = target.split("runtime/dlssnr-amd/", 1)[1]
            if kind == "payload" or not (sources["release"] / "dlssnr-amd" / rel).is_file():
                place(kind, source, rel, digest)

    # 3. Small ultra-new -> aco/rdna3/CC_SMALL_FP8_OPTIMIZED-experimental/ (overwrites the 4 shared int4/records .nrp cleanly)
    for target, kind, source, digest in manifest["cases"]["small"]["files"]:
        if target.startswith("runtime/dlssnr-amd/aco/rdna3/CC_SMALL_FP8_OPTIMIZED-ultra/shaders/"):
            sub = target.split("CC_SMALL_FP8_OPTIMIZED-ultra/", 1)[1]
            place(kind, source, f"aco/rdna3/CC_SMALL_FP8_OPTIMIZED-experimental/{sub}", digest)
        elif (
            target.startswith("runtime/dlssnr-amd/aco/rdna3/records/")
            or target.startswith("runtime/dlssnr-amd/aco/rdna3/int4/records/")
            or target.startswith("runtime/dlssnr-amd/aco/rdna3/shells/")
        ):
            rel = target.split("runtime/dlssnr-amd/", 1)[1]
            if kind == "payload" or not (sources["release"] / "dlssnr-amd" / rel).is_file():
                place(kind, source, rel, digest)

    print(f"Materialized {copied} RDNA3 files into {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
