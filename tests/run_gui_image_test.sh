#!/bin/sh
# Test GUI w trybie obrazu (0.2): podgląd bez zapisu oraz rzeczywisty
# zapis create+format przez kolejkę i przycisk Zastosuj (na kopii obrazu).
set -u
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
SRC="$OUT/gpt.img"
READ="$OUT/gui_read.img"
WRITE="$OUT/gui_write.img"
APP="${PM_TEST_APP:-./bin/openbsd-partition-manager}"
DISPLAY="${PM_TEST_DISPLAY:-:99}"
export DISPLAY

fail=0
ok() { echo "GUI-IMAGE OK:   $*"; }
bad() { echo "GUI-IMAGE FAIL: $*"; fail=1; }

echo "== Test GUI obrazu (DISPLAY=$DISPLAY) =="
mkdir -p "$OUT"
if [ ! -x "$APP" ]; then
	bad "brak $APP"
	exit 1
fi
if [ ! -f "$SRC" ]; then
	bad "brak $SRC (najpierw tests/test_image)"
	exit 1
fi

# Prywatny Xvfb tylko jeśli ekran nie odpowiada.
if ! xdpyinfo >/dev/null 2>&1; then
	Xvfb :99 -screen 0 1280x800x24 -nolisten tcp \
	    >"$OUT/xvfb_gui_image.log" 2>&1 &
	xvfb_pid=$!
	sleep 2
else
	xvfb_pid=""
fi
trap 'if [ -n "${xvfb_pid:-}" ]; then kill "$xvfb_pid" 2>/dev/null || true; fi' EXIT INT TERM

cp "$SRC" "$READ" || exit 1
cksum "$READ" >"$OUT/gui_read.before"
"$APP" --image "$READ" --self-test >"$OUT/gui_image_read.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/gui_image_read.log"; then
	ok "self-test obrazu bez zapisu: PASS"
else
	bad "self-test obrazu bez zapisu: kod $rc"
fi
if grep -q "tryb obrazu: menu Operacje widoczne" "$OUT/gui_image_read.log"; then
	ok "menu Operacje widoczne"
else
	bad "menu Operacje niewidoczne"
fi
if grep -q "tryb obrazu: okno kolejki operacji widoczne" \
    "$OUT/gui_image_read.log"; then
	ok "okno kolejki operacji otwiera się"
else
	bad "okno kolejki nie otworzyło się"
fi
for msg in \
    "symulacja: nowa partycja widoczna w tabeli przed zapisem" \
    "symulacja: mapa pokazuje nowy obszar" \
    "symulacja: nową partycję można wybrać" \
    "symulacja: DELETE w kolejce usuwa partycję z tabeli" \
    "połączone CREATE+FORMAT: trzy operacje w kolejce" \
    "połączone CREATE+FORMAT: wpis disklabel widoczny w podglądzie"; do
	if grep -q "$msg" "$OUT/gui_image_read.log"; then
		ok "$msg"
	else
		bad "brak: $msg"
	fi
done
parts_before=$(sed -n 's/^SELFTEST image parts=//p' \
    "$OUT/gui_image_read.log" | head -1)
cksum "$READ" >"$OUT/gui_read.after"
if cmp -s "$OUT/gui_read.before" "$OUT/gui_read.after"; then
	ok "podgląd obrazu nie zmienił pliku (cksum identyczny)"
else
	bad "podgląd obrazu zmienił plik"
fi

cp "$SRC" "$WRITE" || exit 1
PM_SELFTEST_CONFIRM=1 PM_SELFTEST_WRITE=1 "$APP" --image "$WRITE" --self-test \
    >"$OUT/gui_image_write.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/gui_image_write.log"; then
	ok "self-test zapisu przez GUI: PASS"
else
	bad "self-test zapisu przez GUI: kod $rc"
fi
for msg in \
    "image-write: partycja utworzona i odczytana" \
    "image-write: odnaleziono pmtest" \
    "image-write: FAT zapisany i odczytany"; do
	if grep -q "$msg" "$OUT/gui_image_write.log"; then
		ok "$msg"
	else
		bad "brak: $msg"
	fi
done

