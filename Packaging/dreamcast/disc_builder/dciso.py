"""dciso.py - write the data session of a Dreamcast CD-R as an ISO 9660 image with Joliet names.

Every sector number in the image counts from the session start (MSINFO 0,11702 for an audio/data
disc). The boot sector (IP.BIN) fills the first 16 sectors, the files go in the order given by
their weights (heaviest first, the order the game loads them), and the game's own file index
(dcindex.bin, read by kos_fs_iso9660.c) is filled in with every file's and directory's place.
"""
import datetime
import os
import shutil
import struct

SECTOR = 2048
INDEX_NAME = 'dcindex.bin'


def both16(v):
    return struct.pack('<H', v) + struct.pack('>H', v)


def both32(v):
    return struct.pack('<I', v) + struct.pack('>I', v)


def sectors(size):
    return (size + SECTOR - 1) // SECTOR


def path_hash(path, is_dir):
    """Must match dc_path_hash() in kos_fs_iso9660.c."""
    a = 2166136261 ^ is_dir
    b = (5381 + is_dir) & 0xFFFFFFFF
    for c in path.lower().encode('ascii'):
        a = ((a ^ c) * 16777619) & 0xFFFFFFFF
        b = (b * 33 + c) & 0xFFFFFFFF
    return (a or 1), b


class Node:
    def __init__(self, name, parent=None, source=None, size=0):
        self.name = name
        self.parent = parent
        self.source = source
        self.size = size
        self.children = {} if source is None else None
        self.extent = 0
        self.iso_name = None
        self.dir_size = {}
        self.dir_extent = {}
        self.number = {}

    @property
    def is_dir(self):
        return self.children is not None

    def path(self):
        parts = []
        node = self
        while node.parent is not None:
            parts.append(node.name)
            node = node.parent
        return '/'.join(reversed(parts))


ISO_CHARS = set('ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_')


def iso_names(children):
    """Upper-case ISO 9660 names (31 characters at most, as mkisofs -l), unique within a folder."""
    taken = set()
    for node in sorted(children, key=lambda n: n.name):
        name = node.name.upper()
        if node.is_dir:
            stem, ext = ''.join(c if c in ISO_CHARS else '_' for c in name), ''
        else:
            stem, _, ext = name.rpartition('.') if '.' in name else (name, '', '')
            stem = ''.join(c if c in ISO_CHARS else '_' for c in stem)
            ext = ''.join(c if c in ISO_CHARS else '_' for c in ext)
        limit = 31 - (len(ext) + 1 if ext else 0)
        base = stem[:limit]
        candidate, n = base, 0
        while (candidate, ext) in taken:
            n += 1
            tail = '~%d' % n
            candidate = base[:limit - len(tail)] + tail
        taken.add((candidate, ext))
        node.iso_name = candidate + ('.' + ext if ext else '') + ('' if node.is_dir else ';1')


def iso_date(t):
    return bytes([t.year - 1900, t.month, t.day, t.hour, t.minute, t.second, 0])


def volume_date(t):
    return t.strftime('%Y%m%d%H%M%S00').encode('ascii') + b'\x00'


def dir_record(node, name_bytes, extent, size, t):
    flags = 2 if node is None or node.is_dir else 0
    length = 33 + len(name_bytes)
    length += length & 1
    rec = struct.pack('<BB', length, 0) + both32(extent) + both32(size) + iso_date(t)
    rec += struct.pack('<BBB', flags, 0, 0) + both16(1) + struct.pack('<B', len(name_bytes)) + name_bytes
    return rec + b'\x00' * (length - len(rec))


