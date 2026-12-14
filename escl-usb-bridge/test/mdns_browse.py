"""Browse the LAN for eSCL scanners (_uscan._tcp) and print what is announced."""
import time

from zeroconf import ServiceBrowser, ServiceListener, Zeroconf

TYPE = "_uscan._tcp.local."


class Listener(ServiceListener):
    def add_service(self, zc: Zeroconf, type_: str, name: str) -> None:
        info = zc.get_service_info(type_, name, timeout=3000)
        if not info:
            print(f"found {name} (no details)")
            return
        txt = {k.decode(): (v or b"").decode() for k, v in info.properties.items()}
        print(f"found: {name}")
        print(f"  host: {info.server}  addresses: {info.parsed_addresses()}  port: {info.port}")
        for k in ("ty", "rs", "uuid", "is", "cs", "duplex", "pdl", "adminurl"):
            if k in txt:
                print(f"  {k} = {txt[k]}")

    def update_service(self, zc: Zeroconf, type_: str, name: str) -> None:
        pass

    def remove_service(self, zc: Zeroconf, type_: str, name: str) -> None:
        pass


zc = Zeroconf()
ServiceBrowser(zc, TYPE, Listener())
time.sleep(6)
zc.close()
