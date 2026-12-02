#!/usr/bin/env bash
# Builds the Stage B (real-face) NPU smoke-test package npu_smoke_b_<tag>.tar.gz (HOST side only; nothing is installed or copied to a player here).
#
#   scripts/xt5/build_npu_realface_package.sh <aarch64 face_npu_smoke binary> <tag> [out_dir]
#
# Contents (deterministic tar: sorted names, fixed mtime, root ownership):  npu_smoke_b/face_npu_smoke  npu_smoke_b/run_npu_realface.sh  npu_smoke_b/npu_realface_manifest.TEMPLATE.json  npu_smoke_b/SHA256SUMS
# NOT in the package: RKNN models, face inputs, media manifest, ONNX reference, the filled manifest. Those are separate approved files with their own SHA-256 list. The package contains no face data.
# The Stage A package script build_npu_smoke_package.sh is unchanged. Writes <out_dir>/npu_smoke_b_<tag>.tar.gz and .sha256 and prints both hashes.
set -euo pipefail
BIN="${1:?aarch64 face_npu_smoke binary}"; TAG="${2:?tag}"; OUT="${3:-.}"
HERE="$(cd "$(dirname "$0")" && pwd)"
[ -f "$BIN" ] || { echo "no such binary: $BIN" >&2; exit 2; }
file "$BIN" | grep -q "aarch64" || { echo "refusing: $BIN is not an aarch64 binary" >&2; exit 2; }
case "$TAG" in *[!A-Za-z0-9._-]*|"") echo "bad tag" >&2; exit 2;; esac
OUT="$(mkdir -p "$OUT" && cd "$OUT" && pwd)"
W="$(mktemp -d)"; trap 'rm -f "$W"/npu_smoke_b/* 2>/dev/null; rmdir "$W"/npu_smoke_b "$W" 2>/dev/null || true' EXIT
mkdir "$W/npu_smoke_b"
cp "$BIN" "$W/npu_smoke_b/face_npu_smoke"; cp "$HERE/run_npu_realface.sh" "$W/npu_smoke_b/run_npu_realface.sh"; cp "$HERE/npu_realface_manifest.TEMPLATE.json" "$W/npu_smoke_b/npu_realface_manifest.TEMPLATE.json"
chmod 0755 "$W/npu_smoke_b/face_npu_smoke" "$W/npu_smoke_b/run_npu_realface.sh"; chmod 0644 "$W/npu_smoke_b/npu_realface_manifest.TEMPLATE.json"
( cd "$W/npu_smoke_b" && sha256sum face_npu_smoke run_npu_realface.sh npu_realface_manifest.TEMPLATE.json > SHA256SUMS )
( cd "$W" && tar --sort=name --mtime='2026-01-01 00:00:00 UTC' --owner=0 --group=0 --numeric-owner -cf - npu_smoke_b | gzip -n -9 > "$OUT/npu_smoke_b_${TAG}.tar.gz" )
( cd "$OUT" && sha256sum "npu_smoke_b_${TAG}.tar.gz" > "npu_smoke_b_${TAG}.tar.gz.sha256" && cat "npu_smoke_b_${TAG}.tar.gz.sha256" )
echo "contents:"; cat "$W/npu_smoke_b/SHA256SUMS"
