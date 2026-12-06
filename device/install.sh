#!/bin/sh
# Установка XREAL File Manager на очки (запускать на очках от root):
#   xreal_filemanager, app.conf, nfs.conf.example рядом с этим скриптом.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
PKG=/usrdata/opt/packages/filemanager
VAR=/usrdata/opt/var

mkdir -p "$PKG" "$VAR"
cp -f "$HERE/xreal_filemanager" "$PKG/xreal_filemanager.new"
chmod +x "$PKG/xreal_filemanager.new"
mv -f "$PKG/xreal_filemanager.new" "$PKG/xreal_filemanager"
cp -f "$HERE/app.conf" "$PKG/app.conf"

# Не перезаписывать существующий конфиг NFS (BusyBox cp не поддерживает -n)
[ -f "$VAR/nfs.conf" ] || cp "$HERE/nfs.conf.example" "$VAR/nfs.conf"

if [ -x /usrdata/opt/lib/scan_apps.sh ]; then
    /usrdata/opt/lib/scan_apps.sh
fi
sync
echo "XREAL File Manager установлен: меню лаунчера -> Files"
echo "Настройте подключение NFS в $VAR/nfs.conf"
