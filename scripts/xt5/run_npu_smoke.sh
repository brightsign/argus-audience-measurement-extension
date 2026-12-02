#!/bin/sh
# Runs the isolated NPU smoke test ON THE PLAYER (BusyBox sh, root shell). Part of the npu_smoke_<tag>.tar.gz package; see docs/FACE_XT5_NPU_SMOKE_PROCEDURE.md.
#
#   sh run_npu_smoke.sh selftest                 generated tensors only: no model, no NPU, no image
#   sh run_npu_smoke.sh describe  MANIFEST.json  hash-gate + load both RKNN models on NPU core 2, print tensor names/sizes (no image, no inference)
#   sh run_npu_smoke.sh run       MANIFEST.json  the comparison; writes the one JSON report named in the manifest
#
# It does NOT: install anything, stop/start/restart any service or the player software, reboot, touch /storage/sd/configs, any database, the camera or the running Argus process.
# It sets its library path only for the child process, and clears the allocator variables that a telnet root shell exports (they change allocator behaviour).
D=/storage/sd/npu_smoke
case "$(pwd)" in "$D"|"$D"/*) ;; *) echo "run_npu_smoke: run from $D (cd $D)"; exit 2;; esac
[ -f ./face_npu_smoke ] && [ -f ./SHA256SUMS ] || { echo "run_npu_smoke: face_npu_smoke or SHA256SUMS missing"; exit 2; }
sha256sum -c SHA256SUMS >/dev/null 2>&1 || { echo "run_npu_smoke: SHA256SUMS check FAILED: do not run"; exit 2; }
MODE="$1"; MAN="$2"
E=/var/volatile/bsext/ext_npu_argus/RK3588
[ -d "$E" ] || { echo "run_npu_smoke: extension directory $E not found"; exit 2; }
LOG="$D/run_$(date +%Y%m%d_%H%M%S).log"
{
  echo "== face_npu_smoke $MODE $(date -u +%FT%TZ)"
  echo "thermal_zone0_mC: $(cat /sys/class/thermal/thermal_zone0/temp 2>/dev/null)"
  echo "npu_load: $(cat /sys/kernel/debug/rknpu/load 2>/dev/null)"
  grep -E '^(MemAvailable|MemFree):' /proc/meminfo
} > "$LOG" 2>&1
case "$MODE" in
  selftest) ARGS="--self-test";;
  describe) [ -f "$MAN" ] || { echo "manifest missing"; exit 2; }; ARGS="--manifest $MAN --describe";;
  run)      [ -f "$MAN" ] || { echo "manifest missing"; exit 2; }; grep -q REPLACE_ME "$MAN" && { echo "manifest still contains REPLACE_ME"; exit 2; }; ARGS="--manifest $MAN";;
  *) echo "usage: sh run_npu_smoke.sh selftest | describe MANIFEST | run MANIFEST"; exit 2;;
esac
(
  unset MALLOC_MMAP_THRESHOLD_ MALLOC_TRIM_THRESHOLD_ MALLOC_ARENA_MAX MALLOC_TOP_PAD_ MALLOC_PERTURB_ MALLOC_CHECK_ GLIBC_TUNABLES
  LD_LIBRARY_PATH="$E/bin:$E/lib:/usr/lib"; export LD_LIBRARY_PATH
  ./face_npu_smoke $ARGS
) >> "$LOG" 2>&1
RC=$?
{ echo "exit code: $RC"; echo "thermal_zone0_mC after: $(cat /sys/class/thermal/thermal_zone0/temp 2>/dev/null)"; echo "npu_load after: $(cat /sys/kernel/debug/rknpu/load 2>/dev/null)"; } >> "$LOG" 2>&1
tail -n 40 "$LOG"
echo "log: $LOG  exit: $RC"
exit $RC
