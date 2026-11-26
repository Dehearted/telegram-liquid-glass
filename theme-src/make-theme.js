// Builds theme/LiquidGlass.tdesktop-theme from Telegram Desktop's official Night palette.
//
// Usage:  node theme-src/make-theme.js
//
// Every surface that should become glass is painted in an exact "key" colour.
// The Windhawk mod recognises these colours and replaces them with see-through
// glass, so the K values below MUST match kKeys in mod/telegram-liquid-glass.wh.cpp.
//
// Source palette: night.colors.tdesktop-theme, taken unchanged from
// https://github.com/telegramdesktop/tdesktop (Telegram/Resources/night.tdesktop-theme),
// licensed under GPL-3.0.

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const K = {
  PANEL:   '#0d1117', // chat list, header, compose area, main menu
  CHAT:    '#0b0e13', // chat background
  SIDEBAR: '#090c11', // folders side bar
  HOVER:   '#1a212c', // hover states
  ACTIVE:  '#1f4a7b', // selected chat, main menu cover
  MSGIN:   '#151c26', // incoming bubble
  MSGOUT:  '#234c7d', // outgoing bubble
  FIELD:   '#141a23', // input fields
  BOX:     '#0f141c', // boxes / dialogs, emoji panel
  SERVICE: '#121924', // date and service pills
  MENU:    '#181f2a', // pop-up menus, attach menu, tooltips
};
const T = '#00000000'; // fully transparent: shadows, dim layers, ripples

const overrides = {
  // panels
  windowBg: K.PANEL, windowBgOver: K.HOVER, windowShadowFgFallback: K.PANEL,
  lightButtonBg: K.PANEL, lightButtonBgOver: K.HOVER, outlineButtonBgOver: K.HOVER,
  titleBg: K.PANEL, titleBgActive: K.PANEL, titleButtonBg: K.PANEL, titleButtonBgActive: K.PANEL,
  titleButtonBgOver: K.HOVER, titleButtonBgActiveOver: K.HOVER,
  titleButtonCloseBg: K.PANEL, titleButtonCloseBgActive: K.PANEL,
  topBarBg: K.PANEL, historyComposeAreaBg: K.PANEL, historyComposeAreaBgOver: K.HOVER,
  historyPinnedBg: K.PANEL, historyReplyBg: K.PANEL, historyComposeButtonBgOver: K.HOVER,
  introBg: K.PANEL, mainMenuBg: K.PANEL, mainMenuCoverBg: K.ACTIVE,
  // chat list and folders
  dialogsBg: K.PANEL, dialogsBgOver: K.HOVER, dialogsBgActive: K.ACTIVE,
  sideBarBg: K.SIDEBAR, sideBarBgActive: K.HOVER,
  // inputs
  filterInputInactiveBg: K.FIELD, filterInputActiveBg: K.FIELD,
  // boxes and panels
  boxBg: K.BOX, boxSearchBg: K.BOX, boxDividerBg: K.BOX, contactsBg: K.BOX, contactsBgOver: K.HOVER,
  profileBg: K.BOX, emojiPanBg: K.BOX, emojiPanCategories: K.BOX, emojiPanBgOver: K.HOVER,
  // messages
  msgInBg: K.MSGIN, msgOutBg: K.MSGOUT, msgServiceBg: K.SERVICE, msgServiceBgSelected: '#2b5a8a',
  // pop-up menus (separate windows, the engine handles them too), tooltips
  menuBg: K.MENU, menuBgOver: K.HOVER, menuBgRipple: T, menuSeparatorFg: '#ffffff1a',
  tooltipBg: K.MENU, tooltipBorderFg: K.MENU,
  // shadows, dim layers and outlines would cut through the glass: remove them
  shadowFg: T, windowShadowFg: T, slideFadeOutBg: T, titleShadow: T, layerBg: T,
  historyToDownShadow: T, searchedBarBg: K.PANEL, historyUnreadBarBg: K.SERVICE, historyToDownBg: K.FIELD, historyToDownBgOver: K.HOVER, botKbBg: K.FIELD, botKbDownBg: K.HOVER, historyUnreadBarBorder: T, filterInputBorderFg: T,
  msgInShadow: T, msgOutShadow: T, msgInShadowSelected: T, msgOutShadowSelected: T,
  dialogsRippleBg: T, dialogsRippleBgActive: T, sideBarBgRipple: T, historyComposeButtonBgRipple: T,
  scrollBg: T, scrollBgOver: '#ffffff14', scrollBarBg: '#ffffff40', scrollBarBgOver: '#ffffff70',
  // brighter accents read better on glass
  windowBgActive: '#3d8bff', activeButtonBg: '#2f7bf0', activeButtonBgOver: '#3a86fa',
  windowActiveTextFg: '#7cc0ff', dialogsUnreadBg: '#2f7bf0', historyLinkInFg: '#7cc0ff',
};

