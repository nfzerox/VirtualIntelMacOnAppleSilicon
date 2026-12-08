#!/bin/sh
# VIM_GPU_OVERLAY_V1
# Sonoma and later run WebGL in com.apple.WebKit.GPU, whose sandbox maps
# executable code only from /System/Library/Extensions (and similar system
# paths), never from /Library/GPUBundles. Metal prefers /Library/GPUBundles
# and does not fall back after a sandbox denial, so Safari ends up on the
# software GL renderer.
#
# Each boot this mounts read-only images of the repaired bundles over their
# /System/Library/Extensions paths. Only when every bundle is mounted does it
# also cover /Library/GPUBundles with an empty image, so processes started
# afterwards load the identical repaired code from the allowed path. The
# sealed system volume is never modified, and nothing persists across a
# reboot: each boot starts from the plain /Library/GPUBundles copies, which
# stay the only canonical files (installer, update repair and provisioning
# keep writing there; this script images them again when they change).
#
#   vim-gpu-overlay.sh          mount at boot (LaunchDaemon)
#   vim-gpu-overlay.sh reveal   uncover /Library/GPUBundles for writers
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
LIB=/Library/GPUBundles
SYS=/System/Library/Extensions
CACHE='/Library/Application Support/Virtual Intel Mac/GPUBundleOverlay'
HIDER=VIMGPUBundlesHidden

log() { echo "vim-gpu-overlay: $*"; logger -t vim-gpu-overlay "$*" 2>/dev/null || true; }
mounted() { mount | grep -F " on $1 (" >/dev/null 2>&1; }
unmount() { umount "$1" 2>/dev/null || diskutil unmount force "$1" >/dev/null 2>&1; }

reveal() {
    mounted "$LIB" || return 0
    unmount "$LIB" && log "revealed $LIB"
}

if [ "${1:-}" = reveal ]; then reveal; exit $?; fi
[ "$(id -u)" = 0 ] || { log "must run as root"; exit 1; }
major=$(sw_vers -productVersion | cut -d. -f1)
[ "${major:-0}" -ge 14 ] 2>/dev/null || exit 0
mounted "$LIB" && exit 0

