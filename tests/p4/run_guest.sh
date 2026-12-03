#!/bin/sh
# Guest-side wrapper: stage the real /proc/driver/nvidia version nodes, dump nvdriver's
# telemetry surface, then run the sm_61 CUDA smoke test.
for f in /repo/target/p4/procdriver-files/*; do
    [ -e "$f" ] || continue
    cp -f "$f" /tmp/proc_driver/nvidia/ 2>/dev/null || true
done

echo "--- EVIDENCE: procdriver tree ---"
ls /tmp/proc_driver/nvidia/ 2>/dev/null
echo "--- EVIDENCE: per-gpu information ---"
cat "/tmp/proc_driver/nvidia/gpus/0000:01:00.0/information" 2>/dev/null || echo "(no information file)"
echo "--- EVIDENCE: /dev/nvidia* ---"
ls -l /dev/nvidia* 2>/dev/null | head -10
echo "--- EVIDENCE: hwmon (name=nvdriver) ---"
for h in /sys/class/hwmon/hwmon*; do
    n=$(cat "$h/name" 2>/dev/null)
    [ "$n" = "nvdriver" ] || continue
    echo "hwmon=$h name=$n temp=$(cat $h/temp1_input 2>/dev/null) power=$(cat $h/power1_average 2>/dev/null) gpc=$(cat $h/gpc_clock_mhz 2>/dev/null) mem=$(cat $h/mem_clock_mhz 2>/dev/null) util=$(cat $h/gpu_util_pct 2>/dev/null)"
done
echo "--- EVIDENCE: module params in use ---"
cat /sys/module/nvidia_rs/parameters/driver_version 2>/dev/null
echo "--- EVIDENCE: nvidia-smi ---"
/usr/bin/nvidia-smi --query-gpu=name,driver_version,memory.total --format=csv,noheader 2>&1 | head -4

echo "--- SMOKE ---"
/repo/target/p4/p4_smoke
RC=$?

echo "--- nvidia_rs dmesg ---"
dmesg | grep -iE "nvidia_rs|bringup|acr|pmu|xid" | tail -40
exit $RC
