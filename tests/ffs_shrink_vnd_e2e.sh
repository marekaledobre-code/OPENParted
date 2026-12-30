#!/bin/sh
# Safe, repeatable end-to-end test of OpenBSD FFS SHRINK (and subsequent GROW)
# on a temporary image attached to a script-owned vnd device (OpenBSD 8.0).
#
# Never touches sd*, wd*, or any other physical disk.
# Never invokes doas itself; run manually via doas for the live vnd run,
# or run with --check-only as an unprivileged user (read-only, no vnd, no writes).
set -eu

PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin
export PATH
umask 077

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
EXPECTED_BRANCH="${EXPECTED_BRANCH:-optimize-0.6}"
WORK_BASE="${OPENPARTED_E2E_WORK_BASE:-$REPO/tests/out/ffs-shrink-e2e}"
FFS_VERSIONS="1 2"
SHRINK_MIB=32
MIN_FREE_KB=524288
KEEP_IMAGES=0
CHECK_ONLY=0

RUN_DIR=""
LOG=""
OWNED_VND=""
OWNED_IMG=""
OWNED_IMG_INO=""
OWNED_MNT=""

usage() {
	cat <<EOF
Usage: $0 [options]
  --check-only        Verify prerequisites and safety guards (read-only, no vnd, no writes)
  --ffs 1|2|both      FFS versions to test (default: both)
  --work-base <dir>   Persistent directory outside /tmp (default: $WORK_BASE)
  --keep-images       Keep temporary disk images even when the test passes
  -h, --help          Show this help

Live run (manual, requires root via doas):
  doas $0
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
		--check-only)
			CHECK_ONLY=1
			shift
			;;
		--ffs)
			[ $# -ge 2 ] || { echo "ERROR: --ffs requires an argument" >&2; exit 2; }
			case "$2" in
				1) FFS_VERSIONS="1" ;;
				2) FFS_VERSIONS="2" ;;
				both) FFS_VERSIONS="1 2" ;;
				*) echo "ERROR: --ffs must be 1, 2, or both" >&2; exit 2 ;;
			esac
			shift 2
			;;
		--work-base)
			[ $# -ge 2 ] || { echo "ERROR: --work-base requires an argument" >&2; exit 2; }
			WORK_BASE=$2
			shift 2
			;;
		--keep-images)
			KEEP_IMAGES=1
			shift
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			echo "ERROR: unknown option: $1" >&2
			usage >&2
			exit 2
			;;
	esac
done

ts() {
	date '+%Y-%m-%d %H:%M:%S'
}

log() {
	_msg="[$(ts)] $*"
	printf '%s\n' "$_msg"
	if [ -n "$LOG" ]; then
		printf '%s\n' "$_msg" >>"$LOG"
	fi
}

die() {
	log "ERROR: $*"
	exit 1
}

run_logged() {
	log "CMD: $*"
	_tmp_out="${RUN_DIR}/.cmd.out"
	if "$@" >"$_tmp_out" 2>&1; then
		_rc=0
	else
		_rc=$?
	fi
	if [ -n "$LOG" ]; then
		cat "$_tmp_out" >>"$LOG"
	fi
	cat "$_tmp_out"
	rm -f "$_tmp_out"
	return "$_rc"
}

# --- Safety guards (pure / read-only; testable under --check-only) ---

validate_vnd_name() {
	_dev=$1
	case "$_dev" in
		vnd[0-9]|vnd[0-9][0-9]) ;;
		*) return 1 ;;
	esac
	case "$_dev" in
		sd*|wd*|cd*|fd*) return 1 ;;
	esac
	return 0
}

validate_vnd_nodes() {
	_dev=$1
	validate_vnd_name "$_dev" || return 1
	[ -c "/dev/r${_dev}c" ] && [ -b "/dev/${_dev}c" ]
}

check_vnd_line_free() {
	_dev=$1
	_line=$2
	validate_vnd_name "$_dev" || return 1
	case "$_line" in
		"${_dev}: not in use") return 0 ;;
		*) return 1 ;;
	esac
}

check_vnd_line_owned() {
	_dev=$1
	_img=$2
	_ino=$3
	_line=$4
	validate_vnd_name "$_dev" || return 1
	[ -n "$_img" ] && [ -n "$_ino" ] || return 1
	case "$_ino" in
		*[!0-9]*) return 1 ;;
	esac
	case "$_line" in
		"${_dev}: covering ${_img} on "*"inode ${_ino}"*) return 0 ;;
		*) return 1 ;;
	esac
}

