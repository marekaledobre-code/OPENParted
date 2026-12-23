#!/bin/sh
# Install only the tested read-only helper. Does not change doas policy or disks.
set -eu
ROOT=/home/jeruba/projects/openbsd-partition-manager-deepcode
TARGET=/usr/local/libexec/openbsd-partition-manager/pm-priv-helper
EXPECTED=ef1bd72f95ab62eca71cc7f3c36a75ec3b128652dfc37aaae1e413e54007a06f
cd "$ROOT"
[ "$(sha256 -q bin/pm-priv-helper)" = "$EXPECTED" ] || {
    echo "Helper differs from the tested release; rebuild and retest before installation." >&2
    exit 1
}
[ "$#" -gt 0 ] || set -- --check
case "$1" in
--check)
    [ -f "$TARGET" ] && [ "$(sha256 -q "$TARGET")" = "$EXPECTED" ] || {
        echo "Installed helper is older than this release. Run: $ROOT/install-resize-helper.sh --install" >&2
        exit 1
    }
    [ "$(stat -f '%Su:%Sg:%p' "$TARGET")" = root:operator:102755 ] || {
        echo "Installed helper must be root:operator, mode 2755, on a filesystem allowing setgid." >&2
        exit 1
    }
    "$TARGET" --capabilities | grep -q 'read_only=1'
    echo "RESIZE_HELPER_INSTALL PASS"
    ;;
--install)
    if [ "$(id -u)" != 0 ]; then
        exec /usr/bin/doas /bin/sh "$ROOT/install-resize-helper.sh" --install
    fi
    install -d -o root -g wheel -m 755 /usr/local/libexec/openbsd-partition-manager
    BACKUP="$ROOT/repair-backups/resize-gui-20261118/installed-helper.before"
    if [ -e "$TARGET" ] && [ ! -e "$BACKUP" ]; then
        cp -p "$TARGET" "$BACKUP"
    fi
    STAGE=$(mktemp /usr/local/libexec/openbsd-partition-manager/.pm-priv-helper.XXXXXXXX)
    trap 'rm -f "$STAGE"' EXIT HUP INT TERM
    install -o root -g operator -m 2755 bin/pm-priv-helper "$STAGE"
    [ "$(sha256 -q "$STAGE")" = "$EXPECTED" ]
    "$STAGE" --capabilities | grep -q 'setgid_active=1'
    mv -f "$STAGE" "$TARGET"
    trap - EXIT HUP INT TERM
    /bin/sh "$ROOT/install-resize-helper.sh" --check
    ;;
*)
    echo "Usage: $0 --check | --install" >&2
    exit 2
    ;;
esac
