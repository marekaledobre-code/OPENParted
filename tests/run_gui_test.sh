#!/bin/sh
# Test GUI na Xvfb :99 - nie poprzestaje na sprawdzeniu, że Xvfb działa.
# Weryfikuje: kod wyjścia self-testu, zawartość tabeli i mapy, zagnieżdżenie
# partycji disklabel, działanie przycisku Odśwież, obecność okna w X,
# zrzut ekranu (analiza pikseli) oraz brak zapisów do urządzeń dyskowych
# (ktrace/kdump). Xvfb jest tylko warunkiem dostępu do ekranu.
set -u
PM_LANG="${PM_LANG:-pl}"
export PM_LANG
cd "$(dirname "$0")/.." || exit 1

OUT=tests/out
mkdir -p "$OUT" || exit 1
DISPLAY="${PM_TEST_DISPLAY:-:199}"
export DISPLAY

xvfb_pid=""
app_pid=""
fail=0

cleanup() {
	if [ -n "$app_pid" ]; then
		kill "$app_pid" 2>/dev/null || true
	fi
	if [ -n "$xvfb_pid" ]; then
		kill "$xvfb_pid" 2>/dev/null || true
	fi
}
trap cleanup EXIT INT TERM

ok() { echo "GUI OK:   $*"; }
bad() { echo "GUI FAIL: $*"; fail=1; }

echo "== Test GUI (DISPLAY=$DISPLAY) =="

if [ -z "${PM_TEST_DISPLAY:-}" ]; then
	if xdpyinfo >/dev/null 2>&1; then
		echo "GUI FAIL: prywatny ekran $DISPLAY jest już zajęty"
		exit 1
	fi
	echo "GUI: uruchamiam prywatny Xvfb $DISPLAY"
	Xvfb "$DISPLAY" -screen 0 1280x800x24 >"$OUT/xvfb.log" 2>&1 &
	xvfb_pid=$!
	sleep 1
	if ! kill -0 "$xvfb_pid" 2>/dev/null; then
		echo "GUI FAIL: Xvfb nie uruchomił się"
		cat "$OUT/xvfb.log"
		exit 1
	fi
fi
if xdpyinfo >/dev/null 2>&1; then
	ok "ekran X dostępny"
else
	echo "GUI FAIL: brak ekranu X na $DISPLAY"
	exit 1
fi
screen_size=$(xdpyinfo | awk '/dimensions:/{print $2; exit}')
screen_w=${screen_size%x*}
screen_h=${screen_size#*x}
case "$screen_w:$screen_h" in
*[!0-9:]*|:*|*:) echo "GUI FAIL: nieznana geometria ekranu"; exit 1 ;;
esac

APP="${PM_TEST_APP:-./bin/openbsd-partition-manager}"
if [ ! -x "$APP" ]; then
	echo "GUI FAIL: brak $APP (uruchom make)"
	exit 1
fi

# --- 1. interfejs wiersza poleceń ---
"$APP" --help >"$OUT/help.log" 2>&1
if [ $? -eq 0 ] && grep -q "Użycie" "$OUT/help.log"; then
	ok "--help działa"
else
	bad "--help"
fi
"$APP" --version >"$OUT/version.log" 2>&1
if grep -q "0.6.0-dev" "$OUT/version.log"; then
	ok "--version działa"
else
	bad "--version"
fi
"$APP" --nieznana-opcja >"$OUT/badarg.log" 2>&1
if [ $? -eq 2 ]; then
	ok "nieznany argument kończy się kodem 2"
else
	bad "nieznany argument nie zwrócił kodu 2"
fi
"$APP" --demo --read-only >"$OUT/conflict.log" 2>&1
if [ $? -eq 2 ]; then
	ok "sprzeczne tryby --demo/--read-only kończą się kodem 2"
else
	bad "sprzeczne tryby nie zwróciły kodu 2"
fi
if DISPLAY="" "$APP" --demo --self-test >"$OUT/nodisplay.log" 2>&1; then
	bad "brak DISPLAY nie zwrócił błędu"
else
	if grep -q "brak dostępnego ekranu" "$OUT/nodisplay.log"; then
		ok "brak DISPLAY: czytelny komunikat i błąd"
	else
		bad "brak DISPLAY: nieczytelny komunikat"
	fi
fi

# --- 2. self-test trybu demonstracyjnego ---
"$APP" --demo --self-test >"$OUT/demo_selftest.log" 2>&1
rc=$?
if [ $rc -eq 0 ]; then
	ok "self-test demo: kod wyjścia 0"
else
	bad "self-test demo: kod wyjścia $rc"