validate_work_base_path() {
	_dir=$1
	[ -n "$_dir" ] || return 1
	case "$_dir" in
		/*) ;;
		*) return 1 ;;
	esac
	case "$_dir" in
		"/"|"/tmp"|"/tmp/"*|"/var/tmp"|"/var/tmp/"*|"/dev"|"/dev/"*) return 1 ;;
		*"/.."|*"/../"*|"/.."*) return 1 ;;
		*" "*|*"	"*|*"|"*|*"%"*) return 1 ;;
	esac
	_nl_cnt=$(printf '%s\n' "$_dir" | wc -l | tr -d ' \t')
	[ "$_nl_cnt" = "1" ] || return 1

	# Walk up to nearest existing directory without writing anything
	_probe=$_dir
	while [ ! -d "$_probe" ]; do
		_parent=${_probe%/*}
		[ -n "$_parent" ] || _parent="/"
		[ "$_parent" != "$_probe" ] || return 1
		_probe=$_parent
	done
	case "$_probe" in
		"/tmp"|"/tmp/"*|"/var/tmp"|"/var/tmp/"*|"/dev"|"/dev/"*) return 1 ;;
	esac

	_df_line=$(df -Pk "$_probe" 2>/dev/null | awk 'NR==2 {print $1 "|" $4 "|" $6}')
	[ -n "$_df_line" ] || return 1
	IFS='|' read -r _fs_dev _avail_kb _mp <<EOF
$_df_line
EOF

	case "$_fs_dev" in
		""|/dev/vnd*|vnd*) return 1 ;;
	esac
	case "$_avail_kb" in
		""|*[!0-9]*) return 1 ;;
	esac
	[ "$_avail_kb" -ge "$MIN_FREE_KB" ] || return 1

	_fstype=$(mount | awk -v mp="$_mp" '$2 == "on" && $3 == mp && $4 == "type" {print $5; exit}')
	case "$_fstype" in
		""|mfs|tmpfs|procfs) return 1 ;;
	esac
	return 0
}

validate_plan_stream() {
	_dev=$1
	_expect_backup=${2:-}
	validate_vnd_name "$_dev" || return 1
	awk -v dev="$_dev" -v bdir="$_expect_backup" '
		function hexval(ch,    p) {
			p = index("0123456789ABCDEF", toupper(ch))
			return p > 0 ? p - 1 : -1
		}
		function unescape(s,    out, i, n, c, h1, h2) {
			out = ""
			n = length(s)
			for (i = 1; i <= n; i++) {
				c = substr(s, i, 1)
				if (c == "%") {
					if (i + 2 > n) {
						bad = 1
						return ""
					}
					h1 = hexval(substr(s, i + 1, 1))
					h2 = hexval(substr(s, i + 2, 1))
					if (h1 < 0 || h2 < 0) {
						bad = 1
						return ""
					}
					out = out sprintf("%c", h1 * 16 + h2)
					i += 2
				} else {
					out = out c
				}
			}
			return out
		}
		function is_temp_path(p) {
			return (p == "/tmp" || substr(p, 1, 5) == "/tmp/" ||
			    p == "/var/tmp" || substr(p, 1, 9) == "/var/tmp/")
		}
		BEGIN { dev_ok = 0; dev_bad = 0; op_seen = 0; b_ok = (bdir == ""); bad = 0; }
		/^device=/ {
			val = substr($0, 8)
			if (val == dev) dev_ok++
			else dev_bad++
		}
		/^op=/ {
			op_seen++
			nfields = split(substr($0, 4), fields, "|")
			bcount = 0
			for (fi = 1; fi <= nfields; fi++) {
				if (substr(fields[fi], 1, 7) == "backup=") {
					bcount++
					raw_b = substr(fields[fi], 8)
					dec_b = unescape(raw_b)
					if (bad || dec_b == "" || is_temp_path(dec_b))
						bad = 1
					else if (bdir != "" && dec_b == bdir)
						b_ok = 1
					else if (bdir != "")
						bad = 1
				}
			}
			if (bdir != "" && bcount != 1)
				bad = 1
		}
		END {
			if (bad == 0 && dev_ok == 1 && dev_bad == 0 && op_seen == 1 && b_ok == 1)
				exit 0
			exit 1
		}
	'
}

validate_plan_file() {
	_dev=$1
	_plan=$2
	_expect_backup=${3:-}
	[ -f "$_plan" ] && [ ! -L "$_plan" ] || return 1
	validate_plan_stream "$_dev" "$_expect_backup" <"$_plan"
}

check_prerequisites() {
	_fail=0
	_os=$(uname -s)
	if [ "$_os" = "OpenBSD" ]; then
		echo "PREQ OK   OS: $(uname -srm)"
	else
		echo "PREQ FAIL OS: expected OpenBSD, got $_os"
		_fail=1
	fi

	if [ -d "$REPO/.git" ]; then
		_branch=$(git -c safe.directory="$REPO" -C "$REPO" branch --show-current 2>/dev/null || true)
		if [ "$_branch" = "$EXPECTED_BRANCH" ]; then
			echo "PREQ OK   git branch: $_branch ($(git -c safe.directory="$REPO" -C "$REPO" rev-parse --short HEAD))"
		else
			echo "PREQ FAIL git branch: expected '$EXPECTED_BRANCH', current is '${_branch:-detached}'"
			_fail=1
		fi
	else
		echo "PREQ FAIL repository not found: $REPO"
		_fail=1
	fi

	_tools_miss=0
	for _tool in vnconfig disklabel newfs fsck_ffs growfs dump restore dumpfs \
	    mount umount sha256 stat chflags diff dd mktemp awk sed sort find grep git; do
		if ! command -v "$_tool" >/dev/null 2>&1; then
			echo "PREQ FAIL missing required tool: $_tool"
			_tools_miss=1
			_fail=1
		fi
	done
	if [ "$_tools_miss" -eq 0 ]; then
		echo "PREQ OK   all required OpenBSD tools present in PATH"
	fi

	for _bin in "$REPO/bin/pm-device-backend" "$REPO/tests/ffs_grow_plan" "$REPO/tests/resize_device_plan"; do
		if [ -x "$_bin" ]; then
			echo "PREQ OK   binary executable: $_bin"
		else
			echo "PREQ FAIL missing or non-executable binary: $_bin"
			_fail=1
		fi
	done

	if [ -x "$REPO/bin/pm-device-backend" ]; then
		_ver=$("$REPO/bin/pm-device-backend" --version 2>/dev/null || true)
		case "$_ver" in
			*0.6.0-dev*)
				echo "PREQ OK   pm-device-backend version: $_ver"
				;;
			*)
				echo "PREQ FAIL pm-device-backend version mismatch: '${_ver:-unknown}' (expected 0.6.0-dev)"
				_fail=1
				;;
		esac
	fi

	if [ -d "$REPO/src" ] && [ -x "$REPO/bin/pm-device-backend" ] && \
	    [ -x "$REPO/tests/ffs_grow_plan" ] && [ -x "$REPO/tests/resize_device_plan" ]; then
		_stale=0
		for _src in "$REPO/src/device.c" "$REPO/src/ops.c" "$REPO/src/device_main.c"; do
			if [ -f "$_src" ] && [ "$_src" -nt "$REPO/bin/pm-device-backend" ]; then
				echo "PREQ FAIL stale bin/pm-device-backend (older than $_src)"
				_stale=1
			fi
		done
		for _src in "$REPO/src/device.c" "$REPO/src/ops.c" "$REPO/tests/resize_device_plan.c"; do
			if [ -f "$_src" ] && [ "$_src" -nt "$REPO/tests/resize_device_plan" ]; then
				echo "PREQ FAIL stale tests/resize_device_plan (older than $_src)"
				_stale=1
			fi
		done
		for _src in "$REPO/src/device.c" "$REPO/src/ops.c" "$REPO/tests/ffs_grow_plan.c"; do
			if [ -f "$_src" ] && [ "$_src" -nt "$REPO/tests/ffs_grow_plan" ]; then
				echo "PREQ FAIL stale tests/ffs_grow_plan (older than $_src)"
				_stale=1
			fi
		done
		if [ "$_stale" -eq 0 ]; then
			echo "PREQ OK   binaries up to date with source timestamps"
		else
			echo "PREQ HINT rebuild: make -C $REPO bin/pm-device-backend tests/ffs_grow_plan tests/resize_device_plan"
			_fail=1
		fi
	fi

	if validate_work_base_path "$WORK_BASE"; then
		echo "PREQ OK   persistent work-base valid: $WORK_BASE"
	else
		echo "PREQ FAIL invalid or non-persistent work-base: $WORK_BASE"
		_fail=1
	fi

	_vnd_cnt=0
	for _raw in /dev/rvnd*c; do
		[ -c "$_raw" ] || continue
		_name=${_raw##*/r}
		_name=${_name%c}
		if validate_vnd_nodes "$_name"; then
			_vnd_cnt=$((_vnd_cnt + 1))
		fi
	done
	if [ "$_vnd_cnt" -gt 0 ]; then
		echo "PREQ OK   found $_vnd_cnt vnd device node(s) in /dev"
	else
		echo "PREQ FAIL no usable /dev/rvnd*c nodes found"
		_fail=1
	fi

	return "$_fail"
}

