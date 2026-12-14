#!/bin/sh
set -eu
. ./tests/env.sh
cleanup() {
    for pid in ${server:-} ${first:-} ${second:-} ${one:-} ${two:-} ${new:-} ${third:-}; do
        kill "$pid" 2>/dev/null || true
    done
    rm -rf "$tmp"
}
trap cleanup EXIT
"$root/garden_app" "$host" "$port" --gardeners 2 --seed 13 < "$root/tests/demo.in" > server &
server=$!
await_line server 'UDP '
"$root/monitor_app" "$host" "$port" > first & first=$!
"$root/monitor_app" "$host" "$port" > second & second=$!
await_line first SNAPSHOT_END
await_line second SNAPSHOT_END
"$root/gardener_app" "$host" "$port" 1 10 > one & one=$!
"$root/gardener_app" "$host" "$port" 2 10 > two & two=$!
await_line server "WATER_START gardener=1"
await_line server "WATER_START gardener=2"
await_line second WATER_START
kill -TERM "$second"
wait "$second"
second=
await_line server MONITOR_LEFT
kill -TERM "$one"
wait "$one"
one=
await_line server 'GARDENER_LEFT id=1'
"$root/gardener_app" "$host" "$port" 1 20 > new & new=$!
"$root/monitor_app" "$host" "$port" > third & third=$!
await_line first '^END '
for pid in "$server" "$first" "$two" "$new" "$third"; do wait "$pid"; done
server= first= two= new= third=
grep 'SNAPSHOT phase=running' third
# С момента входа нового наблюдателя их потоки должны совпадать построчно.
sed '1,/^SNAPSHOT_END$/d' third > suffix
tail -n "$(wc -l < suffix)" first | cmp - suffix
grep -q 'FLOWER .*gardener=2 ' third
grep -q 'STATUS .*gardeners=2' third
grep -q '^DONE ' new
grep -q '^DONE ' two
grep 'WATER_CANCEL gardener=1' first
grep 'GARDENER_JOIN id=1 speed=20' first
grep -q WATER_DONE third
grep '^END reason=duration' simulation.log > expected
for file in first third two new; do
    grep '^END ' "$file" | cmp - expected
done
cat expected
echo "OK: observers, reconnect, shutdown"
