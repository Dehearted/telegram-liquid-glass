// Generates assets/icon.ico (16..256 px): a frosted glass droplet on a blue tile.
// Usage: node tools/make-icon.js
const fs = require('fs'), path = require('path'), zlib = require('zlib');
const CRC = Array.from({ length: 256 }, (_, n) => { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0; });
const crc32 = b => { let c = 0xffffffff; for (const x of b) c = CRC[(c ^ x) & 255] ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };
function png(n, rgba) {
  const raw = Buffer.alloc((n * 4 + 1) * n);
  for (let y = 0; y < n; y++) rgba.copy(raw, y * (n * 4 + 1) + 1, y * n * 4, (y + 1) * n * 4);
  const chunk = (t, d) => { const l = Buffer.alloc(4); l.writeUInt32BE(d.length); const td = Buffer.concat([Buffer.from(t), d]); const c = Buffer.alloc(4); c.writeUInt32BE(crc32(td)); return Buffer.concat([l, td, c]); };
  const h = Buffer.alloc(13); h.writeUInt32BE(n, 0); h.writeUInt32BE(n, 4); h[8] = 8; h[9] = 6;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', h), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}
const clamp = v => Math.max(0, Math.min(1, v));
const mix = (a, b, t) => a + (b - a) * t;
function sdRoundBox(x, y, b, r) { const qx = Math.abs(x) - b + r, qy = Math.abs(y) - b + r; return Math.hypot(Math.max(qx, 0), Math.max(qy, 0)) + Math.min(Math.max(qx, qy), 0) - r; }
function sdDrop(x, y) {             // circle with a pointed top
  const c = Math.hypot(x, y - 0.12) - 0.42;
  const cone = Math.max(Math.abs(x) * 0.9 - (y + 0.62) * 0.47, -(y + 0.62));
  const t = Math.max(cone, y - 0.12), k = 0.06, h = Math.max(k - Math.abs(c - t), 0) / k; return Math.min(c, t) - h * h * k * 0.25;
}
function render(n) {
  const ss = 4, out = Buffer.alloc(n * n * 4);
  for (let py = 0; py < n; py++) for (let px = 0; px < n; px++) {
    let R = 0, G = 0, B = 0, A = 0;
    for (let sy = 0; sy < ss; sy++) for (let sx = 0; sx < ss; sx++) {
      const x = ((px + (sx + 0.5) / ss) / n) * 2 - 1, y = ((py + (sy + 0.5) / ss) / n) * 2 - 1;
      const tile = sdRoundBox(x, y, 0.94, 0.38);
      if (tile > 0) continue;
      // tile: deep blue gradient
      let r = mix(0.10, 0.03, (y + 1) / 2), g = mix(0.42, 0.16, (y + 1) / 2), b = mix(0.95, 0.52, (y + 1) / 2);
      // soft light blobs behind the glass
      const blob = Math.exp(-((x + 0.45) ** 2 + (y - 0.45) ** 2) * 3.0) * 0.55;
      r += blob * 0.55; g += blob * 0.35; b += blob * 0.1;
      // glass droplet
      const d = sdDrop(x, y);
      if (d < 0) {
        const t = clamp(-d / 0.5);
        r = mix(r, 1, 0.30 + 0.10 * t); g = mix(g, 1, 0.32 + 0.10 * t); b = mix(b, 1, 0.30 + 0.06 * t);
        const rim = Math.exp(-(((d + 0.025) / 0.03) ** 2));
        r = mix(r, 1, rim * 0.85); g = mix(g, 1, rim * 0.85); b = mix(b, 1, rim * 0.85);
        const spec = Math.exp(-(((x + 0.16) / 0.11) ** 2 + ((y - 0.02) / 0.2) ** 2));
        r = mix(r, 1, spec * 0.9); g = mix(g, 1, spec * 0.9); b = mix(b, 1, spec * 0.9);
      }
      // tile edge highlight
      const edge = Math.exp(-(((tile + 0.02) / 0.025) ** 2)) * (y < 0 ? 0.35 : 0.12);
      r = mix(r, 1, edge); g = mix(g, 1, edge); b = mix(b, 1, edge);
      R += clamp(r); G += clamp(g); B += clamp(b); A += 1;
    }
    const s = ss * ss, o = (py * n + px) * 4;
    if (A) { out[o] = Math.round(R / A * 255); out[o + 1] = Math.round(G / A * 255); out[o + 2] = Math.round(B / A * 255); }
    out[o + 3] = Math.round(A / s * 255);
  }
  return out;
}
const sizes = [16, 24, 32, 48, 64, 128, 256];
const images = sizes.map(n => png(n, render(n)));
const head = Buffer.alloc(6); head.writeUInt16LE(0, 0); head.writeUInt16LE(1, 2); head.writeUInt16LE(sizes.length, 4);
let offset = 6 + 16 * sizes.length; const dir = [];
sizes.forEach((n, i) => { const e = Buffer.alloc(16); e[0] = n & 255; e[1] = n & 255; e.writeUInt16LE(1, 4); e.writeUInt16LE(32, 6); e.writeUInt32LE(images[i].length, 8); e.writeUInt32LE(offset, 12); offset += images[i].length; dir.push(e); });
const root = path.join(__dirname, '..');
fs.writeFileSync(path.join(root, 'assets', 'icon.ico'), Buffer.concat([head, ...dir, ...images]));
fs.writeFileSync(path.join(root, 'assets', 'icon-256.png'), images[images.length - 1]);
console.log('wrote assets/icon.ico');