run_safety_selftest() {
	_sf=0
	_check() {
		_label=$1
		shift
		if "$@"; then
			echo "SAFE OK   $_label"
		else
			echo "SAFE FAIL $_label"
			_sf=1
		fi
	}
	_check_reject() {
		_label=$1
		shift
		if "$@"; then
			echo "SAFE FAIL $_label (unexpectedly accepted)"
			_sf=1
		else
			echo "SAFE OK   $_label"
		fi
	}

	echo "=== Safety guard self-test (read-only, no vnd, no writes) ==="
	_check        "accept vnd0" validate_vnd_name vnd0
	_check        "accept vnd3" validate_vnd_name vnd3
	_check_reject "reject physical disk sd0" validate_vnd_name sd0
	_check_reject "reject physical disk sd1" validate_vnd_name sd1
	_check_reject "reject physical disk wd0" validate_vnd_name wd0
	_check_reject "reject partition vnd0a" validate_vnd_name vnd0a
	_check_reject "reject empty device" validate_vnd_name ""
	_check_reject "reject bare vnd" validate_vnd_name vnd
	_check_reject "reject path traversal ../vnd0" validate_vnd_name ../vnd0

	_check        "accept persistent work-base $WORK_BASE" validate_work_base_path "$WORK_BASE"
	_check_reject "reject /tmp" validate_work_base_path /tmp
	_check_reject "reject /tmp/sub" validate_work_base_path /tmp/sub
	_check_reject "reject /var/tmp" validate_work_base_path /var/tmp
	_check_reject "reject /var/tmp/sub" validate_work_base_path /var/tmp/sub
	_check_reject "reject relative work-base" validate_work_base_path rel/dir
	_check_reject "reject .. traversal" validate_work_base_path /mnt/e2e-test/../tmp
	_check_reject "reject pipe char in work-base" validate_work_base_path "/mnt/e2e-test/bad|dir"
	_check_reject "reject percent char in work-base" validate_work_base_path "/mnt/e2e-test/bad%dir"
	_check_reject "reject /dev path" validate_work_base_path /dev/shm

	_check        "free vnd line accepted" check_vnd_line_free vnd2 "vnd2: not in use"
	_check_reject "busy vnd line rejected as free" check_vnd_line_free vnd2 "vnd2: covering /tmp/x on sd0d, inode 12"
	_check_reject "non-vnd free line rejected" check_vnd_line_free sd0 "sd0: not in use"

	_check        "owned vnd line accepted" check_vnd_line_owned vnd2 "/mnt/e2e-test/a.img" "4242" "vnd2: covering /mnt/e2e-test/a.img on sd0l, inode 4242"
	_check_reject "wrong inode rejected" check_vnd_line_owned vnd2 "/mnt/e2e-test/a.img" "4242" "vnd2: covering /mnt/e2e-test/a.img on sd0l, inode 9999"
	_check_reject "wrong image path rejected" check_vnd_line_owned vnd2 "/mnt/e2e-test/a.img" "4242" "vnd2: covering /mnt/e2e-test/b.img on sd0l, inode 4242"
	_check_reject "unconfigured vnd rejected as owned" check_vnd_line_owned vnd2 "/mnt/e2e-test/a.img" "4242" "vnd2: not in use"
	_check_reject "physical disk rejected as owned" check_vnd_line_owned sd0 "/mnt/e2e-test/a.img" "4242" "sd0: covering /mnt/e2e-test/a.img on sd0l, inode 4242"

	if printf 'PMPLAN 2\ndevice=vnd2\nop=kind=3|backup=/mnt/e2e-test/b\n' | \
	    validate_plan_stream vnd2 /mnt/e2e-test/b; then
		echo "SAFE OK   validate_plan_stream accepts vnd2 + persistent backup"
	else
		echo "SAFE FAIL validate_plan_stream rejected valid vnd2 plan"
		_sf=1
	fi
	if printf 'PMPLAN 2\ndevice=sd0\nop=kind=3|backup=/mnt/e2e-test/b\n' | \
	    validate_plan_stream vnd2 /mnt/e2e-test/b; then
		echo "SAFE FAIL validate_plan_stream accepted sd0 plan"
		_sf=1
	else
		echo "SAFE OK   validate_plan_stream rejects sd0 plan"
	fi
	if printf 'PMPLAN 2\ndevice=wd0\nop=kind=3|backup=/mnt/e2e-test/b\n' | \
	    validate_plan_stream vnd2 /mnt/e2e-test/b; then
		echo "SAFE FAIL validate_plan_stream accepted wd0 plan"
		_sf=1
	else
		echo "SAFE OK   validate_plan_stream rejects wd0 plan"
	fi
	if printf 'PMPLAN 2\ndevice=vnd2\nop=kind=3|backup=/tmp/bad\n' | \
	    validate_plan_stream vnd2 /mnt/e2e-test/b; then
		echo "SAFE FAIL validate_plan_stream accepted /tmp backup"
		_sf=1
	else
		echo "SAFE OK   validate_plan_stream rejects /tmp backup"
	fi
	if printf 'PMPLAN 2\ndevice=vnd2\nop=kind=3|backup=%%2Fmnt%%2Fe2e-test%%2Fb\n' | \
	    validate_plan_stream vnd2 /mnt/e2e-test/b; then
		echo "SAFE OK   validate_plan_stream accepts percent-encoded pm_plan_save backup"
	else
		echo "SAFE FAIL validate_plan_stream rejected percent-encoded backup"
		_sf=1
	fi
	if printf 'PMPLAN 2\ndevice=vnd2\nop=kind=3|backup=%%2Ftmp%%2Fbad\n' | \
	    validate_plan_stream vnd2 /tmp/bad; then
		echo "SAFE FAIL validate_plan_stream accepted percent-encoded /tmp backup"
		_sf=1
	else
		echo "SAFE OK   validate_plan_stream rejects percent-encoded /tmp backup"
	fi
	if printf 'PMPLAN 2\ndevice=vnd2\nop=kind=3|backup=%%2Fvar%%2Ftmp%%2Fbad\n' | \
	    validate_plan_stream vnd2 /var/tmp/bad; then
		echo "SAFE FAIL validate_plan_stream accepted percent-encoded /var/tmp backup"
		_sf=1
	else
		echo "SAFE OK   validate_plan_stream rejects percent-encoded /var/tmp backup"
	fi
	if printf 'PMPLAN 2\ndevice=vnd2\nop=kind=3|backup=%%ZZbad\n' | \
	    validate_plan_stream vnd2 /mnt/e2e-test/b; then
		echo "SAFE FAIL validate_plan_stream accepted malformed percent escape"
		_sf=1
	else
		echo "SAFE OK   validate_plan_stream rejects malformed percent escape"
	fi

	echo "=== Prerequisite check (read-only) ==="
	_pf=0
	if ! check_prerequisites; then
		_pf=1
	fi
	if [ "$(id -u)" = "0" ]; then
		echo "PREQ OK   running as root (euid 0)"
	else
		echo "PREQ INFO running unprivileged (uid=$(id -u)); live vnd run requires manual doas"
	fi

	if [ "$_sf" -ne 0 ]; then
		echo "CHECK_ONLY RESULT: SAFETY_FAIL"
		return 1
	fi
	if [ "$_pf" -ne 0 ]; then
		echo "CHECK_ONLY RESULT: SAFETY_OK_PREREQ_MISSING"
		return 3
	fi
	echo "CHECK_ONLY RESULT: ALL_OK"
	return 0
}

