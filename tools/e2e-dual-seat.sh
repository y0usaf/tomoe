#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)

if [[ ${1:-} == --inside ]]; then
	exec python3 "$ROOT/tools/e2e-dual-seat.py" "$TOMOE_BIN" "$CLIENT_BIN"
fi

cc=${CC:-cc}
tomoe_bin=${TOMOE_BIN:-$root/build/tomoe}
if [[ ! -x $tomoe_bin ]]; then
	printf 'e2e-dual-seat: tomoe binary is not executable: %s\n' "$tomoe_bin" >&2
	exit 1
fi

if [[ -n ${TOMOE_ISOLATED:-} && -n ${XDG_RUNTIME_DIR:-} ]]; then
	isolated=1
	work=$(mktemp -d "$XDG_RUNTIME_DIR/e2e-dual-seat.XXXXXX")
else
	isolated=0
	work=$(mktemp -d "${TMPDIR:-/tmp}/tomoe-e2e-dual.XXXXXX")
fi
trap 'rm -rf "$work"' EXIT

client_bin=$work/e2e-dual-seat-client
"$cc" -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-unused-parameter \
	-Wno-missing-field-initializers \
	-I"$root/lib/wayland/scanner" -I"$root/lib/wayland/include" -I"$root/build" \
	-c "$root/tools/e2e-dual-seat-client.c" -o "$work/e2e-dual-seat-client.o"
"$cc" "$work/e2e-dual-seat-client.o" \
	"$root/build/obj/xdg-shell-protocol.o" \
	"$root/build/obj/wlr-virtual-pointer-unstable-v1-protocol.o" \
	"$root/build/obj/wayland-protocol.o" \
	"$root/build/obj/lib/wayland/wire.o" \
	"$root/build/obj/lib/wayland/client.o" \
	-o "$client_bin"

if ((isolated == 0)); then
	tomoe_bin=$(realpath "$tomoe_bin")
	script=$(realpath "$0")
	set +e
	env -u DISPLAY -u WAYLAND_DISPLAY -u WAYLAND_SOCKET -u TOMOE_SOCKET \
		"$root/tools/isolate" "$work" \
		env TOMOE_BIN="$tomoe_bin" CLIENT_BIN="$client_bin" ROOT="$root" \
		"$script" --inside
	rc=$?
	set -e
	exit "$rc"
fi

exec python3 "$root/tools/e2e-dual-seat.py" "$tomoe_bin" "$client_bin"
