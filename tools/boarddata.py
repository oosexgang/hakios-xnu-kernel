"""A board as data a built kernel and loader read at boot, instead of tables compiled into them.

OpenCore on a PC boots one build on any machine because the machine is described beside it, in the EFI folder. This is
that for Darwin: `tools/boards.py data NAME` writes the text, `mkpayload.py ... board=FILE` puts it into the boot image
(the payload's entry "board"), the loader takes its own lines ("loader.*") and hands the others to the kernel
(/chosen/opencore-board), which bsd/dev/board/core/opencore_import.c reads into the struct darwin_board it would otherwise
find in its table.

  darwin-board 1
  loader.name redwood
  loader.io_base 0x0
  name redwood
  features cpufreq-epss buttons-pmic
  gpu.speeds_khz[2] 450000

Nothing is described twice: the members of struct darwin_board are read from bsd/dev/board/core/board.h, and the values
from the same C initializer tools/boards.py writes into the kernel's table.
"""
import re
import uuid
from dataclasses import dataclass, field

MAGIC = 'darwin-board 1'


@dataclass
class Member:
    name: str
    kind: str                           # 'uint', 'int', 'string', 'chars' or 'struct'
    dims: tuple = ()                    # the lengths of its arrays, outermost first ('chars': the text's room is apart)
    members: list = field(default_factory=list)


def no_comments(text):
    return re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', ' ', text, flags=re.S))


def constants(header):
    """{name: value} of the #defines and enumerators of board.h that are numbers."""
    text, values = no_comments(header), {}
    for name, value in re.findall(r'^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+([0-9a-fA-FxXuUlL]+)[ \t]*$', text, re.M):
        values[name] = number(value, values)
    for body in re.findall(r'\benum\b[^{;]*\{([^}]*)\}', text):
        following = 0
        for entry in filter(None, (part.strip() for part in body.split(','))):
            name, _, expression = (part.strip() for part in entry.partition('='))
            values[name] = number(expression, values) if expression else following
            following = values[name] + 1
    return values


def number(expression, values):
    """A constant expression of C, as far as the board table uses them."""
    def one(match):
        token = match.group(0)
        if token[0].isdigit():
            return str(int(token.rstrip('uUlL'), 0))
        if token not in values:
            raise ValueError(f'"{token}" in "{expression}" is not a constant of board.h')
        return str(values[token])
    plain = re.sub(r'\b\w+\b', one, expression)
    if not re.fullmatch(r'[-0-9 ()|&+*<>~]+', plain):
        raise ValueError(f'not a constant: {expression}')
    return eval(plain, {'__builtins__': {}})         # digits and operators only, as just checked


def struct_members(header, name='darwin_board'):
    """The members of struct NAME in board.h, as a tree."""
    text = no_comments(header)
    start = re.search(r'\bstruct ' + name + r'\s*\{', text)
    if not start:
        raise ValueError(f'no struct {name} in board.h')
    tokens = re.findall(r'\w+|[{}\[\];,*]', text[start.end():])
    values = constants(header)
    members, _ = members_from(tokens, 0, values)
    return members


def members_from(tokens, at, values):
    """The members from TOKENS[AT] to the closing brace; (members, the place after the brace)."""
    out = []
    while tokens[at] != '}':
        inner, kind = [], None
        words = []
        if tokens[at] == 'struct':
            at += 1
            if tokens[at] != '{':
                at += 1                 # a tag
            inner, at = members_from(tokens, at + 1, values)
            kind = 'struct'
        else:
            while tokens[at] in ('const', 'unsigned', 'signed', 'char', 'bool') or re.fullmatch(r'u?int\d+_t', tokens[at]):
                words.append(tokens[at])
                at += 1
        while True:                     # the declarators of this type
            pointer = tokens[at] == '*'
            at += pointer
            member, at = tokens[at], at + 1
            dims = []
            while tokens[at] == '[':
                dims.append(number(tokens[at + 1], values))
                at += 3
            if kind == 'struct':
                out.append(Member(member, 'struct', tuple(dims), inner))
            elif pointer:
                out.append(Member(member, 'string', tuple(dims)))
            elif words and words[-1] == 'char':
                out.append(Member(member, 'chars', tuple(dims[:-1])))
            elif words:
                signed = any(w.startswith('int') for w in words)
                out.append(Member(member, 'int' if signed else 'uint', tuple(dims)))
            else:
                raise ValueError(f'struct darwin_board: a member "{member}" of a type not understood')
            if tokens[at] != ',':
                break
            at += 1
        if tokens[at] != ';':
            raise ValueError(f'struct darwin_board: "{tokens[at]}" after "{member}"')
        at += 1
    return out, at + 1