class Tree:
    def __init__(self):
        self.root = Node('')

    def add(self, disc_path, source=None, size=None):
        """source: a file path, or bytes; disc_path uses forward slashes."""
        parts = disc_path.strip('/').split('/')
        node = self.root
        for part in parts[:-1]:
            child = node.children.get(part.lower())
            if child is None:
                child = Node(part, node)
                node.children[part.lower()] = child
            node = child
        if size is None:
            size = len(source) if isinstance(source, (bytes, bytearray)) else os.path.getsize(source)
        node.children[parts[-1].lower()] = Node(parts[-1], node, source, size)

    def walk(self, node=None):
        node = node or self.root
        yield node
        if node.is_dir:
            for child in sorted(node.children.values(), key=lambda n: n.name):
                yield from self.walk(child)


def build_iso(tree, out_path, ip_bin, volume='DIABLO', session_start=11702, weights=None, progress=None):
    """Writes the image; returns the number of sectors."""
    weights = weights or {}
    t = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
    nodes = list(tree.walk())
    dirs = [n for n in nodes if n.is_dir]
    files = [n for n in nodes if not n.is_dir]
    for d in dirs:
        iso_names(d.children.values())

    # placeholder index, filled in once everything has its place
    entry_count = len(nodes)
    tree.add(INDEX_NAME, bytes(16 + 16 * entry_count))
    index_node = tree.root.children[INDEX_NAME]
    iso_names(tree.root.children.values())
    files.append(index_node)

    # path tables: directories by level, then by parent number, then by name
    def kind_name(node, kind):
        if node.parent is None:
            return b'\x00'
        return node.iso_name.encode('ascii') if kind == 'iso' else node.name.encode('utf-16-be')

    def ordered_dirs(kind):
        result = [tree.root]
        level = [tree.root]
        while level:
            nxt = []
            for parent in level:
                kids = [c for c in parent.children.values() if c.is_dir]
                kids.sort(key=lambda c: kind_name(c, kind))
                nxt += kids
            result += nxt
            level = nxt
        for i, d in enumerate(result):
            d.number[kind] = i + 1
        return result

    def records_for(d, kind):
        kids = sorted(d.children.values(), key=lambda c: kind_name(c, kind))
        return [(None, b'\x00'), (None, b'\x01')] + [(c, kind_name(c, kind)) for c in kids]

    def directory_size(d, kind):
        size = 0
        for _, name in records_for(d, kind):
            length = 33 + len(name)
            length += length & 1
            if size % SECTOR + length > SECTOR:
                size = (size // SECTOR + 1) * SECTOR
            size += length
        return sectors(size) * SECTOR

    def path_table(order, kind, big):
        out = b''
        for d in order:
            name = kind_name(d, kind)
            parent = d.parent.number[kind] if d.parent is not None else 1
            fmt = '>' if big else '<'
            out += struct.pack(fmt + 'BBIH', len(name), 0, d.dir_extent[kind], parent) + name
            if len(name) & 1:
                out += b'\x00'
        return out

    orders = {kind: ordered_dirs(kind) for kind in ('iso', 'joliet')}
    # sizes are known before extents: an entry's length does not depend on where it is
    table_size = {kind: sum(8 + len(kind_name(d, kind)) + (len(kind_name(d, kind)) & 1) for d in orders[kind])
                  for kind in orders}
    lba = 19
    table_at = {}
    for kind in ('iso', 'joliet'):
        table_at[kind] = (lba, lba + sectors(table_size[kind]))
        lba += 2 * sectors(table_size[kind])
    for kind in ('iso', 'joliet'):
        for d in orders[kind]:
            d.dir_size[kind] = directory_size(d, kind)
            d.dir_extent[kind] = session_start + lba
            lba += d.dir_size[kind] // SECTOR

    # files: heaviest first (the boot program and the index lead), then the tree's own order
    files.sort(key=lambda n: -weights.get(n.path().lower(), 0))
    for node in files:
        node.extent = session_start + lba
        lba += sectors(node.size)
    total = lba + 150

    entries = {}
    for node in tree.walk():
        if node.parent is None:
            continue
        key = path_hash(node.path(), 1 if node.is_dir else 0)
        if key in entries:
            raise ValueError('file index hash collision: ' + node.path())
        entries[key] = (node.dir_extent['joliet'], node.dir_size['joliet']) if node.is_dir else (node.extent, node.size)
    blob = struct.pack('<4sIII', b'DCIX', 1, len(entries), session_start)
    for (h1, h2), (extent, size) in sorted(entries.items()):
        blob += struct.pack('<IIII', h1, h2, extent, size)
    index_node.source = blob
    index_node.size = len(blob)

    def descriptor(kind):
        joliet = kind == 'joliet'

        def text(s, n):
            if joliet:
                return s.ljust(n // 2).encode('utf-16-be').ljust(n, b'\x00')
            return s.ljust(n).encode('ascii')

        root = tree.root
        v = bytearray(SECTOR)
        v[0] = 2 if joliet else 1
        v[1:6] = b'CD001'
        v[6] = 1
        v[8:40] = text('SEGA SEGAKATANA', 32)
        v[40:72] = text(volume, 32)
        v[80:88] = both32(total)
        if joliet:
            v[88:91] = b'%/E'
        v[120:124] = both16(1)
        v[124:128] = both16(1)
        v[128:132] = both16(SECTOR)
        v[132:140] = both32(table_size[kind])
        l_at, m_at = table_at[kind]
        struct.pack_into('<I', v, 140, session_start + l_at)
        struct.pack_into('>I', v, 148, session_start + m_at)
        v[156:190] = dir_record(None, b'\x00', root.dir_extent[kind], root.dir_size[kind], t)
        v[190:318] = text('', 128)
        v[318:446] = text('', 128)
        v[446:574] = text('', 128)
        v[574:702] = text('DEVILUTIONX DC DISC BUILDER', 128)
        v[702:813] = text('', 111)
        v[813:830] = volume_date(t)
        v[830:847] = volume_date(t)
        v[847:864] = b'0' * 16 + b'\x00'
        v[864:881] = b'0' * 16 + b'\x00'
        v[881] = 1
        return bytes(v)

    def directory(d, kind):
        out = bytearray()
        for child, name in records_for(d, kind):
            if child is None:
                target = d if name == b'\x00' else (d.parent or d)
                rec = dir_record(None, name, target.dir_extent[kind], target.dir_size[kind], t)
            elif child.is_dir:
                rec = dir_record(child, name, child.dir_extent[kind], child.dir_size[kind], t)
            else:
                rec = dir_record(child, name, child.extent if child.size else 0, child.size, t)
            if len(out) % SECTOR + len(rec) > SECTOR:
                out += b'\x00' * (SECTOR - len(out) % SECTOR)
            out += rec
        return bytes(out).ljust(d.dir_size[kind], b'\x00')

    with open(out_path, 'wb') as out:
        out.write(ip_bin.ljust(16 * SECTOR, b'\x00')[:16 * SECTOR])
        out.write(descriptor('iso'))
        out.write(descriptor('joliet'))
        term = bytearray(SECTOR)
        term[0] = 255
        term[1:6] = b'CD001'
        term[6] = 1
        out.write(bytes(term))
        for kind in ('iso', 'joliet'):
            for big in (False, True):
                out.write(path_table(orders[kind], kind, big).ljust(sectors(table_size[kind]) * SECTOR, b'\x00'))
        for kind in ('iso', 'joliet'):
            for d in orders[kind]:
                out.write(directory(d, kind))
        written = 0
        for node in files:
            assert out.tell() == (node.extent - session_start) * SECTOR or node.size == 0
            if isinstance(node.source, (bytes, bytearray)):
                out.write(node.source)
            else:
                with open(node.source, 'rb') as src:
                    shutil.copyfileobj(src, out, 1 << 20)
            pad = sectors(node.size) * SECTOR - node.size
            if pad:
                out.write(b'\x00' * pad)
            written += node.size
            if progress:
                progress(written)
        out.write(b'\x00' * (150 * SECTOR))
    return total
