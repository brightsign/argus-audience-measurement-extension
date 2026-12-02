#!/bin/sh
# Runs the SYNTHETIC NPU smoke test ON THE PLAYER (BusyBox sh, root shell). Part of the npu_smoke_<tag>.tar.gz package; docs/FACE_XT5_SYNTHETIC_NPU_SMOKE_READINESS.md.
#
#   sh run_npu_synthetic.sh selftest                 generated tensors only: no model, no NPU, no inputs file
#   sh run_npu_synthetic.sh describe MANIFEST.json   60 s baseline, hash-gate + load both RKNN models on NPU core 2, print tensor names/shapes/types, unload (no inference)
#   sh run_npu_synthetic.sh run      MANIFEST.json   60 s baseline, then the guarded inference on the generated tensors; writes the JSON report and the raw output dump named in the manifest
#
# The safeguards (60 s Argus FPS baseline, 1 Hz polls, stop on 2 consecutive polls < 27 FPS, graceful stop at 55 C on any thermal zone, abort at 70 C, stop on NPU error / unreadable status API) live
# INSIDE face_npu_smoke (--synthetic) and read only GET /api/vm/status, /api/display/status, /api/pop/system on 127.0.0.1:20300. This script adds a sysfs temperature / NPU load log before and after.
# It does NOT: install anything, stop/start/restart any service or the player software, reboot, change thermal, kernel, cooling, Argus, Weston or Proof-of-Play settings, touch /storage/sd/configs,
# any database or the camera. Library path is set for the child process only; allocator variables exported by a telnet root shell are cleared.
D=/storage/sd/npu_smoke
case "$(pwd)" in "$D"|"$D"/*) ;; *) echo "run_npu_synthetic: run from $D (cd $D)"; exit 2;; esac
[ -f ./face_npu_smoke ] && [ -f ./SHA256SUMS ] || { echo "run_npu_synthetic: face_npu_smoke or SHA256SUMS missing"; exit 2; }
sha256sum -c SHA256SUMS >/dev/null 2>&1 || { echo "run_npu_synthetic: SHA256SUMS check FAILED: do not run"; exit 2; }
MODE="$1"; MAN="$2"
E=/var/volatile/bsext/ext_npu_argus/RK3588
[ -d "$E" ] || { echo "run_npu_synthetic: extension directory $E not found"; exit 2; }
LOG="$D/synth_$(date +%Y%m%d_%H%M%S).log"
snap() {   # label: all sysfs thermal zones (type, milli-C), NPU load, memory
  echo "-- $1 $(date -u +%FT%TZ)"
  for z in /sys/class/thermal/thermal_zone*; do [ -r "$z/temp" ] && echo "thermal $(cat $z/type 2>/dev/null) $(cat $z/temp 2>/dev/null)"; done
  echo "npu_load: $(cat /sys/kernel/debug/rknpu/load 2>/dev/null)"
  grep -E '^(MemAvailable|MemFree):' /proc/meminfo
}
case "$MODE" in
  selftest) ARGS="--self-test";;
  describe) [ -f "$MAN" ] || { echo "manifest missing"; exit 2; }; ARGS="--synthetic $MAN --describe";;
  run)      [ -f "$MAN" ] || { echo "manifest missing"; exit 2; }; grep -q REPLACE_ME "$MAN" && { echo "manifest still contains REPLACE_ME (approvals, hashes): refusing"; exit 2; }; ARGS="--synthetic $MAN";;
  *) echo "usage: sh run_npu_synthetic.sh selftest | describe MANIFEST | run MANIFEST"; exit 2;;
esac
snap before > "$LOG" 2>&1
(
  unset MALLOC_MMAP_THRESHOLD_ MALLOC_TRIM_THRESHOLD_ MALLOC_ARENA_MAX MALLOC_TOP_PAD_ MALLOC_PERTURB_ MALLOC_CHECK_ GLIBC_TUNABLES
  LD_LIBRARY_PATH="$E/bin:$E/lib:/usr/lib"; export LD_LIBRARY_PATH
  ./face_npu_smoke $ARGS
) >> "$LOG" 2>&1
RC=$?
echo "exit code: $RC (0 pass, 1 numerical/finite/shape failure, 2 manifest or approvals refused, 3 model hash / NPU init, 4 inputs or report, 5 safety guard stop/abort)" >> "$LOG"
snap after >> "$LOG" 2>&1
tail -n 40 "$LOG"
echo "log: $LOG  exit: $RC"
exit $RC
