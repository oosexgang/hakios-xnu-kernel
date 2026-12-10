"""Flattened device trees: read a DTB, rebuild one from /proc/device-tree, write DTB and DTS.

A tree is a Node: a name, its properties (name -> raw bytes, in order) and its children. Nothing here guesses
what a property means; the analysis does that (analyze.py).
"""
from __future__ import annotations

import struct

MAGIC = 0xD00DFEED
BEGIN_NODE, END_NODE, PROP, NOP, END = 1, 2, 3, 4, 9


class TreeError(ValueError):
    pass


class Node:
    def __init__(self, name: str = ''):
        self.name = name
        self.props: dict[str, bytes] = {}
        self.children: list[Node] = []

    # --- navigation ------------------------------------------------------------------------
    def child(self, name: str, create: bool = False) -> Node | None:
        for node in self.children:
            if node.name == name:
                return node
        if create:
            node = Node(name)
            self.children.append(node)
            return node
        return None

    def find(self, path: str) -> Node | None:
        """A node by its path ("/reserved-memory/splash_region"); a component without "@unit" also matches one with."""
        node = self
        for part in [p for p in path.split('/') if p]:
            found = node.child(part)
            if found is None:
                found = next((c for c in node.children if c.name.split('@', 1)[0] == part), None)
            if found is None:
                return None
            node = found
        return node

    def walk(self, path: str = ''):
        """(path, node) of this node and every node under it."""
        here = path + '/' + self.name if path or self.name else '/'
        here = here.replace('//', '/')
        yield here, self
        for node in self.children:
            yield from node.walk('' if here == '/' else here)

    # --- values ------------------------------------------------------------------------------
    def string(self, name: str, default: str = '') -> str:
        value = self.props.get(name)
        if value is None:
            return default
        return value.split(b'\0', 1)[0].decode('utf-8', 'replace')

    def strings(self, name: str) -> list[str]:
        value = self.props.get(name)
        if not value:
            return []
        return [part.decode('utf-8', 'replace') for part in value.rstrip(b'\0').split(b'\0')]

    def cells(self, name: str) -> list[int]:
        value = self.props.get(name)
        if value is None or len(value) % 4:
            return []
        return list(struct.unpack(f'>{len(value) // 4}I', value))

    def cell(self, name: str, default: int | None = None) -> int | None:
        found = self.cells(name)
        return found[0] if found else default

    def regs(self, address_cells: int = 2, size_cells: int = 2) -> list[tuple[int, int]]:
        """reg as (address, size) pairs, read with the parent's #address-cells and #size-cells."""
        cells = self.cells('reg')
        step = address_cells + size_cells
        if not step or len(cells) % step:
            return []
        out = []
        for at in range(0, len(cells), step):
            address = 0
            for cell in cells[at:at + address_cells]:
                address = address << 32 | cell
            size = 0
            for cell in cells[at + address_cells:at + step]:
                size = size << 32 | cell
            out.append((address, size))
        return out

    def compatible(self) -> list[str]:
        return self.strings('compatible')

    def enabled(self) -> bool:
        return self.string('status', 'okay') in ('okay', 'ok')


# --- DTB -> tree -----------------------------------------------------------------------------
def parse_dtb(blob: bytes) -> Node:
    """The tree of a DTB. TreeError for anything that is not a whole, well-formed one (never another error)."""
    try:
        return _parse_dtb(blob)
    except (struct.error, ValueError, IndexError) as error:
        if isinstance(error, TreeError):
            raise
        raise TreeError(f'the device tree is cut short or malformed: {error}') from None


def _parse_dtb(blob: bytes) -> Node:
    if len(blob) < 40:
        raise TreeError('too short for a device tree')
    magic, total, off_struct, off_strings, _, version, _, _, size_strings, size_struct = struct.unpack_from('>10I', blob)
    if magic != MAGIC:
        raise TreeError('not a flattened device tree (no d00dfeed)')
    if total > len(blob) or off_struct >= total or off_strings > total:
        raise TreeError('the header says more than the file holds')
    if version < 17:
        size_struct = total - off_struct
    strings = blob[off_strings:off_strings + size_strings]
    at, end = off_struct, off_struct + size_struct
    stack: list[Node] = []
    root = None
    while at < end:
        (token,) = struct.unpack_from('>I', blob, at)
        at += 4
        if token == BEGIN_NODE:
            stop = blob.index(b'\0', at)
            node = Node(blob[at:stop].decode('utf-8', 'replace'))
            at = (stop + 4) & ~3
            if stack:
                stack[-1].children.append(node)
            else:
                root = node
            stack.append(node)
        elif token == END_NODE:
            if not stack:
                raise TreeError('a node closes that was never opened')
            stack.pop()
        elif token == PROP:
            length, name_at = struct.unpack_from('>II', blob, at)
            at += 8
            name = strings[name_at:strings.index(b'\0', name_at)].decode('utf-8', 'replace')
            if not stack:
                raise TreeError('a property outside every node')
            if at + length > end:
                raise TreeError(f'property {name} runs past the structure block')
            stack[-1].props[name] = blob[at:at + length]
            at = (at + length + 3) & ~3
        elif token == NOP:
            continue
        elif token == END:
            break
        else:
            raise TreeError(f'unknown token {token:#x} at {at - 4:#x}')
    if root is None:
        raise TreeError('no root node')
    return root


