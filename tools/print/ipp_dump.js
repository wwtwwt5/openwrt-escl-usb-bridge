// Minimal IPP response decoder: prints attribute names and values; collections are flattened.
const b = require('fs').readFileSync(process.argv[2]);
console.log('status 0x' + b.readUInt16BE(2).toString(16));
let i = 8, name = '', depth = 0;
while (i < b.length) {
  const tag = b[i++];
  if (tag === 0x03) break;
  if (tag < 0x10) { continue; }                        // group delimiter
  const nl = b.readUInt16BE(i); i += 2;
  const n = b.toString('utf8', i, i + nl); i += nl;
  const vl = b.readUInt16BE(i); i += 2;
  const v = b.subarray(i, i + vl); i += vl;
  if (tag === 0x34) { depth++; console.log(' '.repeat(2 * depth) + (n || name) + ' {'); if (n) name = n; continue; }
  if (tag === 0x37) { console.log(' '.repeat(2 * depth) + '}'); depth--; continue; }
  if (tag === 0x4a) { process.stdout.write(' '.repeat(2 * depth + 2) + v.toString() + ' = '); continue; } // memberAttrName
  let val;
  if (tag === 0x21 || tag === 0x23) val = v.readInt32BE(0);
  else if (tag === 0x22) val = !!v[0];
  else val = JSON.stringify(v.toString('utf8'));
  if (depth) console.log(val);
  else { if (n) name = n; console.log((n ? n : '  +') + (n ? ' = ' : ' ') + val); }
}