if [ "$CHECK_ONLY" -eq 1 ]; then
	run_safety_selftest
	exit $?
fi

# --- Live execution guards (only reached without --check-only) ---

if [ "$(id -u)" != "0" ]; then
	echo "ERROR: live vnd test requires root privileges; run manually via doas (script never invokes doas)." >&2
	echo "HINT:  $0 --check-only   (read-only safety and prerequisite check)" >&2
	exit 1
fi
unset DOAS_USER

if ! check_prerequisites; then
	echo "ERROR: prerequisites not met; aborting before creating images or attaching vnd." >&2
	exit 1
fi

# --- Resource ownership helpers ---

assert_owned_vnd() {
	[ -n "$OWNED_VND" ] && [ -n "$OWNED_IMG" ] && [ -n "$OWNED_IMG_INO" ] || \
		die "no owned vnd device active"
	validate_vnd_nodes "$OWNED_VND" || die "invalid vnd device: $OWNED_VND"
	_state=$(vnconfig -l "$OWNED_VND" 2>/dev/null || true)
	check_vnd_line_owned "$OWNED_VND" "$OWNED_IMG" "$OWNED_IMG_INO" "$_state" || \
		die "vnd ownership check failed for $OWNED_VND (state: $_state)"
}

attach_free_vnd() {
	_img=$1
	[ -f "$_img" ] && [ ! -L "$_img" ] || die "image missing or symlink: $_img"
	[ -z "$OWNED_VND" ] || die "already own $OWNED_VND"
	_ino=$(stat -f '%i' "$_img")
	_mounts=$(mount)
	_chosen=""
	for _raw in /dev/rvnd*c; do
		[ -c "$_raw" ] || continue
		_cand=${_raw##*/r}
		_cand=${_cand%c}
		validate_vnd_nodes "$_cand" || continue
		_state=$(vnconfig -l "$_cand" 2>/dev/null || true)
		check_vnd_line_free "$_cand" "$_state" || continue
		case "$_mounts" in
			*"/dev/${_cand}"*) continue ;;
		esac
		vnconfig "$_cand" "$_img"
		_after=$(vnconfig -l "$_cand" 2>/dev/null || true)
		if ! check_vnd_line_owned "$_cand" "$_img" "$_ino" "$_after"; then
			die "post-attach verification failed for $_cand (state: $_after)"
		fi
		OWNED_VND=$_cand
		OWNED_IMG=$_img
		OWNED_IMG_INO=$_ino
		_chosen=$_cand
		break
	done
	[ -n "$_chosen" ] || die "no free vnd device available"
	log "Attached free vnd: $OWNED_VND -> $OWNED_IMG (inode $OWNED_IMG_INO)"
}

