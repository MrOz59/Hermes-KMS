#!/bin/sh
# SPDX-License-Identifier: MIT
# Tests for hermes-kms-kwin with stand-in devices, sysfs and KWin:
#   sh tools/hermes-kms-kwin/test-hermes-kms-kwin.sh
# /dev/null stands in for a Hermes-KMS card, /dev/full for a Hermes-KMS render
# node and /dev/zero for the GPU render node.
set -u
# Start from a clean environment: CI runners set XDG_CONFIG_HOME, and the
# tests below set these where they need them.
unset XDG_CONFIG_HOME XDG_RUNTIME_DIR KWIN_RESTART_COUNT KWIN_DRM_DEVICES KWIN_RENDER_NODES HERMES_KMS_PAIR_GPU LD_PRELOAD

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
# What KWin was started with: the real preload drops itself from LD_PRELOAD
# once loaded, so read the environment this process began with.
p=$(tr '\0' '\n' < /proc/$$/environ | sed -n 's/^LD_PRELOAD=//p')
echo "LD_PRELOAD=${p:-unset}"
echo "XDG_SESSION_ID=${XDG_SESSION_ID-unset}"
echo "PATH=$PATH"
env | grep -qE '^HERMES_KMS_KWIN_(PATH|LOGIND|GPU|CARD|PRELOAD|SESSION|STOCK)=' && echo "leaked helper variables" || echo "no helper variables"
EOF
printf '#!/bin/sh\nexec kwin_wayland "$@"\n' > "$t/bin/kwin_wayland_wrapper"
chmod 0755 "$t/bin/kwin_wayland" "$t/bin/kwin_wayland_wrapper"

export HERMES_KMS_KWIN_SYSFS="$t/sys" HERMES_KMS_KWIN_DEVDIR="$t/dri" HERMES_KMS_KWIN_BINARY="$t/bin/kwin_wayland"
base_path="$t/bin:/usr/bin:/bin"
run() { PATH="$base_path" XDG_SESSION_ID=c7 sh "$helper" "$@"; }
pre="--preload $t/libhermes-kms-gpu-pair.so"

out=$(run --version); [ "$out" = "hermes-kms-kwin 2" ] && ok "version" || bad "version: $out"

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

# --session: the whole desktop session keeps its cards and logind session.
# The pairing is opt-in: turn it on for these tests, then check the switch.
mkdir -p "$t/home/.config/hermes-kms"
echo enabled > "$t/home/.config/hermes-kms/kwin-session"
export HOME="$t/home"
ln -s /dev/zero "$t/dri/card0"
ln -s /dev/null "$t/dri/card1"
run --session --check $pre > "$t/scheck" 2>&1; expect "session check passes" $? 0
has "session check lists the Hermes-KMS cards" "$t/scheck" "ok session cards=$t/dri/card1 gpu=$t/dri/renderD129 preload=$t/libhermes-kms-gpu-pair.so kwin=$t/bin/kwin_wayland"
mkdir -m 0700 "$t/runtime"
XDG_RUNTIME_DIR="$t/runtime" KWIN_DRM_DEVICES=/dev/dri/card9 run --session $pre -- kwin_wayland_wrapper --xwayland > "$t/sout" 2>&1; expect "session run through the wrapper" $? 0
has "session stages in XDG_RUNTIME_DIR" "$t/sout" "argv0=$t/runtime/hermes-kms-kwin/real/kwin_wayland"
has "session arguments passed" "$t/sout" "args=--xwayland"
has "session keeps KWin's own device choice" "$t/sout" "KWIN_DRM_DEVICES=/dev/dri/card9"
has "session sets no render nodes" "$t/sout" "KWIN_RENDER_NODES=unset"
has "session preload GPU" "$t/sout" "HERMES_KMS_PAIR_GPU=$t/dri/renderD129"
has "session LD_PRELOAD" "$t/sout" "LD_PRELOAD=$t/libhermes-kms-gpu-pair.so"
has "session keeps logind" "$t/sout" "XDG_SESSION_ID=c7"
has "session helper variables removed" "$t/sout" "no helper variables"
run --session --card /dev/null $pre -- kwin_wayland > /dev/null 2>&1; expect "session refuses --card" $? 2
run --session $pre > /dev/null 2>&1; expect "session needs a command" $? 2

