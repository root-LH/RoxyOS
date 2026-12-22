#!/usr/bin/env python3
"""Copy host files into the RXFS file system of a RoxyOS disk image.

Usage: fsadd.py <os.img> <path-in-fs> <host-file> [<path-in-fs> <host-file> ...]

Mirrors kernel/fs/rxfs.c (see kernel/include/rxfs.h for the layout). The
file system starts at sector 2048 and fills the rest of the image. If the
image holds no valid RXFS (a new image, or the old SimpleFS), it is
formatted first, with /bin, /dev and /tmp. Missing parent directories are
created and an existing file with the same path is replaced.

The file system is rebuilt, keeping its files, directories and times,
when it is in the older version 1 layout (64-byte inodes without times)
or smaller than the image (the image was enlarged, IMG_SIZE): everything
is read out, the file system is formatted to fill the image and
everything is written back.
"""

import calendar
import io
import os
import struct
import sys
import time

BLOCK = 512
START_SECTOR = 2048                 # keep in sync with kernel/fs/vfs.c
MAGIC = 0x32465852                  # "RXF2"
VERSION = 2
MIN_INODES = 512                    # one inode per BYTES_PER_INODE, see rxfs.h
MAX_INODES = 65536
BYTES_PER_INODE = 16384
BITS_PER_BLOCK = BLOCK * 8
ROOT_INO = 1
DIRECT = 12
PTRS = BLOCK // 4
NAME_MAX = 27
DIRENT_SIZE = 32

T_FILE = 1                          # S_IFREG
T_DIR = 3                           # S_IFDIR

SUPER_FMT = "<10I"
DIRENT_FMT = "<I28s"
assert struct.calcsize(DIRENT_FMT) == DIRENT_SIZE

# Inode per version: type, nlink, size, blocks[14] (v2: + mtime, ctime, reserved[14])
INODE_FMTS = {1: "<HHI14I", 2: "<HHI14I2I56x"}
INODE_SIZES = {1: 64, 2: 128}
for _v, _fmt in INODE_FMTS.items():
    assert struct.calcsize(_fmt) == INODE_SIZES[_v]


def now():
    """The kernel's clock: local time counted as if it were UTC (RTC, no zone)."""
    return calendar.timegm(time.localtime())


def inode_count(block_count, version):
    """Version 1 always had 512 inodes; version 2 scales with the size."""
    if version == 1:
        return MIN_INODES
    per_block = BLOCK // INODE_SIZES[version]
    n = block_count // (BYTES_PER_INODE // BLOCK)
    n = (n + per_block - 1) // per_block * per_block
    return max(MIN_INODES, min(MAX_INODES, n))


def layout(block_count, version=VERSION):
    bitmap_blocks = (block_count + BITS_PER_BLOCK - 1) // BITS_PER_BLOCK
    inode_start = 1 + bitmap_blocks
    inodes = inode_count(block_count, version)
    inode_blocks = inodes // (BLOCK // INODE_SIZES[version])
    return (MAGIC, version, block_count, inodes, 1, bitmap_blocks,
            inode_start, inode_blocks, inode_start + inode_blocks, ROOT_INO)


def valid_super(sb, sectors, version):
    return sb[2] <= sectors and sb == layout(sb[2], version) and sb[8] < sb[2]


class Inode:
    def __init__(self, ino, fields):
        self.ino = ino
        self.type, self.nlink, self.size = fields[:3]
        self.blocks = list(fields[3:17])
        self.mtime = fields[17] if len(fields) > 17 else 0
        self.ctime = fields[18] if len(fields) > 18 else 0