mount_owned_part() {
	_mode=$1
	_dir=$2
	assert_owned_vnd
	[ -z "$OWNED_MNT" ] || die "mount point already active: $OWNED_MNT"
	case "$_mode" in
		rw) mount -o nodev,nosuid "/dev/${OWNED_VND}a" "$_dir" ;;
		ro) mount -r -o nodev,nosuid,noexec "/dev/${OWNED_VND}a" "$_dir" ;;
		*) die "invalid mount mode: $_mode" ;;
	esac
	OWNED_MNT=$_dir
}

umount_owned_part() {
	[ -n "$OWNED_MNT" ] || return 0
	if mount | grep -q "^/dev/${OWNED_VND}a on ${OWNED_MNT} "; then
		umount "$OWNED_MNT"
	fi
	OWNED_MNT=""
}

detach_owned_vnd() {
	[ -n "$OWNED_VND" ] || return 0
	assert_owned_vnd
	vnconfig -u "$OWNED_VND"
	log "Detached owned vnd: $OWNED_VND"
	OWNED_VND=""
	OWNED_IMG=""
	OWNED_IMG_INO=""
}

cleanup() {
	_rc=$?
	set +e
	if [ -n "$OWNED_MNT" ] && [ -n "$OWNED_VND" ]; then
		if mount | grep -q "^/dev/${OWNED_VND}a on ${OWNED_MNT} "; then
			log "Cleanup: unmounting $OWNED_MNT"
			umount "$OWNED_MNT"
		fi
		OWNED_MNT=""
	fi
	if [ -n "$OWNED_VND" ]; then
		_state=$(vnconfig -l "$OWNED_VND" 2>/dev/null || true)
		if check_vnd_line_owned "$OWNED_VND" "$OWNED_IMG" "$OWNED_IMG_INO" "$_state"; then
			log "Cleanup: detaching owned $OWNED_VND"
			vnconfig -u "$OWNED_VND"
		else
			log "Cleanup: refusing to detach $OWNED_VND (ownership mismatch: $_state)"
		fi
		OWNED_VND=""
		OWNED_IMG=""
		OWNED_IMG_INO=""
	fi
	if [ -n "$RUN_DIR" ] && [ -d "$RUN_DIR" ]; then
		if [ "$_rc" -ne 0 ]; then
			log "RESULT=FAIL (rc=$_rc) — preserved full directory and image(s) for inspection:"
			log "  RUN_DIR=$RUN_DIR"
			log "  LOG=$LOG"
			log "  IMAGES=$RUN_DIR/images"
			log "  BACKUP=$RUN_DIR/backup"
			log "  PLANS=$RUN_DIR/plans"
		else
			rmdir "$RUN_DIR/mnt" 2>/dev/null || true
			if [ "$KEEP_IMAGES" -eq 0 ]; then
				rm -f "$RUN_DIR/images/"*.img 2>/dev/null || true
				rmdir "$RUN_DIR/images" 2>/dev/null || true
			fi
			log "RESULT=PASS — log saved at $LOG"
		fi
	fi
	exit "$_rc"
}
trap cleanup EXIT INT TERM HUP