fi
if grep -q "SELFTEST PASS" "$OUT/demo_selftest.log"; then
	ok "self-test demo: PASS"
else
	bad "self-test demo: brak PASS"
fi
if grep -q "SELFTEST dyski=3" "$OUT/demo_selftest.log"; then
	ok "demo: trzy dyski"
else
	bad "demo: oczekiwano trzech dysków"
fi
if grep -q "zagnieżdżenie: wybrano sd0a" "$OUT/demo_selftest.log"; then
	ok "demo: zagnieżdżona partycja disklabel sd0a"
else
	bad "demo: brak wyboru zagnieżdżonej partycji disklabel"
fi
if grep -q "klik w mapę: " "$OUT/demo_selftest.log"; then
	ok "demo: kliknięcie segmentu mapy wybiera partycję"
else
	bad "demo: klik w mapę nie zadziałał"
fi
if grep -q "przycisk Odśwież zachowuje liczbę dysków" "$OUT/demo_selftest.log"; then
	ok "demo: Odśwież działa"
else
	bad "demo: Odśwież"
fi
if grep -q "proportional=0" "$OUT/demo_selftest.log"; then
	ok "demo: mapa w trybie bezwzględnym"
else
	bad "demo: mapa nie jest w trybie bezwzględnym"
fi
if grep -q "wszystkie pola panelu szczegółów widoczne" "$OUT/demo_selftest.log" &&
    grep -q "wysokość okna <= 800" "$OUT/demo_selftest.log"; then
	ok "demo: okno mieści się na ekranie, panel szczegółów widoczny"
else
	bad "demo: okno lub panel szczegółów poza ekranem"
fi

# --- 2b. self-test domyślnego pełnego menedżera (bez opcji) ---
"$APP" --self-test >"$OUT/manager_selftest.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/manager_selftest.log"; then
	ok "domyślny menedżer (bez opcji): PASS"
else
	bad "domyślny menedżer: kod $rc"
fi
if grep -q "SELFTEST tryb=manager" "$OUT/manager_selftest.log" &&
    grep -q "Tryb tylko do odczytu" "$OUT/manager_selftest.log"; then
	bad "domyślny menedżer nadal komunikuje tryb tylko do odczytu"
else
	ok "domyślny menedżer nie jest trybem tylko do odczytu"
fi
if grep -q "tryb menedżera: menu Operacje widoczne" \
    "$OUT/manager_selftest.log" &&
    grep -q "autoryzacja: doas -C zezwala na backend" \
    "$OUT/manager_selftest.log"; then
	ok "domyślny menedżer: operacje i doas dostępne bez parametrów"
else
	bad "domyślny menedżer: brak operacji lub doas"
fi

# --- 3. self-test trybu tylko do odczytu ---
"$APP" --read-only --self-test >"$OUT/real_selftest.log" 2>&1
rc=$?
if [ $rc -eq 0 ]; then
	ok "self-test read-only: kod wyjścia 0"
else
	bad "self-test read-only: kod wyjścia $rc"
fi
if grep -q "SELFTEST PASS" "$OUT/real_selftest.log"; then
	ok "self-test read-only: PASS"
else
	bad "self-test read-only: brak PASS"
fi
if [ "$(id -u)" -ne 0 ]; then
	if grep -Eq "Brak dostępu|wymagane uprawnienia|Permission denied" \
	    "$OUT/real_selftest.log"; then
		ok "read-only: brak uprawnień jawnie sygnalizowany"
	elif grep -q "Odczyt kompletny" "$OUT/real_selftest.log"; then
		ok "read-only: helper odczytał tablicę bez odmowy dostępu"
	else
		bad "read-only: brak informacji o wyniku odczytu"
	fi
	if grep -q "brak tabeli: zero fałszywych wierszy/mapy" \
	    "$OUT/real_selftest.log"; then
		ok "read-only: brak tablicy nie tworzy fałszywych partycji z mountów"
	elif grep -q "segmenty mapy=[1-9]" "$OUT/real_selftest.log"; then
		ok "read-only: odczytano rzeczywiste segmenty mapy"
	else
		bad "read-only: brak danych i brak jednoznacznego komunikatu"
	fi
