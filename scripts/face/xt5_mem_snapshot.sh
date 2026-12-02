#!/bin/sh
# READ-ONLY memory snapshot of vm_api_server, for the root shell of an XT5 development player (BusyBox: no pgrep, no GNU extras). It changes nothing, kills nothing, writes only to stdout.
#
#   sh xt5_mem_snapshot.sh LABEL            e.g.  sh xt5_mem_snapshot.sh before_scenario_C
#
# Capture the output on the host (bsdrive descend-run, or paste) and keep one file per snapshot. Reaching a root shell stops the presentation until the player software is restarted
# (see docs/FACE_XT5_MEMORY_SAMPLING.md): take a snapshot only where a service restart is approved anyway (just before it), never as an extra interruption.
#
# Sections: process identity and age, /proc/PID/status (RSS split, HWM, threads), smaps_rollup (shared / private / anonymous), the mappings that hold the memory (smaps aggregated by name),
# the ten largest single mappings, open descriptors, system memory. Nothing here names a person, a frame or a session.
LABEL="${1:-snapshot}"
P=""; for p in /proc/[0-9]*; do [ "$(cat $p/comm 2>/dev/null)" = vm_api_server ] && P=${p#/proc/}; done
[ -n "$P" ] || { echo "no vm_api_server process"; exit 1; }
echo "=== MEMSNAP label=$LABEL pid=$P"
UP=$(cut -d' ' -f1 /proc/uptime); ST=$(awk '{print $22}' /proc/$P/stat); HZ=100
echo "uptime_s=$UP starttime_ticks=$ST (CLK_TCK assumed $HZ) process_age_s=$(awk -v u="$UP" -v s="$ST" -v h="$HZ" 'BEGIN{printf "%.0f", u - s / h}') cpu_ticks_utime_stime=$(awk '{print $14" "$15}' /proc/$P/stat)"
echo "--- status"; grep -E "^(VmPeak|VmSize|VmRSS|VmHWM|RssAnon|RssFile|RssShmem|VmData|VmStk|VmSwap|Threads)" /proc/$P/status
echo "--- smaps_rollup (kB)"; cat /proc/$P/smaps_rollup 2>/dev/null
echo "--- smaps by mapping name: Rss | Pss | Private_Dirty | Shared (clean+dirty) | Anonymous   (kB)"
awk '/^[0-9a-f]+-[0-9a-f]+ /{n=$6; if (n=="") n="[anon]"}
     /^Rss:/{r[n]+=$2} /^Pss:/{p[n]+=$2} /^Private_Dirty:/{d[n]+=$2} /^Shared_Clean:/{s[n]+=$2} /^Shared_Dirty:/{s[n]+=$2} /^Anonymous:/{a[n]+=$2}
     END{for (k in r) printf "%8d %8d %8d %8d %8d  %s\n", r[k], p[k], d[k], s[k], a[k], k}' /proc/$P/smaps | sort -rn | head -24
echo "--- ten largest single mappings by Rss (kB, address range, name)"
awk '/^[0-9a-f]+-[0-9a-f]+ /{rng=$1; n=$6; if (n=="") n="[anon]"} /^Rss:/{printf "%8d %s %s\n", $2, rng, n}' /proc/$P/smaps | sort -rn | head -10
echo "--- descriptors: $(ls /proc/$P/fd 2>/dev/null | wc -l)"
echo "--- /proc/meminfo"; head -8 /proc/meminfo
echo "=== END label=$LABEL"
