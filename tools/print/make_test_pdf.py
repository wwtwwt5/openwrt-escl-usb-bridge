"""Render a4-test.html to an exact A4 PDF (and a PNG preview) with Edge."""
from pathlib import Path

from playwright.sync_api import sync_playwright
from pypdf import PdfReader

here = Path(__file__).resolve().parent
with sync_playwright() as pw:
    b = pw.chromium.launch(channel="msedge")
    p = b.new_page(viewport={"width": 794, "height": 1123})
    p.goto((here / "a4-test.html").as_uri())
    p.pdf(path=str(here / "A4打印测试页.pdf"), prefer_css_page_size=True, print_background=True)
    p.screenshot(path=str(here / "a4-test-preview.png"), full_page=True)
    b.close()
r = PdfReader(here / "A4打印测试页.pdf")
print(len(r.pages), "page(s), mediabox", [round(float(v), 2) for v in r.pages[0].mediabox])