# Ponowny odczyt po zapisie: liczba pozycji musi wzrosnąć.
"$APP" --image "$WRITE" --self-test >"$OUT/gui_image_after.log" 2>&1
rc=$?
parts_after=$(sed -n 's/^SELFTEST image parts=//p' \
    "$OUT/gui_image_after.log" | head -1)
if [ $rc -eq 0 ] && [ -n "$parts_before" ] && [ -n "$parts_after" ] &&
    [ "$parts_after" -gt "$parts_before" ]; then
	ok "ponowny odczyt po zapisie: pozycje $parts_before -> $parts_after"
else
	bad "ponowny odczyt nie potwierdził nowej partycji"
fi

if [ "$(stat -f %z "$WRITE" 2>/dev/null)" = \
    "$(stat -f %z "$SRC" 2>/dev/null)" ]; then
	ok "rozmiar obrazu nie zmienił się"
else
	bad "rozmiar obrazu uległ zmianie"
fi

# Zapis asynchroniczny (wątek roboczy): GUI ma pozostać responsywne,
# a wynik musi być identyczny jak w ścieżce synchronicznej.
ASYNC="$OUT/gui_async.img"
cp "$SRC" "$ASYNC" || exit 1
PM_SELFTEST_ASYNC=1 PM_SELFTEST_CONFIRM=1 PM_SELFTEST_WRITE=1 "$APP" --image "$ASYNC" \
    --self-test >"$OUT/gui_image_async.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/gui_image_async.log"; then
	ok "asynchroniczny zapis przez GUI: PASS"
else
	bad "asynchroniczny zapis przez GUI: kod $rc"
fi
if grep -q "image-write: FAT zapisany i odczytany" \
    "$OUT/gui_image_async.log"; then
	ok "asynchroniczny zapis: CREATE+FORMAT zweryfikowane"
else
	bad "asynchroniczny zapis: brak weryfikacji CREATE+FORMAT"
fi

# Dynamiczna kontrola: zapis tylko do pliku obrazu, nigdy do /dev.
if command -v ktrace >/dev/null 2>&1 && command -v kdump >/dev/null 2>&1; then
	cp "$SRC" "$OUT/gui_write_trace.img"
	PM_SELFTEST_CONFIRM=1 PM_SELFTEST_WRITE=1 ktrace -t cn -f "$OUT/gui_write_trace.kt" -i \
	    "$APP" --image "$OUT/gui_write_trace.img" --self-test \
	    >"$OUT/gui_write_trace.log" 2>&1
	if grep -q "SELFTEST PASS" "$OUT/gui_write_trace.log"; then
		ok "zapis przez GUI pod ktrace: PASS"
	else
		bad "zapis przez GUI pod ktrace nie przeszedł"
	fi
	kdump -f "$OUT/gui_write_trace.kt" >"$OUT/gui_write_trace.kdump" 2>&1
	awk '
	{
		if ($0 ~ /NAMI  "\/dev\/(r)?(sd|wd|cd|vnd)[0-9]/) {
			if (prev ~ /O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND/)
				dev_writes++
		}
		if ($0 ~ /NAMI  ".*gui_write_trace\.img/) {
			if (prev ~ /O_WRONLY|O_RDWR/)
				img_writes++
		}
		prev = $0
	}
	END {
		printf "IMAGE_WRITES=%d DEVICE_WRITES=%d\n", img_writes, dev_writes
		exit (dev_writes > 0 ? 1 : 0)
	}' "$OUT/gui_write_trace.kdump" >"$OUT/gui_write_trace.summary"
	if [ $? -eq 0 ]; then
		ok "brak otwarć urządzeń dyskowych do zapisu"
	else
		bad "wykryto zapis do urządzenia dyskowego"
	fi
	cat "$OUT/gui_write_trace.summary"
	if grep -q "IMAGE_WRITES=0" "$OUT/gui_write_trace.summary"; then
		bad "nie wykryto zapisu do pliku obrazu (test nie dotarł do backendu)"
	else
		ok "wykryto zapis wyłącznie do pliku obrazu"
	fi
	rm -f "$OUT/gui_write_trace.kt" "$OUT/gui_write_trace.kdump"
fi

echo "== Test GUI obrazu: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "GUI_IMAGE_TEST FAIL"
	exit 1
fi
echo "GUI_IMAGE_TEST PASS"
exit 0