class RxFS:
    def __init__(self, img, sectors, version=VERSION, check=True):
        self.img = img
        self.sectors = sectors
        self.version = version
        self.inode_fmt = INODE_FMTS[version]
        self.inode_size = INODE_SIZES[version]
        self.inodes_per_block = BLOCK // self.inode_size
        if not check:
            return
        sb = struct.unpack(SUPER_FMT, self.read(0)[:40])
        if not valid_super(sb, sectors, version):
            print(f"fsadd: formatting RXFS ({sectors // 2} KB)")
            self.format()
            sb = struct.unpack(SUPER_FMT, self.read(0)[:40])
        self.load(sb)

    def load(self, sb):
        (_, _, self.block_count, self.inode_count, self.bitmap_start,
         self.bitmap_blocks, self.inode_start, _, self.data_start, _) = sb
        self.balloc_hint = 0

    # -- blocks ---------------------------------------------------------

    def read(self, block):
        self.img.seek((START_SECTOR + block) * BLOCK)
        return self.img.read(BLOCK).ljust(BLOCK, b"\0")

    def write(self, block, data):
        assert len(data) == BLOCK
        self.img.seek((START_SECTOR + block) * BLOCK)
        self.img.write(data)

    def format(self):
        sb = layout(self.sectors, self.version)
        block_count, bitmap_blocks, inode_start, inode_blocks, data_start = \
            sb[2], sb[5], sb[6], sb[7], sb[8]
        used = data_start + 1                   # metadata + root directory block
        for b in range(bitmap_blocks):
            bits = bytearray(BLOCK)
            for bit in range(BITS_PER_BLOCK):
                block = b * BITS_PER_BLOCK + bit
                if block < used or block >= block_count:
                    bits[bit // 8] |= 1 << (bit % 8)
            self.write(1 + b, bytes(bits))
        size = self.inode_size
        for b in range(inode_blocks):
            table = bytearray(BLOCK)
            if b == 0:
                table[0:size] = self.pack_inode(0xFFFF, 0, 0, [0] * 14, 0, 0)
                root = [data_start] + [0] * 13
                t = now()
                table[size:2 * size] = self.pack_inode(T_DIR, 2, 2 * DIRENT_SIZE, root, t, t)
            self.write(inode_start + b, bytes(table))
        entries = (struct.pack(DIRENT_FMT, ROOT_INO, b".") +
                   struct.pack(DIRENT_FMT, ROOT_INO, b".."))
        self.write(data_start, entries.ljust(BLOCK, b"\0"))
        self.write(0, struct.pack(SUPER_FMT, *sb).ljust(BLOCK, b"\0"))
        self.load(sb)
        for d in (b"bin", b"dev", b"tmp"):
            self.create(self.iget(ROOT_INO), d, T_DIR)

    def set_bit(self, block, used):
        bb = self.bitmap_start + block // BITS_PER_BLOCK
        bit = block % BITS_PER_BLOCK
        bits = bytearray(self.read(bb))
        if used:
            bits[bit // 8] |= 1 << (bit % 8)
        else:
            bits[bit // 8] &= ~(1 << (bit % 8)) & 0xFF
        self.write(bb, bytes(bits))

    def balloc(self):
        # Every block below the hint is in use (bfree lowers it).
        for bb in range(self.balloc_hint // BITS_PER_BLOCK, self.bitmap_blocks):
            bits = self.read(self.bitmap_start + bb)
            for i, byte in enumerate(bits):
                if byte == 0xFF:
                    continue
                for j in range(8):
                    block = bb * BITS_PER_BLOCK + i * 8 + j
                    if not byte & (1 << j) and self.data_start <= block < self.block_count:
                        self.set_bit(block, True)
                        self.write(block, bytes(BLOCK))
                        self.balloc_hint = block + 1
                        return block
        sys.exit("fsadd: file system full")

    def bfree(self, block):
        if self.data_start <= block < self.block_count:
            self.set_bit(block, False)
            self.balloc_hint = min(self.balloc_hint, block)

    # -- inodes ---------------------------------------------------------

    def pack_inode(self, type_, nlink, size, blocks, mtime, ctime):
        times = (mtime, ctime) if self.version >= 2 else ()
        return struct.pack(self.inode_fmt, type_, nlink, size, *blocks, *times)

    def iget(self, ino):
        raw = self.read(self.inode_start + ino // self.inodes_per_block)
        off = (ino % self.inodes_per_block) * self.inode_size
        return Inode(ino, struct.unpack(self.inode_fmt, raw[off:off + self.inode_size]))

    def iput(self, inode):
        block = self.inode_start + inode.ino // self.inodes_per_block
        raw = bytearray(self.read(block))
        off = (inode.ino % self.inodes_per_block) * self.inode_size
        raw[off:off + self.inode_size] = self.pack_inode(
            inode.type, inode.nlink, inode.size, inode.blocks, inode.mtime, inode.ctime)
        self.write(block, bytes(raw))

    def ialloc(self, type_):
        for ino in range(1, self.inode_count):
            inode = self.iget(ino)
            if inode.type == 0:
                inode.type, inode.nlink, inode.size = type_, 1, 0
                inode.blocks = [0] * 14
                inode.mtime = inode.ctime = now()
                self.iput(inode)
                return inode
        sys.exit("fsadd: out of inodes")

    # -- block map ------------------------------------------------------

    def entry(self, index_block, i, alloc):
        ptrs = list(struct.unpack(f"<{PTRS}I", self.read(index_block)))
        if not ptrs[i] and alloc:
            ptrs[i] = self.balloc()
            self.write(index_block, struct.pack(f"<{PTRS}I", *ptrs))
        return ptrs[i]

    def bmap(self, inode, fb, alloc):
        if fb < DIRECT:
            slot = fb
        elif fb < DIRECT + PTRS:
            slot = DIRECT
        else:
            slot = DIRECT + 1
        if not inode.blocks[slot] and alloc:
            inode.blocks[slot] = self.balloc()
            self.iput(inode)
        top = inode.blocks[slot]
        if not top or fb < DIRECT:
            return top
        if fb < DIRECT + PTRS:
            return self.entry(top, fb - DIRECT, alloc)
        fb -= DIRECT + PTRS
        middle = self.entry(top, fb // PTRS, alloc)
        return middle and self.entry(middle, fb % PTRS, alloc)

    def free_index(self, block, depth):
        for p in struct.unpack(f"<{PTRS}I", self.read(block)):
            if p:
                if depth > 1:
                    self.free_index(p, depth - 1)
                else:
                    self.bfree(p)
        self.bfree(block)

    def truncate(self, inode):
        for b in inode.blocks[:DIRECT]:
            if b:
                self.bfree(b)
        if inode.blocks[DIRECT]:
            self.free_index(inode.blocks[DIRECT], 1)
        if inode.blocks[DIRECT + 1]:
            self.free_index(inode.blocks[DIRECT + 1], 2)
        inode.blocks, inode.size = [0] * 14, 0
        self.iput(inode)

    def write_at(self, inode, offset, data):
        pos = 0
        while pos < len(data):
            fb, inner = divmod(offset + pos, BLOCK)
            chunk = min(BLOCK - inner, len(data) - pos)
            b = self.bmap(inode, fb, True)
            block = bytearray(self.read(b))
            block[inner:inner + chunk] = data[pos:pos + chunk]
            self.write(b, bytes(block))
            pos += chunk
        if offset + len(data) > inode.size:
            inode.size = offset + len(data)
        inode.mtime = inode.ctime = now()
        self.iput(inode)

    def read_all(self, inode):
        out = bytearray()
        for fb in range((inode.size + BLOCK - 1) // BLOCK):
            b = self.bmap(inode, fb, False)
            out += self.read(b) if b else bytes(BLOCK)
        return bytes(out[:inode.size])

    # -- directories ----------------------------------------------------

    def entries(self, dir_inode):
        data = self.read_all(dir_inode)
        for off in range(0, len(data), DIRENT_SIZE):
            ino, name = struct.unpack(DIRENT_FMT, data[off:off + DIRENT_SIZE])
            yield off, ino, name.split(b"\0", 1)[0]

    def lookup(self, dir_inode, name):
        for _, ino, n in self.entries(dir_inode):
            if ino and n == name:
                return self.iget(ino)
        return None

    def dir_add(self, dir_inode, name, ino):
        off = next((o for o, i, _ in self.entries(dir_inode) if i == 0), dir_inode.size)
        self.write_at(dir_inode, off, struct.pack(DIRENT_FMT, ino, name))

    def create(self, parent, name, type_):
        inode = self.ialloc(type_)
        if type_ == T_DIR:
            inode.nlink = 2
            self.iput(inode)
            self.dir_add(inode, b".", inode.ino)
            self.dir_add(inode, b"..", parent.ino)
            parent.nlink += 1
            self.iput(parent)
        self.dir_add(parent, name, inode.ino)
        return inode

    def mkdirs(self, parts):
        """The directory named by parts (created as needed), from the root."""
        cur = self.iget(ROOT_INO)
        for p in parts:
            nxt = self.lookup(cur, p)
            if nxt is None:
                nxt = self.create(cur, p, T_DIR)
            elif nxt.type != T_DIR:
                sys.exit(f"fsadd: {p.decode()} is not a directory")
            cur = nxt
        return cur

    def install(self, path, payload, mtime=None):
        parts = [p.encode() for p in path.split("/") if p]
        if not parts:
            sys.exit("fsadd: empty path")
        for p in parts:
            if len(p) > NAME_MAX or p in (b".", b".."):
                sys.exit(f"fsadd: bad name '{p.decode()}' (1..{NAME_MAX} bytes)")
        cur = self.mkdirs(parts[:-1])
        inode = self.lookup(cur, parts[-1])
        if inode is None:
            inode = self.create(cur, parts[-1], T_FILE)
        elif inode.type != T_FILE:
            sys.exit(f"fsadd: {path} exists and is not a file")
        else:
            self.truncate(inode)
        self.write_at(inode, 0, payload)
        if mtime is not None:
            inode.mtime = inode.ctime = mtime
            self.iput(inode)
        return inode

    def tree(self):
        """Every (path parts, inode, data) below the root, parents first."""
        out = []

        def walk(dir_inode, prefix):
            for _, ino, name in self.entries(dir_inode):
                if not ino or name in (b".", b".."):
                    continue
                child = self.iget(ino)
                parts = prefix + [name]
                if child.type == T_DIR:
                    out.append((parts, child, None))
                    walk(child, parts)
                elif child.type == T_FILE:
                    out.append((parts, child, self.read_all(child)))

        walk(self.iget(ROOT_INO), [])
        return out


def rebuild(img, sectors):
    """Rewrites a version 1 file system, or one smaller than the image, in
    the current layout filling the image. Keeps the files and directories
    and (from version 2) their times."""
    for version in (VERSION, 1):
        old = RxFS(img, sectors, version=version, check=False)
        sb = struct.unpack(SUPER_FMT, old.read(0)[:40])
        if valid_super(sb, sectors, version):
            break
    else:
        return                              # nothing to keep: RxFS() formats
    if version == VERSION and sb[2] == sectors:
        return
    old.load(sb)
    entries = old.tree()

    what = f"{len(entries)} files and directories"
    if version != VERSION:
        print(f"fsadd: converting RXFS version {version} -> {VERSION} ({what})")
    else:
        print(f"fsadd: growing RXFS {sb[2] // 2} KB -> {sectors // 2} KB ({what})")

    new = RxFS(img, sectors, check=False)
    new.format()
    keep_times = version >= 2
    for parts, inode, data in entries:
        if inode.type == T_DIR:
            new.mkdirs(parts)
        else:
            new.install("/".join(p.decode() for p in parts), data,
                        inode.mtime if keep_times else None)

    # Directory times last: adding their entries above changed them.
    if keep_times:
        for parts, inode, _ in entries:
            if inode.type == T_DIR:
                d = new.mkdirs(parts)
                d.mtime, d.ctime = inode.mtime, inode.ctime
                new.iput(d)


def main():
    args = sys.argv[2:]
    if not args or len(args) % 2:
        sys.exit(__doc__)

    img_path = sys.argv[1]

    # Work on a copy in memory: the image is accessed in some 200,000 small
    # pieces, each of them slow when it lies on a Windows drive (WSL).
    with open(img_path, "r+b") as disk:
        img = io.BytesIO(disk.read())
        img.seek(0, 2)
        sectors = img.tell() // BLOCK - START_SECTOR
        if sectors < 256:
            sys.exit("fsadd: image too small for RXFS")
        rebuild(img, sectors)
        fs = RxFS(img, sectors)
        for fs_path, host_path in zip(args[0::2], args[1::2]):
            with open(host_path, "rb") as f:
                payload = f.read()
            mtime = calendar.timegm(time.localtime(os.path.getmtime(host_path)))
            inode = fs.install(fs_path, payload, mtime)
            print(f"fsadd: {fs_path} ({len(payload)} bytes) -> inode {inode.ino}")
        disk.seek(0)
        disk.write(img.getbuffer())


if __name__ == "__main__":
    main()
