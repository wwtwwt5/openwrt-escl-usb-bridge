"""Offline test of files/www/index.html in a real browser against a mock eSCL server.

The mock serves the page plus /eSCL/* with scripted NextDocument answers (real
TCP, so a transfer can be cut off mid-body), then Playwright drives Edge
through each scenario and pypdf checks the PDF the page assembled.

usage: uv run escl-usb-bridge/test/web_page_test.py [--headed]
"""

import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from playwright.sync_api import sync_playwright
from pypdf import PdfReader

HERE = Path(__file__).resolve().parent
PAGE = HERE.parent / "files" / "www" / "index.html"
FIXTURES = HERE / "out" / "fixtures"
JOB = "/eSCL/ScanJobs/1001"


def make_fixtures():
    """Synthetic A4 pages, so no real scanned documents are needed:
    3 color pages at 300 dpi and 2 grayscale pages at 200 dpi (JFIF density set)."""
    from PIL import Image, ImageDraw, ImageFont

    FIXTURES.mkdir(parents=True, exist_ok=True)

    def page(path, mode, dpi, n, band):
        w, h = round(8.27 * dpi), round(11.69 * dpi)
        img = Image.new("RGB", (w, h), "white")
        d = ImageDraw.Draw(img)
        for y in range(2 * dpi, h - dpi, dpi // 4):  # ruled lines, like a form
            d.line([(dpi // 2, y), (w - dpi // 2, y)], fill=(190, 190, 190), width=2)
        d.rectangle([dpi // 2, dpi // 2, w - dpi // 2, dpi + dpi // 2], fill=band)
        d.text((dpi, 2 * dpi), f"TEST PAGE {n}", fill="black", font=ImageFont.load_default(size=dpi // 2))
        img.convert(mode).save(path, "JPEG", quality=85, dpi=(dpi, dpi))
        return path

    bands = [(210, 40, 40), (40, 150, 60), (40, 80, 210)]
    color = [page(FIXTURES / f"color-{i}.jpg", "RGB", 300, i, bands[i - 1]) for i in (1, 2, 3)]
    gray = [page(FIXTURES / f"gray-{i}.jpg", "L", 200, i, (90, 90, 90)) for i in (1, 2)]
    return color, gray


COLOR, GRAY = make_fixtures()

NS = ('xmlns:scan="http://schemas.hp.com/imaging/escl/2011/05/03" '
      'xmlns:pwg="http://www.pwg.org/schemas/2010/12/sm"')


class Mock:
    steps: list = []          # NextDocument answers, consumed in order
    job_state = "Completed"
    reasons = ["JobCompletedSuccessfully"]
    images = 0
    adf = "ScannerAdfEmpty"
    job_created = False
    deletes = 0
    hits: list = []


def status_xml():
    jobs = ""
    if Mock.job_created:
        reasons = "".join(f"<pwg:JobStateReason>{r}</pwg:JobStateReason>" for r in Mock.reasons)
        jobs = (f"<scan:Jobs><scan:JobInfo><pwg:JobUri>{JOB}</pwg:JobUri><pwg:JobUuid>697-1001</pwg:JobUuid>"
                f"<scan:Age>1</scan:Age><pwg:ImagesCompleted>{Mock.images}</pwg:ImagesCompleted>"
                f"<pwg:ImagesToTransfer>0</pwg:ImagesToTransfer><pwg:JobState>{Mock.job_state}</pwg:JobState>"
                f"<pwg:JobStateReasons>{reasons}</pwg:JobStateReasons></scan:JobInfo></scan:Jobs>")
    return (f'<?xml version="1.0" encoding="UTF-8"?><scan:ScannerStatus {NS}><pwg:Version>2.62</pwg:Version>'
            f"<pwg:State>Idle</pwg:State><scan:AdfState>{Mock.adf}</scan:AdfState>{jobs}</scan:ScannerStatus>")


CAPS = (f'<?xml version="1.0" encoding="UTF-8"?><scan:ScannerCapabilities {NS}>'
        "<pwg:MakeAndModel>HP LaserJet MFP M427fdw (mock)</pwg:MakeAndModel>"
        "<scan:Platen><scan:PlatenInputCaps><scan:SettingProfiles><scan:SettingProfile><scan:SupportedResolutions>"
        "<scan:DiscreteResolutions><scan:DiscreteResolution><scan:XResolution>200</scan:XResolution></scan:DiscreteResolution>"
        "<scan:DiscreteResolution><scan:XResolution>300</scan:XResolution></scan:DiscreteResolution></scan:DiscreteResolutions>"
        "</scan:SupportedResolutions></scan:SettingProfile></scan:SettingProfiles></scan:PlatenInputCaps></scan:Platen>"
        "<scan:Adf><scan:AdfSimplexInputCaps><scan:SettingProfiles><scan:SettingProfile><scan:SupportedResolutions>"
        "<scan:DiscreteResolutions><scan:DiscreteResolution><scan:XResolution>200</scan:XResolution></scan:DiscreteResolution>"
        "<scan:DiscreteResolution><scan:XResolution>300</scan:XResolution></scan:DiscreteResolution></scan:DiscreteResolutions>"
        "</scan:SupportedResolutions></scan:SettingProfile></scan:SettingProfiles></scan:AdfSimplexInputCaps>"
        "<scan:AdfDuplexInputCaps/></scan:Adf></scan:ScannerCapabilities>")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def send(self, code, body=b"", ctype="text/plain", extra=None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def do_GET(self):
        p = self.path
        if p == "/":
            return self.send(200, PAGE.read_bytes(), "text/html; charset=utf-8")
        if p == "/eSCL/ScannerCapabilities":
            return self.send(200, CAPS.encode(), "text/xml")
        if p == "/eSCL/ScannerStatus":
            return self.send(200, status_xml().encode(), "text/xml")
        if p == JOB + "/NextDocument":
            step = Mock.steps.pop(0) if Mock.steps else ("404",)
            Mock.hits.append(step[0])
            kind = step[0]
            if kind in ("404", "410", "503"):
                return self.send(int(kind))
            data = step[1].read_bytes()
            if kind == "page":                      # chunked, like a streaming printer
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Connection", "close")
                self.end_headers()
                for i in range(0, len(data), 32768):
                    part = data[i:i + 32768]
                    self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
                    time.sleep(0.01)
                self.wfile.write(b"0\r\n\r\n")
                self.close_connection = True
                return
            if kind == "cut":                       # connection dies mid-body
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data[: len(data) // 2])
                self.wfile.flush()
                self.close_connection = True
                return
        self.send(404, b"not found\n")

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(n).decode()
        assert "<pwg:DocumentFormat>image/jpeg</pwg:DocumentFormat>" in body, body
        Mock.job_created = True
        self.send(201, extra={"Location": "http://localhost" + JOB})

    def do_DELETE(self):
        Mock.deletes += 1
        Mock.job_state, Mock.reasons = "Canceled", ["JobCanceledByUser"]
        self.send(200)


def setup(steps, state="Completed", reasons=("JobCompletedSuccessfully",), images=None, adf="ScannerAdfLoaded"):
    Mock.steps = list(steps)
    Mock.job_state, Mock.reasons = state, list(reasons)
    Mock.images = images if images is not None else sum(1 for s in steps if s[0] in ("page", "cut"))
    Mock.adf, Mock.job_created, Mock.deletes, Mock.hits = adf, False, 0, []


def run_scan(page, base, src="adf", color="RGB24", fmt="application/pdf", cancel_after=None, cont=False, res="300",
             reload=True):
    """cont=True: press 继续扫描 on the loaded page; reload=False: new scan keeping earlier results."""
    if not cont:
        if reload:
            page.goto(base)
            page.wait_for_function("document.querySelector('#res').options.length > 0")
        page.select_option("#fmt", fmt)
    page.select_option("#src", src)
    page.select_option("#color", color)
    page.select_option("#res", res)
    page.click("#more" if cont else "#go")
    if cancel_after is not None:
        page.wait_for_timeout(cancel_after)
        page.click("#cancel")
    page.wait_for_function("!document.querySelector('#go').disabled", timeout=60000)
    page.wait_for_timeout(300)
    msg = page.locator("#msg")
    return msg.inner_text(), msg.get_attribute("class"), page.locator(".batch .bstat").first.inner_text()


def download_pdf(page, outdir, name):
    link = page.locator(".batch .blinks a.dl").first
    with page.expect_download() as dl:
        link.click()
    path = outdir / name
    dl.value.save_as(path)
    return PdfReader(path)


def check_pdf(reader, files, dpi):
    """dpi: one value for all pages, or a list with one value per page."""
    assert len(reader.pages) == len(files), f"{len(reader.pages)} pages, expected {len(files)}"
    dpis = dpi if isinstance(dpi, list) else [dpi] * len(files)
    for pg, f, dpi in zip(reader.pages, files, dpis):
        img = next(iter(pg["/Resources"]["/XObject"].values())).get_object()
        assert img.get_data() == f.read_bytes(), f"image bytes differ for {f.name}"
        w, h = float(pg.mediabox.width), float(pg.mediabox.height)
        ew, eh = img["/Width"] * 72 / dpi, img["/Height"] * 72 / dpi
        assert abs(w - ew) < 0.02 and abs(h - eh) < 0.02, (w, h, ew, eh)
    reader.trailer  # parsed without strict errors


def main():
    headed = "--headed" in sys.argv
    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{srv.server_address[1]}/"
    outdir = HERE / "out"
    outdir.mkdir(exist_ok=True)
    results = []

    def case(name, fn):
        try:
            fn()
            results.append((name, "PASS", ""))
        except Exception as e:  # noqa: BLE001
            results.append((name, "FAIL", f"{type(e).__name__}: {e}"))

    with sync_playwright() as pw:
        browser = pw.chromium.launch(channel="msedge", headless=not headed)
        ctx = browser.new_context(accept_downloads=True)
        page = ctx.new_page()
        errors = []
        page.on("pageerror", lambda e: errors.append(str(e)))

        def multi_page_pdf():
            setup([("503",), ("page", COLOR[0]), ("503",), ("503",), ("page", COLOR[1]), ("page", COLOR[2]), ("404",)])
            msg, cls, stat = run_scan(page, base)
            assert cls == "ok" and msg == "完成，共 3 页。", (msg, cls)
            assert stat == "共 3 页", stat
            assert page.locator(".batch .item img").count() == 3
            check_pdf(download_pdf(page, outdir, "multi.pdf"), COLOR, 300)
            page.wait_for_function("[...document.querySelectorAll('.batch .item img')].every((i) => i.complete && i.naturalWidth)")
            page.screenshot(path=outdir / "ui-multi.png", full_page=True)

        def gray_pdf_410_completed():
            # printer answers 410 after the last page but reports the job Completed
            setup([("page", GRAY[0]), ("page", GRAY[1]), ("410",)])
            msg, cls, _ = run_scan(page, base, color="Grayscale8")
            assert cls == "ok" and msg == "完成，共 2 页。", (msg, cls)
            r = download_pdf(page, outdir, "gray.pdf")
            check_pdf(r, GRAY, 200)
            img = next(iter(r.pages[0]["/Resources"]["/XObject"].values())).get_object()
            assert img["/ColorSpace"] == "/DeviceGray", img["/ColorSpace"]

        def jpeg_mode():
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("404",)])
            msg, cls, _ = run_scan(page, base, fmt="image/jpeg")
            assert cls == "ok", (msg, cls)
            links = page.locator(".batch .item a.dl")
            assert links.count() == 2 and page.locator(".batch .blinks a").count() == 0
            assert "下载第 1 页" in links.first.inner_text()

        def cut_mid_page():
            # page 2 transfer breaks; the bridge would cancel the job afterwards
            setup([("page", COLOR[0]), ("cut", COLOR[1]), ("410",)], state="Canceled", reasons=["JobCanceledByUser"])
            msg, cls, stat = run_scan(page, base)
            assert cls == "warn", (msg, cls)
            assert "第 2 页传输中断" in msg and "本次收到的 1 页已保留" in msg and "继续扫描" in msg, msg
            assert stat == "共 1 页", stat
            assert "收到 1 页（传输中断）" in page.locator(".batch .runs").first.inner_text()
            assert page.locator(".batch .item .lost").count() == 1
            check_pdf(download_pdf(page, outdir, "cut.pdf"), COLOR[:1], 300)
            page.screenshot(path=outdir / "ui-cut.png", full_page=True)

        def canceled_at_device():
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("410",)], state="Aborted",
                  reasons=["JobCanceledAtDevice"], images=2)
            msg, cls, _ = run_scan(page, base)
            assert cls == "warn" and msg.startswith("任务在打印机面板上被取消了") and "本次收到的 2 页已保留" in msg, (msg, cls)
            check_pdf(download_pdf(page, outdir, "device.pdf"), COLOR[:2], 300)

        def adf_jam():
            setup([("page", COLOR[0]), ("410",)], state="Aborted", reasons=["AbortedBySystem"], adf="ScannerAdfJam")
            msg, cls, _ = run_scan(page, base)
            assert "卡纸" in msg and cls == "warn", (msg, cls)

        def missing_pages_warning():
            setup([("page", COLOR[0]), ("404",)], images=3)
            msg, cls, _ = run_scan(page, base)
            assert cls == "warn" and "打印机记录本次扫描了 3 页" in msg, (msg, cls)

        def user_cancel():
            setup([("503",)] * 30)
            msg, cls, _ = run_scan(page, base, cancel_after=1500)
            assert msg == "已取消。" and cls == "warn", (msg, cls)
            assert Mock.deletes == 1, Mock.deletes

        def platen_single_jpeg_pdf():
            setup([("page", COLOR[2]), ("404",)])
            msg, cls, _ = run_scan(page, base, src="platen")
            assert cls == "ok" and msg == "完成，共 1 页。", (msg, cls)
            check_pdf(download_pdf(page, outdir, "platen.pdf"), COLOR[2:], 300)

        def jam_then_continue():
            # ADF jams after 2 pages; the jammed page goes on the glass, the rest
            # back into the feeder in grayscale 200 dpi; all end up in one PDF
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("410",)], state="Aborted",
                  reasons=["AbortedBySystem"], adf="ScannerAdfJam")
            msg, cls, _ = run_scan(page, base)
            assert "卡纸" in msg and "继续扫描" in msg and cls == "warn", (msg, cls)
            more = page.locator("#more")
            assert more.is_visible() and more.is_enabled() and more.inner_text() == "继续扫描（接在上一份第 2 页后）"

            setup([("page", COLOR[2]), ("404",)])
            msg, cls, stat = run_scan(page, base, src="platen", cont=True)
            assert cls == "ok" and msg == "续扫完成，本次 1 页，这份共 3 页。", (msg, cls)
            assert stat == "共 3 页", stat

            setup([("503",), ("page", GRAY[0]), ("page", GRAY[1]), ("404",)])
            msg, cls, stat = run_scan(page, base, color="Grayscale8", res="200", cont=True)
            assert cls == "ok" and msg == "续扫完成，本次 2 页，这份共 5 页。", (msg, cls)
            assert page.locator(".batch").count() == 1
            runs = page.locator(".batch .runs div").all_inner_texts()
            assert len(runs) == 3 and "（卡纸）" in runs[0] and "续扫 · 玻璃板" in runs[1] and "收到 2 页（完成）" in runs[2], runs
            caps = page.locator(".batch .item .cap").all_inner_texts()
            assert caps == [f"第 {k} 页" for k in range(1, 6)], caps
            check_pdf(download_pdf(page, outdir, "continued.pdf"), COLOR + GRAY, [300, 300, 300, 200, 200])
            page.screenshot(path=outdir / "ui-continue.png", full_page=True)

        def delete_page():
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("page", COLOR[2]), ("404",)])
            run_scan(page, base)
            page.locator(".batch .item").nth(1).locator("button.del").click()   # confirm() accepted
            page.wait_for_function("document.querySelector('.batch .bstat').textContent === '共 2 页'")
            assert page.locator(".batch .item .cap").all_inner_texts() == ["第 1 页", "第 2 页"]
            assert page.locator("#more").inner_text() == "继续扫描（接在上一份第 2 页后）"
            check_pdf(download_pdf(page, outdir, "deleted.pdf"), [COLOR[0], COLOR[2]], 300)

        def merge_all():
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("404",)])
            run_scan(page, base)
            setup([("page", GRAY[0]), ("404",)])
            run_scan(page, base, color="Grayscale8", res="200", reload=False)
            assert page.locator(".batch").count() == 2
            merge = page.locator("#mergeall")
            assert merge.inner_text() == "全部合成一个 PDF（3 页）", merge.inner_text()
            with page.expect_download() as dl:
                merge.click()
            path = outdir / "merged.pdf"
            dl.value.save_as(path)
            check_pdf(PdfReader(path), [COLOR[0], COLOR[1], GRAY[0]], [300, 300, 200])  # oldest scan first

        def jpeg_continue_numbering():
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("404",)])
            run_scan(page, base, fmt="image/jpeg")
            setup([("page", COLOR[2]), ("404",)])
            msg, cls, _ = run_scan(page, base, src="platen", cont=True)
            assert cls == "ok", (msg, cls)
            links = page.locator(".batch .item a.dl")
            assert links.count() == 3 and links.nth(2).get_attribute("download").endswith("_p3.jpg")
            assert page.locator(".batch .blinks a").count() == 0

        page.on("dialog", lambda d: d.accept())
        for name, fn in [("multi_page_pdf", multi_page_pdf), ("gray_pdf_410_completed", gray_pdf_410_completed),
                         ("jpeg_mode", jpeg_mode), ("cut_mid_page", cut_mid_page),
                         ("canceled_at_device", canceled_at_device), ("adf_jam", adf_jam),
                         ("missing_pages_warning", missing_pages_warning), ("user_cancel", user_cancel),
                         ("platen_single_jpeg_pdf", platen_single_jpeg_pdf), ("jam_then_continue", jam_then_continue),
                         ("delete_page", delete_page), ("merge_all", merge_all),
                         ("jpeg_continue_numbering", jpeg_continue_numbering)]:
            case(name, fn)
        if errors:
            results.append(("no_page_errors", "FAIL", "; ".join(errors)))
        browser.close()
    srv.shutdown()

    for name, res, detail in results:
        print(f"{res}  {name}  {detail}")
    sys.exit(0 if all(r == "PASS" for _, r, _ in results) else 1)


if __name__ == "__main__":
    main()
