"""Hardware test of the local files/www/index.html against the live bridge.

Edge opens the real service, but the page itself ("/") is served from the local
file, so a new page can be tried before it is installed on the router. All
/eSCL/* requests go to the real printer. Paper must be in place first.

usage: uv run escl-usb-bridge/test/real_scan_test.py --base http://ROUTER:8090/ [--src adf] [--color RGB24]
                                                      [--res 300] [--fmt application/pdf] [--headed]
"""

import argparse
import time
from pathlib import Path

from playwright.sync_api import sync_playwright
from pypdf import PdfReader

HERE = Path(__file__).resolve().parent
PAGE = HERE.parent / "files" / "www" / "index.html"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True, help="bridge address, e.g. http://192.168.1.1:8090/")
    ap.add_argument("--src", default="adf", choices=["platen", "adf", "adf-duplex"])
    ap.add_argument("--color", default="RGB24", choices=["RGB24", "Grayscale8"])
    ap.add_argument("--res", default="300")
    ap.add_argument("--fmt", default="application/pdf", choices=["application/pdf", "image/jpeg"])
    ap.add_argument("--headed", action="store_true")
    a = ap.parse_args()
    out = HERE / "out" / time.strftime("real-%Y%m%d-%H%M%S")
    out.mkdir(parents=True)

    with sync_playwright() as pw:
        browser = pw.chromium.launch(channel="msedge", headless=not a.headed)
        page = browser.new_context(accept_downloads=True).new_page()
        page.route(a.base, lambda route: route.fulfill(status=200, content_type="text/html; charset=utf-8",
                                                      body=PAGE.read_bytes()))
        errors = []
        page.on("pageerror", lambda e: errors.append(str(e)))
        page.goto(a.base)
        page.wait_for_function("document.querySelector('#res').options.length > 0")
        page.wait_for_timeout(1500)
        print("status before:", page.locator("#state").inner_text(), page.locator("#adf").inner_text())
        page.select_option("#src", a.src)
        page.select_option("#color", a.color)
        page.select_option("#res", a.res)
        page.select_option("#fmt", a.fmt)

        t0 = time.time()
        page.click("#go")
        last = None
        while page.locator("#go").is_disabled() or time.time() - t0 < 1:
            msg = page.locator("#msg").inner_text()
            if msg != last and "正在接收" not in msg:
                print(f"+{time.time() - t0:5.1f}s  {msg}")
                last = msg
            if time.time() - t0 > 900:
                raise SystemExit("scan did not finish within 15 minutes")
            time.sleep(0.3)
        page.wait_for_timeout(500)
        msg, cls = page.locator("#msg").inner_text(), page.locator("#msg").get_attribute("class")
        print(f"+{time.time() - t0:5.1f}s  DONE [{cls}] {msg}")
        print("batch:", page.locator(".batch .bstat").first.inner_text(),
              "| pages shown:", page.locator(".batch .item img").count(),
              "| lost:", page.locator(".batch .item .lost").count())

        if a.fmt == "application/pdf" and page.locator(".batch .blinks a.dl").count():
            with page.expect_download() as dl:
                page.locator(".batch .blinks a.dl").first.click()
            pdf = out / dl.value.suggested_filename
            dl.value.save_as(pdf)
            r = PdfReader(pdf, strict=True)
            sizes = {(round(float(p.mediabox.width)), round(float(p.mediabox.height))) for p in r.pages}
            print(f"PDF {pdf.name}: {len(r.pages)} pages, {pdf.stat().st_size} bytes, page sizes (pt) {sizes}")
        page.screenshot(path=out / "page.png", full_page=True)
        print("page errors:", errors or "none")
        print("saved to", out)
        browser.close()


if __name__ == "__main__":
    main()