fi
if [ "$(id -u)" -ne 0 ]; then
	if grep -q "Permission denied" "$OUT/real_selftest.log"; then
		ok "read-only: odmowa dostępu (Permission denied) pokazana w GUI"
	elif grep -q "Odczyt kompletny" "$OUT/real_selftest.log"; then
		ok "read-only: brak odmowy — odczyt kompletny"
	else
		bad "read-only: wynik dostępu nie jest jednoznaczny"
	fi
	if grep -q "@@" "$OUT/real_selftest.log"; then
		bad "read-only: surowe znaczniki protokołu w GUI"
	else
		ok "read-only: brak surowych znaczników @@ w GUI"
	fi
	if grep -q "Brak rzeczywistej tablicy partycji" \
	    "$OUT/real_selftest.log"; then
		ok "read-only: jawny komunikat o braku rzeczywistej tablicy"
	elif grep -q "pozycje=0" "$OUT/real_selftest.log"; then
		bad "read-only: pusty dysk bez komunikatu o braku tablicy"
	else
		ok "read-only: wszystkie odczytane dyski mają tablice partycji"
	fi
fi

# --- 3b. wskazane urządzenie (--device) ---
"$APP" --device sd0 --self-test >"$OUT/device_selftest.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "SELFTEST PASS" "$OUT/device_selftest.log" &&
    grep -q "tryb menedżera: menu Operacje widoczne" \
    "$OUT/device_selftest.log"; then
	ok "--device sd0 --self-test: PASS, menu Operacje widoczne"
else
	bad "--device sd0 --self-test: kod $rc"
fi

# --- 3c. autoryzacja GUI: PTY zamiast xterm ---
PM_SELFTEST_AUTH=cancel "$APP" --device sd0 --self-test \
    >"$OUT/auth_cancel.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "autoryzacja: anulowanie okna nie uruchamia backendu" \
    "$OUT/auth_cancel.log"; then
	ok "autoryzacja: anulowanie nie uruchamia backendu"
else
	bad "autoryzacja: anulowanie"
fi
PM_SELFTEST_AUTH=dialog-cancel "$APP" --device sd0 --self-test \
    >"$OUT/auth_dialog_cancel.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "okno hasła: pole ukrywa znaki" \
    "$OUT/auth_dialog_cancel.log"; then
	ok "autoryzacja: okno GTK ma ukryte pole hasła"
else
	bad "autoryzacja: okno hasła"
fi
PM_SELFTEST_AUTH=dialog-ok "$APP" --device sd0 --self-test \
    >"$OUT/auth_dialog_ok.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "okno hasła: Autoryzuj przekazuje wpisane hasło" \
    "$OUT/auth_dialog_ok.log"; then
	ok "autoryzacja: przycisk Autoryzuj przekazuje hasło z pola"
else
	bad "autoryzacja: przycisk Autoryzuj"
fi
PM_SELFTEST_AUTH=wrong "$APP" --device sd0 --self-test \
    >"$OUT/auth_wrong.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "autoryzacja: złe hasło rozpoznane przez PTY/doas" \
    "$OUT/auth_wrong.log"; then
	ok "autoryzacja: złe hasło rozpoznane przez PTY/doas"
else
	bad "autoryzacja: złe hasło"
fi
PM_SELFTEST_NO_RESULT=1 "$APP" --device sd0 --self-test \
    >"$OUT/auth_no_result.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "brak wyniku: kolejka wyczyszczona" \
    "$OUT/auth_no_result.log"; then
	ok "brak wyniku backendu: odczyt dysku i czyszczenie kolejki"
else
	bad "brak wyniku backendu"
fi
PM_SELFTEST_EXEC_FAIL=1 "$APP" --device sd0 --self-test \
    >"$OUT/auth_exec_fail.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "awaria procesu: kolejka zachowana" \
    "$OUT/auth_exec_fail.log"; then
	ok "awaria uruchomienia procesu: jawny komunikat, kolejka zachowana"
else
	bad "awaria uruchomienia procesu"
fi

PM_SELFTEST_RESULT=ok "$APP" --device sd0 --self-test \
    >"$OUT/result_ok.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "wynik ok+kod 0: sukces i odczyt dysku" \
    "$OUT/result_ok.log"; then
	ok "wynik backendu: sukces tylko przy status=ok i kodzie 0"
else
	bad "wynik backendu: sukces"
fi
PM_SELFTEST_RESULT=partial "$APP" --device sd0 --self-test \
    >"$OUT/result_partial.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "wynik partial: odczyt dysku i czyszczenie" \
    "$OUT/result_partial.log"; then
	ok "wynik backendu: częściowe wykonanie wymusza odczyt"
else
	bad "wynik backendu: częściowe wykonanie"
fi
PM_SELFTEST_RESULT=validation "$APP" --device sd0 --self-test \
    >"$OUT/result_validation.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "walidacja: kolejka zachowana" \
    "$OUT/result_validation.log"; then
	ok "wynik backendu: odrzucenie walidacji zachowuje kolejkę"
else
	bad "wynik backendu: walidacja"