# Anything missing starts stock KWin with the original arguments.
XDG_RUNTIME_DIR="$t/runtime" run --session --preload "$t/missing.so" -- kwin_wayland "it's" 'two words' > "$t/fb" 2> "$t/fberr"; expect "missing preload starts stock KWin" $? 0
has "stock KWin is the installed one" "$t/fb" "argv0=$t/bin/kwin_wayland"
has "stock KWin keeps quoted arguments" "$t/fb" "args=it's two words"
has "stock KWin has no preload" "$t/fb" "LD_PRELOAD=unset"
grep -q "preload $t/missing.so is missing; starting KWin without the GPU pairing" "$t/fberr" && ok "fallback says why" || { bad "fallback message"; cat "$t/fberr"; }
echo disabled > "$t/home/.config/hermes-kms/kwin-session"
HOME="$t/home" XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland > "$t/off" 2> "$t/offerr"; expect "turned off starts stock KWin" $? 0
has "turned off: stock KWin" "$t/off" "argv0=$t/bin/kwin_wayland"
grep -q "not turned on (it is on when the first line of $t/home/.config/hermes-kms/kwin-session is \"enabled\")" "$t/offerr" && ok "turned off says why" || { bad "turned off message"; cat "$t/offerr"; }
rm "$t/home/.config/hermes-kms/kwin-session"
HOME="$t/home" XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland > "$t/nofile" 2>&1; expect "no switch file starts stock KWin" $? 0
has "no switch file: stock KWin" "$t/nofile" "argv0=$t/bin/kwin_wayland"
echo "something else" > "$t/home/.config/hermes-kms/kwin-session"
HOME="$t/home" XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland > "$t/junk" 2>&1; expect "unknown switch value starts stock KWin" $? 0
has "unknown switch value: stock KWin" "$t/junk" "argv0=$t/bin/kwin_wayland"
echo enabled > "$t/home/.config/hermes-kms/kwin-session"
HOME="$t/home" XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland > "$t/on" 2>&1; expect "enabled pairs" $? 0
has "enabled: staged KWin" "$t/on" "argv0=$t/runtime/hermes-kms-kwin/real/kwin_wayland"
mkdir -p "$t/xdg/hermes-kms"; echo disabled > "$t/xdg/hermes-kms/kwin-session"
HOME="$t/home" XDG_CONFIG_HOME="$t/xdg" XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland > "$t/off2" 2>&1; expect "XDG_CONFIG_HOME switch" $? 0
has "XDG_CONFIG_HOME switch: stock KWin" "$t/off2" "argv0=$t/bin/kwin_wayland"
rm "$t/dri/card1"
XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland > "$t/fb2" 2>&1; expect "no Hermes-KMS card starts stock KWin" $? 0
has "no card: stock KWin" "$t/fb2" "argv0=$t/bin/kwin_wayland"
run --session --check $pre > /dev/null 2>&1; expect "session check fails without a Hermes-KMS card" $? 3
ln -s /dev/null "$t/dri/card1"
env -u XDG_RUNTIME_DIR PATH="$base_path" XDG_SESSION_ID=c7 sh "$helper" --session $pre -- kwin_wayland > "$t/fb3" 2>&1; expect "no runtime directory starts stock KWin" $? 0
has "no runtime directory: stock KWin" "$t/fb3" "argv0=$t/bin/kwin_wayland"

# Two crashes in a row with the pairing: stock KWin from then on.
rm -rf "$t/runtime/hermes-kms-kwin"
XDG_RUNTIME_DIR="$t/runtime" KWIN_RESTART_COUNT=1 run --session $pre -- kwin_wayland_wrapper > "$t/c1" 2>&1; expect "one crash keeps the pairing" $? 0
has "one crash: staged KWin" "$t/c1" "argv0=$t/runtime/hermes-kms-kwin/real/kwin_wayland"
XDG_RUNTIME_DIR="$t/runtime" KWIN_RESTART_COUNT=2 run --session $pre -- kwin_wayland_wrapper > "$t/c2" 2> "$t/c2err"; expect "two crashes start stock KWin" $? 0
has "two crashes: stock KWin" "$t/c2" "argv0=$t/bin/kwin_wayland"
has "two crashes: no preload" "$t/c2" "LD_PRELOAD=unset"
has "two crashes: no helper variables" "$t/c2" "no helper variables"
grep -q "KWin crashed 2 times in a row" "$t/c2err" && ok "two crashes say why" || { bad "two crashes message"; cat "$t/c2err"; }
XDG_RUNTIME_DIR="$t/runtime" run --session $pre -- kwin_wayland_wrapper > "$t/c3" 2> "$t/c3err"; expect "next login after crashes" $? 0
has "next login: stock KWin" "$t/c3" "argv0=$t/bin/kwin_wayland"
grep -q "delete $t/runtime/hermes-kms-kwin/crashed or restart to try again" "$t/c3err" && ok "next login says how to retry" || { bad "retry message"; cat "$t/c3err"; }
rm "$t/runtime/hermes-kms-kwin/crashed"
XDG_RUNTIME_DIR="$t/runtime" KWIN_RESTART_COUNT=0 run --session $pre -- kwin_wayland_wrapper > "$t/c4" 2>&1; expect "pairing again after removing the marker" $? 0
has "after the marker: staged KWin" "$t/c4" "argv0=$t/runtime/hermes-kms-kwin/real/kwin_wayland"

if command -v setcap > /dev/null 2>&1 && command -v getcap > /dev/null 2>&1 && setcap cap_sys_nice+ep "$t/bin/kwin_wayland" 2> /dev/null; then
	run --card /dev/null --dir "$t/caps" $pre -- kwin_wayland > /dev/null 2>&1
	[ -n "$(getcap "$t/bin/kwin_wayland")" ] && [ -z "$(getcap "$t/caps/real/kwin_wayland")" ] &&
		ok "copy drops file capabilities" || bad "copy kept file capabilities: $(getcap "$t/caps/real/kwin_wayland")"
else
	echo "skip copy drops file capabilities (needs setcap and permission to use it)"
fi

[ "$failures" = 0 ] && { echo "hermes-kms-kwin: all tests passed"; exit 0; }
echo "hermes-kms-kwin: $failures failed"; exit 1
