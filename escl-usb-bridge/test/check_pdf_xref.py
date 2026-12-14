"""Strictly verify PDFs written by the web page: every xref offset must point at its 'N 0 obj'."""
import re
import sys

from pypdf import PdfReader

for path in sys.argv[1:]:
    data = open(path, "rb").read()
    sx = int(re.search(rb"startxref\n(\d+)\n%%EOF\n$", data).group(1))
    assert data[sx:sx + 5] == b"xref\n", "startxref does not point at xref"
    m = re.match(rb"xref\n0 (\d+)\n", data[sx:])
    count = int(m.group(1))
    table = data[sx + m.end(): sx + m.end() + 20 * count]
    for i in range(1, count):
        off = int(table[20 * i: 20 * i + 10])
        assert data[off:].startswith(b"%d 0 obj\n" % i), f"object {i} offset {off} wrong"
    r = PdfReader(path, strict=True)
    print(f"OK {path}: {len(r.pages)} pages, {count - 1} objects, {len(data)} bytes, header {data[:8]!r}")
