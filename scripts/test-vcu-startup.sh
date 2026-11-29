#!/bin/bash
# Check whether the stock begonia vpud can initialize the VCU transport.
set -euo pipefail

if [[ ${1:-} != --private-mounts ]]; then
    exec unshare --mount --propagation private --pid --fork --kill-child \
        -- bash "$0" --private-mounts
fi

firmware=/sys/class/misc/vcu/firmware
formats=/sys/class/misc/vcu/formats
if [[ ! -c /dev/vcu || ! -r "$firmware" || ! -r "$formats" ]]; then
    echo "Load begonia-vcu before testing vpud" >&2
    exit 1
fi
if [[ $(<"$firmware") != waiting ]]; then
    echo "The VCU transport is already initialized" >&2
    exit 1
fi

root=$(mktemp -d /run/begonia-vcu.XXXXXX)
runner=
ready=
mounted=false
cleanup() {
    if [[ -n $runner ]]; then
        kill "$runner" 2>/dev/null || true
        wait "$runner" || true
    fi
    if ! "$mounted" || umount -R "$root"; then
        rm -rf -- "$root"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

chmod 0755 "$root"
mount --bind "$root" "$root"
mounted=true
mkdir -p "$root"/{stock-system,system,vendor,apex,dev,proc}
mkdir -p "$root/sys/firmware/devicetree/base"
mount -o ro,noload /dev/disk/by-partlabel/system "$root/stock-system"
mount -o ro,noload /dev/disk/by-partlabel/vendor "$root/vendor"
system=$root/stock-system
if [[ -d $system/system/apex ]]; then
    system=$system/system
fi
mount --bind "$system" "$root/system"
mount --bind "$system/apex" "$root/apex"
mount -t tmpfs -o mode=0755,nosuid,noexec tmpfs "$root/dev"
mount -t proc -o ro,nosuid,nodev,noexec proc "$root/proc"
touch "$root/sys/firmware/devicetree/base/model"
mount -o bind,ro /sys/firmware/devicetree/base/model "$root/sys/firmware/devicetree/base/model"

for name in null zero random urandom vcu; do
    read -r major minor < <(stat -c '%t %T' "/dev/$name")
    mknod -m 600 "$root/dev/$name" c "$((16#$major))" "$((16#$minor))"
    chown 1013:1013 "$root/dev/$name"
done

loader=/apex/com.android.runtime/bin/linker
daemon=/vendor/bin/vpud
test -x "$root$loader"
test -x "$root$daemon"
libraries=/vendor/lib:/system/lib:/apex/com.android.runtime/lib/bionic:/apex/com.android.vndk.current/lib
command=(env -i "LD_LIBRARY_PATH=$libraries"
    chroot --userspec=1013:1013 --groups=1000,1013,1026
    "$root" "$loader" "$daemon" -f)
if [[ -n ${VCU_TRACE:-} ]]; then
    command=(strace -f -o "$VCU_TRACE" "${command[@]}")
fi

timeout --kill-after=2s 12s "${command[@]}" &
runner=$!
for ((tries = 0; tries < 60; tries++)); do
    supported_formats=$(<"$formats")
    status=$(<"$firmware")
    case $supported_formats in
        failed|empty)
            echo "Stock vpud initialized but did not return decoder formats" >&2
            exit 1
            ;;
        waiting|pending) ;;
        *)
            if [[ $status == 'ready '* ]]; then
                printf '%s\n%s\n' "$status" "$supported_formats"
                if [[ ${VCU_TEST_DECODERS:-0} == 1 ]]; then
                    result=0
                    for codec in H264 H265; do
                        if printf '%s\n' "$codec" > /sys/class/misc/vcu/test_decoder; then
                            printf '%s decoder instance opened and closed\n' "$codec"
                        else
                            printf '%s decoder instance check failed\n' "$codec" >&2
                            result=1
                        fi
                    done
                    exit "$result"
                fi
                exit 0
            fi
            ;;
    esac
    if [[ $status == 'ready '* ]]; then
        ready=$status
    fi
    kill -0 "$runner" 2>/dev/null || break
    sleep 0.2
done

if [[ -n $ready ]]; then
    echo "Stock vpud initialized but the decoder format query timed out" >&2
else
    echo "Stock vpud did not complete the VCU startup handshake" >&2
fi
exit 1
