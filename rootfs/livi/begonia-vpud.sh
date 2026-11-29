#!/bin/bash
# Run the stock begonia vpud inside an isolated Android runtime.
set -euo pipefail

if [[ ${1:-} != --private-mounts ]]; then
    exec unshare --mount --propagation private --pid --fork --kill-child \
        -- bash "$0" --private-mounts "$@"
fi
shift

serve=false
if [[ ${1:-} == --serve ]]; then
    serve=true
    shift
    if (($#)); then
        echo 'Usage: begonia-vpud.sh --serve' >&2
        exit 2
    fi
    [[ -c /dev/vcu ]] || modprobe begonia-vcu
    [[ -c /dev/ion ]] || modprobe begonia-ion
fi

firmware=/sys/class/misc/vcu/firmware
formats=/sys/class/misc/vcu/formats
decoder_test=/sys/class/misc/vcu/test_decoder
ion_stats=/sys/class/misc/ion/buffer_stats
h264_cycles=${VCU_H264_CYCLES:-0}
if [[ ! $h264_cycles =~ ^(0|[1-9][0-9]?|100)$ ]]; then
    echo "VCU_H264_CYCLES must be an integer from 0 to 100" >&2
    exit 2
fi
if [[ ! -c /dev/vcu || ! -r "$firmware" || ! -r "$formats" ]]; then
    echo "Load begonia-vcu before testing vpud" >&2
    exit 1
fi
if [[ $(<"$firmware") != waiting ]]; then
    echo "The VCU transport is already initialized" >&2
    exit 1
fi

devices=(null zero random urandom vcu)
if [[ -c /dev/ion ]]; then
    devices+=(ion)
fi
if ((h264_cycles > 0)) && [[ ! -r "$ion_stats" || ! -c /dev/ion ]]; then
    echo "Load begonia-ion before testing H.264 DMA buffer lifetime" >&2
    exit 1
fi

check_h264_cycles() {
    local live bytes allocations queries previous_allocations previous_queries cycle poll

    read -r live bytes previous_allocations previous_queries < "$ion_stats"
    if ((live != 0 || bytes != 0)); then
        echo "ION allocator is already in use" >&2
        return 1
    fi

    for ((cycle = 1; cycle <= h264_cycles; cycle++)); do
        if ! printf 'H264\n' > "$decoder_test"; then
            echo "H.264 init/deinit failed on cycle $cycle" >&2
            return 1
        fi
        # The final DMA-buf fput can be deferred when vpud closes an fd.
        for ((poll = 0; poll < 40; poll++)); do
            read -r live bytes allocations queries < "$ion_stats"
            if ((live == 0 && bytes == 0)); then
                break
            fi
            sleep 0.05
        done
        if ((live != 0 || bytes != 0)); then
            echo "H.264 cycle $cycle left $live buffers and $bytes bytes live" >&2
            return 1
        fi
        if ((allocations <= previous_allocations || queries <= previous_queries)); then
            echo "H.264 cycle $cycle did not allocate a DMA buffer and retrieve an IOVA" >&2
            return 1
        fi
        printf 'H.264 cycle %d/%d released all DMA buffers (%d allocations, %d IOVA queries)\n' \
            "$cycle" "$h264_cycles" "$((allocations - previous_allocations))" \
            "$((queries - previous_queries))"
        previous_allocations=$allocations
        previous_queries=$queries
    done
}

root=$(mktemp -d /run/begonia-vcu.XXXXXX)
runner=
ready=
mounted=false
video_loaded=false
term_status=143
if "$serve"; then
    term_status=0
fi
cleanup() {
    if [[ -n $runner ]]; then
        kill "$runner" 2>/dev/null || true
        wait "$runner" || true
    fi
    if "$video_loaded"; then
        rmmod begonia_video || true
    fi
    if ! "$mounted" || umount -R --lazy "$root"; then
        rm -rf -- "$root"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit "$term_status"' TERM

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

for name in "${devices[@]}"; do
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

daemon_timeout=$((12 + 8 * h264_cycles))
if (($#)); then
    daemon_timeout=$((daemon_timeout + 25))
fi
if "$serve"; then
    daemon_timeout=0
fi
timeout --kill-after=2s "${daemon_timeout}s" "${command[@]}" &
runner=$!

serve_decoder() {
    local name device=

    if [[ $'\n'$supported_formats != *$'\n'H264\ * ]]; then
        echo 'The stock VCU does not advertise H.264' >&2
        return 1
    fi
    if [[ ! -d /sys/module/begonia_video ]]; then
        modprobe begonia-video
        video_loaded=true
    fi
    for name in /sys/class/video4linux/video*/name; do
        if [[ -r $name && $(<"$name") == begonia-vdec ]]; then
            device=${name%/name}
            break
        fi
    done
    if [[ -z $device ]]; then
        echo 'The begonia V4L2 decoder did not register' >&2
        return 1
    fi
    device=/dev/${device##*/}
    udevadm wait --timeout=5 "$device"
    systemd-notify --ready --status="Stock VCU ready on $device"
    wait "$runner"
}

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
                if "$serve"; then
                    serve_decoder
                    exit
                fi
                if ((h264_cycles > 0)); then
                    check_h264_cycles
                fi
                if (($#)); then
                    "$@"
                fi
                if [[ ${VCU_TEST_DECODERS:-0} == 1 ]]; then
                    result=0
                    for codec in H264 H265; do
                        if printf '%s\n' "$codec" > "$decoder_test"; then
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
