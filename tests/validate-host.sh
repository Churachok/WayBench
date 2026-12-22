#!/bin/sh
# Только пассивные прогоны. Запускать в исследуемой сессии из каталога проекта.
set -eu
bench=${1:-./waybench}
out=${2:-build/validation-0.2/host}
mkdir -p "$out"
export LC_ALL=C

idle_snapshot() {
    for f in /sys/devices/system/cpu/cpu[0-9]*/cpuidle/state*/time; do
        test -r "$f" || continue
        printf '%s,%s\n' "$f" "$(cat "$f")"
    done
}

"$bench" doctor > "$out/doctor.json"
target=$(jq -r '.software.compositor.pid // empty' "$out/doctor.json")

# Эталонные утилиты работают только в этом прогоне.
{
    command -v free >/dev/null && free -b
    if test -n "$target"; then
        ps -p "$target" -o pid,nlwp,rss,vsz,time
        grep -E '^(Rss|Pss|Private_Clean|Private_Dirty):' "/proc/$target/smaps_rollup" || true
    fi
    if command -v sensors >/dev/null; then sensors -u; fi
    if command -v nvidia-smi >/dev/null; then
        nvidia-smi --query-gpu=pci.bus_id,utilization.gpu,memory.used,memory.total,temperature.gpu,power.draw \
            --format=csv,noheader,nounits || true
    fi
} > "$out/ref-before.txt"

"$bench" run --mode standard --duration 6 --interval 1000 --warmup 1 --cooldown 0 --repeat 1 \
    --output "$out" > "$out/reference.path" &
reference=$!
trap 'kill -TERM "$reference" 2>/dev/null || true' INT TERM
vmstat -w 1 8 > "$out/ref-vmstat.txt"
{
    free -b
    if test -n "$target"; then
        ps -p "$target" -o pid,nlwp,rss,vsz,time
        grep -E '^(Rss|Pss|Private_Clean|Private_Dirty):' "/proc/$target/smaps_rollup" || true
    fi
    if command -v sensors >/dev/null; then sensors -u; fi
    if command -v nvidia-smi >/dev/null; then
        nvidia-smi --query-gpu=pci.bus_id,utilization.gpu,memory.used,memory.total,temperature.gpu,power.draw \
            --format=csv,noheader,nounits || true
    fi
} > "$out/ref-after.txt"
wait "$reference"
trap - INT TERM
"$bench" validate "$(cat "$out/reference.path")"

# По два повтора, порядок меняется между блоками. В измерительном окне нет эталонных утилит.
for block in 1 2; do
    if test "$block" = 1; then order="light standard deep"; rates="1000 100"
    else order="deep standard light"; rates="100 1000"; fi
    for interval in $rates; do
        for mode in $order; do
            tag=$mode-$interval-$block
            idle_snapshot > "$out/$tag.idle-before"
            "$bench" run --mode "$mode" --duration 8 --interval "$interval" --warmup 1 --cooldown 1 \
                --repeat 1 --output "$out" > "$out/$tag.path"
            idle_snapshot > "$out/$tag.idle-after"
        done
    done
done
"$bench" calibrate --duration 5 --interval 1000 --warmup 0 --cooldown 0 --repeat 1 \
    --output "$out" > "$out/calibration.path"
