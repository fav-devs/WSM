#!/usr/bin/env python3
"""Small, dependency-free FAT12/16/32 helper for WSM's host side (Python 3.8+, standard library only).

Used by:
  * scripts/build-provision-image.py  -> build_image(): a FAT16 "superfloppy" image (no partition
    table) from a folder, volume label e.g. WSMPROV, long file names (VFAT LFN), deterministic.
  * scripts/wsm-oc-csr.py             -> FatVolume: read and replace one file (EFI/OC/config.plist)
    inside a raw disk image (GPT, MBR or no partition table), in place.

Not a general file system driver: no deletes, no renames, no directory creation in existing images.
Everything is bounds-checked; a malformed image raises FatError instead of writing anything.
"""
import os
import struct

SECTOR = 512
FIXED_DATE = (2026 - 1980) << 9 | 1 << 5 | 1        # 2026-01-01, keeps images reproducible
FIXED_TIME = 0


class FatError(Exception):
    pass


# ----------------------------------------------------------------------------------- names

_SHORT_OK = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'()-@^_`{}~")


def _is_short(name):
    if name in (".", ".."):
        return True
    base, dot, ext = name.partition(".")
    return (name == name.upper() and 1 <= len(base) <= 8 and len(ext) <= 3 and "." not in ext
            and all(c in _SHORT_OK for c in base + ext))


def _short_name(name, taken):
    """8.3 name (11 bytes) for name; BASIS~N when a long name entry is needed."""
    if _is_short(name):
        base, _, ext = name.partition(".")
        return (base.ljust(8) + ext.ljust(3)).encode("ascii")
    stem, _, ext = name.upper().rpartition(".") if "." in name.strip(".") else (name.upper(), "", "")
    clean = lambda s: "".join(c if c in _SHORT_OK else "_" for c in s.replace(" ", "").replace(".", ""))
    stem, ext = clean(stem) or "_", clean(ext)[:3]
    for n in range(1, 1000000):
        tail = "~%d" % n
        cand = (stem[: 8 - len(tail)] + tail).ljust(8) + ext.ljust(3)
        if cand not in taken:
            return cand.encode("ascii")
    raise FatError("too many similar names")


def _lfn_checksum(short11):
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _lfn_entries(name, short11):
    units = name.encode("utf-16-le")
    chars = [units[i:i + 2] for i in range(0, len(units), 2)]
    if len(chars) > 255:
        raise FatError("name too long: " + name)
    chars.append(b"\0\0")
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    if len(chars) > 13 and chars[-14:] == [b"\0\0"] + [b"\xff\xff"] * 13:
        chars = chars[:-13]                        # name fills the last entry exactly
    csum = _lfn_checksum(short11)
    parts = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    out = []
    for seq, part in enumerate(parts, 1):
        e = bytearray(32)
        e[0] = seq | (0x40 if seq == len(parts) else 0)
        e[1:11] = b"".join(part[0:5]); e[11] = 0x0F; e[13] = csum
        e[14:26] = b"".join(part[5:11]); e[28:32] = b"".join(part[11:13])
        out.append(bytes(e))
    return list(reversed(out))


def _dir_entry(short11, attr, cluster, size):
    return struct.pack("<11sBBBHHHHHHHI", short11, attr, 0, 0, FIXED_TIME, FIXED_DATE, FIXED_DATE,
                       (cluster >> 16) & 0xFFFF, FIXED_TIME, FIXED_DATE, cluster & 0xFFFF, size)


# ----------------------------------------------------------------------------------- builder

