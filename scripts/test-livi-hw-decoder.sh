#!/bin/bash
# Decode an Annex B stream with a V4L2 decoder in LIVI's bundled GStreamer.
set -euo pipefail
bundle=$(realpath "${1:?Usage: test-livi-hw-decoder.sh GSTREAMER_DIRECTORY h264|h265 ANNEX_B_FILE [EXPECTED_I420]}")
codec=${2:?Expected h264 or h265}
stream=$(realpath "${3:?Expected an Annex B elementary stream}")
reference=
if [[ -n ${4:-} ]]; then
    reference=$(realpath "$4")
    test -s "$reference"
fi
case "$codec" in
    h264|h265) ;;
    *) echo "Expected h264 or h265" >&2; exit 2 ;;
esac
test -s "$stream"
test -x "$bundle/bin/gst-inspect-1.0"
test -x "$bundle/bin/gst-launch-1.0"
test -x "$bundle/libexec/gstreamer-1.0/gst-plugin-scanner"

scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
export LD_LIBRARY_PATH="$bundle/lib"
export GST_PLUGIN_SYSTEM_PATH_1_0="$bundle/lib/gstreamer-1.0"
export GST_PLUGIN_PATH_1_0=
export GST_PLUGIN_SCANNER_1_0="$bundle/libexec/gstreamer-1.0/gst-plugin-scanner"
export GST_REGISTRY_1_0="$scratch/registry.bin"

sink=(identity name=decoded silent=false '!' fakesink sync=false)
if [[ -n $reference ]]; then
    sink=(videoconvert '!' video/x-raw,format=I420 '!'
        filesink "location=$scratch/decoded.i420" sync=false)
fi

# These are the Linux V4L2 factories tried by LIVI.
detected=false
for decoder in "v4l2sl${codec}dec" "v4l2${codec}dec"; do
    if ! "$bundle/bin/gst-inspect-1.0" "$decoder" >/dev/null; then
        continue
    fi
    detected=true
    if timeout 20s "$bundle/bin/gst-launch-1.0" -v \
        filesrc "location=$stream" '!' "${codec}parse" '!' "$decoder" '!' \
        "${sink[@]}" > "$scratch/pipeline.log" 2>&1; then
        if [[ -n $reference ]]; then
            if cmp -s "$reference" "$scratch/decoded.i420"; then
                printf '%s produced all expected %s frames\n' "$decoder" "$codec"
                exit 0
            fi
            printf '%s decoded output differs from %s\n' "$decoder" "$reference" >&2
        elif grep -F ':decoded: last-message = chain' "$scratch/pipeline.log" >/dev/null; then
            printf '%s produced decoded %s frames\n' "$decoder" "$codec"
            exit 0
        fi
    fi
    cat "$scratch/pipeline.log" >&2
done

if "$detected"; then
    echo "LIVI's V4L2 decoder produced no verified $codec frames" >&2
else
    echo "LIVI's GStreamer found no V4L2 $codec decoder" >&2
fi
exit 1
