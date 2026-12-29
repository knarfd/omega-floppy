#!/usr/bin/env python3
"""OMEGA-Stick server: a folder as a writable USB stick for an ESP32-S3 (firmware in ../src).

The folder is laid out as a FAT32 disk that exists only as a calculation. The board passes the sectors on
between USB and this program. What the host writes is kept in a temporary file next to it, and when the host
has been quiet for a moment the changed files are written back to the folder as ordinary files.

Nothing is lost by a mistake of the host: a file that it overwrites is first copied to .omega-sicherung, and one
that it deletes is moved to .omega-papierkorb. Both are not visible on the stick.

Only the Python standard library is needed (3.9 or later).
"""
import bisect
import hashlib
import hmac
import os
import shutil
import signal
import socket
import struct
import sys
import tempfile
import threading
import time
from array import array
from collections import OrderedDict

SECTOR, PER = 512, 64
CLUSTER = SECTOR * PER                      # 32 KB, also the block that the board asks for
START = 2048                                # of the partition
LEAST, MOST = 70_000, 1_000_000             # clusters: FAT32 starts at 65525; THEA1200 takes up to 32 GB
EOC = 0x0FFFFFFF
BACKUP, TRASH = '.omega-sicherung', '.omega-papierkorb'
JUNK = {BACKUP, TRASH, '.ds_store', '.appledouble', '.recycle', '#recycle', '@eadir', '@recycle', '.trashes',
        '.spotlight-v100', '.fseventsd', 'system volume information', '$recycle.bin', 'thumbs.db', 'lost+found'}
PART = '.omega-teil'                        # a file that is being written
BIG = 64 << 20                              # above this: no copy before a change
VERSION = '1.0'


def log(*a):
    print(time.strftime('%H:%M:%S'), *a, flush=True)


def junk(name):
    n = name.lower()
    return n in JUNK or n.startswith('._') or n.startswith('.smbdelete') or n.endswith(PART)


def vname(name):
    """The name on the stick: without what FAT does not allow."""
    s = ''.join('_' if ord(c) < 32 or c in '"*/:<>?\\|' or 0xD800 <= ord(c) < 0xE000 else c for c in name)
    if s and s[-1] in '. ':
        s = s[:-1] + '_'
    return s


class Node:
    __slots__ = ('name', 'real', 'dir', 'size', 'mtime', 'first', 'n', 'children', 'parent')

    def __init__(self, name, real, isdir, size=0, mtime=0, parent=None):
        self.name, self.real, self.dir, self.size, self.mtime, self.parent = name, real, isdir, size, mtime, parent
        self.first = self.n = 0
        self.children = []


class Known:
    """A file or folder of the stick as the folder on the server has it now."""
    __slots__ = ('dir', 'first', 'size', 'chain', 'node', 'real', 'made')

    def __init__(self, isdir, first, size, chain, node, real, made=False):
        self.dir, self.first, self.size, self.chain, self.node, self.real, self.made = isdir, first, size, chain, node, real, made


class Broken(Exception):
    """The host is in the middle of something: look again later."""


