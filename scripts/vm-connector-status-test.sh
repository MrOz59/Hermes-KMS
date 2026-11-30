#!/usr/bin/env bash
# Hermes-KMS connector status test.
#
# Intended for a disposable virtme-ng guest:
#
#   virtme-ng --run --cwd "$PWD" --exec \
#     "bash scripts/vm-connector-status-test.sh"
#
# Needs no GPU and no compositor. DRM only refreshes a connector's stored
# status on a probe, and nobody probes a session card once its compositor has
# gone. What this pins down: after an output was held and probed ("connected"
# stored), the connector's sysfs status reads "disconnected" once the holder
# exits, with no further probe, both when hotplug events are off and on.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
CTL="$REPO/tools/hermes-kmsctl/hermes-kmsctl"
TEST_TMP="$(mktemp -d /tmp/hermes-status.XXXXXX)"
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
			[ -e "$dir/status" ] || continue
			printf '%s\n' "$dir"
			return 0
		done
	done
	return 1
}

run_case()
{
	local label="$1" events="$2"

	printf '\n--- hotplug_events=%s ---\n' "$events"
	insmod "$KO" initial_enabled=0 hotplug_events="$events" outputs=1
	LOADED_BY_TEST=1
	sleep 0.5
	CONN="$(hermes_connector_dir)" || {
		printf 'FAIL: no Hermes connector found\n' >&2
		FAIL=1
		return
	}

	"$CTL" hold 1920x1080@60 >"$TEST_TMP/$label-hold.log" 2>&1 &
	HOLDER=$!
	sleep 1
	# A probe stores "connected", as a compositor's would.
	timeout -k 1s 20s modetest -M hermes-kms -c >/dev/null 2>&1 || true
	check "$label: status while held" "connected" "$(cat "$CONN/status")"

	kill "$HOLDER"
	wait "$HOLDER" 2>/dev/null || true
	HOLDER=
	sleep 0.5
	# No probe on purpose: the driver must have stored the change itself.
	check "$label: status after the holder exits" "disconnected" "$(cat "$CONN/status")"

	rmmod hermes_kms
	LOADED_BY_TEST=0
	sleep 0.3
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
run_case quiet 0
run_case events 1

if [ "$FAIL" -ne 0 ]; then
	printf '\nRESULT: FAIL\n'
	exit 1
fi
printf '\nRESULT: PASS\n'
