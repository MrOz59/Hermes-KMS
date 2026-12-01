#!/bin/sh
# SPDX-License-Identifier: MIT
# Tests for hermes-kms-kwin with stand-in devices, sysfs and KWin:
#   sh tools/hermes-kms-kwin/test-hermes-kms-kwin.sh
# /dev/null stands in for a Hermes-KMS card, /dev/full for a Hermes-KMS render
# node and /dev/zero for the GPU render node.
set -u

here=$(cd "$(dirname "$0")" && pwd)
helper=$here/hermes-kms-kwin
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
failures=0
ok() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n' "$1"; failures=$((failures + 1)); }
expect() { # name, command status, expected status
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (status $2, expected $3)"; fi
}
has() { # name, file, fixed string
	if grep -qxF -- "$3" "$2"; then ok "$1"; else bad "$1: no line '$3' in:"; sed 's/^/     /' "$2"; fi
}

num() { set -- $(stat -L -c '%t %T' "$1"); printf '%d:%d' "0x$1" "0x$2"; }
mkdir -p "$t/sys/dev/char/$(num /dev/null)/device" "$t/sys/dev/char/$(num /dev/full)/device" "$t/dri" "$t/bin"
echo session > "$t/sys/dev/char/$(num /dev/null)/device/hermes_kms_role"
echo session > "$t/sys/dev/char/$(num /dev/full)/device/hermes_kms_role"
ln -s /dev/full "$t/dri/renderD128"
ln -s /dev/zero "$t/dri/renderD129"
# A real shared object to preload: the built gpu-pair library from make, else an
# empty one compiled here.
lib=${HERMES_KMS_KWIN_TEST_PRELOAD:-}
if [ -n "$lib" ]; then
	cp "$lib" "$t/libhermes-kms-gpu-pair.so"
elif ! ${CC:-cc} -shared -o "$t/libhermes-kms-gpu-pair.so" -x c /dev/null 2> /dev/null; then
	echo "cannot build a stand-in preload (set HERMES_KMS_KWIN_TEST_PRELOAD or CC)"; exit 1
fi

cat > "$t/bin/kwin_wayland" <<'EOF'
#!/bin/sh
echo "argv0=$0"
echo "args=$*"
echo "KWIN_DRM_DEVICES=${KWIN_DRM_DEVICES-unset}"
echo "KWIN_RENDER_NODES=${KWIN_RENDER_NODES-unset}"
echo "HERMES_KMS_PAIR_GPU=${HERMES_KMS_PAIR_GPU-unset}"
echo "LD_PRELOAD=${LD_PRELOAD-unset}"
echo "XDG_SESSION_ID=${XDG_SESSION_ID-unset}"
echo "PATH=$PATH"
env | grep -qE '^HERMES_KMS_KWIN_(PATH|LOGIND|GPU|CARD|PRELOAD)=' && echo "leaked helper variables" || echo "no helper variables"
EOF
printf '#!/bin/sh\nexec kwin_wayland "$@"\n' > "$t/bin/kwin_wayland_wrapper"
chmod 0755 "$t/bin/kwin_wayland" "$t/bin/kwin_wayland_wrapper"

export HERMES_KMS_KWIN_SYSFS="$t/sys" HERMES_KMS_KWIN_DEVDIR="$t/dri" HERMES_KMS_KWIN_BINARY="$t/bin/kwin_wayland"
base_path="$t/bin:/usr/bin:/bin"
run() { PATH="$base_path" XDG_SESSION_ID=c7 sh "$helper" "$@"; }
pre="--preload $t/libhermes-kms-gpu-pair.so"

out=$(run --version); [ "$out" = "hermes-kms-kwin 1" ] && ok "version" || bad "version: $out"

run --check --card /dev/null $pre > "$t/check" 2>&1; expect "check passes" $? 0
grep -q "gpu=$t/dri/renderD129 " "$t/check" && ok "default GPU skips the Hermes-KMS render node" || { bad "default GPU"; cat "$t/check"; }