class Volume:
    def __init__(self, root, drawers=150, free_mb=2048, readonly=False):
        self.root, self.many, self.readonly = os.path.realpath(root), drawers, readonly
        self.lock = threading.RLock()
        t = time.time()
        self.top = Node('', self.root, True)
        self.warned = 0
        self._scan(self.top, {self._id(self.root)}, 0)
        self._layout(free_mb)
        self._meta()
        self.over = {}                      # block -> bits of its sectors that were written
        self.file = tempfile.TemporaryFile(prefix='omega-stick-')
        self.touched = set()                # blocks written since the last look
        self.last_write = 0.0
        self.pending = False
        self.fds = OrderedDict()
        self.known = {}
        self._first_view()
        self.stamp = os.stat(self.root)
        files = sum(1 for k in self.known.values() if not k.dir)
        log(f'Ordner eingelesen: {files} Dateien, {self.used * CLUSTER >> 20} MB belegt, {(self.clusters - self.used) * CLUSTER >> 20} MB frei '
            f'({time.time() - t:.1f} s)')
        self.files = files

    # ---- the folder -----------------------------------------------------------------------
    @staticmethod
    def _id(path):
        s = os.stat(path)
        return s.st_dev, s.st_ino

    def _scan(self, node, above, depth):
        try:
            found = sorted(os.scandir(node.real), key=lambda e: (e.name.lower(), e.name))
        except OSError as e:
            log(f'Ordner nicht lesbar: {node.real} ({e.strerror})')
            return
        seen = set()
        for e in found:
            if junk(e.name):
                continue
            name = vname(e.name)
            try:
                st = e.stat()
                isdir = e.is_dir()
                if not isdir and not e.is_file():
                    continue
            except OSError:
                continue
            if not name or len(name.encode('utf-16-le')) > 510 or name.lower() in seen or (not isdir and st.st_size >= 0xFFFFFFFF):
                log(f'Übersprungen (Name doppelt oder zu lang, oder Datei zu groß für FAT32): {e.path}')
                continue
            if isdir and ((st.st_dev, st.st_ino) in above or depth > 30):
                continue
            seen.add(name.lower())
            c = Node(name, e.path, isdir, 0 if isdir else st.st_size, st.st_mtime, node)
            node.children.append(c)
            if isdir:
                self._scan(c, above | {(st.st_dev, st.st_ino)}, depth + 1)
        self._drawers(node)

    def _drawers(self, node):
        """The file browser of THEA1200 stops somewhere after 180 folders: a full folder gets folders A to Z."""
        stay = [c for c in node.children if not c.dir or c.name.upper() == 'THEA1200' or c.name.startswith('.')]
        move = [c for c in node.children if c.dir and c not in stay] if self.many else []
        if len(move) <= self.many:
            return
        taken = {c.name.lower() for c in stay}
        by = {}
        for c in move:
            k = c.name[0].upper()
            by.setdefault(k if 'A' <= k <= 'Z' else '0-9', []).append(c)
        node.children = stay
        for k in sorted(by):
            name = k
            while name.lower() in taken:
                name += '_'
            d = Node(name, node.real, True, 0, 0, node)
            d.children = by[k]
            for c in by[k]:
                c.parent = d
            node.children.append(d)

    # ---- the disk -------------------------------------------------------------------------
    def _slots(self, name):
        return (len(name.encode('utf-16-le')) // 2 + 12) // 13 + 1

    def _layout(self, free_mb):
        dirs, files, queue = [], [], [self.top]
        for d in queue:                     # breadth first: neighbours on the disk are read together
            dirs.append(d)
            for c in d.children:
                (queue if c.dir else files).append(c)
        nxt = 2
        self.owners = []
        for d in dirs:
            d.size = (1 if d is self.top else 2) * 32 + sum(self._slots(c.name) for c in d.children) * 32
            d.n = max(1, -(-d.size // CLUSTER))
            d.first, nxt = nxt, nxt + d.n
            self.owners.append(d)
        spare = min(free_mb * 1024 * 1024 // CLUSTER, MOST // 4)
        left_out = 0
        for d in dirs:                      # the files of a folder next to each other
            keep = []
            for c in d.children:
                if not c.dir:
                    c.n = -(-c.size // CLUSTER)
                    if nxt + c.n > MOST - spare:
                        left_out += 1
                        continue
                    if c.n:
                        c.first, nxt = nxt, nxt + c.n
                        self.owners.append(c)
                keep.append(c)
            d.children = keep
        if left_out:
            log(f'ACHTUNG: {left_out} Dateien passen nicht mehr auf den Stick (höchstens 32 GB)')
        self.starts = [o.first for o in self.owners]
        self.used = nxt - 2
        self.clusters = min(MOST, max(LEAST, self.used + max(spare, 64)))
        self.fat = -(-(self.clusters + 2) * 4 // SECTOR)
        self.reserved = 32
        while (START + self.reserved + 2 * self.fat) % PER:
            self.reserved += 1
        self.data = START + self.reserved + 2 * self.fat
        self.sectors = self.data + self.clusters * PER
        self.block0 = self.data // PER      # the block of cluster 2

    def _meta(self):
        """Everything before the first cluster, and the listings of the folders."""
        m = self.meta = bytearray(self.data * SECTOR)
        ident = struct.unpack('<I', hashlib.sha256(os.urandom(8)).digest()[:4])[0]
        size = self.sectors - START
        struct.pack_into('<I', m, 440, ident)
        struct.pack_into('<B3sB3sII', m, 446, 0, b'\xfe\xff\xff', 0x0C, b'\xfe\xff\xff', START, size)
        m[510:512] = b'\x55\xaa'
        boot = bytearray(SECTOR)
        struct.pack_into('<3s8sHBHBHHBHHHII', boot, 0, b'\xeb\x58\x90', b'MSWIN4.1', SECTOR, PER, self.reserved, 2, 0, 0, 0xF8, 0, 63, 255, START, size)
        struct.pack_into('<IHHIHH', boot, 36, self.fat, 0, 0, 2, 1, 6)
        struct.pack_into('<BBBI11s8s', boot, 64, 0x80, 0, 0x29, ident, b'OMEGA NAS  ', b'FAT32   ')
        boot[510:512] = b'\x55\xaa'
        info = bytearray(SECTOR)
        struct.pack_into('<I', info, 0, 0x41615252)
        struct.pack_into('<III', info, 484, 0x61417272, self.clusters - self.used, self.used + 2)
        struct.pack_into('<I', info, 508, 0xAA550000)
        for at in (0, 6):
            o = (START + at) * SECTOR
            m[o:o + 2 * SECTOR] = boot + info
        fat = array('I', bytes((self.clusters + 2) * 4))
        fat[0], fat[1] = 0x0FFFFFF8, EOC
        for o in self.owners:
            end = o.first + o.n
            fat[o.first:end] = array('I', range(o.first + 1, end + 1))
            fat[end - 1] = EOC
        if sys.byteorder != 'little':
            fat.byteswap()
        raw = fat.tobytes()
        for k in (0, 1):
            o = (START + self.reserved + k * self.fat) * SECTOR
            m[o:o + len(raw)] = raw
        self.listings = {}
        for o in self.owners:
            if o.dir:
                self.listings[o.first] = self._listing(o)

    @staticmethod
    def _date(t):
        try:
            x = time.localtime(t) if t else None
            if not x or not 1980 <= x.tm_year <= 2107:
                raise ValueError
        except (ValueError, OSError, OverflowError):
            return 0, 47 << 9 | 1 << 5 | 1
        return x.tm_hour << 11 | x.tm_min << 5 | min(x.tm_sec, 59) // 2, (x.tm_year - 1980) << 9 | x.tm_mon << 5 | x.tm_mday

    def _record(self, short, attr, first, size, mtime=0):
        t, d = self._date(mtime)
        return struct.pack('<11sBBBHHHHHHHI', short, attr, 0, 0, t, d, d, first >> 16, t, d, first & 0xFFFF, size)

    def _listing(self, d):
        out = []
        if d is self.top:
            out.append(self._record(b'OMEGA NAS  ', 0x08, 0, 0))
        else:
            up = d.parent
            out.append(self._record(b'.          ', 0x10, d.first, 0))
            out.append(self._record(b'..         ', 0x10, 0 if up is self.top else up.first, 0))
        for i, c in enumerate(d.children):
            ext = ''
            if not c.dir and '.' in c.name:
                ext = ''.join(x for x in c.name.rsplit('.', 1)[1].upper() if x.isascii() and x.isalnum())[:3]
            short = f'F{i:07d}{ext:<3}'.encode()          # only has to be unique: the long name is the real one
            s = 0
            for x in short:
                s = ((s >> 1 | (s & 1) << 7) + x) & 0xFF
            w = c.name.encode('utf-16-le')
            parts = (len(w) // 2 + 12) // 13
            if len(w) < parts * 26:
                w += b'\0\0'
            w = w.ljust(parts * 26, b'\xff')
            for k in range(parts, 0, -1):
                p = w[(k - 1) * 26:k * 26]
                out.append(struct.pack('<B10sBBB12sH4s', k | (0x40 if k == parts else 0), p[:10], 0x0F, 0, s, p[10:22], 0, p[22:]))
            out.append(self._record(short, 0x10 if c.dir else 0x20, c.first, 0 if c.dir else c.size, c.mtime))
        return b''.join(out)

    # ---- reading and writing sectors ------------------------------------------------------
    def _owner(self, c):
        i = bisect.bisect_right(self.starts, c) - 1
        if i < 0:
            return None
        o = self.owners[i]
        return o if c < o.first + o.n else None

    def _pread(self, node, offset, n):
        fd = self.fds.get(node)
        try:
            if fd is None:
                fd = os.open(node.real, os.O_RDONLY)
                if len(self.fds) >= 24:
                    os.close(self.fds.popitem(last=False)[1])
                self.fds[node] = fd
            else:
                self.fds.move_to_end(node)
            return os.pread(fd, n, offset)
        except OSError as e:
            if self.warned < 50:
                self.warned += 1
                log(f'Lesefehler: {node.real} ({e.strerror})')
            return b''

    def _base(self, b):
        """A block as the folder has it, without the zeros at its end."""
        if b < self.block0:
            return bytes(self.meta[b * CLUSTER:(b + 1) * CLUSTER])
        c = b - self.block0 + 2
        o = self._owner(c)
        if o is None:
            return b''
        at = (c - o.first) * CLUSTER
        if o.dir:
            return self.listings[o.first][at:at + CLUSTER]
        return self._pread(o, at, min(CLUSTER, max(0, o.size - at)))

    def block(self, b):
        bits = self.over.get(b, 0)
        if not bits:
            return self._base(b)
        full = bits == (1 << PER) - 1
        mine = os.pread(self.file.fileno(), CLUSTER, b * CLUSTER).ljust(CLUSTER, b'\0')
        if full:
            return mine
        out = bytearray(self._base(b).ljust(CLUSTER, b'\0'))
        k = 0
        while k < PER:
            if bits >> k & 1:
                e = k
                while e < PER and bits >> e & 1:
                    e += 1
                out[k * SECTOR:e * SECTOR] = mine[k * SECTOR:e * SECTOR]
                k = e
            else:
                k += 1
        return bytes(out)

    def read(self, lba, count):
        with self.lock:
            if lba % PER == 0 and count == PER:
                return self.block(lba // PER)
            out = bytearray()
            while count:
                b, k = divmod(lba, PER)
                n = min(count, PER - k)
                out += self.block(b).ljust(CLUSTER, b'\0')[k * SECTOR:(k + n) * SECTOR]
                lba, count = lba + n, count - n
            return bytes(out)

    def write(self, lba, data):
        if self.readonly or len(data) % SECTOR or lba + len(data) // SECTOR > self.sectors:
            return False
        with self.lock:
            os.pwrite(self.file.fileno(), data, lba * SECTOR)
            n = len(data) // SECTOR
            while n:
                b, k = divmod(lba, PER)
                m = min(n, PER - k)
                self.over[b] = self.over.get(b, 0) | ((1 << m) - 1) << k
                self.touched.add(b)
                lba, n = lba + m, n - m
            self.last_write = time.monotonic()
            self.pending = True
        return True

    # ---- what the host has made of it -----------------------------------------------------
    def _fat_now(self):
        a = (START + self.reserved) * SECTOR
        raw = bytearray(self.meta[a:a + (self.clusters + 2) * 4])
        first = START + self.reserved
        for b in self.over:
            if (b + 1) * PER <= first or b * PER >= first + self.fat:
                continue
            data, bits = self.block(b).ljust(CLUSTER, b'\0'), self.over[b]
            for k in range(PER):
                s = b * PER + k - first
                if bits >> k & 1 and 0 <= s < self.fat:
                    e = min(len(raw), (s + 1) * SECTOR)
                    if s * SECTOR < e:
                        raw[s * SECTOR:e] = data[k * SECTOR:k * SECTOR + e - s * SECTOR]
        fat = array('I', bytes(raw))
        if sys.byteorder != 'little':
            fat.byteswap()
        return fat

    def _chain(self, fat, first):
        """The clusters from this one on. A run in one piece comes as a range: that is quick to compare."""
        if not first:
            return range(0)
        o = self._owner(first)
        if o and o.first == first:          # as we have laid it out?
            end = first + o.n
            if fat[end - 1] >= 0x0FFFFFF8 and (o.n == 1 or fat[first:end - 1] == array('I', range(first + 1, end))):
                return range(first, end)
        out, seen, c = [], set(), first
        while True:
            if not 2 <= c < self.clusters + 2 or c in seen:
                raise Broken(f'Kette bei Cluster {c}')
            seen.add(c)
            out.append(c)
            c = fat[c] & 0x0FFFFFFF
            if c >= 0x0FFFFFF8:
                break
        r = range(out[0], out[0] + len(out))
        return r if out == list(r) else tuple(out)

    def _entries(self, chain):
        long, want = {}, None
        for c in chain:
            data = self.block(c - 2 + self.block0).ljust(CLUSTER, b'\0')
            for at in range(0, CLUSTER, 32):
                r = data[at:at + 32]
                if r[0] == 0:
                    return
                if r[0] == 0xE5:
                    long = {}
                    continue
                if r[11] & 0x3F == 0x0F:
                    if r[0] & 0x40:
                        long, want = {}, r[13]
                    if r[13] == want:
                        long[r[0] & 0x1F] = r[1:11] + r[14:26] + r[28:32]
                    continue
                short, attr = r[:11], r[11]
                s = 0
                for x in short:
                    s = ((s >> 1 | (s & 1) << 7) + x) & 0xFF
                name = None
                if long and s == want and sorted(long) == list(range(1, len(long) + 1)):
                    w = b''.join(long[k] for k in sorted(long))
                    u = struct.unpack(f'<{len(w) // 2}H', w)
                    u = u[:u.index(0)] if 0 in u else u
                    name = struct.pack(f'<{len(u)}H', *u).decode('utf-16-le', 'replace')
                long = {}
                if attr & 0x08 or r[0] == 0x2E:
                    continue
                if name is None:
                    b = (b'\xe5' if short[0] == 5 else short[:1]) + short[1:8]
                    b, e = b.decode('cp850').rstrip(), short[8:].decode('cp850').rstrip()
                    b, e = b.lower() if r[12] & 8 else b, e.lower() if r[12] & 16 else e
                    name = b + ('.' + e if e else '')
                if not name or '/' in name or '\0' in name or name in ('.', '..'):
                    raise Broken('Name')
                first = struct.unpack_from('<H', r, 20)[0] << 16 | struct.unpack_from('<H', r, 26)[0]
                yield name, bool(attr & 0x10), first, struct.unpack_from('<I', r, 28)[0]

    def _view(self, fat):
        view, seen = {}, set()

        def walk(path, first):
            if first in seen or len(path) > 40:
                raise Broken('Ordner im Kreis')
            seen.add(first)
            for name, isdir, f, size in self._entries(self._chain(fat, first)):
                p = path + (name,)
                if p in view:
                    raise Broken('Name doppelt')
                if isdir and not f:
                    raise Broken('Ordner ohne Cluster')
                view[p] = (isdir, f, size)
                if isdir:
                    walk(p, f)
        walk((), 2)
        return view

    def _first_view(self):
        def walk(path, node):
            for c in node.children:
                p = path + (c.name,)
                self.known[p] = Known(c.dir, c.first, 0 if c.dir else c.size, range(c.first, c.first + c.n), c, c.real)
                if c.dir:
                    walk(p, c)
        self.known[()] = Known(True, 2, 0, range(2, 2 + self.top.n), self.top, self.root)
        walk((), self.top)

    # ---- back to the folder ---------------------------------------------------------------
    def _own(self, path, isdir):
        """New files belong to whoever owns the folder, also when we run as root in a container."""
        try:
            if os.geteuid() == 0:
                os.chown(path, self.stamp.st_uid, self.stamp.st_gid)
            os.chmod(path, 0o775 if isdir else 0o664)
        except OSError:
            pass

    def _side(self, kind, real):
        """The place for this file in the folder of copies or of deleted files."""
        rel = os.path.relpath(real, self.root)
        base = os.path.join(self.root, kind)
        if kind == TRASH:
            base = os.path.join(base, time.strftime('%Y-%m-%d_%H-%M-%S'))
        to = os.path.join(base, rel)
        d = self.root
        for part in os.path.relpath(os.path.dirname(to), self.root).split(os.sep):
            d = os.path.join(d, part)
            if not os.path.isdir(d):
                os.mkdir(d)
                self._own(d, True)
        n = 1
        while kind == TRASH and os.path.lexists(to):
            to, n = f'{os.path.join(base, rel)}.{n}', n + 1
        return to

    def _backup(self, k, real):
        if k is None or k.made or not os.path.isfile(real) or not os.path.getsize(real):
            return
        to = self._side(BACKUP, real)
        if os.path.exists(to) or os.path.getsize(real) > BIG:
            return
        shutil.copy2(real, to)
        self._own(to, False)

    def _content(self, chain, size, node):
        """The bytes of a file. Broken: the host has not written all of them yet."""
        if len(chain) != -(-size // CLUSTER):
            raise Broken('Länge')
        left = size
        for c in chain:
            b, n = c - 2 + self.block0, min(left, CLUSTER)
            need = (1 << -(-n // SECTOR)) - 1
            if need & ~self.over.get(b, 0) and (node is None or self._owner(c) is not node):
                raise Broken('noch nicht alles geschrieben')
            yield self.block(b).ljust(CLUSTER, b'\0')[:n]
            left -= n

    def _save(self, path, first, size, chain, k, real):
        node = k.node if k else None
        same = k is not None and k.size == size and k.chain == chain and k.first == first and os.path.isfile(real)
        if same:
            dirty = [i for i, c in enumerate(chain) if c - 2 + self.block0 in self.touched]
            if not dirty:
                return False
            if size > BIG and os.path.getsize(real) == size:      # a hard disk image: only what has changed
                with open(real, 'r+b') as f:
                    for i in dirty:
                        n = min(CLUSTER, size - i * CLUSTER)
                        f.seek(i * CLUSTER)
                        f.write(self.block(chain[i] - 2 + self.block0).ljust(CLUSTER, b'\0')[:n])
                    f.flush()
                    os.fsync(f.fileno())
                return True
        part = real + PART
        try:
            with open(part, 'wb') as f:
                for d in self._content(chain, size, node):
                    f.write(d)
                f.flush()
                os.fsync(f.fileno())
            if same and k is not None and os.path.getsize(real) == size:
                with open(part, 'rb') as a, open(real, 'rb') as b:        # written again, but the same
                    if all(x == b.read(1 << 20) for x in iter(lambda: a.read(1 << 20), b'')):
                        return False
            self._backup(k, real)
            self._own(part, False)
            os.replace(part, real)
        finally:
            if os.path.exists(part):
                os.unlink(part)
        return True

    def _real(self, path):
        up = self.known.get(path[:-1])
        return None if up is None else os.path.join(up.real, path[-1])

    def _moved(self, old, new, real):
        """Everything that is known under the old path is now under the new one."""
        n = len(old)
        was = self.known[old].real
        for p in [p for p in self.known if p[:n] == old]:
            k = self.known.pop(p)
            k.real = real + k.real[len(was):]
            if k.node:
                k.node.real = real + k.node.real[len(was):] if k.node.real.startswith(was) else k.node.real
            self.known[new + p[n:]] = k

    def look(self, final=False):
        """Bring the folder up to date with the stick. True: nothing is left to do."""
        with self.lock:
            if not self.pending:
                return True
            quiet = time.monotonic() - self.last_write
            try:
                fat = self._fat_now()
                view = self._view(fat)
            except Broken as e:
                if final:
                    log(f'ACHTUNG: Das Dateisystem ist unvollständig ({e}), letzte Änderungen fehlen')
                return False
            left = False
            gone = [p for p in self.known if p and p not in view]
            files = sum(1 for k in self.known.values() if not k.dir)
            if len(gone) > 20 and len(gone) > len(self.known) / 2:
                log('ACHTUNG: Der Stick wurde formatiert oder fast ganz geleert. Auf dem Server ändere ich dafür nichts.')
                self.pending = False
                self.touched.clear()
                return True
            # renamed or moved: the same first cluster under another name
            for p in sorted((p for p in view if p not in self.known), key=len):
                if p in self.known:
                    continue
                isdir, first, size = view[p]
                old = next((q for q in self.known if q and q not in view and first and self.known[q].first == first and self.known[q].dir == isdir), None)
                real = self._real(p)
                if old is None or real is None or os.path.lexists(real):
                    continue
                was = self.known[old].real
                if self.known[old].node and self.known[old].node.dir and was == self.known.get(old[:-1], self.known[()]).real:
                    continue                # a drawer does not exist on the server
                try:
                    os.rename(was, real)
                except OSError as e:
                    log(f'Umbenennen ging nicht: {was} ({e.strerror})')
                    continue
                self._moved(old, p, real)
                log(f'Umbenannt: {"/".join(old)} -> {"/".join(p)}')
            for p in sorted(view, key=len):
                isdir, first, size = view[p]
                k = self.known.get(p)
                if k and k.dir != isdir:
                    left = True             # was a file, is a folder: first the old one has to go, below
                    self._drop(p)
                    k = None
                real = k.real if k else self._real(p)
                if real is None:
                    left = True
                    continue
                try:
                    chain = self._chain(fat, first)
                    if isdir:
                        if not k:
                            if not os.path.isdir(real):
                                os.mkdir(real)
                                self._own(real, True)
                                log(f'Neuer Ordner: {"/".join(p)}')
                            self.known[p] = Known(True, first, 0, chain, None, real, True)
                        else:
                            k.chain, k.first = chain, first
                        continue
                    if not size and (k is None or k.size) and quiet < 10 and not final:
                        left = True         # just made or emptied: its contents are still to come
                        continue
                    if k is None and os.path.lexists(real) and not os.path.isdir(real):
                        self._backup(Known(False, 0, 0, (), None, real), real)       # came onto the server in the meantime
                    if self._save(p, first, size, chain, k, real):
                        log(f'Gespeichert: {"/".join(p)} ({size} Bytes)')
                    self.known[p] = Known(False, first, size, chain, k.node if k else None, real, k.made if k else True)
                except Broken as e:
                    left = True
                    if final:
                        log(f'ACHTUNG: Nicht vollständig geschrieben, fehlt auf dem Server: {"/".join(p)} ({e})')
                except OSError as e:
                    left = True
                    log(f'FEHLER beim Speichern von {real}: {e.strerror}')
                    if quiet > 30:
                        left = False        # do not go on with it for ever
            for p in sorted((p for p in self.known if p and p not in view), key=len, reverse=True):
                self._drop(p)
            if not left:
                self.touched.clear()
                self.pending = False
            return not left

    def _drop(self, p):
        k = self.known.pop(p, None)
        if k is None:
            return
        for q in [q for q in self.known if q[:len(p)] == p]:
            self._drop(q)
        up = self.known.get(p[:-1])
        if k.dir and up and k.real == up.real:
            return                          # a drawer
        try:
            if not os.path.lexists(k.real):
                return
            if k.dir:
                try:
                    os.rmdir(k.real)
                except OSError:
                    pass                    # holds something that the stick does not show
            elif k.made:
                os.unlink(k.real)
            else:
                to = self._side(TRASH, k.real)
                os.rename(k.real, to)
                if k.node:
                    k.node.real = to
            log(f'Gelöscht: {"/".join(p)}' + ('' if k.dir or k.made else f' (liegt noch in {TRASH})'))
        except OSError as e:
            log(f'Löschen ging nicht: {k.real} ({e.strerror})')

    def close(self):
        with self.lock:
            self.look(final=True)
            for fd in self.fds.values():
                os.close(fd)
            self.fds.clear()
            self.file.close()


# ---- the board ----------------------------------------------------------------------------
# Greeting: server "OMS1" + 16 random bytes; board HMAC-SHA256(key, those) + 8 bytes of its own, new with every start of
# the stick; server B status, B flags, H 0, I sectors, I files. The same 8 bytes again: the same disk goes on.
# Then, from the board, 12 bytes: B what, B 0, H sectors, I first sector, I bytes that follow. The answer has the same form,
# with a status in the second byte, and always comes in the order of the questions.
HEAD = struct.Struct('<BBHII')
OK, WRONG_KEY, NO_FOLDER, FAILED = 0, 1, 2, 3


class Server:
    def __init__(self, root, key, port, drawers, free_mb, readonly):
        self.root, self.key, self.port = root, key.encode(), port
        self.options = (drawers, free_mb, readonly)
        self.volume, self.session, self.conn = None, None, None
        self.lock = threading.Lock()
        self.stop = threading.Event()

    def run(self):
        threading.Thread(target=self.watch, daemon=True).start()
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(('', self.port))
        s.listen(8)
        s.settimeout(0.5)
        log(f'OMEGA-Stick-Server {VERSION} wartet auf Port {self.port}, Ordner {self.root}')
        while not self.stop.is_set():
            try:
                c, who = s.accept()
            except socket.timeout:
                continue
            threading.Thread(target=self.serve, args=(c, who[0]), daemon=True).start()
        s.close()
        with self.lock:
            if self.volume:
                self.volume.close()
        log('Beendet')

    def watch(self):
        while not self.stop.wait(0.5):
            v = self.volume
            try:
                if v and v.pending and time.monotonic() - v.last_write > 1.5:
                    if not v.look():
                        self.stop.wait(1.5)
            except Exception as e:          # noqa: never let this thread die
                log(f'FEHLER: {type(e).__name__}: {e}')
                self.stop.wait(5)

    @staticmethod
    def take(c, n):
        out = bytearray(n)
        m, at = memoryview(out), 0
        while at < n:
            k = c.recv_into(m[at:])
            if not k:
                raise ConnectionError
            at += k
        return bytes(out)

    def serve(self, c, who):
        try:
            c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            c.settimeout(10)
            nonce = os.urandom(16)
            c.sendall(b'OMS1' + nonce)
            hello = self.take(c, 40)
            if not hmac.compare_digest(hmac.new(self.key, nonce, hashlib.sha256).digest(), hello[:32]):
                log(f'{who}: falsches Passwort')
                time.sleep(1)
                return c.sendall(struct.pack('<BBHII', WRONG_KEY, 0, 0, 0, 0))
            with self.lock:
                old, self.conn = self.conn, c
                if old:
                    try:
                        old.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                fresh = self.session != hello[32:]
                if fresh:
                    if self.volume:
                        self.volume.close()
                        self.volume = None
                    if not os.path.isdir(self.root):
                        return c.sendall(struct.pack('<BBHII', NO_FOLDER, 0, 0, 0, 0))
                    self.volume, self.session = Volume(self.root, *self.options), hello[32:]
                v = self.volume
            log(f'{who}: Stick {"eingesteckt" if fresh else "wieder verbunden"}')
            c.sendall(struct.pack('<BBHII', OK, (1 if v.readonly else 0) | (2 if fresh else 0), 0, v.sectors, v.files))
            c.settimeout(None)
            c.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            for name, value in (('TCP_KEEPIDLE', 20), ('TCP_KEEPINTVL', 5), ('TCP_KEEPCNT', 4)):
                if hasattr(socket, name):
                    c.setsockopt(socket.IPPROTO_TCP, getattr(socket, name), value)
            while True:
                what, _, count, lba, size = HEAD.unpack(self.take(c, HEAD.size))
                if what == ord('R') and count and lba + count <= v.sectors and not size:
                    d = v.read(lba, count).rstrip(b'\0')              # the zeros at the end need not travel
                    c.sendall(HEAD.pack(what, OK, count, lba, len(d)) + d)
                elif what == ord('W') and size == count * SECTOR and 0 < count <= 256:
                    d = self.take(c, size)
                    c.sendall(HEAD.pack(what, OK if v.write(lba, d) else FAILED, count, lba, 0))
                elif what == ord('P'):
                    c.sendall(HEAD.pack(what, OK, 0, 0, 0))
                else:
                    log(f'{who}: unbekannte Anfrage {what}')
                    return
        except (OSError, ValueError):       # gone: the disk stays as it is, the board may come back
            pass
        finally:
            if self.conn is c:
                self.conn = None
                log(f'{who}: Verbindung beendet')
            c.close()


def main():
    e = os.environ
    root = sys.argv[1] if len(sys.argv) > 1 else e.get('ORDNER', '/spiele')
    key = e.get('PASSWORT', '')
    if not key:
        sys.exit('PASSWORT fehlt')
    if not os.path.isdir(root):
        sys.exit(f'Ordner {root} gibt es nicht')
    s = Server(root, key, int(e.get('PORT', '8086')), int(e.get('SCHUBLADEN', '150')), int(e.get('FREI_MB', '2048')),
               e.get('NUR_LESEN', '0').lower() in ('1', 'ja', 'true'))
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda *_: s.stop.set())
    s.run()


if __name__ == '__main__':
    main()