const root = path.join(__dirname, '..');
const src = fs.readFileSync(path.join(__dirname, 'night.colors.tdesktop-theme'), 'utf8');
const seen = new Set();
let colors = src.split(/\r?\n/).map(line => {
  const m = line.match(/^(\w+):\s*([^;]+);(.*)$/);
  if (!m) return line;
  const [, key, , rest] = m;
  seen.add(key);
  if (overrides[key]) return `${key}: ${overrides[key]};${rest}`;
  if (/Ripple/.test(key) && /Bg/.test(key)) return `${key}: ${T};${rest}`; // no ripple flashes
  return line;
}).join('\n');
for (const [k, v] of Object.entries(overrides)) if (!seen.has(k)) colors += `\n${k}: ${v};`;
colors += '\n';

// 64x64 solid PNG in the chat-background key colour.
function solidPng(w, h, hex) {
  const r = parseInt(hex.slice(1, 3), 16), g = parseInt(hex.slice(3, 5), 16), b = parseInt(hex.slice(5, 7), 16);
  const raw = Buffer.alloc((w * 3 + 1) * h);
  for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) {
    const o = y * (w * 3 + 1) + 1 + x * 3; raw[o] = r; raw[o + 1] = g; raw[o + 2] = b;
  }
  const chunk = (type, data) => {
    const len = Buffer.alloc(4); len.writeUInt32BE(data.length);
    const td = Buffer.concat([Buffer.from(type), data]);
    const c = Buffer.alloc(4); c.writeUInt32BE(crc32(td));
    return Buffer.concat([len, td, c]);
  };
  const ihdr = Buffer.alloc(13); ihdr.writeUInt32BE(w, 0); ihdr.writeUInt32BE(h, 4); ihdr[8] = 8; ihdr[9] = 2;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]),
    chunk('IHDR', ihdr), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}

const CRC_TABLE = Array.from({ length: 256 }, (_, n) => {
  let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0;
});
function crc32(buf) { let c = 0xffffffff; for (const x of buf) c = CRC_TABLE[(c ^ x) & 255] ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; }

// Minimal ZIP writer (deflate), fixed timestamp so the output is reproducible.
function zip(files) {
  const locals = [], centrals = []; let offset = 0;
  const DOS_TIME = 0, DOS_DATE = (2026 - 1980) << 9 | 1 << 5 | 1;
  for (const [name, data] of files) {
    const nameBuf = Buffer.from(name), comp = zlib.deflateRawSync(data), crc = crc32(data);
    const lh = Buffer.alloc(30);
    lh.writeUInt32LE(0x04034b50, 0); lh.writeUInt16LE(20, 4); lh.writeUInt16LE(0, 6); lh.writeUInt16LE(8, 8);
    lh.writeUInt16LE(DOS_TIME, 10); lh.writeUInt16LE(DOS_DATE, 12); lh.writeUInt32LE(crc, 14);
    lh.writeUInt32LE(comp.length, 18); lh.writeUInt32LE(data.length, 22); lh.writeUInt16LE(nameBuf.length, 26); lh.writeUInt16LE(0, 28);
    const ch = Buffer.alloc(46);
    ch.writeUInt32LE(0x02014b50, 0); ch.writeUInt16LE(20, 4); ch.writeUInt16LE(20, 6); ch.writeUInt16LE(0, 8); ch.writeUInt16LE(8, 10);
    ch.writeUInt16LE(DOS_TIME, 12); ch.writeUInt16LE(DOS_DATE, 14); ch.writeUInt32LE(crc, 16);
    ch.writeUInt32LE(comp.length, 20); ch.writeUInt32LE(data.length, 24); ch.writeUInt16LE(nameBuf.length, 28);
    ch.writeUInt32LE(offset, 42);
    locals.push(lh, nameBuf, comp); centrals.push(ch, nameBuf);
    offset += 30 + nameBuf.length + comp.length;
  }
  const cd = Buffer.concat(centrals), end = Buffer.alloc(22);
  end.writeUInt32LE(0x06054b50, 0); end.writeUInt16LE(files.length, 8); end.writeUInt16LE(files.length, 10);
  end.writeUInt32LE(cd.length, 12); end.writeUInt32LE(offset, 16);
  return Buffer.concat([...locals, cd, end]);
}

const out = path.join(root, 'theme', 'LiquidGlass.tdesktop-theme');
fs.mkdirSync(path.dirname(out), { recursive: true });
fs.writeFileSync(out, zip([
  ['colors.tdesktop-theme', Buffer.from(colors)],
  ['background.png', solidPng(64, 64, K.CHAT)],
]));
console.log(`wrote ${path.relative(root, out)} (${Object.keys(overrides).length} overrides)`);