# --- Test data & verification helpers ---

populate_dataset() {
	_root=$1
	_ver=$2
	mkdir -m 0750 "$_root/sub" "$_root/sub/deep"
	printf 'OPENParted FFS%s shrink/grow E2E text payload\n' "$_ver" >"$_root/sub/a.txt"
	chmod 0640 "$_root/sub/a.txt"
	printf '#!/bin/sh\necho ffs%s-ok\n' "$_ver" >"$_root/sub/run.sh"
	chmod 0755 "$_root/sub/run.sh"
	printf 'nested-deep-file-%s\n' "$_ver" >"$_root/sub/deep/leaf.txt"
	chmod 0600 "$_root/sub/deep/leaf.txt"
	: >"$_root/empty.dat"
	chmod 0644 "$_root/empty.dat"
	# 4 MiB deterministic binary payload (fast, non-zero, verifiable by SHA-256)
	awk -v v="$_ver" 'BEGIN {
		s = "OPENPARTED-FFS" v "-PAYLOAD-0123456789abcdef-BLOCK-DATA-LINE-END\n"
		for (i = 0; i < 65536; i++) printf "%06d %s", i, s
	}' | dd bs=65536 count=64 of="$_root/payload4m.bin" 2>/dev/null
	chmod 0644 "$_root/payload4m.bin"
	printf 'shared-hardlink-content-ffs%s\n' "$_ver" >"$_root/hl1.txt"
	chmod 0644 "$_root/hl1.txt"
	ln "$_root/hl1.txt" "$_root/hl2.txt"
	ln -s "sub/a.txt" "$_root/sym_a"
	if command -v python3 >/dev/null 2>&1; then
		python3 -c 'import os,sys; os.utime(sys.argv[1], (1705318496, 1705318496), follow_symlinks=False)' "$_root/sym_a"
	fi
	printf 'bsd-nodump-flag-test-ffs%s\n' "$_ver" >"$_root/nodump.txt"
	chmod 0644 "$_root/nodump.txt"
	_nonroot="${DOAS_USER:-${SUDO_USER:-nobody}}"
	if [ "$_nonroot" != "root" ] && id "$_nonroot" >/dev/null 2>&1; then
		_nonroot_grp=$(id -gn "$_nonroot" 2>/dev/null || echo "$_nonroot")
		printf 'owned-by-nonroot-ffs%s\n' "$_ver" >"$_root/owned.txt"
		chmod 0640 "$_root/owned.txt"
		chown "${_nonroot}:${_nonroot_grp}" "$_root/owned.txt"
		touch -t 202401151234.56 "$_root/owned.txt"
	fi
	# Set deterministic mtimes bottom-up (files first, then directories)
	touch -t 202401151234.56 \
		"$_root/sub/deep/leaf.txt" \
		"$_root/sub/a.txt" \
		"$_root/sub/run.sh" \
		"$_root/empty.dat" \
		"$_root/payload4m.bin" \
		"$_root/hl1.txt" \
		"$_root/nodump.txt"
	chflags nodump "$_root/nodump.txt"
	touch -t 202401151234.56 "$_root/sub/deep"
	touch -t 202401151234.56 "$_root/sub"
}

manifest_tree() {
	_root=$1
	_out=$2
	(
		cd "$_root"
		find . | LC_ALL=C sort | while IFS= read -r _p; do
			[ "$_p" = "." ] && continue
			_meta=$(stat -f '%HT|%Mp%Lp|%u|%g|%z|%m|%f|%l|%i|%Y' "$_p")
			if [ -f "$_p" ] && [ ! -L "$_p" ]; then
				_sha=$(sha256 -q "$_p")
			else
				_sha="-"
			fi
			printf '%s|%s|%s\n' "$_p" "$_meta" "$_sha"
		done
	) | awk -F'|' '
		{
			p=$1; typ=$2; mode=$3; uid=$4; gid=$5; sz=$6; mt=$7; flg=$8; nl=$9; ino=$10; tgt=$11; sha=$12
			if (typ == "Directory") {
				sz = "0"; nl = "0"; hl = "-"
			} else if ((nl + 0) > 1) {
				if (!(ino in first)) first[ino] = p
				hl = "HL:" first[ino]
			} else {
				hl = "-"
			}
			printf "%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s\n",
			    p, typ, mode, uid, gid, sz, mt, flg, nl, hl, tgt, sha
		}
	' >"$_out"
}

read_label_part_a_bytes() {
	_dev=$1
	disklabel "$_dev" | awk '
		/^bytes\/sector:/ { ss = $2 }
		/^[[:space:]]*a:/ { sec = $2 }
		END {
			if (ss > 0 && sec > 0) printf "%.0f\n", ss * sec
			else exit 1
		}
	'
}

