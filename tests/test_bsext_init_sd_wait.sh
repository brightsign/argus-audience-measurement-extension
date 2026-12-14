#!/bin/sh
# Boot race: BrightSign OS mounts the SD card at /storage/sd.fwup first and only
# moves it to /storage/sd ~38 s after boot, but the extension starts ~31 s after
# boot. Without a wait, attention_demo / dashboard-server / argus-exporter miss
# /storage/sd/configs/config.json and run on the package config until restarted.
#
# Extracts wait_for_sd_mount() from bsext_init and drives it against a fake
# /proc/mounts and /sys/block, under whatever POSIX sh runs this file
# (run it with busybox sh too:  busybox sh <this>).
set -u
here=$(cd "$(dirname "$0")" && pwd)
init="$here/../bsext_init"
for f in sd_card_present sd_mounted sd_mount_pending wait_for_sd_mount; do
    fn=$(sed -n "/^$f() {/,/^}/p" "$init")
    [ -n "$fn" ] || { echo "FAIL: $f() not found in bsext_init"; exit 1; }
    eval "$fn"
done

work=$(mktemp -d "${TMPDIR:-/tmp}/sdwait.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT INT TERM
fail=0

SD_LINE='/dev/mmcblk1p1 /storage/sd vfat rw,nosuid,nodev,noexec 0 0'
FWUP_LINE='/dev/mmcblk1p1 /storage/sd.fwup vfat rw,nosuid,nodev,noexec 0 0'
BASE_LINE='/dev/mmcblk0p5 / ext4 ro 0 0'

# setup <case> <mounts-content> <sd-card-present:yes|no>
setup() {
    d="$work/$1"; mkdir -p "$d/sys/mmcblk0/device"
    printf '%s\n' "$2" > "$d/mounts"
    echo MMC > "$d/sys/mmcblk0/device/type"          # on-board eMMC
    if [ "$3" = yes ]; then
        mkdir -p "$d/sys/mmcblk1/device"; echo SD > "$d/sys/mmcblk1/device/type"
    fi
    export SD_WAIT_MOUNTS="$d/mounts" SD_WAIT_SYSBLOCK="$d/sys"
}
check() {  # check <name> <want-rc> <got-rc> <out> <want-substring>
    if [ "$3" -eq "$2" ] && printf '%s' "$4" | grep -q "$5"; then
        echo "ok   $1"
    else
        echo "FAIL $1: rc=$3 (want $2) out='$4' (want '$5')"; fail=1
    fi
}

# 1. Already mounted (e.g. manual restart): no wait.
setup mounted "$BASE_LINE
$SD_LINE" yes
out=$(wait_for_sd_mount 5 2>&1); rc=$?
check "already mounted -> immediate" 0 $rc "$out" "mounted after 0s"

# 2. No SD card in the player: must not delay startup.
setup nocard "$BASE_LINE" no
t0=$(date +%s); out=$(wait_for_sd_mount 5 2>&1); rc=$?; dt=$(( $(date +%s) - t0 ))
check "no SD card -> no wait" 0 $rc "$out" "No SD card"
[ $dt -le 1 ] || { echo "FAIL no SD card waited ${dt}s"; fail=1; }

# 3. The boot race: card only at /storage/sd.fwup, moved to /storage/sd 2 s later.
setup late "$BASE_LINE
$FWUP_LINE" yes
( sleep 2; printf '%s\n%s\n' "$BASE_LINE" "$SD_LINE" > "$work/late/mounts.new" \
    && mv "$work/late/mounts.new" "$work/late/mounts" ) &
out=$(wait_for_sd_mount 10 2>&1); rc=$?
wait
check "late mount -> waits then proceeds" 0 $rc "$out" "mounted after [23]s"

# 4. /storage/sd.fwup counts as "card present" even if sysfs type is unreadable.
setup fwuponly "$BASE_LINE
$FWUP_LINE" no
out=$(wait_for_sd_mount 1 2>&1); rc=$?
check "card seen via sd.fwup -> waits" 1 $rc "$out" "not mounted after 1s"

# 5. Card present but never mounted: bounded, warns, does not hang.
setup never "$BASE_LINE" yes
t0=$(date +%s); out=$(wait_for_sd_mount 2 2>&1); rc=$?; dt=$(( $(date +%s) - t0 ))
check "never mounted -> times out" 1 $rc "$out" "WARNING: SD card not mounted after 2s"
[ $dt -le 4 ] || { echo "FAIL timeout took ${dt}s"; fail=1; }

# 6. A path that merely starts with /storage/sd (sd.fwup) is not the mount.
setup prefix "$BASE_LINE
$FWUP_LINE" yes
out=$(wait_for_sd_mount 1 2>&1); rc=$?
check "/storage/sd.fwup is not /storage/sd" 1 $rc "$out" "not mounted"

# 7. sd_mount_pending: true only when a card is present but not yet at /storage/sd.
setup p1 "$BASE_LINE
$FWUP_LINE" yes;  sd_mount_pending && r=0 || r=1
check "pending: card at sd.fwup" 0 $r "x" "x"
setup p2 "$BASE_LINE
$SD_LINE" yes;    sd_mount_pending && r=0 || r=1
check "not pending: already mounted" 1 $r "x" "x"
setup p3 "$BASE_LINE" no; sd_mount_pending && r=0 || r=1
check "not pending: no card" 1 $r "x" "x"

# 8. do_start must NEVER block on the SD card: BrightSign OS only moves the card
#    to /storage/sd after extension start-up returns, so a foreground wait
#    deadlocks the boot (seen on an XT5: player never finished booting). The
#    wait + service start must run in a detached background job whose stdio
#    does not hold the caller's pipes open.
body=$(sed -n '/^do_start() {/,/^}/p' "$init")
fg=$(printf '%s\n' "$body" | grep -n 'wait_for_sd_mount' | grep -v '&[[:space:]]*$' | grep -v '^[0-9]*:[[:space:]]*#')
bg=$(printf '%s\n' "$body" | grep 'wait_for_sd_mount' | grep -v '^[[:space:]]*#' | grep 'start_services' | grep '</dev/null' | grep '&[[:space:]]*$')
if [ -z "$fg" ] && [ -n "$bg" ]; then
    echo "ok   do_start backgrounds the SD wait (no foreground wait)"
else
    echo "FAIL do_start: SD wait must be '( wait_for_sd_mount ...; start_services ) </dev/null >log 2>&1 &'"
    [ -n "$fg" ] && echo "     foreground call: $fg"; fail=1
fi
if printf '%s\n' "$body" | grep -q '^[[:space:]]*if sd_mount_pending; then'; then
    echo "ok   do_start only defers when the mount is pending"
else
    echo "FAIL do_start must check sd_mount_pending"; fail=1
fi

# 9. A pending background start must be cancelled by stop/restart.
stopbody=$(sed -n '/^do_stop() {/,/^}/p' "$init")
if printf '%s\n' "$stopbody" | grep -q 'stop_sd_waiter' && printf '%s\n' "$body" | grep -q 'stop_sd_waiter'; then
    echo "ok   stop/restart cancel a pending SD wait"
else
    echo "FAIL do_start and do_stop must call stop_sd_waiter"; fail=1
fi

# 10. Services start in the foreground when no wait is needed (manual restart,
#     no SD card): behaviour unchanged from before.
if printf '%s\n' "$body" | grep -q '^[[:space:]]*start_services[[:space:]]*$'; then
    echo "ok   start_services runs directly when no wait is needed"
else
    echo "FAIL do_start must call start_services directly when the mount is not pending"; fail=1
fi

# 11. Behaviour: run the real do_start (OS commands stubbed) with the card still
#     at /storage/sd.fwup. It must return at once, and start the services only
#     after /storage/sd appears.
for f in do_start stop_sd_waiter; do eval "$(sed -n "/^$f() {/,/^}/p" "$init")"; done
registry() { :; }; pgrep() { return 1; }; pkill() { :; }
get_soc_name() { echo RK3588; }; setup_gstreamer_env() { :; }; setup_argus_dashboard() { :; }
start_services() { date +%s > "$work/started"; }
setup boot "$BASE_LINE
$FWUP_LINE" yes
SD_WAIT_PIDFILE="$work/sdwait.pid"; SD_WAIT_LOG="$work/start.log"; DISABLE_AUTO_START=false
DAEMON_NAME=bsext-argus PIDFILE="$work/a.pid" STREAM_SERVER_PIDFILE="$work/b.pid"
MQTT_BROKER_PIDFILE="$work/c.pid" ARGUS_EXPORTER_PIDFILE="$work/d.pid" DASHBOARD_SERVER_PIDFILE="$work/e.pid"
t0=$(date +%s); do_start >/dev/null 2>&1; dt=$(( $(date +%s) - t0 ))
[ $dt -le 1 ] && echo "ok   do_start returned in ${dt}s with SD pending" \
              || { echo "FAIL do_start blocked for ${dt}s"; fail=1; }
sleep 1
[ ! -f "$work/started" ] && echo "ok   services not started before mount" \
                         || { echo "FAIL services started before /storage/sd mounted"; fail=1; }
printf '%s\n%s\n' "$BASE_LINE" "$SD_LINE" > "$work/boot/mounts.new" && mv "$work/boot/mounts.new" "$work/boot/mounts"
i=0; while [ ! -f "$work/started" ] && [ $i -lt 5 ]; do sleep 1; i=$((i+1)); done
[ -f "$work/started" ] && grep -q "SD card mounted after" "$SD_WAIT_LOG" \
    && echo "ok   services started after mount" \
    || { echo "FAIL services not started after mount (log: $(cat "$SD_WAIT_LOG" 2>/dev/null))"; fail=1; }
[ ! -f "$SD_WAIT_PIDFILE" ] && echo "ok   waiter pidfile cleaned up" || { echo "FAIL waiter pidfile left behind"; fail=1; }

# 12. Behaviour: stop while waiting cancels the pending start.
rm -f "$work/started"
setup boot2 "$BASE_LINE
$FWUP_LINE" yes
do_start >/dev/null 2>&1; sleep 1
stop_sd_waiter >/dev/null 2>&1
printf '%s\n%s\n' "$BASE_LINE" "$SD_LINE" > "$work/boot2/mounts"
sleep 2
[ ! -f "$work/started" ] && echo "ok   stop cancels pending start" \
                         || { echo "FAIL services started after stop"; fail=1; }

[ $fail -eq 0 ] && echo "PASS: bsext_init SD mount wait" || echo "FAILED"
exit $fail
