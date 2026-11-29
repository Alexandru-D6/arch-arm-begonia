#!/bin/bash
# Check the stock begonia VCU transport with the same launcher used by LIVI.
set -euo pipefail
script_dir=$(cd -- "$(dirname -- "$0")" && pwd)
exec bash "$script_dir/../rootfs/livi/begonia-vpud.sh" "$@"
