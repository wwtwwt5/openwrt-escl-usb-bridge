#!/bin/sh
# Install (or upgrade) escl-usb-bridge from the directory this script is in.
# An existing /etc/config/escl-usb-bridge is kept.
set -e
SRC=$(dirname "$0")

for f in escl-usb-bridge escl-usb-bridge.init escl-usb-bridge.config index.html; do
	[ -f "$SRC/$f" ] || { echo "missing $SRC/$f" >&2; exit 1; }
done

cp "$SRC/escl-usb-bridge" /usr/sbin/escl-usb-bridge.new
chmod 0755 /usr/sbin/escl-usb-bridge.new
mv /usr/sbin/escl-usb-bridge.new /usr/sbin/escl-usb-bridge

mkdir -p /usr/share/escl-usb-bridge
cp "$SRC/index.html" /usr/share/escl-usb-bridge/index.html

cp "$SRC/escl-usb-bridge.init" /etc/init.d/escl-usb-bridge
chmod 0755 /etc/init.d/escl-usb-bridge

[ -f /etc/config/escl-usb-bridge ] || cp "$SRC/escl-usb-bridge.config" /etc/config/escl-usb-bridge

# keep the program across firmware upgrades (/etc/config is kept anyway)
for f in /usr/sbin/escl-usb-bridge /usr/share/escl-usb-bridge/ /etc/init.d/escl-usb-bridge; do
	grep -qxF "$f" /etc/sysupgrade.conf 2>/dev/null || echo "$f" >> /etc/sysupgrade.conf
done

/etc/init.d/escl-usb-bridge enable
if [ "$(/etc/init.d/escl-usb-bridge status 2>/dev/null)" = running ]; then
	/etc/init.d/escl-usb-bridge restart
else
	/etc/init.d/escl-usb-bridge start
fi
echo "escl-usb-bridge installed: $(/usr/sbin/escl-usb-bridge -V)"
