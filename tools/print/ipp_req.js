// Build an IPP Get-Printer-Attributes request for the tray / media attributes.
const fs = require('fs');
const parts = [];
const u8 = (...b) => parts.push(Buffer.from(b));
const str = (tag, name, value) => {
  const n = Buffer.from(name), v = Buffer.from(value);
  const h = Buffer.alloc(5); h[0] = tag; h.writeUInt16BE(n.length, 1);
  parts.push(h.subarray(0, 3), n);
  const l = Buffer.alloc(2); l.writeUInt16BE(v.length); parts.push(l, v);
};
u8(0x02, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x01, 0x01);   // IPP 2.0, Get-Printer-Attributes, id 1, operation group
str(0x47, 'attributes-charset', 'utf-8');
str(0x48, 'attributes-natural-language', 'en');
str(0x45, 'printer-uri', 'ipp://localhost/ipp/print');
const want = ['printer-input-tray', 'media-ready', 'media-col-ready', 'media-default', 'media-source-supported', 'printer-state-reasons'];
want.forEach((w, i) => str(0x44, i ? '' : 'requested-attributes', w));
u8(0x03);
fs.writeFileSync(process.argv[2], Buffer.concat(parts));
