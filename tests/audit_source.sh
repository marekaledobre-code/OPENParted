#!/bin/sh
# Audyt statyczny źródeł (0.4).
#
# Zapis do plików jest dozwolony wyłącznie w:
#   src/image.c   - tablice GPT/MBR/disklabel obrazów,
#   src/ops.c     - plan tekstowy,
#   src/device.c  - wynik backendu urządzeń,
#   src/gui_app.c - usuwanie prywatnego katalogu planu w /tmp.
# GUI nie otwiera urządzeń do zapisu. Zapis urządzenia wykonuje wyłącznie
# pm-device-backend pod doas, po sprawdzeniu mountów, euid i planu.
set -u
cd "$(dirname "$0")/.." || exit 1

fail=0
checks_run=0

# Jednorazowo usuwa komentarze C ze źródeł (/* ... */ i // ...),
# zachowując literały — zapobiega fałszywym wynikom PASS/FAIL z komentarzy.
STRIP_DIR=$(mktemp -d /tmp/pm-audit-strip.XXXXXX) || exit 1
trap 'rm -rf "$STRIP_DIR"' EXIT
mkdir -p "$STRIP_DIR/src" "$STRIP_DIR/include"
for _f in src/*.c include/*.h; do
	cc -E -fpreprocessed -dD -P "$_f" 2>/dev/null > "$STRIP_DIR/$_f" || cp "$_f" "$STRIP_DIR/$_f"
done

strip_comments() {
	for _sf in "$@"; do
		cat "$STRIP_DIR/$_sf"
	done
}

absent_all() {
	pattern=$1
	desc=$2
	checks_run=$((checks_run + 1))
	if grep -nE -- "$pattern" "$STRIP_DIR"/src/*.c "$STRIP_DIR"/include/*.h >/dev/null 2>&1; then
		echo "AUDIT FAIL [static]: $desc"
		grep -nE -- "$pattern" "$STRIP_DIR"/src/*.c "$STRIP_DIR"/include/*.h | head -5
		fail=1
	else
		echo "AUDIT OK [static]:   $desc"
	fi
}

present() {
	pattern=$1
	desc=$2
	checks_run=$((checks_run + 1))
	if grep -qE -- "$pattern" "$STRIP_DIR"/src/*.c "$STRIP_DIR"/include/*.h 2>/dev/null; then
		echo "AUDIT OK [static]:   $desc"
	else
		echo "AUDIT FAIL [static]: $desc"
		fail=1
	fi
}

present_in() {
	file=$1
	pattern=$2
	desc=$3
	checks_run=$((checks_run + 1))
	if grep -qE -- "$pattern" "$STRIP_DIR/$file" 2>/dev/null; then
		echo "AUDIT OK [static]:   $desc"
	else
		echo "AUDIT FAIL [static]: $desc"
		fail=1
	fi
}

absent_in() {
	file=$1
	pattern=$2
	desc=$3
	checks_run=$((checks_run + 1))
	if grep -qE -- "$pattern" "$STRIP_DIR/$file" 2>/dev/null; then
		echo "AUDIT FAIL [static]: $desc"
		grep -nE -- "$pattern" "$STRIP_DIR/$file" | head -5
		fail=1
	else
		echo "AUDIT OK [static]:   $desc"
	fi
}

nm_absent() {
	sym_re=$1
	desc=$2
	shift 2
	checks_run=$((checks_run + 1))
	found=""
	for obj in "$@"; do
		[ -f "$obj" ] || continue
		m=$(nm -u "$obj" 2>/dev/null | awk '{print $NF}' | grep -E "^(${sym_re})$" || true)
		if [ -n "$m" ]; then
			found="$found $obj:$m"
		fi
	done
	if [ -n "$found" ]; then
		echo "AUDIT FAIL [binary/nm]: $desc ($found)"
		fail=1
	else
		echo "AUDIT OK [binary/nm]:   $desc"
	fi
}

echo "== Audyt źródeł (0.4) =="

absent_all 'system[[:space:]]*\(' 'brak system()'
absent_all 'popen[[:space:]]*\(' 'brak popen()'
absent_all 'execl[ep]?[[:space:]]*\(' 'brak execl/execlp/execle'
absent_all 'execvp[e]?[[:space:]]*\(' 'brak execvp/execvpe'
absent_all 'posix_spawn[[:space:]]*\(' 'brak posix_spawn'
absent_all '/bin/sh' 'brak powłoki'
absent_all 'sudo' 'brak sudo'
absent_all 'getpass[[:space:]]*\(|readpassphrase' 'brak własnej obsługi hasła'
absent_all 'open[[:space:]]*\([^;]*doas\.conf' 'doas.conf nie jest otwierany do zapisu'
# Only mkfs.f2fs in pm_format_staged takes "-w" followed by ssbuf.
checks_run=$((checks_run + 1))
if awk '
	FNR == 1 { staged = 0; prev = "" }
	/^pm_format_staged\(/ { staged = (FILENAME == "src/image.c") }
	/^}/ { staged = 0 }
	{
		line = $0
		sub(/^[[:space:]]+/, "", line)
		if (pending) {
			if (FNR == 1 || line != "argv[n++] = ssbuf;") {
				print pending
				bad = 1
			}
			pending = ""
		}
		if (/"-w"|"-R"|"-A"/) {
			hit = FILENAME ":" FNR ":" $0
			if (staged && !seen && prev == "} else if (strcasecmp(fs, \"f2fs\") == 0) {" &&
			    line == "argv[n++] = \"-w\";") {
				pending = hit
				seen = 1
			} else {
				print hit
				bad = 1
			}
		}
		prev = line
	}
	END { if (pending) print pending; if (bad || pending) exit 1 }
' src/*.c include/*.h; then
	echo "AUDIT OK:   brak flag zapisu disklabel przez CLI"
else
	echo "AUDIT FAIL: brak flag zapisu disklabel przez CLI"
	fail=1
fi
absent_all '"-i"|"-g"|"-u"|"-B"' 'brak flag zapisu fdisk'

# Zapis tylko w dozwolonych modułach.
bad_write=""
for f in src/*.c; do
	case "$f" in
	src/image.c|src/ops.c|src/device.c|src/priv_helper.c) continue ;;
	src/gui_app.c) continue ;;
	esac
	if strip_comments "$f" | grep -qE 'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND'; then
		bad_write="$bad_write $f"
	fi
done
checks_run=$((checks_run + 1))
if [ -z "$bad_write" ]; then
	echo "AUDIT OK:   flagi zapisu tylko w image.c/ops.c/device.c"
else
	echo "AUDIT FAIL: flagi zapisu poza backendami:$bad_write"
	fail=1
fi

bad_open=""
for f in src/*.c; do
	case "$f" in
	src/image.c|src/ops.c|src/device.c|src/priv_helper.c) continue ;;
	src/gui_app.c) continue ;;
	esac
	if strip_comments "$f" | grep -qE '(^|[^a-zA-Z_])open[[:space:]]*\('; then
		bad_open="$bad_open $f"
	fi
done
checks_run=$((checks_run + 1))
if [ -z "$bad_open" ]; then
	echo "AUDIT OK:   open() tylko w backendach"
else
	echo "AUDIT FAIL: open() poza backendami:$bad_open"
	fail=1
fi

absent_in src/gui_app.c 'pwrite[[:space:]]*\(|O_RDWR|O_WRONLY|O_CREAT|O_TRUNC' \
    'GUI nie otwiera plików ani urządzeń do zapisu'
absent_in src/device_main.c 'open[[:space:]]*\(' 'device_main bez open'
absent_in src/priv_helper.c 'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|pwrite' \
    'pomocnik odczytu bez zapisu'
absent_in src/priv_client.c 'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|pwrite' \
    'klient pomocnika bez zapisu'

# Integralność backendów.
present_in src/image.c 'S_ISREG' 'backend obrazów sprawdza zwykły plik'
present_in src/image.c '!S_ISREG' 'backend obrazów odrzuca nie-pliki'
present_in src/image.c 'pm_image_write_fd' 'wspólny zapis tablicy przez fd'
present_in include/pm_model.h 'PM_LABEL_SECTOR_BYTES 512U' 'etykieta disklabel w jednym sektorze 512 B'
present_in src/image.c 'pwrite_full\(fd, buf, io_len, io_off\)' 'zapis etykiety w sektorze I/O'
present_in src/image.c 'io_off = off - \(off % io_len\)' 'wyrównanie zapisu do sektora fizycznego'
present_in src/image.c 'memcpy\(buf \+ delta, label, sizeof label\)' 'etykieta pod offsetem +512 w sektorze 4K'
present_in src/image.c 'pm_image_verify_label_fd' 'bezpośrednia weryfikacja sektora etykiety'
present_in src/image.c 'offsetof\(struct disklabel, d_partitions\[MAXPARTITIONS\]\)' 'suma kontrolna i długość do 16 partycji'
present_in src/ops.c 'lstat\(path' 'wykonanie obrazu odrzuca symlinki'
present_in src/ops.c 'rename\(tmppath, path\)' 'atomowa podmiana obrazu'
present_in src/ops.c 'verify_reload' 'weryfikacja obrazu ponownym odczytem'
present_in src/ops.c 'PMPLAN 2' 'format planu urządzenia (z tożsamością)'
present_in src/ops.c 'identity=' 'tożsamość nośnika zapisana w planie'
present_in src/identity.c 'OPENPARTED-MEDIUM-1' 'tożsamość liczona z surowych sektorów'
present_in src/device.c 'verify_device_fd' 'weryfikacja tożsamości na deskryptorze'
present_in src/device.c 'descriptor_geometry\(' 'geometria odczytywana z otwartego deskryptora bez ioctl'
present_in src/image.c 'validate_gpt_fd' 'walidacja obu kopii GPT'
present_in src/image.c 'kopia nagłówka niezgodna z głównym' 'spójność primary/backup GPT'
present_in src/pm_types.c 'pm_fs_classify_ext' 'wspólna klasyfikacja ext2/3/4'
present_in src/model.c 'ext2/3/4' 'typ ext niepotwierdzony w GUI'
present_in src/device.c 'PMCHECK precheck=ok full=no' 'uczciwa kontrola wstępna bez root'
present_in src/device.c 'PMCHECK full=ok' 'pełna kontrola z root'
absent_all 'ioctl[[:space:]]*\([^)]*DIOCGDINFO' 'brak ioctl DIOCGDINFO niezgodnego z pledge'
present_in src/ops.c 'pm_disk_fingerprint' 'odcisk tablicy w planie'

# Backend urządzeń.
present_in src/device.c 'geteuid\(\) != 0' 'zapis urządzenia wymaga euid 0 (doas)'
present_in src/device.c 'S_ISCHR' 'urządzenie musi być znakowe'
present_in src/device.c 'pm_device_mounted' 'sprawdzanie zamontowanych partycji'
present_in src/device.c 'pm_plan_load' 'backend chroni plan'
present_in src/device.c 'pm_disk_fingerprint' 'backend chroni odcisk urządzenia'
present_in src/device.c 'pm_image_write_fd' 'zapis tablicy przez wspólny koder'
present_in src/device.c 'pm_image_verify_label_fd' 'weryfikacja sektora disklabel na nośniku'
present_in src/device.c 'bezpośrednia weryfikacja sektora disklabel' 'raportowanie etapu etykiety'
present_in src/device.c 'sektor disklabel na nośniku zweryfikowany' 'rozdzielenie błędu zapisu i błędu jądra'
present_in src/device.c 'apply_partial = 1' 'częściowy zapis raportowany od pierwszej operacji I/O'
present_in src/device.c 'verify_reload' 'ponowny odczyt po zapisie'
present_in src/device.c 'O_NOFOLLOW' 'wynik bez podążania za symlinkiem'
present_in src/device.c 'plan_directory' 'wynik tylko w katalogu planu'
present_in src/device.c 'pm_fs_tool_path\(op->fs, 0\)' 'format przez wykryte narzędzie systemowe'
present_in src/pm_types.c '"/sbin/newfs"' 'newfs dla ffs'
present_in src/pm_types.c '"/sbin/newfs_msdos"' 'newfs_msdos dla FAT'
present_in src/device.c '/sbin/growfs' 'growfs przez narzędzie systemowe'
present_in src/device_main.c 'unveil\(dir, "rwc"\)' 'unveil katalogu planu (zapis i tworzenie wyniku)'
present_in src/device_main.c 'unveil\("/dev", "rw"\)' 'unveil /dev'
present_in src/device_main.c 'stdio rpath wpath cpath proc exec disklabel' \
    'pledge backendu urządzeń'
present_in src/device_main.c 'realpath' 'plan ma ścieżkę bezwzględną'

# doas / GTK.
present_in src/gui_app.c 'app_apply_via_doas' 'GUI uruchamia backend przez doas'
present_in src/gui_app.c '"/usr/bin/doas"' 'używany systemowy doas'
present_in src/gui_app.c 'forkpty' 'PTY: doas nie wymaga xterm'
present_in src/gui_app.c 'closefrom\(3\)' 'doas/backend nie dziedziczy deskryptorów GUI'
present_in src/gui_app.c 'execv\(argv\[0\], argv\)' 'jedno execv doas w procesie PTY'
present_in src/gui_app.c 'argv\[0\] = \(char \*\)"/usr/bin/doas"' 'stała ścieżka doas w execv'
present_in src/gui_app.c 'doas_preflight' 'preflight doas -C'
present_in src/gui_app.c 'doas_needs_password' 'pomijanie hasła przy nopass'
present_in src/gui_app.c '"permit"' 'wynik preflight doas'
present_in src/gui_app.c 'gtk_entry_set_visibility\(GTK_ENTRY\(entry\), FALSE\)' 'pole hasła ukrywa znaki'
present_in src/gui_app.c 'gtk_entry_set_text\(GTK_ENTRY\(entry\), ""\)' 'bufor pola hasła jest czyszczony'
present_in src/gui_app.c 'explicit_bzero\(app->auth_password' 'hasło czyszczone w pamięci'
present_in src/gui_app.c 'gtk_progress_bar_pulse' 'pasek postępu autoryzacji'
present_in src/gui_app.c 'on_auth_child_exit' 'odbiór wyniku backendu'
present_in src/gui_app.c 'app_finish_apply' 'klasyfikacja wyniku backendu'
present_in src/gui_app.c 'PM_RESULT_UNKNOWN_STATE' 'brak wyniku wymusza odczyt dysku'
present_in src/gui_app.c 'pending_started_path' 'znacznik startu backendu w GUI'
present_in src/gui_app.c 'pending_cleanup' 'sprzątanie planu i znacznika w /tmp'
present_in src/gui_app.c 'open\(app->pending_result_path, O_RDONLY \| O_NOFOLLOW\)' 'wynik czytany bez podążania za symlinkiem'
absent_in src/gui_app.c '/usr/X11R6/bin/xterm' 'brak zależności od xterm'
absent_in src/gui_app.c 'xterm -e' 'brak uruchamiania doas przez xterm'
absent_in src/gui_app.c 'setenv|putenv' 'hasło nie trafia do środowiska'
absent_in src/gui_app.c 'auth_password.*argv|argv.*auth_password' 'hasło nie trafia do argv'
absent_in src/gui_app.c 'fprintf[^;]*auth_password|fwrite[^;]*auth_password' 'hasło nie trafia do logów'
present_in src/device.c 'write_started' 'backend zapisuje znacznik startu'
present_in src/device.c 'PMSTARTED' 'format znacznika startu'
present_in src/pm_auth.c 'pm_result_classify' 'wspólna klasyfikacja wyniku'

# Pledge / X11.
present 'stdio rpath wpath cpath unix proc exec prot_exec disklabel tty' \
    'tryby operacyjne mają wpath/cpath na plan i tty dla PTY'
present 'stdio rpath unix proc exec prot_exec disklabel' \
    'tryb demo bez wpath/cpath'
present 'write_mode = mode == PM_MODE_IMAGE' 'wpath/cpath tylko w trybach zapisu'
present 'display_uses_tcp' 'warunkowe DISPLAY TCP'
present 'tcp \? " inet" : ""' 'inet warunkowo'
present_in src/priv_helper.c 'stdio rpath proc exec disklabel' \
    'pomocnik odczytu bez wpath/cpath'
present_in src/priv_helper.c '--check' 'pomocnik ma test dostępu tylko-do-odczytu'
present_in src/priv_helper.c 'device_read=yes' 'test pomocnika potwierdza odczyt'
present_in src/priv_helper.c '_permit_setugid = S_ISGID' 'deklaracja setgid dla libc OpenBSD'
present_in src/priv_helper.c 'execve\(path, argv, envp\)' 'execve z jawnym środowiskiem'
present_in src/priv_helper.c 'PATH=/sbin:/usr/sbin:/bin:/usr/bin' 'stałe środowisko narzędzi'
present_in src/priv_helper.c 'check_tool' 'weryfikacja root-owned narzędzi'
present_in src/priv_helper.c 'run_tool\("/sbin/disklabel", "-n"' 'disklabel -n (bez trwałych zmian)'
present_in src/priv_helper.c 'unveil\("/usr/mdec", "r"\)' 'unveil /usr/mdec dla fdisk'
present_in src/priv_helper.c 'stdio rpath wpath disklabel proc exec' 'execpromises: suma potrzeb disklabel/fdisk'
absent_in src/priv_helper.c '"cpath' 'execpromises bez cpath'
present_in src/priv_client.c '/usr/local/libexec/openbsd-partition-manager/pm-priv-helper' \
    'klient preferuje zainstalowanego pomocnika'
present '--demo' 'obsługa --demo'
present '--read-only' 'obsługa --read-only'
present '--image' 'obsługa --image'
present '--device' 'obsługa --device'

# execv per plik.
check_exec_count() {
	file=$1
	expected=$2
	label=$3
	pattern=${4:-'execv('}
	checks_run=$((checks_run + 1))
	n=$(grep -c "$pattern" "$file" 2>/dev/null || true)
	if [ "$n" = "$expected" ]; then
		echo "AUDIT OK:   $label ($n execv)"
	else
		echo "AUDIT FAIL: $label: oczekiwano $expected, jest $n"
		fail=1
	fi
}
check_exec_count src/detect_openbsd.c 1 'wykrywanie: jedno execv'
check_exec_count src/image.c 1 'obraz/RESIZE: jedno execve z jawnym środowiskiem' 'execve('
present_in src/image.c 'execve\(argv\[0\], argv, envp\)' 'RESIZE: narzędzia z jawnym środowiskiem'
check_exec_count src/device.c 1 'urządzenia: jedno execve (run_tool)' 'execve('
check_exec_count src/priv_client.c 1 'klient: jedno execv (pomocnik)'
check_exec_count src/priv_helper.c 1 'pomocnik: jedno execve (run_tool)' 'execve('
check_exec_count src/gui_app.c 1 'GUI: jedno execv doas w PTY'

checks_run=$((checks_run + 1))
guard_line=$(grep -n 'pm_command_allowed(path, argv)' src/detect_openbsd.c | head -1 | cut -d: -f1)
exec_line=$(grep -n 'execv(path, argv)' src/detect_openbsd.c | head -1 | cut -d: -f1)
if [ -n "$guard_line" ] && [ -n "$exec_line" ] && [ "$guard_line" -lt "$exec_line" ]; then
	echo "AUDIT OK:   kontrola poleceń przed execv"
else
	echo "AUDIT FAIL: brak kontroli przed execv"
	fail=1
fi


# Kontrole kompilacyjne / symboli binarnych (nie do oszukania komentarzem ani makrem).
if [ -f build/device.o ] && [ -f build/gui_app.o ]; then
	nm_absent 'system|popen|execl|execlp|execle|execvp|execvpe|posix_spawn|getpass|readpassphrase' \
	    'brak zakazanych wywołań powłoki/hasła w skompilowanych obiektach' build/*.o
	nm_absent 'pwrite' \
	    'GUI, pomocnik, klient i device_main nie importują pwrite()' \
	    build/gui_app.o build/priv_helper.o build/priv_client.o build/device_main.o
	nm_absent 'open|openat' \
	    'device_main nie importuje open()/openat()' build/device_main.o
	nm_absent 'ioctl' \
	    'device.o i priv_helper.o nie importują ioctl()' \
	    build/device.o build/priv_helper.o
fi

echo "== Audyt: $checks_run sprawdzeń, błędów: $fail =="
if [ "$fail" -ne 0 ]; then
	echo "AUDIT_SOURCE FAIL"
	exit 1
fi
echo "AUDIT_SOURCE PASS"
exit 0
