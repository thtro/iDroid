# SPDX-License-Identifier: GPL-3.0-or-later
# Sourced by s11-auto.sh and s11-run.sh from the checkout's root.
#
# Root never runs a file another user can write. Nothing goes to /data/local/tmp,
# which belongs to shell: adb streams build/s11-sched straight into a new 0700
# directory that root makes under /data/adb (root's own). Root compares the
# copy's SHA-256 with the Mac's build before running it, and removes the
# directory afterwards.

s11_build() {
  local host
  case $(uname -s) in
    Darwin) host=darwin-x86_64 ;;
    *) host=linux-x86_64 ;;
  esac
  mkdir -p build
  "${ANDROID_NDK:?set ANDROID_NDK}/toolchains/llvm/prebuilt/$host/bin/aarch64-linux-android33-clang" \
    -Wall -Werror -O2 gpu/perf/s11-sched.c -o build/s11-sched
  if command -v sha256sum >/dev/null; then
    S11_SHA=$(sha256sum build/s11-sched)
  else
    S11_SHA=$(shasum -a 256 build/s11-sched)
  fi
  S11_SHA=${S11_SHA%% *}
  [[ $S11_SHA =~ ^[0-9a-f]{64}$ ]]
}

# s11_sched PID big|boost|auto [SECONDS]
s11_sched() {
  [[ ${S11_SHA:-} =~ ^[0-9a-f]{64}$ ]] || { echo "run s11_build first" >&2; return 2; }
  [[ "$*" =~ ^[1-9][0-9]*\ (big|boost|auto)(\ [1-9][0-9]{0,3})?$ ]] || return 2
  # Single-quoted for su; it uses no single quotes itself.
  local root='umask 077; '\
'case $(stat -c %u.%a /data/adb) in 0.7[0145][0145]) ;; *) echo "/data/adb is not root-only" >&2; exit 1 ;; esac; '\
'd=$(mktemp -d /data/adb/idroid-perf.XXXXXX) || exit 1; trap "rm -rf $d" EXIT; '\
'cat >"$d/s11-sched" || exit 1; '\
'[ "$(sha256sum "$d/s11-sched" | cut -d " " -f 1)" = '"$S11_SHA"' ] || { echo "s11-sched checksum mismatch" >&2; exit 1; }; '\
'chmod 700 "$d/s11-sched" && "$d/s11-sched" '"$*"
  adb shell -T "su -c '$root'" <build/s11-sched
}
