#!/bin/sh
#
# The colors oracle: the bar must take its background from
# ~/.config/tyler/colors at startup, must ignore a rewrite of the file
# until SIGUSR1, must then repaint in the new color and restart the
# status feeder, and the compositor must still quit clean.
#
# Headless, one output, HOME in a scratch directory with the file in
# place before the start. The bar is read back through TYLER_BAR_DUMP:
# with no client and no status line the bottom-right pixel is the title
# field's normal background. The feeder is a stub first on PATH under
# config.h's name: it logs its PID at each start and prints nothing, so
# no status line redraws the bar behind the oracle's back.
#
#       colors-oracle.sh TYLER
set -eu

tyler=$1

runtime=$(mktemp -d)
trap 'rm -rf "$runtime"' EXIT

mkdir -p "$runtime/home/.config/tyler" "$runtime/bars" "$runtime/bin"

starts=$runtime/feeder-starts
printf '#!/bin/sh\necho $$ >> "%s"\nexec sleep 60\n' "$starts" \
        > "$runtime/bin/tyler-status"
chmod +x "$runtime/bin/tyler-status"

colors=$runtime/home/.config/tyler/colors
dump=$runtime/bars/bar-HEADLESS-1.ppm

# the compiled normal_bg is #222222; both of these differ from it
cat > "$colors" <<EOF
# the oracle's palette

normal_bg #102030
EOF

HOME="$runtime/home" \
PATH="$runtime/bin:$PATH" \
TYLER_BAR_DUMP="$runtime/bars" \
XDG_RUNTIME_DIR="$runtime" \
WLR_BACKENDS=headless \
WLR_RENDERER_ALLOW_SOFTWARE=1 \
WLR_HEADLESS_OUTPUTS=1 \
        "$tyler" > "$runtime/log" 2>&1 &
pid=$!

# the stub feeders are setsid'd away from us: kill them by logged PID
fail() {
        echo "oracle: $1" >&2
        echo "--- tyler" >&2
        sed 's/^/  /' "$runtime/log" >&2
        kill -KILL "$pid" 2>/dev/null || true
        for f in $(cat "$starts" 2>/dev/null); do
                kill -KILL "$f" 2>/dev/null || true
        done
        exit 1
}

# The dump's bottom-right pixel as rrggbb, or nothing while the file is
# missing or still being written: its size must match its header.
pixel() {
        [ -s "$dump" ] || return 0

        dims=$(head -n 2 "$dump" | tail -n 1)
        case $dims in
        *' '*) ;;
        *) return 0 ;;
        esac

        size=$((3 + ${#dims} + 1 + 4 + ${dims% *} * ${dims#* } * 3))
        [ "$(wc -c < "$dump")" -eq "$size" ] || return 0

        tail -c 3 "$dump" | od -An -tx1 | tr -d ' \n'
}

# Wait up to 10s for a complete dump in the given color; say what was
# seen last if none comes.
await() {
        waited=0
        seen=
        while [ "$seen" != "$1" ]; do
                kill -0 "$pid" 2>/dev/null || fail "tyler died waiting for #$1"
                waited=$((waited + 1))
                [ "$waited" -gt 100 ] &&
                        fail "$2: no bar in #$1 within 10s (last: ${seen:-no dump})"
                sleep 0.1
                seen=$(pixel)
        done
}

# wait for the socket (see teardown-oracle.sh for why not a fixed sleep)
waited=0
while ! grep -aq 'running on wayland-' "$runtime/log" 2>/dev/null; do
        kill -0 "$pid" 2>/dev/null || fail "tyler died before it came up"
        waited=$((waited + 1))
        [ "$waited" -gt 200 ] && fail "tyler never came up within 20s"
        sleep 0.1
done

# gate 1: the file's color from the first bar on
await 102030 "startup"

# gate 2a: the rewrite alone changes nothing
printf 'normal_bg #405060\n' > "$colors"
sleep 0.5
seen=$(pixel)
[ "$seen" = 102030 ] || fail "the rewrite alone redrew the bar in #$seen"

# Gate 2b: SIGUSR1 to our own child repaints. The old dump goes first,
# so only a redraw after the signal can satisfy the wait.
rm -f "$dump"
kill -USR1 "$pid"
await 405060 "reload"

# Gate 2c: the reload restarted the feeder. The first one must be gone
# (reaped, so kill -0 fails), and a second must have started.
[ -s "$starts" ] || fail "the stub feeder never started"
first=$(sed -n 1p "$starts")
waited=0
while kill -0 "$first" 2>/dev/null; do
        waited=$((waited + 1))
        [ "$waited" -gt 50 ] && fail "the first feeder ($first) outlived the reload"
        sleep 0.1
done

waited=0
while [ "$(wc -l < "$starts")" -lt 2 ]; do
        waited=$((waited + 1))
        [ "$waited" -gt 50 ] && fail "no second feeder within 5s of the reload"
        sleep 0.1
done
[ "$(wc -l < "$starts")" -eq 2 ] || fail "$(wc -l < "$starts") feeder starts, wanted 2"

# gate 3: a clean quit, which also takes the new feeder down
kill -TERM "$pid"
rc=0
wait "$pid" || rc=$?
[ "$rc" -eq 0 ] || fail "quit exited $rc, wanted 0"
