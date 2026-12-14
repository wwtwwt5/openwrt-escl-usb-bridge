// Summarise a PJL + PCL XL print file: PJL lines, MediaSize / orientation / source per page.
const fs = require('fs');
const b = fs.readFileSync(process.argv[2]);
const txt = b.toString('latin1');
for (const l of txt.split(/\r?\n/)) if (l.includes('@PJL')) console.log('PJL', l.replace(/[\x00-\x1f]/g, '').slice(0, 120));
const hdr = txt.indexOf(') HP-PCL XL');
console.log('PCL XL header:', hdr >= 0 ? txt.slice(hdr, txt.indexOf('\n', hdr)).trim() : 'none');
const SIZE = { 0: 'Letter', 1: 'Legal', 2: 'A4', 3: 'Executive', 4: 'Ledger', 5: 'A3', 6: 'COM10', 7: 'Monarch', 8: 'C5', 9: 'DL', 10: 'JB4', 11: 'JB5', 12: 'B5', 14: 'JPostcard', 15: 'JDoublePostcard', 16: 'A5', 17: 'A6', 18: 'JB6' };
// ubyte attr: c0 <v> f8 <id>; string attr (ubyte_array): c8 c0 <len> <chars> f8 <id>
const attr = { 0x25: 'MediaSize', 0x26: 'MediaSource', 0x28: 'Orientation', 0x2f: 'CustomMediaSize' };
let page = 0;
for (let i = 0; i < b.length - 4; i++) {
  if (b[i] === 0xf8 && attr[b[i + 1]]) {
    const id = b[i + 1];
    let val = '?';
    if (b[i - 2] === 0xc0) val = id === 0x25 ? (SIZE[b[i - 1]] ?? 'enum ' + b[i - 1]) : String(b[i - 1]);
    else {
      const m = txt.slice(Math.max(0, i - 24), i).match(/\xc8\xc0(.)([A-Za-z0-9 ]+)$/s);
      if (m) val = JSON.stringify(m[2]);
    }
    console.log(`  ${attr[id]} = ${val}`);
  }
  if (b[i] === 0x43 && b[i - 2] === 0xf8 && b[i - 1] === 0x28) console.log(`BeginPage #${++page}`);
}