def build_image(src_dir, out_path, label="WSMPROV", size_mb=None):
    """Writes a FAT16 superfloppy image containing src_dir's files and folders."""
    files = []
    total = 0
    for root, dirs, names in os.walk(src_dir):
        dirs.sort()
        for n in sorted(names):
            p = os.path.join(root, n)
            if os.path.islink(p):
                raise FatError("symbolic links are not supported: " + p)
            total += os.path.getsize(p)
            files.append(p)
    if size_mb is None:
        size_mb = max(16, int(total * 1.25 / 1048576) + 8)
    if not 16 <= size_mb <= 2000:
        raise FatError("size must be 16..2000 MB for FAT16")
    sectors = size_mb * 2048
    spc = 1
    while sectors // spc > 65524 - 64:
        spc *= 2
    reserved, nfats, root_entries = 1, 2, 512
    root_sectors = root_entries * 32 // SECTOR
    clusters = (sectors - reserved - root_sectors) // spc
    fat_sectors = (clusters * 2 + 4 + SECTOR - 1) // SECTOR
    clusters = (sectors - reserved - root_sectors - nfats * fat_sectors) // spc
    if not 4085 <= clusters <= 65524:
        raise FatError("cluster count %d out of FAT16 range" % clusters)
    data_start = reserved + nfats * fat_sectors + root_sectors
    csize = spc * SECTOR
    fat = [0] * (clusters + 2)
    fat[0], fat[1] = 0xFFF8, 0xFFFF
    data = {}                     # cluster -> bytes
    next_free = [2]

    def alloc(nbytes):
        n = max(1, (nbytes + csize - 1) // csize)
        first = next_free[0]
        if first + n > clusters + 2:
            raise FatError("image too small for the content")
        for i in range(n):
            fat[first + i] = first + i + 1 if i < n - 1 else 0xFFFF
        next_free[0] += n
        return first, n

    def write_chain(first, blob):
        for i in range(0, max(len(blob), 1), csize):
            data[first + i // csize] = blob[i:i + csize]

    vid = struct.unpack("<I", struct.pack("<I", (sum(label.encode()) * 2654435761) & 0xFFFFFFFF))[0]

    def make_dir(path, self_cluster, parent_cluster, is_root, nclusters=0):
        entries = []
        taken = set()
        if is_root:
            entries.append(_dir_entry(label.upper().encode("ascii")[:11].ljust(11), 0x08, 0, 0))
        else:
            entries.append(_dir_entry(b".          ", 0x10, self_cluster, 0))
            entries.append(_dir_entry(b"..         ", 0x10, parent_cluster, 0))
        for n in sorted(os.listdir(path)):
            p = os.path.join(path, n)
            short = _short_name(n, taken)
            taken.add(short.decode("ascii"))
            lfn = [] if _is_short(n) else _lfn_entries(n, short)
            if os.path.isdir(p):
                # Room for the folder's entries: 2 + per name its LFN entries and the 8.3 entry.
                slots = 2 + sum(1 + (len(c.encode("utf-16-le")) // 2 + 13) // 13 for c in os.listdir(p))
                first, count = alloc(slots * 32)
                make_dir(p, first, 0 if is_root else self_cluster, False, count)
                entries += lfn + [_dir_entry(short, 0x10, first, 0)]
            else:
                blob = open(p, "rb").read()
                first, _ = alloc(len(blob)) if blob else (0, 0)
                if blob:
                    write_chain(first, blob)
                entries += lfn + [_dir_entry(short, 0x20, first, len(blob))]
        raw = b"".join(entries)
        if is_root:
            if len(raw) > root_entries * 32:
                raise FatError("too many entries in the root folder")
            return raw
        if len(raw) > nclusters * csize:
            raise FatError("internal: folder %s outgrew its clusters" % path)
        write_chain(self_cluster, raw)
        return raw

    root_raw = make_dir(src_dir, 0, 0, True)
    boot = bytearray(SECTOR)
    boot[0:3] = b"\xEB\x3C\x90"
    boot[3:11] = b"WSMFAT  "
    struct.pack_into("<HBHBHHBHHHII", boot, 11, SECTOR, spc, reserved, nfats, root_entries,
                     sectors if sectors < 65536 else 0, 0xF8, fat_sectors, 32, 64, 0,
                     sectors if sectors >= 65536 else 0)
    struct.pack_into("<BBBI11s8s", boot, 36, 0x80, 0, 0x29, vid, label.upper().encode("ascii")[:11].ljust(11), b"FAT16   ")
    boot[510:512] = b"\x55\xAA"
    fat_bytes = struct.pack("<%dH" % len(fat), *fat).ljust(fat_sectors * SECTOR, b"\0")
    with open(out_path, "wb") as f:
        f.truncate(sectors * SECTOR)
        f.seek(0); f.write(boot)
        for i in range(nfats):
            f.seek((reserved + i * fat_sectors) * SECTOR); f.write(fat_bytes)
        f.seek((reserved + nfats * fat_sectors) * SECTOR); f.write(root_raw)
        for c, blob in data.items():
            f.seek((data_start + (c - 2) * spc) * SECTOR); f.write(blob)
    return out_path


# ----------------------------------------------------------------------------------- reader / patcher

def partitions(img):
    """Byte offsets of candidate FAT volumes in a raw disk image (GPT, MBR, or the whole image)."""
    img.seek(0)
    head = img.read(SECTOR * 2)
    out = []
    if len(head) >= 1024 and head[512:520] == b"EFI PART":
        lba, count, esize = struct.unpack_from("<QII", head, 512 + 72)
        if esize < 128 or count > 1024:
            raise FatError("bad GPT header")
        img.seek(lba * SECTOR)
        table = img.read(count * esize)
        for i in range(count):
            e = table[i * esize:(i + 1) * esize]
            if len(e) < 48 or e[:16] == b"\0" * 16:
                continue
            first = struct.unpack_from("<Q", e, 32)[0]
            out.append(first * SECTOR)
    elif len(head) >= 512 and head[510:512] == b"\x55\xAA" and not _looks_like_bpb(head):
        for i in range(4):
            typ = head[446 + i * 16 + 4]
            start = struct.unpack_from("<I", head, 446 + i * 16 + 8)[0]
            if typ and typ != 0xEE and start:
                out.append(start * SECTOR)
    if not out:
        out.append(0)
    return out


def _looks_like_bpb(sec):
    bps, spc = struct.unpack_from("<HB", sec, 11)
    return sec[0] in (0xEB, 0xE9) and bps in (512, 1024, 2048, 4096) and spc in (1, 2, 4, 8, 16, 32, 64, 128)


class FatVolume:
    def __init__(self, f, offset=0):
        self.f, self.off = f, offset
        f.seek(offset)
        bs = f.read(SECTOR)
        if len(bs) < SECTOR or not _looks_like_bpb(bs) or bs[510:512] != b"\x55\xAA":
            raise FatError("no FAT boot sector at offset %d" % offset)
        (self.bps, self.spc, self.reserved, self.nfats, self.root_entries, tot16, _media, fat16,
         _spt, _heads, _hidden, tot32) = struct.unpack_from("<HBHBHHBHHHII", bs, 11)
        self.fat_size = fat16 or struct.unpack_from("<I", bs, 36)[0]
        total = tot16 or tot32
        self.root_sectors = (self.root_entries * 32 + self.bps - 1) // self.bps
        self.data_start = self.reserved + self.nfats * self.fat_size + self.root_sectors
        if not self.fat_size or total <= self.data_start:
            raise FatError("inconsistent BPB")
        self.clusters = (total - self.data_start) // self.spc
        self.type = 12 if self.clusters < 4085 else 16 if self.clusters < 65525 else 32
        self.root_cluster = struct.unpack_from("<I", bs, 44)[0] if self.type == 32 else 0
        self.csize = self.bps * self.spc
        f.seek(offset + self.reserved * self.bps)
        self.fat = bytearray(f.read(self.fat_size * self.bps))

    # FAT entries
    def _get(self, c):
        if self.type == 16:
            return struct.unpack_from("<H", self.fat, c * 2)[0]
        if self.type == 32:
            return struct.unpack_from("<I", self.fat, c * 4)[0] & 0x0FFFFFFF
        v = struct.unpack_from("<H", self.fat, c * 3 // 2)[0]
        return v >> 4 if c & 1 else v & 0xFFF

    def _set(self, c, v):
        if self.type == 16:
            struct.pack_into("<H", self.fat, c * 2, v & 0xFFFF)
        elif self.type == 32:
            old = struct.unpack_from("<I", self.fat, c * 4)[0]
            struct.pack_into("<I", self.fat, c * 4, (old & 0xF0000000) | (v & 0x0FFFFFFF))
        else:
            i = c * 3 // 2
            old = struct.unpack_from("<H", self.fat, i)[0]
            new = (old & 0x000F) | ((v & 0xFFF) << 4) if c & 1 else (old & 0xF000) | (v & 0xFFF)
            struct.pack_into("<H", self.fat, i, new)

    def _eoc(self):
        return {12: 0xFFF, 16: 0xFFFF, 32: 0x0FFFFFFF}[self.type]

    def _is_end(self, v):
        return v >= {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[self.type]

    def chain(self, first):
        out, c = [], first
        while 2 <= c < self.clusters + 2:
            if c in out or len(out) > self.clusters:
                raise FatError("cluster loop")
            out.append(c)
            c = self._get(c)
            if self._is_end(c):
                break
        return out

    def _cpos(self, c):
        return self.off + (self.data_start + (c - 2) * self.spc) * self.bps

    def _read_chain(self, first):
        buf = bytearray()
        for c in self.chain(first):
            self.f.seek(self._cpos(c)); buf += self.f.read(self.csize)
        return bytes(buf)

    def _dir_raw(self, cluster):
        """(bytes, [absolute byte offset of each 32-byte slot])"""
        if cluster == 0 and self.type != 32:
            pos = self.off + (self.reserved + self.nfats * self.fat_size) * self.bps
            self.f.seek(pos)
            raw = self.f.read(self.root_entries * 32)
            return raw, [pos + i * 32 for i in range(len(raw) // 32)]
        first = cluster or self.root_cluster
        raw, slots = bytearray(), []
        for c in self.chain(first):
            self.f.seek(self._cpos(c)); raw += self.f.read(self.csize)
            slots += [self._cpos(c) + i * 32 for i in range(self.csize // 32)]
        return bytes(raw), slots

    def listdir(self, cluster=0):
        raw, slots = self._dir_raw(cluster)
        out, lfn = [], []
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn = []; continue
            if e[11] == 0x0F:
                lfn.insert(0, e[1:11] + e[14:26] + e[28:32]); continue
            attr = e[11]
            if attr & 0x08:
                lfn = []; continue
            short = e[0:8].decode("latin-1").rstrip() + ("." + e[8:11].decode("latin-1").rstrip() if e[8:11].strip() else "")
            name = b"".join(lfn).decode("utf-16-le", "replace").split("\0")[0] if lfn else short
            lfn = []
            first = struct.unpack_from("<H", e, 26)[0] | (struct.unpack_from("<H", e, 20)[0] << 16 if self.type == 32 else 0)
            out.append({"name": name, "short": short, "dir": bool(attr & 0x10), "cluster": first,
                        "size": struct.unpack_from("<I", e, 28)[0], "slot": slots[i // 32]})
        return out

    def lookup(self, path):
        cluster, entry = 0, None
        for part in [p for p in path.replace("\\", "/").split("/") if p]:
            match = [e for e in self.listdir(cluster) if e["name"].lower() == part.lower() or e["short"].lower() == part.lower()]
            if not match:
                raise FatError("not found: " + path)
            entry = match[0]
            cluster = entry["cluster"]
        if entry is None:
            raise FatError("not a file: " + path)
        return entry

    def read(self, path):
        e = self.lookup(path)
        if e["dir"]:
            raise FatError("is a directory: " + path)
        return self._read_chain(e["cluster"])[: e["size"]] if e["cluster"] else b""

    def replace(self, path, blob):
        """Overwrites an existing file in place, growing or shrinking its cluster chain."""
        e = self.lookup(path)
        if e["dir"] or not e["cluster"]:
            raise FatError("cannot replace " + path)
        chain = self.chain(e["cluster"])
        need = max(1, (len(blob) + self.csize - 1) // self.csize)
        if need > len(chain):
            free = [c for c in range(2, self.clusters + 2) if self._get(c) == 0][: need - len(chain)]
            if len(free) < need - len(chain):
                raise FatError("volume full")
            for a, b in zip(chain[-1:] + free[:-1], free):
                self._set(a, b)
            chain += free
        for c in chain[need:]:
            self._set(c, 0)
        chain = chain[:need]
        self._set(chain[-1], self._eoc())
        for i, c in enumerate(chain):
            piece = blob[i * self.csize:(i + 1) * self.csize].ljust(self.csize, b"\0")
            self.f.seek(self._cpos(c)); self.f.write(piece)
        self.f.seek(e["slot"] + 28); self.f.write(struct.pack("<I", len(blob)))
        for i in range(self.nfats):
            self.f.seek(self.off + (self.reserved + i * self.fat_size) * self.bps); self.f.write(self.fat)
        self.f.flush()


def find_file(img, path):
    """(FatVolume, entry) for the first volume in img that contains path."""
    for off in partitions(img):
        try:
            v = FatVolume(img, off)
            v.lookup(path)
            return v
        except FatError:
            continue
    raise FatError("no FAT volume with " + path)
