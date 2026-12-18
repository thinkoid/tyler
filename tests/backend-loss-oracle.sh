#!/bin/sh
#
# Destroy a nested compositor's primary backend during event dispatch.
# Usage: ./tests/backend-loss-oracle.sh ./build/tyler

###### Functions

cleanup() {
    for pid in "$child" "$parent"; do
        [ -n "$pid" ] || continue
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    done
    rm -rf "$runtime"
}

fail() {
    echo "oracle: $*" >&2
    for log in "$runtime"/*.log; do
        tail -n 15 "$log" >&2
    done
    exit 1
}

wait_ready() {
    waited=0
    while ! grep -aq 'running on wayland-' "$2" 2>/dev/null; do
        kill -0 "$1" 2>/dev/null || fail "$2 exited during startup"
        waited=$((waited + 1))
        [ "$waited" -lt 200 ] || fail "$2 timed out during startup"
        sleep 0.1
    done
}

###### Main body

tyler=$1
parent=
child=
ulimit -c 0 || exit 1
runtime=$(mktemp -d) || exit 1
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
export XDG_RUNTIME_DIR="$runtime" WLR_RENDERER_ALLOW_SOFTWARE=1
unset WAYLAND_SOCKET WLR_BACKENDS

WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 \
    "$tyler" >"$runtime/parent.log" 2>&1 &
parent=$!
wait_ready "$parent" "$runtime/parent.log"
socket=$(sed -n 's/.*running on \(wayland-[0-9]*\).*/\1/p' "$runtime/parent.log")
[ -S "$runtime/$socket" ] || fail "missing parent socket"

# Let wlroots select Wayland. With WLR_BACKENDS=wayland the backend
# can disappear without taking down the multi-backend Tyler listens to.
WAYLAND_DISPLAY="$socket" WLR_WL_OUTPUTS=2 \
    "$tyler" >"$runtime/child.log" 2>&1 &
child=$!
wait_ready "$child" "$runtime/child.log"
[ "$(grep -ac 'screen WL-' "$runtime/child.log")" -eq 2 ] ||
    fail "expected two nested outputs"

kill -TERM "$parent" || fail "could not stop parent"
wait "$parent"
result=$?
parent=
[ "$result" -eq 0 ] || fail "parent exited $result"

waited=0
while kill -0 "$child" 2>/dev/null; do
    waited=$((waited + 1))
    [ "$waited" -lt 100 ] || fail "child survived backend loss"
    sleep 0.1
done
wait "$child"
result=$?
child=
[ "$result" -eq 0 ] || fail "child exited $result on backend loss"
grep -aq 'backend destroyed' "$runtime/child.log" || fail "no backend loss reported"
