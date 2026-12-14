# Общие настройки и ограниченное ожидание событий.
root=$PWD
tmp=$(mktemp -d)
cd "$tmp"
port=$((20000 + $$ % 30000))
host=127.0.0.1
await_line() {
    i=0
    until grep -q "$2" "$1"; do
        i=$((i+1))
        if [ "$i" -gt 100 ]; then cat "$1"; exit 1; fi
        sleep 0.05
    done
}