def parse_initializer(text):
    """A C initializer of braces, designators and constants: a list of (designator or None, value)."""
    tokens = re.findall(r'"(?:\\.|[^"\\])*"|\.\w+|[{},=]|[^{},="\s]+(?:\s+[^{},="\s.]+)*',
                        no_comments_outside_strings(text))

    def value(at):
        token = tokens[at]
        if token == '{':
            items, at = [], at + 1
            while tokens[at] != '}':
                designator = None
                if tokens[at].startswith('.') and tokens[at + 1] == '=':
                    designator, at = tokens[at][1:], at + 2
                item, at = value(at)
                items.append((designator, item))
                if tokens[at] == ',':
                    at += 1
            return items, at + 1
        if token.startswith('"'):
            return re.sub(r'\\(.)', r'\1', token[1:-1]), at + 1
        return token.encode(), at + 1

    return value(0)[0]


def no_comments_outside_strings(text):
    return re.sub(r'("(?:\\.|[^"\\])*")|/\*.*?\*/', lambda m: m.group(1) or ' ', text, flags=re.S)


def flatten(members, items, values, prefix=''):
    """(path, value) for everything the initializer ITEMS of a struct with MEMBERS sets."""
    by_name = {m.name: i for i, m in enumerate(members)}
    place = 0
    for designator, item in items:
        if designator is not None:
            if designator not in by_name:
                raise ValueError(f'struct darwin_board has no member {prefix}{designator}')
            place = by_name[designator]
        member = members[place]
        place += 1
        yield from flatten_member(member, member.dims, item, values, prefix + member.name)


def flatten_member(member, dims, item, values, path):
    if dims:
        if not isinstance(item, list) or len(item) > dims[0]:
            raise ValueError(f'{path}: not a list of at most {dims[0]}')
        for i, (_, element) in enumerate(item):
            yield from flatten_member(member, dims[1:], element, values, f'{path}[{i}]')
    elif member.kind == 'struct':
        yield from flatten(member.members, item, values, path + '.')
    elif member.kind in ('string', 'chars'):
        if not isinstance(item, str) or '\n' in item:
            raise ValueError(f'{path}: not one line of text')
        yield path, item
    else:
        if isinstance(item, list):                      # { 0 } for a scalar
            item = item[0][1]
        yield path, number(item.decode(), values)


def kernel_lines(header, row, feature_names):
    """The lines for the kernel of one board's row of the table (the C text between its braces, braces included)."""
    values, members = constants(header), struct_members(header)
    by_bit = {values['DARWIN_HAS_' + name.upper().replace('-', '_')]: name for name in feature_names}
    lines = []
    for designator, item in parse_initializer(row):
        if designator == 'features':
            bits = number(item.decode(), values)
            lines.append(' '.join(['features'] + [name for bit, name in sorted(by_bit.items()) if bits & bit]))
        else:
            for path, value in flatten(members, [(designator, item)], values):
                lines.append(f'{path} {value}')
    return lines


PLATFORM_NEEDS = ('gic_dist', 'gic_redist', 'psci', 'cores', 'core_shift')


def platform_missing(soc):
    """The keys of soc.dtsi's platform { } the loader cannot start a phone without that are not there."""
    return [key for key in PLATFORM_NEEDS if key not in soc.get('platform', {})]