# --- /proc/device-tree -> tree ---------------------------------------------------------------
def from_files(entries) -> Node:
    """A tree from (path relative to the tree's top, bytes) of each property file: what a tar of /proc/device-tree
    holds. A directory with no files still appears as a node when it is named in entries as (path + '/', None)."""
    root = Node('')
    for path, data in entries:
        parts = [p for p in path.strip('/').split('/') if p and p != '.']
        if not parts:
            continue
        node = root
        directories = parts if data is None else parts[:-1]
        for part in directories:
            node = node.child(part, create=True)
        if data is not None:
            # (the kernel adds "name" to every node of /proc/device-tree: it is the node's name, not a property)
            if parts[-1] == 'name':
                own = directories[-1].split('@', 1)[0].encode() if directories else b''
                if data.rstrip(b'\0') == own:
                    continue
            node.props[parts[-1]] = data

    def order(node):
        # a tar of /proc/device-tree lists nodes in the directory's own order: by name and unit address instead
        def key(child):
            base, _, unit = child.name.partition('@')
            try:
                return (base, int(unit.split(',')[0], 16) if unit else -1, unit)
            except ValueError:
                return (base, -1, unit)
        node.children.sort(key=key)
        for child in node.children:
            order(child)
    order(root)
    return root


# --- tree -> DTB -----------------------------------------------------------------------------
def to_dtb(root: Node, boot_cpu: int = 0) -> bytes:
    strings = bytearray()
    offsets: dict[str, int] = {}
    body = bytearray()

    def name_at(name):
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name.encode() + b'\0')
        return offsets[name]

    def pad():
        body.extend(b'\0' * (-len(body) % 4))

    def emit(node):
        body.extend(struct.pack('>I', BEGIN_NODE))
        body.extend(node.name.encode() + b'\0')
        pad()
        for name, value in node.props.items():
            body.extend(struct.pack('>III', PROP, len(value), name_at(name)))
            body.extend(value)
            pad()
        for child in node.children:
            emit(child)
        body.extend(struct.pack('>I', END_NODE))

    emit(root)
    body.extend(struct.pack('>I', END))
    reserve = b'\0' * 16
    off_reserve = 40
    off_struct = off_reserve + len(reserve)
    off_strings = off_struct + len(body)
    total = off_strings + len(strings)
    header = struct.pack('>10I', MAGIC, total, off_struct, off_strings, off_reserve, 17, 16, boot_cpu,
                         len(strings), len(body))
    return header + reserve + bytes(body) + bytes(strings)


# --- tree -> DTS -----------------------------------------------------------------------------
def _printable_strings(value: bytes) -> bool:
    if not value or value[-1] != 0 or value[0] == 0:
        return False
    for part in value[:-1].split(b'\0'):
        if not part or any(c < 0x20 or c > 0x7e for c in part):
            return False
    return True


def value_text(value: bytes) -> str:
    if not value:
        return ''
    if _printable_strings(value):
        return ' = ' + ', '.join('"' + p.decode().replace('\\', '\\\\').replace('"', '\\"') + '"'
                                 for p in value[:-1].split(b'\0')) + ';'
    if len(value) % 4 == 0:
        cells = struct.unpack(f'>{len(value) // 4}I', value)
        return ' = <' + ' '.join(f'{c:#x}' for c in cells) + '>;'
    return ' = [' + ' '.join(f'{b:02x}' for b in value) + '];'


def to_dts(root: Node) -> str:
    out = ['/dts-v1/;', '']

    def emit(node, depth):
        tab = '\t' * depth
        out.append(f'{tab}{node.name or "/"} {{')
        for name, value in node.props.items():
            text = value_text(value)
            out.append(f'{tab}\t{name}{text if text else ";"}')
        for child in node.children:
            out.append('')
            emit(child, depth + 1)
        out.append(f'{tab}}};')

    emit(root, 0)
    return '\n'.join(out) + '\n'


# --- what is private in a phone's tree -------------------------------------------------------
PRIVATE_PROPS = {('', 'serial-number'), ('chosen', 'kaslr-seed'), ('chosen', 'rng-seed')}
PRIVATE_ANYWHERE = ('local-mac-address', 'mac-address', 'local-bd-address')


def scrub(root: Node) -> list[str]:
    """Remove what identifies the one phone (its serial number, the boot's random seeds, androidboot.serialno) and
    say what was removed."""
    removed = []
    for (where, name) in PRIVATE_PROPS:
        node = root if not where else root.child(where)
        if node is not None and name in node.props:
            del node.props[name]
            removed.append(f'/{where}:{name}'.replace('//', '/'))
    chosen = root.child('chosen')
    if chosen is not None and 'bootargs' in chosen.props:
        words = chosen.string('bootargs').split()
        kept = [w for w in words if not w.startswith(('androidboot.serialno=', 'androidboot.cpuid=',
                                                      'androidboot.ap_serial=', 'androidboot.wifimacaddr=',
                                                      'androidboot.btmacaddr='))]
        if kept != words:
            chosen.props['bootargs'] = (' '.join(kept)).encode() + b'\0'
            removed.append('/chosen:bootargs (serial and addresses)')
    # a network part's own address, wherever the tree keeps one (Wi-Fi, Bluetooth, Ethernet nodes)
    for path, node in root.walk():
        for name in PRIVATE_ANYWHERE:
            if name in node.props:
                del node.props[name]
                removed.append(f'{path}:{name}')
    return removed
