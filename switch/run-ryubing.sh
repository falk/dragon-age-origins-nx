#!/bin/bash
# run-ryubing.sh <nro> <log> [marker-regex] [ceiling-seconds]: runs an NRO under Ryubing
# through kisak-switch-v2's run-ryubing-until.sh and stops when the marker appears in
# the log (the guest's svcOutputDebugString lines land there). Prints the runner's exit
# status only; read the log with rg. Override any path below through the environment.
set -u
: "${RYUBING_UNTIL:=$HOME/Projects/kisak-switch-v2/scripts/platform/switch/run-ryubing-until.sh}"
: "${RYUBING_CLI:=$HOME/Experiments/kisak-ops/ryubing/publish/Ryujinx}"
: "${RYUJINX_CONFIG_DIR:=$HOME/.config/ryubing-multipass}" # a profile with keys and firmware
export RYUBING_CLI RYUJINX_CONFIG_DIR
# The NVIDIA GPU, as chaostheory-nx's ryubing.sh does.
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/nvidia_icd.json
export __NV_PRIME_RENDER_OFFLOAD=1 __VK_LAYER_NV_optimus=NVIDIA_only
[ $# -ge 2 ] || { sed -n 2,5p "$0"; exit 2; }
"$RYUBING_UNTIL" "$1" "$2" "${3:-Clean exit}" "${4:-60}" > /dev/null 2>&1
status=$?
echo "ryubing: exit $status (0 = marker seen), log $2"
exit $status
