set -eu

tool=$1
root=$(mktemp -d ./build/integration.XXXXXX)
pid=
trap 'if test -n "$pid"; then kill -TERM "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true; fi; rm -rf -- "$root"' EXIT HUP INT TERM
mkdir "$root/local" "$root/skip" "$root/interrupted" "$root/runtime"
export XDG_RUNTIME_DIR="$root/runtime"
export WAYLAND_DISPLAY=absent-test-socket
unset WAYLAND_SOCKET XDG_SESSION_TYPE

"$tool" doctor > "$root/doctor.json"
grep -q '"status":"\{0,1\}TEMPORARILY_UNAVAILABLE"\|"TEMPORARILY_UNAVAILABLE"\|"DEPENDENCY_MISSING"' "$root/doctor.json"
grep -q '"architecture"' "$root/doctor.json"

archive=$("$tool" baseline --duration 1 --interval 100 --repeat 2 --warmup 0 --cooldown 1 \
    --output "$root/local")
"$tool" validate "$archive"
project=${archive%.tar.gz}
test -f "$project/checksums.sha256"
cp -R "$project" "$root/reexport"
reexport=$("$tool" export "$root/reexport")
"$tool" validate "$reexport"
first=$project/scenarios/baseline/run_001
second=$project/scenarios/baseline/run_002
for run in "$first" "$second"; do
    test "$(wc -l < "$run/samples.csv")" -eq 11
    grep -Eq '"worker_reaped"[[:space:]]*:[[:space:]]*true' "$run/memory_lifecycle.json"
    grep -Eq '"actual_cooldown_ns"[[:space:]]*:[[:space:]]*[1-9][0-9]{9,}' "$run/memory_lifecycle.json"
    grep -Eq '"result"[[:space:]]*:[[:space:]]*"completed"' "$run/scenario_metadata.json"
    awk -F, 'NR > 1 { if ($24 == "" || $24 != 0) exit 1 }' "$run/samples.csv"
done
test "$(grep 'scenario_worker_pid' "$first/scenario_metadata.json")" != \
     "$(grep 'scenario_worker_pid' "$second/scenario_metadata.json")"
gzip -dc "$archive" | head -c 1024 | gzip > "$root/bad.tar.gz"
if "$tool" validate "$root/bad.tar.gz" >/dev/null 2>&1; then exit 1; fi

if "$tool" run --scenario video --duration 1 --repeat 1 --warmup 0 --cooldown 0 \
    --output "$root/skip" > "$root/skipped"; then exit 1; fi
skip=$(cat "$root/skipped")
"$tool" validate "$skip"
grep -q '"NOT_TESTED"' "${skip%.tar.gz}/scenarios/video/run_001/scenario_metadata.json"
if "$tool" baseline --duration 100 --interval 1 --repeat 1 --warmup 0 --cooldown 0 \
    --max-output-mib 65536 --memory-mib 384 --output "$root/skip" > "$root/capped"; then exit 1; fi
capped=$(cat "$root/capped")
grep -q 'лимит экспорта\|лимит памяти' "${capped%.tar.gz}/scenarios/baseline/run_001/scenario_metadata.json"
"$tool" validate "$capped"

"$tool" baseline --duration 3 --interval 100 --repeat 1 --warmup 0 --cooldown 0 \
    --output "$root/interrupted" > "$root/partial" &
pid=$!
found=no
for i in $(seq 1 100); do
    if find "$root/interrupted" -type d -name run_001 | grep -q run_001; then
        found=yes
        break
    fi
    sleep 0.1
done
test "$found" = yes
sleep 0.4
kill -TERM "$pid"
result=0
wait "$pid" || result=$?
pid=
test "$result" -eq 143
partial=$(cat "$root/partial")
"$tool" validate "$partial"
grep -q '"interrupted"' "${partial%.tar.gz}/scenarios/baseline/run_001/scenario_metadata.json"
grep -Eq '"worker_reaped"[[:space:]]*:[[:space:]]*true' \
    "${partial%.tar.gz}/scenarios/baseline/run_001/memory_lifecycle.json"
echo 'Интеграционные проверки пройдены'

resumed=$("$tool" resume "${partial%.tar.gz}")
test "$resumed" != "$partial"
"$tool" validate "$resumed"
test -f "${partial%.tar.gz}/scenarios/baseline/run_001.attempt-001/scenario_metadata.json"
grep -q '"completed"' "${partial%.tar.gz}/scenarios/baseline/run_001/checkpoint.json"
"$tool" validate "$partial"

mkdir "$root/thermal"
if "$tool" baseline --duration 1 --interval 100 --repeat 2 --warmup 1 --cooldown 0 \
    --max-temp-c 1 --output "$root/thermal" > "$root/thermal-archive"; then
    # В охлаждённой или виртуальной среде доступные датчики могут быть ниже порога.
    true
fi
thermal=$(cat "$root/thermal-archive")
"$tool" validate "$thermal"
if grep -q '"thermal_stop":true' "${thermal%.tar.gz}/summary.json"; then
    test ! -d "${thermal%.tar.gz}/scenarios/baseline/run_002"
    grep -q '"measurement_start_ns":null' "${thermal%.tar.gz}/scenarios/baseline/run_001/scenario_metadata.json"
fi

awk -F, 'NR==1 { width=NF } NF != width { exit 1 }' "$first/samples.csv"
awk -F, 'NR>1 && $12!="" && ($12<$4 || $13<$12) { exit 1 }' "$first/metrics.csv"
echo 'Контрольные точки, защита по температуре и границы времени проверены'
