#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SSH is an executable wrapper connecting to the logged-in guest.
set -eu
: "${SSH:?set SSH to your guest SSH wrapper}"
mkdir -p build
gpu=$(adb shell pidof libgpuhost.so)
log() { adb shell run-as dev.idroid.panel cat files/mac/gpu-host.log; }
for mode in "$@"; do
  adb shell dumpsys activity activities | grep topResumedActivity | grep -q dev.idroid.panel || exit 1
  file=build/$mode-$(date +%s).log
  start=$(log | wc -l)
  if [[ $mode == auto || $mode == ws || $mode == both ]]; then
    ws=$(adb shell ps -A -o PID,COMM | awk '$2=="[WindowServer]" || $2=="WindowServer" {print $1}')
    [[ $ws =~ ^[0-9]+$ ]] || exit 1
    flag=boost
    if [[ $mode == auto ]]; then flag=auto; fi
    adb shell su -c "/data/local/tmp/idroid-sched $ws $flag" & windowjob=$!
  else
    windowjob=
  fi
  case $mode in
    both) adb shell su -c "/data/local/tmp/idroid-sched $gpu boost" & job=$! ;;
    big|boost) adb shell su -c "/data/local/tmp/idroid-sched $gpu $mode" & job=$! ;;
    auto|ws|base) job= ;;
    *) exit 2 ;;
  esac
  sleep 1
  timeout 18 "$SSH" /tmp/motion
  if [[ -n $job ]]; then wait "$job"; fi
  if [[ -n $windowjob ]]; then wait "$windowjob"; fi
  log | tail -n +$((start+1)) > "$file"
  awk '/frame hint: [0-9]+ frames in/ && $5>10 && $8<1.2 {f+=$5;t+=$8;d+=$11;n++}
    END{if(!n)exit 1;print FILENAME,n,"samples",f/t,"host fps",d/n,"mean of median ms"}' "$file"
done
