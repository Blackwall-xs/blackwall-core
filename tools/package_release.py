#!/usr/bin/env python3
# Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/package_release.py - package Blackwall + Lilith release artifacts (PKG-1, PKG-3).

Standard library only.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

sys.dont_write_bytecode = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VERSION_FILE = os.path.join(REPO_ROOT, "VERSION")
SEMVER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")
MANIFEST_SCHEMA = "lilith.package-manifest/1"


def read_repo_version(version_file: str = VERSION_FILE) -> str:
    with open(version_file, "r", encoding="utf-8") as handle:
        ver = handle.read().strip()
    if not SEMVER_RE.match(ver):
        raise ValueError(f"Invalid VERSION '{ver}' in {version_file}; expected X.Y.Z")
    return ver


def verify_tag_matches_version(tag: str, version: str) -> None:
    expected = f"v{version}"
    if tag != expected:
        raise ValueError(f"Tag '{tag}' does not match VERSION '{expected}' (PKG-1)")


def verify_binary_version(exe_path: str, expected_product: str, expected_version: str) -> str:
    proc = subprocess.run(
        [exe_path, "--version"],
        capture_output=True,
        text=True,
        timeout=15,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"{exe_path} --version exited {proc.returncode}: {proc.stderr.strip()}"
        )
    banner = proc.stdout.strip().splitlines()[0] if proc.stdout.strip() else ""
    expected_prefix = f"{expected_product} {expected_version}"
    if not banner.startswith(expected_prefix):
        raise ValueError(
            f"Version mismatch for {exe_path}: got '{banner}', expected prefix '{expected_prefix}' (PKG-1)"
        )
    return banner


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def build_package_manifest(stage_dir: str, version: str, platform_name: str) -> dict:
    entries = []
    for root, _, files in os.walk(stage_dir):
        for fname in sorted(files):
            if fname == "package-manifest.json":
                continue
            full = os.path.join(root, fname)
            rel = os.path.relpath(full, stage_dir).replace("\\", "/")
            entries.append(
                {
                    "path": rel,
                    "bytes": os.path.getsize(full),
                    "sha256": sha256_file(full),
                }
            )
    entries.sort(key=lambda item: item["path"])
    return {
        "schema": MANIFEST_SCHEMA,
        "version": version,
        "platform": platform_name,
        "files": entries,
    }


def write_package_manifest(stage_dir: str, version: str, platform_name: str) -> str:
    manifest = build_package_manifest(stage_dir, version, platform_name)
    out_path = os.path.join(stage_dir, "package-manifest.json")
    with open(out_path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(manifest, handle, indent=2)
        handle.write("\n")
    return out_path


def verify_package_manifest(stage_dir: str) -> list[str]:
    manifest_path = os.path.join(stage_dir, "package-manifest.json")
    if not os.path.isfile(manifest_path):
        return [f"Missing package-manifest.json in {stage_dir}"]
    with open(manifest_path, "r", encoding="utf-8") as handle:
        data = json.load(handle)
    if data.get("schema") != MANIFEST_SCHEMA:
        return [f"Invalid manifest schema: {data.get('schema')}"]
    errors = []
    for entry in data.get("files", []):
        rel = entry.get("path", "")
        full = os.path.join(stage_dir, rel)
        if not os.path.isfile(full):
            errors.append(f"Missing packaged file: {rel}")
            continue
        actual_size = os.path.getsize(full)
        if actual_size != entry.get("bytes"):
            errors.append(f"Size mismatch for {rel}: {actual_size} != {entry.get('bytes')}")
            continue
        actual_hash = sha256_file(full)
        if actual_hash != entry.get("sha256"):
            errors.append(f"SHA-256 mismatch for {rel}: {actual_hash} != {entry.get('sha256')}")
    return errors


def create_archive(stage_dir: str, archive_path: str) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(archive_path)), exist_ok=True)
    if archive_path.endswith(".zip"):
        with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for root, _, files in os.walk(stage_dir):
                for fname in sorted(files):
                    full = os.path.join(root, fname)
                    rel = os.path.relpath(full, stage_dir).replace("\\", "/")
                    zf.write(full, arcname=rel)
    elif archive_path.endswith(".tar.gz"):
        with tarfile.open(archive_path, "w:gz") as tf:
            for root, _, files in os.walk(stage_dir):
                for fname in sorted(files):
                    full = os.path.join(root, fname)
                    rel = os.path.relpath(full, stage_dir).replace("\\", "/")
                    tf.add(full, arcname=rel)
    else:
        raise ValueError(f"Unsupported archive format: {archive_path}")