fi
PM_SELFTEST_RESULT=inconsistent "$APP" --device sd0 --self-test \
    >"$OUT/result_inconsistent.log" 2>&1
if [ $? -eq 0 ] &&
    grep -q "wynik niespójny: brak fałszywego sukcesu" \
    "$OUT/result_inconsistent.log"; then
	ok "wynik backendu: niespójny wynik nie jest sukcesem"
else
	bad "wynik backendu: niespójny wynik"
fi

# --- 4. zrzut ekranu i analiza pikseli ---
# Analiza PNG oczekuje ciemnej palety, niezależnie od preferencji użytkownika.
PM_THEME=dark "$APP" --demo >"$OUT/demo_run.log" 2>&1 &
app_pid=$!
sleep 2
if kill -0 "$app_pid" 2>/dev/null; then
	ok "aplikacja demo działa w tle"
else
	bad "aplikacja demo zakończyła się przedwcześnie"
	cat "$OUT/demo_run.log"
fi
if command -v xwininfo >/dev/null 2>&1; then
	window_seen=0
	attempt=0
	while [ "$attempt" -lt 20 ]; do
		xwininfo -root -tree >"$OUT/tree.txt" 2>&1
		if grep -F "\"$(basename "$APP")\"" "$OUT/tree.txt" | grep -Eq '[[:space:]][0-9]{3,4}x[0-9]{3,4}\+'; then
			window_seen=1
			break
		fi
		sleep 0.5
		attempt=$((attempt + 1))
	done
	if [ "$window_seen" -eq 1 ]; then
		ok "okno aplikacji widoczne w drzewie X"
		sleep 1
	else
		bad "okno aplikacji niewidoczne w drzewie X"
		cat "$OUT/demo_run.log"
	fi
else
	bad "brak xwininfo"
fi
if command -v scrot >/dev/null 2>&1; then
	if scrot -o "$OUT/demo.png" >"$OUT/scrot.log" 2>&1; then
		ok "zrzut ekranu zapisany"
	else
		bad "scrot nie zapisał zrzutu"
	fi
else
	bad "brak scrot"
fi
if [ -f "$OUT/demo.png" ] && [ -x ./tests/png_check ]; then
	if ./tests/png_check "$OUT/demo.png" "$screen_w" "$screen_h" >"$OUT/png_check.log" 2>&1; then
		ok "analiza PNG: interfejs narysowany"
	else
		bad "analiza PNG nie przeszła"
	fi
	cat "$OUT/png_check.log"
fi
kill "$app_pid" 2>/dev/null || true
wait "$app_pid" 2>/dev/null || true
app_pid=""

# --- 5. ktrace: brak otwarć urządzeń do zapisu ---
if command -v ktrace >/dev/null 2>&1 && command -v kdump >/dev/null 2>&1; then
	if ktrace -f "$OUT/ktrace.out" -i "$APP" --read-only --self-test \
	    >"$OUT/ktrace_run.log" 2>&1; then
		kdump -f "$OUT/ktrace.out" >"$OUT/kdump.txt" 2>&1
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
						print "READ_OPEN  " prev " " $0
					}
				}
			}
			prev = $0
		}
		END {
			printf "DEVICE_OPENS=%d READONLY=%d WRITES=%d\n", opens, reads, writes
			exit (writes > 0 ? 1 : 0)
		}' "$OUT/kdump.txt" >"$OUT/dev_access.txt"
		rc=$?
		cat "$OUT/dev_access.txt" | tail -4
		if [ $rc -eq 0 ]; then
			ok "ktrace: brak otwarć urządzeń dyskowych do zapisu"
		else
			bad "ktrace: wykryto otwarcie urządzenia do zapisu"
		fi
		if grep -q "READONLY=0" "$OUT/dev_access.txt"; then
			echo "GUI INFO: ktrace nie zarejestrował prób odczytu /dev (sprawdź log)"
		else
			ok "ktrace: narzędzia próbowały czytać urządzenia tylko O_RDONLY"
		fi
		if grep -q "SELFTEST PASS" "$OUT/ktrace_run.log"; then
			ok "ktrace: self-test read-only zaliczony pod śledzeniem"
		else
			bad "ktrace: self-test nie zaliczony"
		fi
	else
		echo "GUI INFO: ktrace nie uruchomił aplikacji - pominięto test dynamiczny"
	fi
else
	echo "GUI INFO: brak ktrace/kdump - pominięto test dynamiczny"
fi

echo "== Test GUI: błędy: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "GUI_TEST FAIL"
	exit 1
fi
echo "GUI_TEST PASS"
exit 0
