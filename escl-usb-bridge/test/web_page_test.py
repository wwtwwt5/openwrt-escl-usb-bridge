"""Offline test of files/www/index.html in a real browser against a mock eSCL + IPP server.

The mock serves the page, /eSCL/* with scripted NextDocument answers (real TCP,
so a transfer can be cut off mid-body), and /ipp/print with a minimal IPP 2.0
handler, then Playwright drives Edge through each scenario and pypdf checks
both assembled scan PDFs and uploaded print PDFs.

usage: uv run escl-usb-bridge/test/web_page_test.py [--headed]
"""

import io
import struct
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
    """Synthetic A4 fixtures so tests run completely offline without real scans:
    3 color JPEGs at 300 dpi, 2 grayscale JPEGs at 200 dpi, and a 2-page A4 PDF."""
    from PIL import Image, ImageDraw, ImageFont

    FIXTURES.mkdir(parents=True, exist_ok=True)

    def make_page(mode, dpi, n, band):
        w, h = round(8.27 * dpi), round(11.69 * dpi)
        img = Image.new("RGB", (w, h), "white")
        d = ImageDraw.Draw(img)
        for y in range(2 * dpi, h - dpi, dpi // 4):  # ruled lines, like a form
            d.line([(dpi // 2, y), (w - dpi // 2, y)], fill=(190, 190, 190), width=2)
        d.rectangle([dpi // 2, dpi // 2, w - dpi // 2, dpi + dpi // 2], fill=band)
        d.text((dpi, 2 * dpi), f"TEST PAGE {n}", fill="black", font=ImageFont.load_default(size=dpi // 2))
        return img.convert(mode)

    def save_jpg(path, mode, dpi, n, band):
        make_page(mode, dpi, n, band).save(path, "JPEG", quality=85, dpi=(dpi, dpi))
        return path

    bands = [(210, 40, 40), (40, 150, 60), (40, 80, 210)]
    color = [save_jpg(FIXTURES / f"color-{i}.jpg", "RGB", 300, i, bands[i - 1]) for i in (1, 2, 3)]
    gray = [save_jpg(FIXTURES / f"gray-{i}.jpg", "L", 200, i, (90, 90, 90)) for i in (1, 2)]
    test_pdf = FIXTURES / "sample-2page.pdf"
    p1 = make_page("RGB", 100, 1, bands[0])
    p2 = make_page("RGB", 100, 2, bands[1])
    p1.save(test_pdf, "PDF", save_all=True, append_images=[p2], resolution=100.0)
    return color, gray, test_pdf


COLOR, GRAY, TEST_PDF = make_fixtures()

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

    # IPP mock state
    ipp_next_job = 101
    ipp_jobs: dict = {}       # job_id -> {attrs, doc, polls, state, cancelled}
    ipp_hold_processing = False
    ipp_cancels: list = []


def ipp_parse(data: bytes):
    """Minimal IPP 2.0 request decoder returning (op_id, req_id, op_attrs, job_attrs, payload)."""
    _, _, op_id, req_id = struct.unpack(">BBHI", data[:8])
    i = 8
    cur_group = None
    op_attrs, job_attrs = {}, {}
    cur_name = None
    col_stack = []
    pending_member = None
    while i < len(data):
        tag = data[i]
        i += 1
        if tag == 0x03:
            break
        if tag < 0x10:
            cur_group = op_attrs if tag == 1 else job_attrs
            cur_name = None
            continue
        nl = struct.unpack(">H", data[i:i + 2])[0]
        i += 2
        name = data[i:i + nl].decode("utf-8", "replace")
        i += nl
        vl = struct.unpack(">H", data[i:i + 2])[0]
        i += 2
        raw = data[i:i + vl]
        i += vl
        if tag == 0x34:
            obj = {}
            if col_stack:
                col_stack[-1][pending_member or name or "_"] = obj
                pending_member = None
            else:
                k = name or cur_name
                cur_name = k
                cur_group.setdefault(k, []).append(obj)
            col_stack.append(obj)
            continue
        if tag == 0x37:
            col_stack.pop()
            continue
        if tag == 0x4A:
            pending_member = raw.decode("utf-8", "replace")
            continue
        if tag in (0x21, 0x23) and len(raw) == 4:
            val = struct.unpack(">i", raw)[0]
        elif tag == 0x22 and len(raw) >= 1:
            val = bool(raw[0])
        elif tag == 0x33 and len(raw) == 8:
            val = list(struct.unpack(">ii", raw))
        else:
            val = raw.decode("utf-8", "replace")
        if col_stack:
            col_stack[-1][pending_member or "_"] = val
            pending_member = None
        else:
            k = name or cur_name
            cur_name = k
            cur_group.setdefault(k, []).append(val)
    return op_id, req_id, op_attrs, job_attrs, data[i:]


def ipp_attr(tag, name: str, val) -> bytes:
    nb = name.encode("utf-8")
    if tag == "col":
        out = bytearray([0x34]) + struct.pack(">H", len(nb)) + nb + struct.pack(">H", 0)
        for mt, mn, mv in val:
            mnb = mn.encode("utf-8")
            out += bytes([0x4A]) + struct.pack(">HH", 0, len(mnb)) + mnb + ipp_attr(mt, "", mv)
        return bytes(out) + bytes([0x37, 0, 0, 0, 0])
    if tag in (0x21, 0x23):
        vb = struct.pack(">i", val)
    elif tag == 0x22:
        vb = bytes([1 if val else 0])
    elif tag == 0x33:
        vb = struct.pack(">ii", val[0], val[1])
    else:
        vb = str(val).encode("utf-8")
    return bytes([tag]) + struct.pack(">H", len(nb)) + nb + struct.pack(">H", len(vb)) + vb


def ipp_resp(status: int, req_id: int, group_tag: int | None = None, attrs: list = ()):
    out = bytearray(struct.pack(">BBHI", 2, 0, status, req_id))
    out.append(0x01)
    out += ipp_attr(0x47, "attributes-charset", "utf-8")
    out += ipp_attr(0x48, "attributes-natural-language", "en")
    if group_tag is not None and attrs:
        out.append(group_tag)
        for t, n, v in attrs:
            out += ipp_attr(t, n, v)
    out.append(0x03)
    return bytes(out)


def handle_ipp(body: bytes) -> bytes:
    op_id, req_id, op_attrs, job_attrs, payload = ipp_parse(body)
    if op_id == 0x000B:  # Get-Printer-Attributes
        return ipp_resp(0, req_id, 0x04, [
            (0x41, "printer-make-and-model", "HP LaserJet MFP M427fdw (mock)"),
            (0x23, "printer-state", 3),
            (0x44, "printer-state-reasons", "wifi-not-configured-report"),
            (0x44, "media-ready", "iso_a4_210x297mm"),
            ("col", "media-col-ready", [
                ("col", "media-size", [(0x21, "x-dimension", 21000), (0x21, "y-dimension", 29700)]),
                (0x44, "media-source", "tray-2"),
            ]),
            (0x21, "marker-levels", 29),
            (0x21, "queued-job-count", 0),
            (0x21, "pdf-size-constraints", 75000000),
            (0x22, "page-ranges-supported", True),
            (0x33, "copies-supported", (1, 99)),
            (0x44, "sides-supported", "one-sided"),
            (0x44, "", "two-sided-long-edge"),
            (0x44, "", "two-sided-short-edge"),
            (0x44, "print-scaling-supported", "auto"),
            (0x44, "", "fit"),
            (0x44, "", "fill"),
            (0x44, "", "none"),
            (0x49, "document-format-supported", "application/pdf"),
            (0x49, "", "image/jpeg"),
        ])
    if op_id == 0x0005:  # Create-Job
        jid = Mock.ipp_next_job
        Mock.ipp_next_job += 1
        Mock.ipp_jobs[jid] = {"op": op_attrs, "job": job_attrs, "doc": b"", "polls": 0, "state": 3}
        return ipp_resp(0, req_id, 0x02, [
            (0x21, "job-id", jid),
            (0x45, "job-uri", f"ipp://127.0.0.1/ipp/print/{jid}"),
            (0x23, "job-state", 3),
            (0x44, "job-state-reasons", "none"),
        ])
    if op_id == 0x0006:  # Send-Document
        jid = op_attrs["job-id"][0]
        j = Mock.ipp_jobs[jid]
        j["doc"] = payload
        j["doc_format"] = op_attrs.get("document-format", [""])[0]
        j["state"] = 5
        return ipp_resp(0, req_id, 0x02, [
            (0x21, "job-id", jid),
            (0x23, "job-state", 5),
            (0x44, "job-state-reasons", "none"),
        ])
    if op_id == 0x0009:  # Get-Job-Attributes
        jid = op_attrs["job-id"][0]
        j = Mock.ipp_jobs[jid]
        j["polls"] += 1
        if j["state"] == 5 and not Mock.ipp_hold_processing and j["polls"] >= 2:
            j["state"] = 9
        rsn = "job-completed-successfully" if j["state"] == 9 else "job-canceled-by-user" if j["state"] == 7 else "none"
        return ipp_resp(0, req_id, 0x02, [
            (0x21, "job-id", jid),
            (0x23, "job-state", j["state"]),
            (0x44, "job-state-reasons", rsn),
            (0x21, "job-impressions-completed", 2 if j["state"] == 9 else 0),
        ])
    if op_id == 0x0008:  # Cancel-Job
        jid = op_attrs["job-id"][0]
        Mock.ipp_cancels.append(jid)
        if jid in Mock.ipp_jobs:
            Mock.ipp_jobs[jid]["state"] = 7
        return ipp_resp(0, req_id)
    return ipp_resp(0x0501, req_id)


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
        raw = self.rfile.read(n)
        if self.path == "/ipp/print":
            return self.send(200, handle_ipp(raw), "application/ipp")
        body = raw.decode()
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


def reset_ipp(hold=False):
    Mock.ipp_jobs = {}
    Mock.ipp_cancels = []
    Mock.ipp_hold_processing = hold


def open_fresh(page, url):
    """Force a real full reload even when only the URL hash changes."""
    page.goto("about:blank")
    page.goto(url)


def run_scan(page, base, src="adf", color="RGB24", fmt="application/pdf", cancel_after=None, cont=False, res="300",
             reload=True):
    """cont=True: press 继续扫描 on the loaded page; reload=False: new scan keeping earlier results."""
    if not cont:
        if reload:
            open_fresh(page, base + "#scan")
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

        def default_tab_is_print():
            reset_ipp()
            open_fresh(page, base)
            page.wait_for_function("document.querySelector('#pstate').textContent.includes('空闲')")
            assert page.locator("#printPanel").is_visible()
            assert not page.locator("#scanPanel").is_visible()
            tray = page.locator("#ptray").inner_text()
            assert "纸盒 2：A4" in tray and "碳粉 29%" in tray, tray

        def print_pdf_duplex_ranges():
            reset_ipp()
            open_fresh(page, base)
            page.wait_for_function("document.querySelector('#pstate').textContent.includes('空闲')")
            page.set_input_files("#fileInput", str(TEST_PDF))
            page.wait_for_selector("#pqueue .pfile")
            page.fill("#pcopies", "2")
            page.select_option("#psides", "two-sided-long-edge")
            page.fill("#pranges", "1-1")
            page.screenshot(path=outdir / "ui-print-pdf.png", full_page=True)
            page.click("#pgo")
            page.wait_for_function("document.querySelector('#pmsg').className === 'ok'", timeout=15000)
            assert page.locator("#pmsg").inner_text() == "打印完成。"
            assert len(Mock.ipp_jobs) == 1
            j = next(iter(Mock.ipp_jobs.values()))
            assert j["job"]["copies"] == [2], j["job"]
            assert j["job"]["sides"] == ["two-sided-long-edge"], j["job"]
            assert j["job"]["media"] == ["iso_a4_210x297mm"], j["job"]
            assert j["job"]["print-scaling"] == ["fit"], j["job"]
            assert j["job"]["page-ranges"] == [[1, 1]], j["job"]
            assert j["doc_format"] == "application/pdf"
            assert j["doc"] == TEST_PDF.read_bytes()
            assert "已完成" in page.locator("#phist").inner_text()

        def print_images_to_a4_pdf():
            reset_ipp()
            open_fresh(page, base)
            page.wait_for_function("document.querySelector('#pstate').textContent.includes('空闲')")
            page.set_input_files("#fileInput", [str(COLOR[0]), str(COLOR[1])])
            page.wait_for_selector("#pqueue .pimg")
            assert page.locator("#pqueue .pimg").count() == 2
            # Rotate first image 90 deg and move second image before first
            page.locator("#pqueue .pimg").nth(0).locator("button", has_text="↻").click()
            page.locator("#pqueue .pimg").nth(1).locator("button", has_text="←").click()
            page.select_option("#psides", "two-sided-long-edge")
            page.screenshot(path=outdir / "ui-print-imgs.png", full_page=True)
            page.click("#pgo")
            page.wait_for_function("document.querySelector('#pmsg').className === 'ok'", timeout=20000)
            assert len(Mock.ipp_jobs) == 1
            j = next(iter(Mock.ipp_jobs.values()))
            assert j["job"]["sides"] == ["two-sided-long-edge"]
            assert j["doc_format"] == "application/pdf"
            r = PdfReader(io.BytesIO(j["doc"]))
            assert len(r.pages) == 2, len(r.pages)
            w, h = float(r.pages[0].mediabox.width), float(r.pages[0].mediabox.height)
            assert abs(w - 595.2) < 1.0 and abs(h - 841.92) < 1.0, (w, h)

        def reject_office_and_invalid():
            reset_ipp()
            open_fresh(page, base)
            page.wait_for_function("document.querySelector('#pstate').textContent.includes('空闲')")
            page.set_input_files("#fileInput", [
                {"name": "report.docx", "mimeType": "application/vnd.openxmlformats-officedocument.wordprocessingml.document", "buffer": b"PK\x03\x04fake"},
                {"name": "broken.pdf", "mimeType": "application/pdf", "buffer": b"not a pdf"},
            ])
            warn = page.locator("#pfileWarn").inner_text()
            assert "另存为 PDF" in warn and "打印机驱动" in warn and "不是有效的 PDF" in warn, warn
            assert page.locator("#pgo").is_disabled()

        def cancel_print_job():
            reset_ipp(hold=True)
            open_fresh(page, base)
            page.wait_for_function("document.querySelector('#pstate').textContent.includes('空闲')")
            page.set_input_files("#fileInput", str(TEST_PDF))
            page.click("#pgo")
            page.wait_for_function("document.querySelector('#pmsg').textContent.includes('任务 #')", timeout=10000)
            page.click("#pcancel")
            page.wait_for_function("document.querySelector('#pmsg').className === 'warn'", timeout=10000)
            assert "已取消" in page.locator("#pmsg").inner_text()
            assert len(Mock.ipp_cancels) >= 1

        def scan_to_print_copy_flow():
            reset_ipp()
            setup([("page", COLOR[0]), ("page", COLOR[1]), ("404",)])
            msg, cls, _ = run_scan(page, base)
            assert cls == "ok", (msg, cls)
            page.locator(".batch .blinks button", has_text="打印这份").click()
            assert page.locator("#printPanel").is_visible()
            assert page.locator("#pqueue .pfile").count() == 1
            page.click("#pgo")
            page.wait_for_function("document.querySelector('#pmsg').className === 'ok'", timeout=15000)
            assert len(Mock.ipp_jobs) == 1
            j = next(iter(Mock.ipp_jobs.values()))
            r = PdfReader(io.BytesIO(j["doc"]))
            assert len(r.pages) == 2

        page.on("dialog", lambda d: d.accept())
        for name, fn in [("default_tab_is_print", default_tab_is_print),
                         ("print_pdf_duplex_ranges", print_pdf_duplex_ranges),
                         ("print_images_to_a4_pdf", print_images_to_a4_pdf),
                         ("reject_office_and_invalid", reject_office_and_invalid),
                         ("cancel_print_job", cancel_print_job),
                         ("scan_to_print_copy_flow", scan_to_print_copy_flow),
                         ("multi_page_pdf", multi_page_pdf), ("gray_pdf_410_completed", gray_pdf_410_completed),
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
