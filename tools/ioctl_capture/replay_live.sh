#!/bin/sh
# Replays the recorded stock workloads against the loaded nvidia_rs and diffs the ioctl
# transcript with a stock golden.
#
#   sh tools/ioctl_capture/replay_live.sh                       # the AD107 golden, current card
#   sh tools/ioctl_capture/replay_live.sh --golden captures/golden/stock-620.85.02.json
#   sh tools/ioctl_capture/replay_live.sh --update              # accept the current divergences
#
# Each golden keeps its own baseline directory (captures/baseline/<golden-stem>/), so a baseline
# written against one card's transcript is never read as another card's accepted divergences.
#
# Needs nvidia_rs loaded and healthy (tools/dev_health.sh). It only opens the driver's nodes
# like any CUDA program; it never swaps drivers.
set -u
cd "$(dirname "$0")/../.." || exit 2
UPDATE=
GOLDEN=captures/golden/stock-620.73.04.json
while [ "$#" -gt 0 ]; do
    case "$1" in
        --golden)
            [ "$#" -ge 2 ] || { echo "--golden needs a golden file" >&2; exit 2; }
            GOLDEN=$2
            shift 2
            ;;
        --update)
            UPDATE=--update-baseline
            shift
            ;;
        *)
            echo "usage: $0 [--golden GOLDEN.json] [--update]" >&2
            exit 2
            ;;
    esac
done
[ -f "$GOLDEN" ] || { echo "missing golden capture: $GOLDEN" >&2; exit 2; }
stem=${GOLDEN##*/}
stem=${stem%.json}
BASE=captures/baseline/$stem
[ ! -f tools/dev_health.sh ] || sh tools/dev_health.sh pre >/dev/null 2>&1 || { echo "dev_health pre failed; not replaying"; exit 1; }
[ -d /sys/module/nvidia_rs ] || { echo "nvidia_rs is not loaded"; exit 1; }
mkdir -p captures/ours "$BASE"
rc=0
for w in nvidia-smi-L:"nvidia-smi -L" nvidia-smi:"nvidia-smi" cuda-basic:"python3 tools/ioctl_capture/cuda_basic.py" probe-smi-q:"nvidia-smi -q"; do
    name=${w%%:*}
    cmd=${w#*:}
    # Allow baselined failing workloads to be judged solely by replay_diff.py while
    # skipping diff/baseline updates if capture_stock.sh fails or records zero ioctls,
    # and stopping the loop immediately on timeout (exit 124).
    # shellcheck disable=SC2086
    CAPTURE_SUDO=sudo NV_CAPTURE_ALLOW_WORKLOAD_FAIL=1 sh tools/ioctl_capture/capture_stock.sh run "ours/$name" -- $cmd >/dev/null
    cap_rc=$?
    if [ "$cap_rc" -eq 124 ]; then
        echo "capture timed out on $name (exit=124); stopping replay loop" >&2
        exit 124
    fi
    if [ "$cap_rc" -ne 0 ]; then
        rc=1
        continue
    fi
    if [ ! -s "captures/ours/$name.jsonl" ]; then
        echo "empty capture for $name despite exit=0; refusing to diff or update baseline" >&2
        rc=1
        continue
    fi
    python3 tools/ioctl_capture/replay_diff.py diff "$GOLDEN" "$name" \
        "captures/ours/$name.jsonl" --baseline "$BASE/$name.json" $UPDATE || rc=1
done
exit $rc