run --card /dev/null --dir "$t/stage" $pre -- kwin_wayland_wrapper --drm --xwayland session > "$t/out" 2>&1; expect "run through the wrapper" $? 0
has "staged copy runs" "$t/out" "argv0=$t/stage/real/kwin_wayland"
has "arguments passed" "$t/out" "args=--drm --xwayland session"
has "KWIN_DRM_DEVICES is GPU:card" "$t/out" "KWIN_DRM_DEVICES=$t/dri/renderD129:/dev/null"
has "KWIN_RENDER_NODES" "$t/out" "KWIN_RENDER_NODES=$t/dri/renderD129"
has "preload GPU" "$t/out" "HERMES_KMS_PAIR_GPU=$t/dri/renderD129"
has "LD_PRELOAD" "$t/out" "LD_PRELOAD=$t/libhermes-kms-gpu-pair.so"
has "no logind session" "$t/out" "XDG_SESSION_ID=none"
has "PATH restored for KWin" "$t/out" "PATH=$base_path"
has "helper variables removed" "$t/out" "no helper variables"
[ "$(stat -c '%a' "$t/stage")" = 700 ] && ok "staging directory is private" || bad "staging directory mode $(stat -c '%a' "$t/stage")"
cmp -s "$t/bin/kwin_wayland" "$t/stage/real/kwin_wayland" && ok "copy matches the installed binary" || bad "copy differs"

LD_PRELOAD=/usr/lib/other.so run --card /dev/null --gpu /dev/zero --dir "$t/stage" $pre --logind -- kwin_wayland > "$t/out2" 2>&1; expect "second run reuses the directory" $? 0
has "explicit GPU" "$t/out2" "KWIN_DRM_DEVICES=/dev/zero:/dev/null"
has "--logind keeps the session" "$t/out2" "XDG_SESSION_ID=c7"
has "existing LD_PRELOAD kept after ours" "$t/out2" "LD_PRELOAD=$t/libhermes-kms-gpu-pair.so /usr/lib/other.so"

run --check --card /dev/zero $pre > /dev/null 2>&1; expect "refuses a card that is not Hermes-KMS" $? 3
run --check --card /dev/null --gpu /dev/full $pre > /dev/null 2>&1; expect "refuses a Hermes-KMS node as the GPU" $? 3
run --check --card /dev/null --gpu /dev/zero --preload "$t/missing.so" > /dev/null 2>&1; expect "refuses a missing preload" $? 3
run --check --card "$t/libhermes-kms-gpu-pair.so" $pre > /dev/null 2>&1; expect "refuses a regular file as the card" $? 3
run --card /dev/null --dir relative $pre -- kwin_wayland > /dev/null 2>&1; expect "refuses a relative directory" $? 3
mkdir -p "$t/open/real"; chmod 0777 "$t/open"
run --card /dev/null --dir "$t/open" $pre -- kwin_wayland > /dev/null 2>&1; expect "refuses a directory others can write" $? 3
run --card /dev/null --dir "$t/stage" $pre > /dev/null 2>&1; expect "needs a command" $? 2
run --bogus > /dev/null 2>&1; expect "rejects unknown options" $? 2

if command -v setcap > /dev/null 2>&1 && command -v getcap > /dev/null 2>&1 && setcap cap_sys_nice+ep "$t/bin/kwin_wayland" 2> /dev/null; then
	run --card /dev/null --dir "$t/caps" $pre -- kwin_wayland > /dev/null 2>&1
	[ -n "$(getcap "$t/bin/kwin_wayland")" ] && [ -z "$(getcap "$t/caps/real/kwin_wayland")" ] &&
		ok "copy drops file capabilities" || bad "copy kept file capabilities: $(getcap "$t/caps/real/kwin_wayland")"
else
	echo "skip copy drops file capabilities (needs setcap and permission to use it)"
fi

[ "$failures" = 0 ] && { echo "hermes-kms-kwin: all tests passed"; exit 0; }
echo "hermes-kms-kwin: $failures failed"; exit 1