def loader_lines(name, board, soc):
    """The lines for the loader: struct platform (boot/loader/src/platform.h)."""
    platform, loader = soc['platform'], board.get('loader', {})
    out = {'name': name, 'io_base': hex(platform.get('io_base', 0)), 'io_size': hex(platform.get('io_size', 0)),
           'gic_dist': hex(platform['gic_dist']), 'gic_redist': hex(platform['gic_redist'])}
    for key in ('gic_redist_size', 'gic_redist_stride', 'uart', 'ufs', 'ufs_irq'):
        if key in platform:
            out[key] = hex(platform[key])
    out.update(psci_hvc=int(platform['psci'] == 'hvc'), log_other_cpu=int(loader.get('log_other_cpu', False)),
               uefi_charger=int(loader.get('uefi_charger', False)), cores=platform['cores'],
               core_shift=platform['core_shift'], timeout_scale=platform.get('timeout_scale', 0),
               small_cores=hex(platform.get('small_cores', 0)), fb_base=hex(loader.get('fb_base', 0)))
    own = board.get('storage')
    if own:
        out['own.type'] = uuid.UUID(own['type_guid']).bytes_le.hex()
        out['own.unique'] = uuid.UUID(own['unique_guid']).bytes_le.hex()
        for key in ('first_lba', 'last_lba', 'write_first'):
            out['own.' + key] = own[key]
    return [f'loader.{key} {value}' for key, value in out.items()]


def fields_header(header):
    """board_fields.h: where each member of struct darwin_board lies, for bsd/dev/board/core/opencore_import.c."""
    rows = []

    def walk(members, prefix, place, arrays):
        for m in members:
            path, at = prefix + m.name, place + m.name
            around = list(arrays)
            for _ in m.dims:
                around.append(at)
                path, at = path + '[]', at + '[0]'
            if m.kind == 'struct':
                walk(m.members, path + '.', at + '.', around)
            elif path != 'features':
                rows.append((path, at, m.kind, around))

    walk(struct_members(header), '', '', [])
    out = ['/*',
           ' * GENERATED by tools/boards.py gen from struct darwin_board (bsd/dev/board/core/board.h): do not edit.',
           ' * Where each member lies, by the name the board data calls it (tools/boarddata.py).',
           ' */',
           '#ifndef _DARWIN_BOARD_FIELDS_H',
           '#define _DARWIN_BOARD_FIELDS_H',
           '',
           'enum darwin_field_kind {',
           '\tDARWIN_FIELD_UINT = 0,',
           '\tDARWIN_FIELD_INT,',
           '\tDARWIN_FIELD_STRING,',
           '\tDARWIN_FIELD_CHARS,',
           '};',
           '',
           'struct darwin_field {',
           '\tconst char *path;',
           '\tuint32_t offset;',
           '\tuint8_t kind;',
           '\tuint8_t size;',
           '\tuint16_t counts[2];',
           '\tuint32_t strides[2];',
           '};',
           '',
           '#define DARWIN_SIZE(m) sizeof(((struct darwin_board *)0)->m)',
           '#define DARWIN_COUNT(m) (uint16_t)(DARWIN_SIZE(m) / DARWIN_SIZE(m[0]))',
           '',
           'static const struct darwin_field darwin_fields[] = {']
    for path, at, kind, arrays in rows:
        if len(arrays) > 2:
            raise ValueError(f'{path}: more arrays within one another than opencore_import.c counts')
        counts = ', '.join([f'DARWIN_COUNT({a})' for a in arrays] + ['0'] * (2 - len(arrays)))
        strides = ', '.join([f'(uint32_t)DARWIN_SIZE({a}[0])' for a in arrays] + ['0'] * (2 - len(arrays)))
        out.append(f'\t{{ "{path}", (uint32_t)offsetof(struct darwin_board, {at}), DARWIN_FIELD_{kind.upper()}, '
                   f'(uint8_t)DARWIN_SIZE({at}), {{ {counts} }}, {{ {strides} }} }},')
    out += ['};', '', '#undef DARWIN_SIZE', '#undef DARWIN_COUNT', '', '#endif /* _DARWIN_BOARD_FIELDS_H */', '']
    return '\n'.join(out)
