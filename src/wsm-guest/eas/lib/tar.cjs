'use strict';
// Minimal ustar/pax writer for the chunked project archive (docs/eas-prestage.md).
//
// A chunk is a run of tar entries with no end-of-archive marker, compressed as one gzip member.
// The archive is chunk members concatenated, then one member holding the two zero blocks that end a
// tar. gzip readers (gzip -d, bsdtar/libarchive, GNU tar, Node's zlib) read concatenated members as
// one stream, which is what `tar -zxf` in @expo/build-tools does with it.

const fs = require('fs');
const zlib = require('zlib');

const BLOCK = 512;
const ZERO = Buffer.alloc(BLOCK * 2);

function octal(n, width) {   // width includes the trailing NUL
  const s = Math.floor(n).toString(8);
  if (s.length > width - 1) return null;
  return s.padStart(width - 1, '0') + '\0';
}

function isPlainAscii(buf) {
  for (const b of buf) if (b < 0x20 || b > 0x7e) return false;
  return true;
}

function paxRecord(key, value) {
  const body = ` ${key}=${value}\n`;
  const bodyLen = Buffer.byteLength(body);
  let len = bodyLen + String(bodyLen).length;
  if (String(len).length !== String(len - bodyLen).length) len = bodyLen + String(len).length;
  return `${len}${body}`;
}

function rawHeader({ name, mode, size, mtime, type, linkname }) {
  const h = Buffer.alloc(BLOCK);
  h.write(name, 0, 100, 'utf8');
  h.write(octal(mode & 0o7777, 8), 100, 'ascii');
  h.write(octal(0, 8), 108, 'ascii');
  h.write(octal(0, 8), 116, 'ascii');
  h.write(octal(size, 12) || octal(0, 12), 124, 'ascii');
  h.write(octal(Math.max(0, mtime), 12) || octal(0, 12), 136, 'ascii');
  h.write('        ', 148, 'ascii');
  h.write(type, 156, 'ascii');
  if (linkname) h.write(linkname, 157, 100, 'utf8');
  h.write('ustar\0', 257, 'ascii');
  h.write('00', 263, 'ascii');
  let sum = 0;
  for (const b of h) sum += b;
  h.write(octal(sum, 7) + ' ', 148, 'ascii');
  return h;
}

// Header block(s) for one entry. type: 'file' | 'dir' | 'symlink'. name is the full archive path
// (directories without the trailing slash; it is added here).
function header({ name, type, mode, size = 0, mtime = 0, linkname = '' }) {
  const fullName = type === 'dir' ? name + '/' : name;
  const tf = type === 'file' ? '0' : type === 'dir' ? '5' : '2';
  const nameBuf = Buffer.from(fullName, 'utf8');
  const linkBuf = Buffer.from(linkname, 'utf8');
  const pax = [];
  if (nameBuf.length > 100 || !isPlainAscii(nameBuf)) pax.push(paxRecord('path', fullName));
  if (linkBuf.length > 100 || !isPlainAscii(linkBuf)) pax.push(paxRecord('linkpath', linkname));
  if (octal(size, 12) === null) pax.push(paxRecord('size', String(size)));
  const parts = [];
  if (pax.length) {
    const body = Buffer.from(pax.join(''), 'utf8');
    parts.push(rawHeader({ name: 'project/PaxHeader', mode: 0o644, size: body.length, mtime, type: 'x' }));
    parts.push(body, Buffer.alloc((BLOCK - (body.length % BLOCK)) % BLOCK));
  }
  const shortName = nameBuf.length > 100 || !isPlainAscii(nameBuf) ? asciiStub(fullName) : fullName;
  const shortLink = linkBuf.length > 100 || !isPlainAscii(linkBuf) ? asciiStub(linkname) : linkname;
  parts.push(rawHeader({ name: shortName, mode, size: type === 'file' ? size : 0, mtime, type: tf, linkname: shortLink }));
  return Buffer.concat(parts);
}

function asciiStub(s) {   // readers use the pax value; this only has to be valid ASCII of 100 bytes or less
  return s.replace(/[^\x20-\x7e]/g, '_').slice(-100);
}

function padding(size) { return Buffer.alloc((BLOCK - (size % BLOCK)) % BLOCK); }

// Writes one gzip member holding `entries` to `outFile`.
// entries: [{ name, type, mode, size, mtime, linkname, src }] where src is the file to read for 'file'.
// Throws if a file's size changed since it was scanned (the caller rebuilds or falls back).
async function writeChunk(outFile, entries, level) {
  const gz = zlib.createGzip({ level, memLevel: 9 });
  const out = fs.createWriteStream(outFile);
  const done = new Promise((resolve, reject) => {
    out.on('finish', resolve).on('error', reject);
    gz.on('error', reject);
  });
  gz.pipe(out);
  const write = buf => (gz.write(buf) ? null : new Promise(r => gz.once('drain', r)));
  for (const e of entries) {
    const w = write(header(e));
    if (w) await w;
    if (e.type !== 'file') continue;
    let seen = 0;
    if (e.size <= 4 << 20) {
      const data = await fs.promises.readFile(e.src);
      seen = data.length;
      if (seen === e.size) { const w2 = write(data); if (w2) await w2; }
    } else {
      const rs = fs.createReadStream(e.src, { highWaterMark: 1 << 20 });
      for await (const d of rs) {
        seen += d.length;
        if (seen > e.size) break;
        const w2 = write(d); if (w2) await w2;
      }
    }
    if (seen !== e.size) {
      gz.destroy(); out.destroy();
      const err = new Error(`file changed while archiving: ${e.src} (${e.size} -> ${seen} bytes)`);
      err.code = 'WSM_FILE_CHANGED';
      throw err;
    }
    const pad = padding(e.size);
    if (pad.length) { const w3 = write(pad); if (w3) await w3; }
  }
  gz.end();
  await done;
}

// The last gzip member: the two zero blocks that end a tar.
function endMember() { return zlib.gzipSync(ZERO, { level: 9 }); }

module.exports = { header, writeChunk, endMember, BLOCK };