def write_checksums_file(artifacts_dir: str, out_file: str) -> str:
    lines = []
    for fname in sorted(os.listdir(artifacts_dir)):
        if fname == os.path.basename(out_file):
            continue
        full = os.path.join(artifacts_dir, fname)
        if os.path.isfile(full) and (fname.endswith(".zip") or fname.endswith(".tar.gz")):
            lines.append(f"{sha256_file(full)}  {fname}\n")
    if not lines:
        raise ValueError(f"No release archives found in {artifacts_dir}")
    with open(out_file, "w", encoding="utf-8", newline="\n") as handle:
        handle.writelines(lines)
    return out_file


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Package Blackwall + Lilith release artifacts.")
    parser.add_argument("--platform", choices=["windows-x64", "linux-x86_64"], help="Target platform")
    parser.add_argument("--build-dir", help="CMake build directory")
    parser.add_argument("--out-dir", help="Output directory for release archive")
    parser.add_argument("--tag", help="Optional git tag (vX.Y.Z) to verify against VERSION")
    parser.add_argument("--verify-manifest", help="Verify an existing staged package-manifest.json directory")
    parser.add_argument("--write-checksums", help="Write SHA256SUMS.txt for archives in this directory")
    parser.add_argument("--compat-bin", help="Optional Blackwall Compatibility executable (bwcompat.exe) to bundle")
    parser.add_argument("--compat-shaders", help="Optional compiled shader-replace directory to bundle beside bwcompat.exe")
    parser.add_argument("--compat-credits", help="Optional CREDITS.md for Blackwall Compatibility (bundled as COMPATIBILITY_CREDITS.md)")
    parser.add_argument("--compat-d3d12", help="Optional Agility SDK D3D12 folder (D3D12Core.dll, d3d12SDKLayers.dll) for bwcompat.exe")
    args = parser.parse_args(argv)

    version = read_repo_version()
    if args.tag:
        verify_tag_matches_version(args.tag, version)

    if args.verify_manifest:
        errs = verify_package_manifest(args.verify_manifest)
        if errs:
            for e in errs:
                print(f"ERROR: {e}", file=sys.stderr)
            return 1
        print(f"Manifest verified: {args.verify_manifest}")
        return 0

    if args.write_checksums:
        sums_path = os.path.join(args.write_checksums, "SHA256SUMS.txt")
        write_checksums_file(args.write_checksums, sums_path)
        print(f"Wrote checksums: {sums_path}")
        return 0

    if not args.platform or not args.build_dir or not args.out_dir:
        parser.error("--platform, --build-dir, and --out-dir are required when packaging")

    stage_dir = os.path.join(args.out_dir, f"stage-{args.platform}")
    if os.path.isdir(stage_dir):
        shutil.rmtree(stage_dir)
    os.makedirs(stage_dir, exist_ok=True)

    if args.platform == "windows-x64":
        blackwall_exe = os.path.join(args.build_dir, "blackwall.exe")
        lilith_exe = os.path.join(args.build_dir, "apps", "lilith", "lilith.exe")
        verify_binary_version(blackwall_exe, "Blackwall", version)
        verify_binary_version(lilith_exe, "Lilith", version)
        shutil.copy2(blackwall_exe, os.path.join(stage_dir, "blackwall.exe"))
        shutil.copy2(lilith_exe, os.path.join(stage_dir, "lilith.exe"))
        for fname in sorted(os.listdir(args.build_dir)):
            if fname.lower().endswith(".dll"):
                shutil.copy2(os.path.join(args.build_dir, fname), os.path.join(stage_dir, fname))
        if args.compat_bin:
            if not os.path.isfile(args.compat_bin):
                raise FileNotFoundError(f"Missing --compat-bin: {args.compat_bin}")
            shutil.copy2(args.compat_bin, os.path.join(stage_dir, os.path.basename(args.compat_bin)))
        if args.compat_shaders:
            if not os.path.isdir(args.compat_shaders):
                raise FileNotFoundError(f"Missing --compat-shaders dir: {args.compat_shaders}")
            shutil.copytree(args.compat_shaders, os.path.join(stage_dir, "shader-replace"), dirs_exist_ok=True)
        if args.compat_credits:
            if not os.path.isfile(args.compat_credits):
                raise FileNotFoundError(f"Missing --compat-credits: {args.compat_credits}")
            shutil.copy2(args.compat_credits, os.path.join(stage_dir, "COMPATIBILITY_CREDITS.md"))
        if args.compat_d3d12:
            if not os.path.isdir(args.compat_d3d12):
                raise FileNotFoundError(f"Missing --compat-d3d12 dir: {args.compat_d3d12}")
            dst_d3d12 = os.path.join(stage_dir, "D3D12")
            os.makedirs(dst_d3d12, exist_ok=True)
            for fname in ("D3D12Core.dll", "d3d12SDKLayers.dll"):
                src = os.path.join(args.compat_d3d12, fname)
                if not os.path.isfile(src):
                    raise FileNotFoundError(f"Missing Agility SDK runtime file: {src}")
                shutil.copy2(src, os.path.join(dst_d3d12, fname))
        ext = "zip"
    else:
        lilith_bin = os.path.join(args.build_dir, "apps", "lilith", "lilith")
        verify_binary_version(lilith_bin, "Lilith", version)
        shutil.copy2(lilith_bin, os.path.join(stage_dir, "lilith"))
        desktop_file = os.path.join(args.build_dir, "apps", "lilith", "lilith.desktop")
        if os.path.isfile(desktop_file):
            shutil.copy2(desktop_file, os.path.join(stage_dir, "lilith.desktop"))
        ext = "tar.gz"

    shutil.copy2(VERSION_FILE, os.path.join(stage_dir, "VERSION"))
    license_file = os.path.join(REPO_ROOT, "LICENSE")
    if os.path.isfile(license_file):
        shutil.copy2(license_file, os.path.join(stage_dir, "LICENSE"))

    write_package_manifest(stage_dir, version, args.platform)
    errs = verify_package_manifest(stage_dir)
    if errs:
        for e in errs:
            print(f"ERROR: {e}", file=sys.stderr)
        return 1

    archive_name = f"blackwall-v{version}-{args.platform}.{ext}"
    archive_path = os.path.join(args.out_dir, archive_name)
    create_archive(stage_dir, archive_path)
    print(f"Packaged: {archive_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