read_dumpfs_info() {
	_raw=$1
	dumpfs "$_raw" | head -n 30 | awk '
		/^magic[[:space:]]/ {
			if (index($0, "(FFS1)") > 0) ver = "1"
			else if (index($0, "(FFS2)") > 0) ver = "2"
		}
		{
			for (i = 1; i < NF; i++) {
				if ($i == "size" && sz == "" && $(i+1) ~ /^[0-9]+$/) sz = $(i+1)
				if ($i == "fsize" && fsz == "" && $(i+1) ~ /^[0-9]+$/) fsz = $(i+1)
			}
		}
		END {
			if (ver != "" && sz > 0 && fsz > 0)
				printf "%s:%.0f\n", ver, sz * fsz
			else
				exit 1
		}
	'
}

# --- Setup run workspace on persistent filesystem ---

mkdir -p "$WORK_BASE"
RUN_DIR=$(mktemp -d "$WORK_BASE/run-$(date '+%Y%m%d-%H%M%S').XXXXXX")
chmod 0700 "$RUN_DIR"
mkdir -m 0700 "$RUN_DIR/images" "$RUN_DIR/backup" "$RUN_DIR/mnt" "$RUN_DIR/plans" "$RUN_DIR/manifests"
LOG="$RUN_DIR/run.log"
: >"$LOG"
chmod 0600 "$LOG"

log "=== OpenBSD FFS SHRINK + GROW E2E on private vnd ==="
log "HOST=$(hostname) OS=$(uname -srm)"
log "REPO=$REPO BRANCH=$(git -c safe.directory="$REPO" -C "$REPO" branch --show-current) COMMIT=$(git -c safe.directory="$REPO" -C "$REPO" rev-parse --short HEAD)"
log "RUN_DIR=$RUN_DIR FFS_VERSIONS=[$FFS_VERSIONS] SHRINK_MIB=$SHRINK_MIB"

export PM_PRIV_HELPER="$REPO/bin/pm-priv-helper"

