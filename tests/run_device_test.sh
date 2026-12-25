#!/bin/sh
# Test dynamiczny backendu urządzeń (0.3).
# Nie wykonuje zapisu na żadnym urządzeniu fizycznym. Sprawdza:
# mount refusal, euid!=0 refusal, doas -C/-n, PTY/tty i brak zapisów /dev.
set -u
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
BIN="${PM_DEVICE_BACKEND:-./bin/pm-device-backend}"
fail=0
ok() { echo "DEVICE OK:   $*"; }
bad() { echo "DEVICE FAIL: $*"; fail=1; }

mkdir -p "$OUT"
tmp=$(mktemp -d /tmp/pmdev.XXXXXX) || exit 1
plan="$tmp/plan"
trap 'rm -rf "$tmp"' EXIT INT TERM

cat >"$plan" <<'EOF'
PMPLAN 2
device=sd1
size=1073741824
total=2097152
first=2048
last=2097151
sector=512
scheme=2
identity=none
identity_source=none
fingerprint=0000000000000000
count=1
op=kind=2|level=0|target=MBR%201|parent=|start=0|size=0|type=|fs=|name=|grow=0
EOF
chmod 0600 "$plan"

echo "== Test backendu urządzeń =="
if "$BIN" --version | grep -q "0.6.0-dev"; then
	ok "wersja backendu 0.6.0-dev"
else
	bad "wersja backendu"
fi

"$BIN" --check "$plan" >"$OUT/device_check_sd1.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "PMCHECK precheck=ok" \
    "$OUT/device_check_sd1.log" && grep -q "full=no" \
    "$OUT/device_check_sd1.log"; then
	ok "check sd1 bez root: jawnie precheck, bez zapisu"
else
	bad "check sd1: kod $rc"
fi
if grep -q "PMCHECK ok" "$OUT/device_check_sd1.log"; then
	bad "check bez root ogloszono jako pelne PMCHECK ok"
else
	ok "check bez root nie oglasza pelnego OK"
fi
if [ -e "$tmp/result" ]; then
	bad "check utworzył plik wyniku"
else
	ok "check nie tworzy wyniku"
fi

sed 's/^device=sd1$/device=sd0/' "$plan" >"$tmp/plan_mounted"
chmod 0600 "$tmp/plan_mounted"
"$BIN" --check "$tmp/plan_mounted" >"$OUT/device_check_sd0.log" 2>&1
rc=$?
if [ $rc -eq 4 ] && grep -qi "zamontowan" "$OUT/device_check_sd0.log"; then
	ok "check sd0: odmowa z powodu zamontowanej partycji"
else
	bad "check sd0: kod $rc (oczekiwano 4)"
fi

"$BIN" --apply "$plan" >"$OUT/device_apply_user.log" 2>&1
rc=$?
if [ $rc -eq 3 ] && grep -q "doas" "$OUT/device_apply_user.log"; then
	ok "apply jako user: odmowa, wymagane doas"
else
	bad "apply jako user: kod $rc"
fi
if [ -e "$tmp/result" ]; then
	bad "apply jako user utworzył wynik"
else
	ok "apply jako user nie tworzy wyniku"
fi

if command -v doas >/dev/null 2>&1; then
	doas -C /etc/doas.conf "$BIN" \
	    >"$OUT/device_doas_check.log" 2>&1
	if grep -q "permit" "$OUT/device_doas_check.log"; then
		ok "doas -C: backend dozwolony"
	else
		bad "doas -C: brak permit"
	fi
	doas -n "$BIN" --check "$plan" \
	    >"$OUT/device_doas_n.log" 2>&1
	rc=$?
	if [ $rc -ne 0 ] && grep -qi "authentication required" \
	    "$OUT/device_doas_n.log"; then
		ok "doas -n: autoryzacja wymagana, backend nieuruchomiony"
	else
		bad "doas -n: kod $rc"
	fi
else
	bad "brak /usr/bin/doas"
fi

# GUI używa PTY, nie xterm. Sprawdź, że doas pod PTY z błędnym hasłem
# nie wykona polecenia.
if command -v python3 >/dev/null 2>&1; then
	marker="$tmp/pty_marker"
	python3 - "$marker" <<'PYEOF'
import os, pty, select, sys, time
marker = sys.argv[1]
pid, fd = pty.fork()
if pid == 0:
    os.execv('/usr/bin/doas', ['doas', '/usr/bin/touch', marker])
buf = b''
sent = False
st = None
end = time.time() + 8
while time.time() < end:
    r, _, _ = select.select([fd], [], [], 0.2)
    if r:
        try:
            d = os.read(fd, 4096)
        except OSError:
            break
        if not d:
            break
        buf += d
        if b'password:' in buf and not sent:
            os.write(fd, b'definitely-wrong-password\n')
            sent = True
        if b'Authentication failed' in buf:
            os.kill(pid, 9)
            break
    w, ws = os.waitpid(pid, os.WNOHANG)
    if w == pid:
        st = ws
        break
if st is None:
    try:
        os.kill(pid, 9)
    except OSError:
        pass
    os.waitpid(pid, 0)
sys.exit(0 if not os.path.exists(marker) else 1)
PYEOF
	if [ $? -eq 0 ] && [ ! -e "$marker" ]; then
		ok "PTY+doas: błędne hasło nie wykonuje polecenia"
	else
		bad "PTY+doas: polecenie wykonane lub błąd PTY"
	fi
else
	echo "DEVICE SKIP: python3 niedostępny dla testu PTY"
fi

# ktrace: apply jako user nie może otworzyć /dev do zapisu.
if command -v ktrace >/dev/null 2>&1 && command -v kdump >/dev/null 2>&1; then
	ktrace -t cn -f "$OUT/device_apply.kt" -i "$BIN" --apply "$plan" \
	    >"$OUT/device_apply_trace.log" 2>&1
	kdump -f "$OUT/device_apply.kt" >"$OUT/device_apply.kdump" 2>&1
	awk '
	{
		if ($0 ~ /NAMI  "\/dev\/(r)?(sd|wd|cd|vnd)[0-9]/ &&
		    prev ~ /O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND/)
			writes++
		prev = $0
	}
	END { printf "DEV_WRITES=%d\n", writes; exit (writes > 0) }
	' "$OUT/device_apply.kdump" >"$OUT/device_apply.summary"
	if [ $? -eq 0 ]; then
		ok "ktrace: apply jako user bez zapisów do /dev"
	else
		bad "ktrace: wykryto zapis do /dev"
	fi
	cat "$OUT/device_apply.summary"
	rm -f "$OUT/device_apply.kt" "$OUT/device_apply.kdump"
fi

echo "== Test backendu urządzeń: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "DEVICE_TEST FAIL"
	exit 1
fi
echo "DEVICE_TEST PASS"
