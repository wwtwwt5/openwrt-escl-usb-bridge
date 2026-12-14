#!/bin/sh
# Remove escl-usb-bridge. Use --purge to also delete /etc/config/escl-usb-bridge.
if [ -x /etc/init.d/escl-usb-bridge ]; then
	/etc/init.d/escl-usb-bridge stop
	/etc/init.d/escl-usb-bridge disable
fi
rm -f /etc/init.d/escl-usb-bridge /usr/sbin/escl-usb-bridge
rm -rf /usr/share/escl-usb-bridge
if [ -f /etc/avahi/services/escl-usb-scanner.service ]; then
	rm -f /etc/avahi/services/escl-usb-scanner.service
	/usr/sbin/avahi-daemon -r >/dev/null 2>&1
fi
sed -i -e '\#^/usr/sbin/escl-usb-bridge$#d' -e '\#^/usr/share/escl-usb-bridge/$#d' \
	-e '\#^/etc/init.d/escl-usb-bridge$#d' /etc/sysupgrade.conf
[ "$1" = "--purge" ] && rm -f /etc/config/escl-usb-bridge
echo "escl-usb-bridge removed."
