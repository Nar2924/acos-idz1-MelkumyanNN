#!/bin/sh
# Одинаковая конфигурация без подписчика и с одним независимым наблюдателем.
set -eu
. ./tests/env.sh
cleanup() {
    for pid in ${server:-} ${worker1:-} ${worker2:-} ${watcher:-}; do
        kill "$pid" 2>/dev/null || true
    done
    rm -rf "$tmp"
}
trap cleanup EXIT
for mode in separate observer; do
    sed '9s/.*/1.5/' "$root/tests/demo.in" > config
    "$root/garden_app" "$host" "$port" --gardeners 2 --local-output < config > garden &
    server=$!
    await_line garden 'UDP '
    if [ "$mode" = observer ]; then
        "$root/monitor_app" "$host" "$port" > watch & watcher=$!
        await_line watch SNAPSHOT_END
    fi
    "$root/gardener_app" "$host" "$port" 1 20 > first & worker1=$!
    "$root/gardener_app" "$host" "$port" 2 20 > second & worker2=$!
    await_line garden '^END '
    for pid in "$server" "$worker1" "$worker2" ${watcher:-}; do wait "$pid"; done
    server= worker1= worker2= watcher=
    grep -q 'STATE flower=' garden
    if grep -Eq 'WATER_START|GARDENER_JOIN|STATUS' garden; then exit 1; fi
    grep -q '^DONE ' first
    grep -q '^DONE ' second
    if [ "$mode" = observer ]; then
        grep -q 'WATER_DONE gardener=1' watch
        grep -q 'WATER_DONE gardener=2' watch
        grep -E '^SNAPSHOT |WATER_DONE|STATUS|^END ' watch
    else
        grep 'STATE flower=' garden | head -2
        grep -E '^SELECT|^WATERING|^DONE' first
    fi
    echo "OK: $mode"
done
