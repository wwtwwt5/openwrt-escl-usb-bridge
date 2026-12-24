#!/bin/sh
# Remove escl-usb-bridge. Use --purge to also delete /etc/config/escl-usb-bridge.
if [ -x /etc/init.d/escl-usb-bridge ]; then
	/etc/init.d/escl-usb-bridge stop
	/etc/init.d/escl-usb-bridge disable
fi
rm -f /etc/init.d/escl-usb-bridge /usr/sbin/escl-usb-bridge
rm -rf /usr/share/escl-usb-bridge
changed=0
for svc in /etc/avahi/services/escl-usb-scanner.service /etc/avahi/services/escl-usb-printer.service; do
	if [ -f "$svc" ]; then
		rm -f "$svc"
		changed=1
	fi
done
[ "$changed" -eq 1 ] && /usr/sbin/avahi-daemon -r >/dev/null 2>&1
sed -i -e '\#^/usr/sbin/escl-usb-bridge$#d' -e '\#^/usr/share/escl-usb-bridge/$#d' \
	-e '\#^/etc/init.d/escl-usb-bridge$#d' /etc/sysupgrade.conf
[ "$1" = "--purge" ] && rm -f /etc/config/escl-usb-bridge
echo "escl-usb-bridge removed."
