#!/bin/zsh
# v0.1 probe: what Sony ZV-E10 exposes over USB PTP (PC Remote) via gphoto2.
# Camera: USB Connection = PC Remote, mode dial = M, lens in MF, card inserted.
# Usage: tools/v01_usb_probe.sh [tag]   e.g. tag=hs (direct) / fs (through USB 1.1 hub)
# Every change is restored at the end; captured files land in ./v01_out/<tag>/.

zmodload zsh/datetime
tag=${1:-direct}
out=${0:A:h:h}/v01_out/$tag   # repo root, git-ignored
mkdir -p $out
report=$out/report.txt
: > $report

log()  { print -r -- "$*" | tee -a $report; }
step() { log ""; log "=== $1"; }
run()  { # run gphoto2, log output + duration + exit code
  local t0=$EPOCHREALTIME
  gphoto2 "$@" 2>&1 | tee -a $report
  local rc=${pipestatus[1]}
  log "--> rc=$rc, $(( EPOCHREALTIME - t0 )) s"
  return $rc
}
# Sony applies settings async (~1-2 s): set + wait in one session, then read back
setw() { run --set-config "$1" --wait-event=2s; }
cur() { gphoto2 --get-config "$1" 2>/dev/null | awk -F': ' '/^Current:/{print $2}'; }

# macOS grabs PTP cameras with ptpcamerad -> gphoto2 "Could not claim USB device"
pkill -x ptpcamerad 2>/dev/null

step "detect"
run --auto-detect
log "USB speed (macOS):"
system_profiler SPUSBDataType | grep -iE -A8 'ZV-E10|sony' | grep -iE 'speed|product|sony' | tee -a $report

step "summary"
run --summary

step "all config (full dump -> config.txt)"
gphoto2 --list-all-config > $out/config.txt 2>&1
log "$(grep -c '^/main' $out/config.txt) config entries; key ones:"
for k in iso shutterspeed f-number exposurecompensation whitebalance colortemperature \
         imagequality capturetarget focusmode manualfocus bulb batterylevel availableshots; do
  log "  $k = $(cur $k)"
done

step "ISO set/readback"
iso0=$(cur iso)
setw iso=800 && log "readback: $(cur iso)"
setw iso=3200 && log "readback: $(cur iso)"

step "shutter set/readback"
ss0=$(cur shutterspeed)
setw shutterspeed=1/250 && log "readback: $(cur shutterspeed)"
setw shutterspeed=10 && log "readback: $(cur shutterspeed)"

step "liveview frame (capture-preview)"
run --capture-preview --filename $out/preview.jpg --force-overwrite
ls -l $out/thumb_preview.jpg 2>/dev/null | tee -a $report

step "capture + download (current quality: $(cur imagequality))"
# AF-A refuses to fire when it can't lock -> force MF
fm0=$(cur focusmode)
setw focusmode=Manual
setw shutterspeed=1/250
run --capture-image-and-download --filename "$out/cap_%n.%C" --force-overwrite
ls -l $out/cap_* 2>/dev/null | tee -a $report

step "bulb 3 s"
if setw shutterspeed=Bulb; then
  run --set-config bulb=1 --wait-event=3s --set-config bulb=0 \
      --wait-event-and-download=15s --filename "$out/bulb_%n.%C" --force-overwrite
  ls -l $out/bulb_* 2>/dev/null | tee -a $report
fi

step "focus drive: manualfocus is a range -7..7 (step size), sends near then far; watch the lens"
gphoto2 --get-config manualfocus 2>&1 | tee -a $report
for v in -7 -7 -7 7 7 7; do run --set-config manualfocus=$v --wait-event=300ms; done

step "restore"
[[ -n $fm0 ]] && run --set-config focusmode="$fm0"
[[ -n $ss0 ]] && run --set-config shutterspeed="$ss0"
[[ -n $iso0 ]] && run --set-config iso="$iso0"

log ""
log "Done. Report: $report"
