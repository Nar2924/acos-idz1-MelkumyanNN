#!/bin/sh
# Изолированная сеть Docker. Нужен локальный Linux-образ с make, gcc и tar.
set -eu
image=${IMAGE:-asm-course}
net=$(docker network create --internal "idz5-$$")
nodes=""
cleanup() {
    for node in $nodes; do docker rm -f "$node" >/dev/null; done
    docker network rm "$net" >/dev/null
}
trap cleanup EXIT
for role in server left right; do
    id=$(docker run --pull never --rm -d --network "$net" -w /tmp --entrypoint sleep "$image" 120)
    nodes="$nodes $id"
    case "$role" in
        server) server=$id ;;
        left) left=$id ;;
        right) right=$id ;;
    esac
done
COPYFILE_DISABLE=1 tar --no-xattrs -cf - common garden gardener monitor Makefile tests/demo.in |
    docker exec -i "$server" sh -ec 'tar xf - && make -s'
for node in "$left" "$right"; do
    docker exec "$server" tar cf - monitor_app gardener_app | docker exec -i "$node" tar xf -
done
ip=$(docker inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' "$server")
wait_for() {
    docker exec "$1" sh -ec '
        for i in $(seq 1 160); do
            if grep -q "$2" "$1"; then exit 0; fi
            sleep 0.05
        done
        cat "$1"; exit 1' sh "$2" "$3"
}
docker exec -d "$server" sh -c 'sed "9s/.*/5/" tests/demo.in | ./garden_app 0.0.0.0 5050 --gardeners 2 --seed 13 > server'
wait_for "$server" server 'UDP '
for node in "$left" "$right"; do
    docker exec -d "$node" sh -c 'echo $$ > pid; exec ./monitor_app "$1" 5050 > observer' sh "$ip"
    wait_for "$node" observer SNAPSHOT_END
done
docker exec -d "$left" sh -c './gardener_app "$1" 5050 1 10 > worker' sh "$ip"
docker exec -d "$right" sh -c './gardener_app "$1" 5050 2 10 > worker' sh "$ip"
wait_for "$right" observer WATER_START
docker exec "$right" sh -c 'kill -TERM "$(cat pid)"'
wait_for "$left" observer MONITOR_LEFT
docker exec -d "$right" sh -c './monitor_app "$1" 5050 > observer' sh "$ip"
wait_for "$right" observer 'SNAPSHOT phase=running'
wait_for "$server" server '^END '
end=$(docker exec "$server" grep '^END ' server)
for node in "$left" "$right"; do
    for log in observer worker; do
        wait_for "$node" "$log" '^END '
        test "$(docker exec "$node" grep '^END ' "$log")" = "$end"
    done
done
docker exec "$server" grep 'MONITOR_' server
docker exec "$right" grep -E '^SNAPSHOT |WATER_DONE|^END ' observer
echo 'OK: three Linux nodes, independent observers, reconnect, four matching summaries'
