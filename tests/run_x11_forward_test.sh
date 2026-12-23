#!/bin/sh
# Test X11 Forwarding (TCP) bez ingerencji w sesję SSH użytkownika.
#
# Symuluje ścieżkę klienta X11 forwarding: łączy się z serwerem X przez
# localhost:NN.0 (TCP), a nie przez gniazdo unixowe. Weryfikuje:
#   - uruchomienie GUI i pełny self-test przez TCP,
#   - warunkowe dodanie obietnicy pledge "inet" tylko dla DISPLAY TCP,
#   - brak "inet" dla lokalnego DISPLAY unix (:NN),
#   - zrzut ekranu przez TCP i jego analizę,
#   - brak otwarć urządzeń dyskowych do zapisu.
#
# Domyślnie używa prywatnego Xvfb na :97, aby nie dotykać realnego
# forwardowanego ekranu (np. :10 użytkownika).
set -u
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
mkdir -p "$OUT" || exit 1

NUM="${X11_TEST_DISPLAY_NUM:-97}"
UNIX_DISPLAY=":${NUM}"
TCP_DISPLAY="127.0.0.1:${NUM}.0"
LOCALHOST_DISPLAY="localhost:${NUM}.0"
APP="${PM_TEST_APP:-./bin/openbsd-partition-manager}"

xvfb_pid=""
app_pid=""
fail=0

cleanup() {
	if [ -n "$app_pid" ]; then
		kill "$app_pid" 2>/dev/null || true
		wait "$app_pid" 2>/dev/null || true
	fi
	if [ -n "$xvfb_pid" ]; then
		kill "$xvfb_pid" 2>/dev/null || true
		wait "$xvfb_pid" 2>/dev/null || true
	fi
}
trap cleanup EXIT INT TERM

ok() { echo "FORWARD OK:   $*"; }
bad() { echo "FORWARD FAIL: $*"; fail=1; }

echo "== Test X11 Forwarding (TCP), display ${NUM} =="

if [ ! -x "$APP" ]; then
	echo "FORWARD FAIL: brak $APP (uruchom make)"
	exit 1
fi

# Użyj istniejącego serwera tylko jeśli odpowiada po TCP; w przeciwnym razie
# uruchom prywatny Xvfb z nasłuchem TCP.
if ! DISPLAY="$TCP_DISPLAY" xdpyinfo >/dev/null 2>&1; then
	echo "FORWARD: uruchamiam prywatny Xvfb ${UNIX_DISPLAY} z nasłuchem TCP"
	Xvfb "$UNIX_DISPLAY" -screen 0 1280x800x24 -listen tcp \
	    >"$OUT/xvfb_forward.log" 2>&1 &
	xvfb_pid=$!
	sleep 2
fi
if DISPLAY="$TCP_DISPLAY" xdpyinfo >/dev/null 2>&1; then
	ok "serwer X osiągalny przez TCP ($TCP_DISPLAY)"
else
	echo "FORWARD FAIL: brak serwera X na $TCP_DISPLAY"
	exit 1
fi
screen_size=$(DISPLAY="$TCP_DISPLAY" xdpyinfo | awk '/dimensions:/{print $2; exit}')
screen_w=${screen_size%x*}
screen_h=${screen_size#*x}
case "$screen_w:$screen_h" in
*[!0-9:]*|:*|*:) echo "FORWARD FAIL: nieznana geometria ekranu"; exit 1 ;;
esac
if DISPLAY="$LOCALHOST_DISPLAY" xdpyinfo >/dev/null 2>&1; then
	ok "serwer X osiągalny przez localhost ($LOCALHOST_DISPLAY)"
else
	bad "brak połączenia przez localhost"
fi

# --- 1. self-test demo przez TCP ---
DISPLAY="$TCP_DISPLAY" "$APP" --demo --self-test \
    >"$OUT/forward_demo.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/forward_demo.log"; then
	ok "self-test demo przez TCP: PASS"
else
	bad "self-test demo przez TCP: kod $rc"
fi
if grep -q "SELFTEST dyski=3" "$OUT/forward_demo.log"; then
	ok "TCP demo: trzy dyski"
else
	bad "TCP demo: oczekiwano trzech dysków"