# Only bundles we repaired, and only where the system has the same bundle.
bundles=
for src in "$LIB"/*.bundle; do
    [ -d "$src" ] || continue
    b=$(basename "$src" .bundle)
    if [ ! -d "$SYS/$b.bundle" ]; then log "no $SYS/$b.bundle; leaving $LIB in use"; exit 0; fi
    bundles="$bundles $b"
done
[ -n "$bundles" ] || exit 0

mkdir -p "$CACHE" && chmod 700 "$CACHE" || exit 0
if [ -e "$CACHE/SkipNextBoot" ]; then rm -f "$CACHE/SkipNextBoot"; log "skipped for one boot"; exit 0; fi

# Files by size, mode and mtime; folders by mode only. guest-video-relay
# rewrites vim-video-caps.bin (and so touches its folder) every boot; the
# file is optional (readers fall back to shared memory), so it is ignored.
stamp() { (cd "$1" && { find . -type d -print0 | xargs -0 stat -f '%N %p'
                        find . ! -type d ! -name 'vim-video-caps.bin*' -print0 | xargs -0 stat -f '%N %p %z %m'; } |
           LC_ALL=C sort | shasum -a 256 | cut -d' ' -f1 | sed 's/^/v3-/'); }

# The copies must come from this system's own bundles. After a macOS update
# they are stale until update repair regenerates them; until then keep
# today's behaviour, and never cover the native bundle the repair reads.
fresh() {
    cmp -s "$LIB/$1.bundle/Contents/Info.plist" "$SYS/$1.bundle/Contents/Info.plist" || return 1
    [ "$(stamp "$LIB/$1.bundle")" != "$(cat "$CACHE/$1.stamp" 2>/dev/null)" ] && return 0
    [ "$(stamp "$SYS/$1.bundle")" = "$(cat "$CACHE/$1.native" 2>/dev/null)" ]
}

image() { # bundle -> path of an up-to-date read-only image
    src="$LIB/$1.bundle"; img="$CACHE/$1.dmg"; want=$(stamp "$src")
    if [ -f "$img" ] && [ "$(cat "$CACHE/$1.stamp" 2>/dev/null)" = "$want" ]; then echo "$img"; return 0; fi
    native=$(stamp "$SYS/$1.bundle")
    stage=$(mktemp -d "$CACHE/stage.XXXXXX") || return 1
    rm -f "$img" "$CACHE/$1.stamp" "$CACHE/$1.native"
    # A plain folder name: given a .bundle, hdiutil nests it inside the volume.
    if ditto "$src" "$stage/root" &&
       hdiutil create -quiet -fs HFS+ -volname "VIM-$1" -format UDRO -srcfolder "$stage/root" "$img" >/dev/null &&
       [ "$(stamp "$src")" = "$want" ]; then
        echo "$native" > "$CACHE/$1.native"; echo "$want" > "$CACHE/$1.stamp"; rm -rf "$stage"; echo "$img"; return 0
    fi
    rm -rf "$stage" "$img"; return 1
}

undo() {
    for b in $bundles; do mounted "$SYS/$b.bundle" && umount "$SYS/$b.bundle" 2>/dev/null; done
    log "$1; leaving $LIB in use"; exit 0
}

for b in $bundles; do
    if mounted "$SYS/$b.bundle"; then
        # Already mounted this boot. If provisioning changed the copies
        # since, they apply from the next boot; do not cover them now.
        [ "$(stamp "$LIB/$b.bundle")" = "$(cat "$CACHE/$b.stamp" 2>/dev/null)" ] || { log "$b changed; applies after restart"; exit 0; }
        continue
    fi
    fresh "$b" || undo "$b is not prepared from this system"
    img=$(image "$b") || undo "cannot image $b"
    ok=
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        hdiutil attach -quiet -nobrowse -readonly -owners on -noverify -mountpoint "$SYS/$b.bundle" "$img" >/dev/null 2>&1 && { ok=1; break; }
        sleep 3
    done
    [ -n "$ok" ] || undo "cannot mount $b"
    cmp -s "$LIB/$b.bundle/Contents/Info.plist" "$SYS/$b.bundle/Contents/Info.plist" || undo "$b overlay differs"
done

# If WindowServer is already up, let it finish loading Metal from $LIB
# before covering it, so a load in progress never sees the folder vanish.
if pgrep -x WindowServer >/dev/null; then
    for _ in $(seq 1 120); do
        ws=$(pgrep -x WindowServer | head -1)
        [ -n "$ws" ] && lsof -p "$ws" 2>/dev/null | grep -q -e "$LIB/" -e "$SYS/AppleParavirtGPUMetal.bundle/" && break
        sleep 1
    done
fi

empty="$CACHE/Empty.dmg"
[ -f "$empty" ] || hdiutil create -quiet -fs HFS+ -volname "$HIDER" -size 1m -format UDRO -srcfolder /var/empty "$empty" >/dev/null 2>&1 ||
    { rm -f "$empty"; undo "cannot create cover image"; }
hdiutil attach -quiet -nobrowse -readonly -mountpoint "$LIB" "$empty" >/dev/null 2>&1 || undo "cannot cover $LIB"
log "mounted$bundles over $SYS"
# A WebKit GPU process that started first (Safari restoring windows at login)
# fell back to software rendering. Restart it; WebKit relaunches it at once.
for p in $(pgrep -f '/com.apple.WebKit.GPU.xpc/'); do
    vmmap "$p" 2>/dev/null | grep -q GLRendererFloat && kill "$p" && log "restarted WebKit GPU process $p"
done
exit 0
