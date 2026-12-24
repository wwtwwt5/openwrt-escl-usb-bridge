"""Browse the LAN for eSCL scanners (_uscan._tcp) and IPP/AirPrint printers (_ipp._tcp)."""
import time

from zeroconf import ServiceBrowser, ServiceListener, Zeroconf

TYPES = [
    "_uscan._tcp.local.",
    "_ipp._tcp.local.",
    "_universal._sub._ipp._tcp.local.",
]


class Listener(ServiceListener):
    def add_service(self, zc: Zeroconf, type_: str, name: str) -> None:
        info = zc.get_service_info(type_, name, timeout=3000)
        if not info:
            print(f"[{type_}] found {name} (no details)")
            return
        txt = {k.decode(): (v or b"").decode() for k, v in info.properties.items()}
        print(f"[{type_}] found: {name}")
        print(f"  host: {info.server}  addresses: {info.parsed_addresses()}  port: {info.port}")
        for k in ("ty", "rs", "rp", "uuid", "UUID", "is", "cs", "duplex", "Duplex", "Color", "pdl", "URF", "adminurl"):
            if k in txt:
                print(f"  {k} = {txt[k]}")

    def update_service(self, zc: Zeroconf, type_: str, name: str) -> None:
        pass

    def remove_service(self, zc: Zeroconf, type_: str, name: str) -> None:
        pass


zc = Zeroconf()
for t in TYPES:
    ServiceBrowser(zc, t, Listener())
time.sleep(6)
zc.close()