fi
if grep -q "zagnieżdżenie: wybrano sd0a" "$OUT/forward_demo.log"; then
	ok "TCP demo: zagnieżdżona partycja disklabel"
else
	bad "TCP demo: brak zagnieżdżenia"
fi

# --- 2. self-test read-only przez TCP ---
DISPLAY="$TCP_DISPLAY" "$APP" --read-only --self-test \
    >"$OUT/forward_real.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/forward_real.log"; then
	ok "self-test read-only przez TCP: PASS"
else
	bad "self-test read-only przez TCP: kod $rc"
fi
real_disks=$(sed -n 's/^SELFTEST dyski=//p' "$OUT/forward_real.log" |
    head -1)
if [ -n "$real_disks" ] && [ "$real_disks" -ge 2 ]; then
	ok "TCP read-only: wykryto $real_disks dyski"
else
	bad "TCP read-only: oczekiwano co najmniej dwóch dysków"
fi
if [ "$(id -u)" -ne 0 ]; then
	if grep -q "Permission denied" "$OUT/forward_real.log"; then
		ok "TCP read-only: odmowa dostępu nadal jawna"
	elif grep -q "Odczyt kompletny" "$OUT/forward_real.log"; then
		ok "TCP read-only: helper odczytał tablicę bez odmowy dostępu"
	else
		bad "TCP read-only: brak informacji o wyniku odczytu"
	fi
fi

# --- 3. pledge: TCP musi mieć "inet", unix nie może go mieć ---
if command -v ktrace >/dev/null 2>&1 && command -v kdump >/dev/null 2>&1; then
	DISPLAY="$TCP_DISPLAY" ktrace -f "$OUT/forward_tcp.kt" -i "$APP" \
	    --read-only --self-test >"$OUT/forward_tcp_trace.log" 2>&1
	if grep -q "SELFTEST PASS" "$OUT/forward_tcp_trace.log"; then
		ok "TCP: self-test zaliczony pod ktrace"
	else
		bad "TCP: self-test nie zaliczony pod ktrace"
	fi
	strings "$OUT/forward_tcp.kt" >"$OUT/forward_tcp.strings" 2>/dev/null
	tcp_init=$(grep "stdio rpath wpath" "$OUT/forward_tcp.strings" | head -1)
	tcp_run=$(grep "wpath cpath unix proc exec" "$OUT/forward_tcp.strings" | head -1)
	case "$tcp_init" in
	*inet*) ok "TCP: pledge inicjalizacji zawiera inet" ;;
	*) bad "TCP: pledge inicjalizacji bez inet" ;;
	esac
	case "$tcp_run" in
	*inet*) ok "TCP: pledge runtime zawiera inet" ;;
	*) bad "TCP: pledge runtime bez inet" ;;
	esac

	DISPLAY="$UNIX_DISPLAY" ktrace -f "$OUT/forward_unix.kt" -i "$APP" \
	    --demo --self-test >"$OUT/forward_unix_trace.log" 2>&1
	strings "$OUT/forward_unix.kt" >"$OUT/forward_unix.strings" 2>/dev/null
	unix_run=$(grep "stdio rpath unix" "$OUT/forward_unix.strings" | head -1)
	case "$unix_run" in
	*inet*) bad "UNIX: nieoczekiwanie dodano inet" ;;
	*) ok "UNIX: brak inet dla lokalnego gniazda (zachowana minimalizacja)" ;;
	esac

	# --- 4. brak zapisów do urządzeń dyskowych także przez TCP ---
	kdump -f "$OUT/forward_tcp.kt" >"$OUT/forward_tcp.kdump" 2>&1
	awk '
	{
		if ($0 ~ /NAMI  "\/dev\/(r)?(sd|wd|cd|vnd)[0-9]/) {
			if (prev ~ /CALL  open/ || prev ~ /CALL  openat/) {
				opens++
				if (prev ~ /O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND/) {
					writes++
					print "WRITE_OPEN " prev " " $0
				} else if (prev ~ /O_RDONLY/) {
					reads++
				}
			}
		}
		prev = $0
	}
	END {
		printf "DEVICE_OPENS=%d READONLY=%d WRITES=%d\n", opens, reads, writes
		exit (writes > 0 ? 1 : 0)
	}' "$OUT/forward_tcp.kdump" >"$OUT/forward_dev_access.txt"
	if [ $? -eq 0 ]; then
		ok "TCP: brak otwarć urządzeń dyskowych do zapisu"
	else
		bad "TCP: wykryto zapis do urządzenia"
	fi
	if grep -q "READONLY=0" "$OUT/forward_dev_access.txt"; then
		bad "TCP: brak prób odczytu urządzeń (test nie dotarł do disklabel/fdisk)"
	else
		ok "TCP: narzędzia czytały urządzenia tylko O_RDONLY"
	fi
	cat "$OUT/forward_dev_access.txt"
