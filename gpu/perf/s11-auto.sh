#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# From a Mac with the NDK and adb. Start after logging in to the macOS guest.
set -euo pipefail
cd "$(dirname "$0")/../.."
seconds=${1:-600}
[[ $seconds =~ ^[1-9][0-9]{0,3}$ && $seconds -le 3600 ]] || exit 2
[[ $(adb shell getprop ro.product.model) == SM-X730 ]] || { echo "Expected Galaxy Tab S11 SM-X730" >&2; exit 1; }
pid=$(adb shell ps -A -o PID,COMM | awk '$2=="[WindowServer]" || $2=="WindowServer" {print $1}')
[[ $pid =~ ^[0-9]+$ ]] || { echo "Expected one running WindowServer" >&2; exit 1; }
mkdir -p build
"${ANDROID_NDK:?set ANDROID_NDK}/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android33-clang" \
  -Wall -Werror -O2 gpu/perf/s11-sched.c -o build/s11-sched
remote=/data/local/tmp/idroid-auto-$$
trap 'adb shell rm -f "$remote"' EXIT
adb push build/s11-sched "$remote"
adb shell su -c "$remote $pid auto $seconds"
