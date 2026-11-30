#!/usr/bin/env bash
# Hermes-KMS SDR-only output test.
#
# Intended for a disposable virtme-ng guest:
#
#   virtme-ng --run --cwd "$PWD" --exec \
#     "bash scripts/vm-sdr-only-test.sh"
#
# Needs no GPU and no compositor. With hdr_enable=1 every output advertises
# HDR; SET_OUTPUT's SDR_ONLY flag must take it away for that connect only.
# What this pins down:
#
#   1. An output held with --sdr-only publishes the 128-byte base EDID with no
#      extension, and modetest still sees the connector.
#   2. The same output held without the flag publishes the 256-byte EDID with
#      the CTA extension again: the flag does not stick past its connect.
#   3. The SDR EDID is the HDR EDID's base block, apart from the extension
#      count and checksum, so a compositor sees the same monitor identity.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
CTL="$REPO/tools/hermes-kmsctl/hermes-kmsctl"
TEST_TMP="$(mktemp -d /tmp/hermes-sdr.XXXXXX)"
FAIL=0
LOADED_BY_TEST=0
HOLDER=

cleanup()
{
	if [ -n "$HOLDER" ]; then
		kill "$HOLDER" 2>/dev/null || true
		wait "$HOLDER" 2>/dev/null || true
	fi
	if [ "$LOADED_BY_TEST" -eq 1 ]; then
		timeout -k 1s 5s rmmod hermes_kms 2>/dev/null || true
	fi
	rm -rf -- "$TEST_TMP"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

check()
{
	local what="$1" expected="$2" actual="$3"

	if [ "$actual" != "$expected" ]; then
		printf 'FAIL: %s expected %s, got %s\n' \
			"$what" "$expected" "${actual:-<empty>}" >&2
		FAIL=1
	else
		printf 'ok: %s = %s\n' "$what" "$actual"
	fi
}

# The Hermes card's connector directory, found by the bound driver rather than
# a fixed cardN index (same as vm-hdr-test.sh).
hermes_connector_dir()
{
	local card dir

	for card in /sys/class/drm/card[0-9]*; do
		case "${card##*/}" in
		*-*) continue ;;
		esac
		[ -e "$card/device/driver" ] || continue
		[ "$(basename "$(readlink -f "$card/device/driver")")" = hermes-kms ] ||
			continue
		for dir in "$card"-*; do
			[ -e "$dir/edid" ] || continue
			printf '%s\n' "$dir"
			return 0
		done
	done
	return 1
}

# Hold the output (extra arguments go before the command), probe it so its
# EDID blob exists, record the EDID, then let go.
hold_and_measure()
{
	local label="$1"
	shift

	"$CTL" "$@" hold 1920x1080@60 >"$TEST_TMP/$label-hold.log" 2>&1 &
	HOLDER=$!
	sleep 1
	if ! kill -0 "$HOLDER" 2>/dev/null; then
		printf 'FAIL: %s holder exited early:\n' "$label" >&2
		cat "$TEST_TMP/$label-hold.log" >&2
		HOLDER=
		FAIL=1
		return 1
	fi
	timeout -k 1s 20s modetest -M hermes-kms -c >"$TEST_TMP/$label-props.log" 2>&1 || true
	cp "$CONN/edid" "$TEST_TMP/$label.bin"
	check "$label: connector status while held" "connected" "$(cat "$CONN/status")"

	kill "$HOLDER"
	wait "$HOLDER" 2>/dev/null || true
	HOLDER=
	sleep 0.5
}

[ "$(id -u)" -eq 0 ] || {
	printf 'run as root (virtme-ng --exec runs as root by default)\n' >&2
	exit 1
}
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$CTL" ] || { printf 'hermes-kmsctl not built: run make tools\n' >&2; exit 1; }
command -v modetest >/dev/null || {
	printf 'modetest is required\n' >&2
	exit 1
}
[ ! -d /sys/module/hermes_kms ] || {
	printf 'hermes_kms is already loaded; use a disposable VM or unload it first\n' >&2
	exit 1
}

printf '=== kernel %s ===\n' "$(uname -r)"
insmod "$KO" initial_enabled=0 hotplug_events=0 outputs=1 hdr_enable=1
LOADED_BY_TEST=1
sleep 0.5

CONN="$(hermes_connector_dir)" || {
	printf 'FAIL: no Hermes connector found in /sys/class/drm\n' >&2
	exit 1
}
printf 'connector: %s\n' "$CONN"

check "uapi version" "15" \
	"$("$CTL" version 2>/dev/null | sed -n 's/^uapi_version=//p' | head -n1)"
check "SDR-only capability" "true" \
	"$("$CTL" caps 2>/dev/null | sed -n 's/^sdr_only_output=//p' | head -n1)"

printf '\n--- held with --sdr-only ---\n'
hold_and_measure sdr --sdr-only
check "sdr: published EDID size" "128" "$(stat -c%s "$TEST_TMP/sdr.bin")"
check "sdr: extension count byte" "0" \
	"$(od -An -tu1 -j126 -N1 "$TEST_TMP/sdr.bin" | tr -d ' ')"

printf '\n--- held without the flag ---\n'
hold_and_measure hdr
check "hdr: published EDID size" "256" "$(stat -c%s "$TEST_TMP/hdr.bin")"
check "hdr: extension count byte" "1" \
	"$(od -An -tu1 -j126 -N1 "$TEST_TMP/hdr.bin" | tr -d ' ')"

# The SDR EDID is the HDR one's base block with the extension dropped.
check "sdr base block equals hdr base block apart from count and checksum" "same" \
	"$(cmp -s <(head -c 126 "$TEST_TMP/sdr.bin") <(head -c 126 "$TEST_TMP/hdr.bin") && echo same || echo different)"

if [ "$FAIL" -ne 0 ]; then
	printf '\nRESULT: FAIL\n'
	exit 1
fi
printf '\nRESULT: PASS\n'
