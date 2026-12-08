#!/bin/sh
# make.sh VERSION OUT.tar.gz - пакет filemanager для xreal-installer (раскладка от /usrdata).
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd); S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/opt/packages/filemanager" "$P/opt/var" "$P/opt/bin"
echo filemanager > "$P/pkg/ID"; echo "$1" > "$P/pkg/VERSION"
echo opt/var/nfs.conf > "$P/pkg/conffiles"
install -m 755 "$HERE/dist/xreal_filemanager" "$P/opt/packages/filemanager/xreal_filemanager"
install -m 644 "$HERE/device/app.conf" "$P/opt/packages/filemanager/app.conf"
install -m 644 "$HERE/device/nfs.conf.example" "$P/opt/var/nfs.conf"
install -m 755 "$HERE/dist/xreal_rc_glass" "$P/opt/bin/xreal_rc_glass"   # пульт с телефона (S55-rc-bridge)
( cd "$P" && tar czf "$2" --owner=0 --group=0 pkg opt ); rm -rf "$S"
