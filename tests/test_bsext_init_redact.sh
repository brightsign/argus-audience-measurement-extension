#!/bin/sh
# Pen-test D.26.02: bsext_init must never print camera credentials.
# Extracts redact_url() from bsext_init itself and checks it, under whatever
# POSIX sh runs this file (run it with busybox sh too:  busybox sh <this>).
set -u
here=$(cd "$(dirname "$0")" && pwd)
init="$here/../bsext_init"
fn=$(sed -n '/^redact_url() {/,/^}/p' "$init")
[ -n "$fn" ] || { echo "FAIL: redact_url() not found in bsext_init"; exit 1; }
eval "$fn"

fail=0
t() {
    got=$(redact_url "$1")
    if [ "$got" = "$2" ]; then echo "ok   $1"; else echo "FAIL $1 -> $got (want $2)"; fail=1; fi
}
t 'rtsp://admin:S3cret@192.168.0.10:554/stream1' 'rtsp://***@192.168.0.10:554/stream1'
t 'rtsp://user@cam.local/live' 'rtsp://***@cam.local/live'
t 'rtsp://u:p@ss@host/x' 'rtsp://***@host/x'
t 'rtsps://a:b@host' 'rtsps://***@host'
t 'rtsp://u:p%21w%40d@host:8556/cam3' 'rtsp://***@host:8556/cam3'
t 'rtsp://h/cam?channel=1&user=admin&Password=x&subtype=0' 'rtsp://h/cam?channel=1&user=***&Password=***&subtype=0'
t 'rtsp://u:p@h/live?token=abc#frag' 'rtsp://***@h/live?token=***#frag'
t 'rtsp://192.168.0.100:8554/live' 'rtsp://192.168.0.100:8554/live'
t 'rtsp://h/p@th' 'rtsp://h/p@th'
t '/dev/video0' '/dev/video0'
t 'usb_camera' 'usb_camera'
t '' ''

# No echo in bsext_init may print a raw video source / registry value.
# (A bare  echo "$video_source"  is get_video_source's return value, captured
#  by callers with $(...), not a message -- it is allowed.)
if grep -nE 'echo .*\$(video_source|SELECTED|\(get_video_source\))' "$init" \
     | grep -v redact_url | grep -vE ':[[:space:]]*echo "\$video_source"$'; then
    echo "FAIL: unredacted video source echo in bsext_init (lines above)"; fail=1
fi
[ $fail -eq 0 ] && echo "PASS: bsext_init redaction" || echo "FAILED"
exit $fail