for VER in $FFS_VERSIONS; do
	log "================ FFS$VER E2E START ================"
	IMG="$RUN_DIR/images/ffs${VER}.img"
	dd if=/dev/zero of="$IMG" bs=1 count=0 seek=536870912 2>/dev/null
	run_logged "$REPO/tests/ffs_grow_plan" seed "$IMG"
	attach_free_vnd "$IMG"
	assert_owned_vnd

	run_logged disklabel -c "$OWNED_VND"
	run_logged newfs -O "$VER" -f 2048 -b 16384 "/dev/r${OWNED_VND}a"

	# Populate test data & metadata
	mount_owned_part rw "$RUN_DIR/mnt"
	populate_dataset "$RUN_DIR/mnt" "$VER"
	umount_owned_part

	# Baseline manifest (RO mount) + baseline fsck + geometry
	MANIFEST_BEFORE="$RUN_DIR/manifests/ffs${VER}_before.txt"
	mount_owned_part ro "$RUN_DIR/mnt"
	manifest_tree "$RUN_DIR/mnt" "$MANIFEST_BEFORE"
	umount_owned_part
	log "Baseline manifest entries: $(wc -l <"$MANIFEST_BEFORE" | tr -d ' \t')"

	run_logged fsck_ffs -fn "/dev/r${OWNED_VND}a"
	PART_BEFORE=$(read_label_part_a_bytes "$OWNED_VND")
	DUMP_BEFORE=$(read_dumpfs_info "/dev/r${OWNED_VND}a")
	FFS_VER_BEFORE=${DUMP_BEFORE%%:*}
	FFS_BYTES_BEFORE=${DUMP_BEFORE#*:}
	[ "$FFS_VER_BEFORE" = "$VER" ] || die "FFS$VER baseline dumpfs magic mismatch: $DUMP_BEFORE"
	log "Baseline geometry: part=${PART_BEFORE} B ffs=${FFS_BYTES_BEFORE} B (FFS${FFS_VER_BEFORE})"

	# --- Phase 1: SHRINK (64 MiB -> SHRINK_MIB) ---
	SHRINK_DIR="$RUN_DIR/plans/ffs${VER}-shrink"
	mkdir -m 0700 "$SHRINK_DIR"
	SHRINK_PLAN="$SHRINK_DIR/plan"
	BACKUP_DIR="$RUN_DIR/backup"

	assert_owned_vnd
	run_logged "$REPO/tests/resize_device_plan" "$OWNED_VND" "$SHRINK_PLAN" "$SHRINK_MIB" "$BACKUP_DIR"

	validate_plan_file "$OWNED_VND" "$SHRINK_PLAN" "$BACKUP_DIR" || \
		die "shrink plan safety validation failed: $SHRINK_PLAN"

	run_logged "$REPO/bin/pm-device-backend" --check "$SHRINK_PLAN"
	run_logged "$REPO/bin/pm-device-backend" --apply "$SHRINK_PLAN"

	[ -f "$SHRINK_DIR/result" ] || die "missing backend result file: $SHRINK_DIR/result"
	log "Shrink result: $(tr '\n' ' ' <"$SHRINK_DIR/result")"
	grep -q '^status=ok$' "$SHRINK_DIR/result" || die "shrink backend did not report status=ok"
	grep -q '^partial=0$' "$SHRINK_DIR/result" || die "shrink backend did not report partial=0"
	grep -q 'SHRINK FFS' "$SHRINK_DIR/result" || die "shrink backend result missing SHRINK FFS summary"

	# Verify backup cleanup after successful shrink
	_leftover=$(find "$BACKUP_DIR" -maxdepth 1 -name 'pm-ffs-shrink.*' 2>/dev/null | head -n 1 || true)
	[ -z "$_leftover" ] || die "leftover shrink backup directory after success: $_leftover"

	# Independent fsck, geometry, and full data+metadata verification after SHRINK
	run_logged fsck_ffs -fn "/dev/r${OWNED_VND}a"
	PART_SHRUNK=$(read_label_part_a_bytes "$OWNED_VND")
	DUMP_SHRUNK=$(read_dumpfs_info "/dev/r${OWNED_VND}a")
	FFS_VER_SHRUNK=${DUMP_SHRUNK%%:*}
	FFS_BYTES_SHRUNK=${DUMP_SHRUNK#*:}
	TARGET_BYTES=$((SHRINK_MIB * 1048576))
	log "Post-shrink geometry: part=${PART_SHRUNK} B ffs=${FFS_BYTES_SHRUNK} B (FFS${FFS_VER_SHRUNK})"

	[ "$FFS_VER_SHRUNK" = "$VER" ] || die "FFS version changed after shrink: $FFS_VER_SHRUNK != $VER"
	[ "$PART_SHRUNK" -eq "$TARGET_BYTES" ] || die "shrunk partition size $PART_SHRUNK != $TARGET_BYTES"
	[ "$FFS_BYTES_SHRUNK" -gt 0 ] && [ "$FFS_BYTES_SHRUNK" -le "$TARGET_BYTES" ] && \
		[ "$FFS_BYTES_SHRUNK" -lt "$FFS_BYTES_BEFORE" ] || \
		die "shrunk FFS size invalid: before=$FFS_BYTES_BEFORE after=$FFS_BYTES_SHRUNK target=$TARGET_BYTES"

	MANIFEST_SHRUNK="$RUN_DIR/manifests/ffs${VER}_after_shrink.txt"
	mount_owned_part ro "$RUN_DIR/mnt"
	manifest_tree "$RUN_DIR/mnt" "$MANIFEST_SHRUNK"
	umount_owned_part
	run_logged diff -u "$MANIFEST_BEFORE" "$MANIFEST_SHRUNK"
	log "FFS$VER SHRINK data + metadata + fsck verification PASS"

	# --- Phase 2: Subsequent GROW (resize bounds + growfs) ---
	GROW_DIR="$RUN_DIR/plans/ffs${VER}-grow"
	mkdir -m 0700 "$GROW_DIR"
	GROW_PLAN="$GROW_DIR/plan"

	assert_owned_vnd
	run_logged "$REPO/tests/ffs_grow_plan" "$OWNED_VND" resize "$GROW_PLAN"
	validate_plan_file "$OWNED_VND" "$GROW_PLAN" || \
		die "grow plan safety validation failed: $GROW_PLAN"

	run_logged "$REPO/bin/pm-device-backend" --check "$GROW_PLAN"
	run_logged "$REPO/bin/pm-device-backend" --apply "$GROW_PLAN"

	[ -f "$GROW_DIR/result" ] || die "missing grow result file: $GROW_DIR/result"
	log "Grow result: $(tr '\n' ' ' <"$GROW_DIR/result")"
	grep -q '^status=ok$' "$GROW_DIR/result" || die "grow backend did not report status=ok"
	grep -q '^partial=0$' "$GROW_DIR/result" || die "grow backend did not report partial=0"

	run_logged "$REPO/tests/ffs_grow_plan" "$OWNED_VND" verify
	run_logged fsck_ffs -fn "/dev/r${OWNED_VND}a"
	PART_GROWN=$(read_label_part_a_bytes "$OWNED_VND")
	DUMP_GROWN=$(read_dumpfs_info "/dev/r${OWNED_VND}a")
	FFS_VER_GROWN=${DUMP_GROWN%%:*}
	FFS_BYTES_GROWN=${DUMP_GROWN#*:}
	log "Post-grow geometry: part=${PART_GROWN} B ffs=${FFS_BYTES_GROWN} B (FFS${FFS_VER_GROWN})"

	[ "$FFS_VER_GROWN" = "$VER" ] || die "FFS version changed after grow: $FFS_VER_GROWN != $VER"
	[ "$PART_GROWN" -gt "$PART_SHRUNK" ] || die "grown partition size $PART_GROWN <= $PART_SHRUNK"
	[ "$FFS_BYTES_GROWN" -gt "$FFS_BYTES_SHRUNK" ] || die "grown FFS size $FFS_BYTES_GROWN <= $FFS_BYTES_SHRUNK"

	MANIFEST_GROWN="$RUN_DIR/manifests/ffs${VER}_after_grow.txt"
	mount_owned_part ro "$RUN_DIR/mnt"
	manifest_tree "$RUN_DIR/mnt" "$MANIFEST_GROWN"
	umount_owned_part
	run_logged diff -u "$MANIFEST_BEFORE" "$MANIFEST_GROWN"
	log "FFS$VER GROW data + metadata + fsck verification PASS"

	detach_owned_vnd
	if [ "$KEEP_IMAGES" -eq 0 ]; then
		rm -f "$IMG"
	fi
	log "================ FFS$VER E2E PASS ================"
done

log "ALL REQUESTED FFS SHRINK + GROW E2E TESTS PASSED"