else
	echo "FORWARD INFO: brak ktrace/kdump - pominięto weryfikację pledge"
fi

# --- 4b. tryb obrazu przez TCP: inet + warunkowe wpath ---
if [ -f "$OUT/gpt.img" ]; then
	DISPLAY="$TCP_DISPLAY" ktrace -t cnt -f "$OUT/forward_image_tcp.kt" \
	    -i "$APP" --image "$OUT/gpt.img" --self-test \
	    >"$OUT/forward_image_tcp.log" 2>&1
	if grep -q "SELFTEST PASS" "$OUT/forward_image_tcp.log"; then
		ok "obraz przez TCP: self-test PASS"
	else
		bad "obraz przez TCP: self-test FAIL"
	fi
	strings "$OUT/forward_image_tcp.kt" >"$OUT/forward_image_tcp.strings"
	if grep "stdio rpath wpath cpath" "$OUT/forward_image_tcp.strings" |
	    grep -q "inet"; then
		ok "obraz przez TCP: pledge zawiera inet i wpath/cpath"
	else
		bad "obraz przez TCP: brak inet lub wpath/cpath"
	fi
	rm -f "$OUT/forward_image_tcp.kt"
fi

# --- 5. zrzut ekranu przez TCP ---
PM_THEME=dark DISPLAY="$TCP_DISPLAY" "$APP" --demo >"$OUT/forward_run.log" 2>&1 &
app_pid=$!
sleep 3
if kill -0 "$app_pid" 2>/dev/null; then
	ok "aplikacja działa przez TCP"
else
	bad "aplikacja zakończyła się przedwcześnie przez TCP"
fi
found=0
i=0
while [ "$i" -lt 30 ]; do
	DISPLAY="$TCP_DISPLAY" xwininfo -root -tree \
	    >"$OUT/forward_tree.txt" 2>&1
	if grep -F "\"$(basename "$APP")\"" "$OUT/forward_tree.txt" | grep -Eq '[[:space:]][0-9]{3,4}x[0-9]{3,4}\+'; then
		found=1
		break
	fi
	sleep 0.2
	i=$((i + 1))
done
if [ "$found" -eq 1 ]; then
	ok "okno widoczne przez TCP"
	sleep 1
else
	bad "okno niewidoczne przez TCP"
fi
if command -v scrot >/dev/null 2>&1; then
	if DISPLAY="$TCP_DISPLAY" scrot -o "$OUT/forward_demo.png" \
	    >"$OUT/forward_scrot.log" 2>&1; then
		ok "zrzut ekranu przez TCP zapisany"
	else
		bad "scrot nie zapisał zrzutu przez TCP"
	fi
else
	bad "brak scrot"
fi
kill "$app_pid" 2>/dev/null || true
wait "$app_pid" 2>/dev/null || true
app_pid=""

if [ -f "$OUT/forward_demo.png" ] && [ -x ./tests/png_check ]; then
	if ./tests/png_check "$OUT/forward_demo.png" "$screen_w" "$screen_h" \
	    >"$OUT/forward_png.log" 2>&1; then
		ok "analiza PNG przez TCP: interfejs narysowany"
	else
		bad "analiza PNG przez TCP nie przeszła"
	fi
	cat "$OUT/forward_png.log"
fi

echo "== Test X11 Forwarding: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "X11_FORWARD_TEST FAIL"
	exit 1
fi
echo "X11_FORWARD_TEST PASS"
exit 0
