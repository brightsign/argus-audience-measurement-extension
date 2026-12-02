#!/bin/sh
# STAGE B: runs the REAL-FACE NPU smoke test ON THE PLAYER (BusyBox sh, root shell). Part of the npu_smoke_b_<tag>.tar.gz package; docs/FACE_STAGE_B_XT5_PACKAGE.md.
# THIS SCRIPT IS NOT AUTHORISATION. face_npu_smoke --realface itself refuses unless the manifest carries complete model-use (scope xt5_realface_evaluation), media (xt5_realface_media) and hardware approvals,
# the media manifest hash matches and its content is authorised, the inputs hash matches, and the model hashes match. Nothing runs on the XT5 without the separate hardware approval.
#
#   sh run_npu_realface.sh selftest                  generated tensors only; no model, no NPU, no face data
#   sh run_npu_realface.sh describe MANIFEST.json    all gates, 60 s baseline, load both RKNN models on NPU core 2, print tensor names/shapes, unload (no inference)
#   sh run_npu_realface.sh run      MANIFEST.json    all gates, 60 s baseline, guarded inference on the exact real-face tensors; writes the report and the raw dump named in the manifest
#   sh run_npu_realface.sh cleanup  FILE [FILE...]   removes the named regular files in THIS directory, one by one (no directories, no globs, no paths)
#
# Data location: this directory must be RAM scratch (/usr/local/... or /tmp/..., exec-capable tmpfs): real-face inputs, dump and report are never written to the VFAT card or flash by this script.
# Files are created mode 0600 (umask 077). The log holds only sysfs temperatures, memory and the tool's own summary lines: no image, tensor, embedding or per-face value.
# It does NOT: install anything, stop/start/restart any service or the player software, reboot, change thermal, kernel, cooling, Argus, Weston or Proof-of-Play settings, touch /storage/sd/configs,
# any database or the camera. Library path is set for the child process only; allocator variables exported by a telnet root shell are cleared.
umask 077
MODE="$1"; MAN="$2"
case "$(pwd)" in /usr/local/*|/tmp/*) ;; *) echo "run_npu_realface: run from RAM scratch under /usr/local or /tmp (not the SD card)"; exit 2;; esac
if [ "$MODE" = cleanup ]; then
  shift; [ $# -ge 1 ] || { echo "cleanup: name the files"; exit 2; }
  for f in "$@"; do
    case "$f" in */*|..*|-*|*[\*\?\[]*) echo "cleanup: refusing '$f' (names only, no paths or patterns)"; continue;; esac
    if [ -f "./$f" ] && [ ! -L "./$f" ]; then rm -f "./$f" && echo "removed $f"; else echo "skipped $f (not a regular file here)"; fi
  done
  echo "note: removal from tmpfs frees the RAM pages; it does not prove physical erasure. A reboot clears RAM scratch."; exit 0
fi
[ -f ./face_npu_smoke ] && [ -f ./SHA256SUMS ] || { echo "run_npu_realface: face_npu_smoke or SHA256SUMS missing"; exit 2; }
sha256sum -c SHA256SUMS >/dev/null 2>&1 || { echo "run_npu_realface: SHA256SUMS check FAILED: do not run"; exit 2; }
E=/var/volatile/bsext/ext_npu_argus/RK3588
[ -d "$E" ] || { echo "run_npu_realface: extension directory $E not found"; exit 2; }
LOG="./realface_$(date +%Y%m%d_%H%M%S).log"
snap() {   # label: all sysfs thermal zones (type, milli-C), NPU load, memory
  echo "-- $1 $(date -u +%FT%TZ)"
  for z in /sys/class/thermal/thermal_zone*; do [ -r "$z/temp" ] && echo "thermal $(cat $z/type 2>/dev/null) $(cat $z/temp 2>/dev/null)"; done
  echo "npu_load: $(cat /sys/kernel/debug/rknpu/load 2>/dev/null)"
  grep -E '^(MemAvailable|MemFree):' /proc/meminfo
}
case "$MODE" in
  selftest) ARGS="--self-test";;
  describe) [ -f "$MAN" ] || { echo "manifest missing"; exit 2; }; grep -q REPLACE_ME "$MAN" && { echo "manifest still contains REPLACE_ME: refusing"; exit 2; }; ARGS="--realface $MAN --describe";;
  run)      [ -f "$MAN" ] || { echo "manifest missing"; exit 2; }; grep -q REPLACE_ME "$MAN" && { echo "manifest still contains REPLACE_ME (approvals, hashes): refusing"; exit 2; }; ARGS="--realface $MAN";;
  *) echo "usage: sh run_npu_realface.sh selftest | describe MANIFEST | run MANIFEST | cleanup FILE..."; exit 2;;
esac
snap before > "$LOG" 2>&1
(
  unset MALLOC_MMAP_THRESHOLD_ MALLOC_TRIM_THRESHOLD_ MALLOC_ARENA_MAX MALLOC_TOP_PAD_ MALLOC_PERTURB_ MALLOC_CHECK_ GLIBC_TUNABLES
  LD_LIBRARY_PATH="$E/bin:$E/lib:/usr/lib"; export LD_LIBRARY_PATH
  ./face_npu_smoke $ARGS
) >> "$LOG" 2>&1
RC=$?
echo "exit code: $RC (0 pass, 1 numerical/finite/shape failure, 2 manifest / approvals / media manifest refused, 3 model hash / NPU init, 4 inputs or report, 5 safety guard stop/abort)" >> "$LOG"
snap after >> "$LOG" 2>&1
tail -n 40 "$LOG"
echo "log: $LOG  exit: $RC"
exit $RC
