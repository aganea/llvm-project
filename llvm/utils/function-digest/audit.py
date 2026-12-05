#!/usr/bin/env python3
"""PROTOTYPE. Compare function digests with the code generated for them.

Reads the <n>.obj and <n>.fndig files that run-corpus.py wrote (or <n>.cgdig,
the digests computed before code generation), and answers:
 - how long the digests took to compute;
 - whether two functions with the same digest always got the same code;
 - how many functions were generated more than once, which a build could
   skip, and how many of those the digest fails to recognize.

The code of a function is its section and the sections associated with it,
except debug info. Each must be in a section of its own (/Gy). Code is
compared with its relocations: a relocation target is a symbol name, or a
position in the function's own sections. A reference into a section that the
whole object shares, such as .rdata, is compared by section name only. A
reference to a constant of the object is compared by the content of the
constant, and one to a variable of the object by the name of the variable.
"""

import argparse
import collections
import glob
import hashlib
import os
import struct
import sys

IMAGE_SCN_CNT_CODE = 0x20
IMAGE_SCN_LNK_COMDAT = 0x1000
IMAGE_SCN_LNK_NRELOC_OVFL = 0x01000000
IMAGE_SCN_MEM_WRITE = 0x80000000
IMAGE_SYM_CLASS_EXTERNAL = 2
IMAGE_SYM_CLASS_STATIC = 3
IMAGE_COMDAT_SELECT_ASSOCIATIVE = 5
# Bytes that an AMD64 relocation of each type patches.
RELOCATION_SIZE = {1: 8, 10: 2, 12: 1}


class Section:
    def __init__(self, index, name, characteristics, data, relocations):
        self.index = index
        self.name = name
        self.characteristics = characteristics
        self.data = data
        self.relocations = relocations
        self.selection = 0
        self.associated = 0
        self.leader = None
        self.named_symbols = 0
        self.content = None


class Symbol:
    def __init__(self, name, value, section, kind, storage):
        self.name = name
        self.value = value
        self.section = section
        self.kind = kind
        self.storage = storage
        self.is_section = False


class Object:
    def __init__(self, path):
        with open(path, 'rb') as f:
            d = f.read()
        big = d[0:4] == b'\x00\x00\xff\xff'
        if big:
            count, symbols_at, symbol_count = struct.unpack_from('<III', d, 44)
            header_size, symbol_size, symbol_format = 56, 20, '<IiHBB'
        else:
            _, count, _, symbols_at, symbol_count, optional, _ = \
                struct.unpack_from('<HHIIIHH', d, 0)
            # A section number is unsigned: an object that is not a big one
            # holds up to 65279 sections. The numbers above that, which mean
            # an absolute or a debug symbol, are never those of a section.
            header_size, symbol_size, symbol_format = 20 + optional, 18, '<IHHBB'
        strings_at = symbols_at + symbol_count * symbol_size

        def string(offset):
            start = strings_at + offset
            return d[start:d.index(b'\0', start)].decode('latin-1')

        self.sections = [None]
        for i in range(count):
            at = header_size + i * 40
            name = d[at:at + 8].rstrip(b'\0').decode('latin-1')
            if name.startswith('/'):
                name = string(int(name[1:]))
            (_, _, size, data_at, relocations_at, _, relocation_count, _,
             characteristics) = struct.unpack_from('<IIIIIIHHI', d, at + 8)
            if (characteristics & IMAGE_SCN_LNK_NRELOC_OVFL and
                    relocation_count == 0xffff):
                relocation_count = struct.unpack_from('<I', d,
                                                      relocations_at)[0] - 1
                relocations_at += 10
            relocations = [struct.unpack_from('<IIH', d, relocations_at + j * 10)
                           for j in range(relocation_count)]
            data = d[data_at:data_at + size] if data_at else b''
            self.sections.append(
                Section(i + 1, name, characteristics, data, relocations))

        self.symbols = {}
        i = 0
        while i < symbol_count:
            at = symbols_at + i * symbol_size
            if d[at:at + 4] == b'\0\0\0\0':
                name = string(struct.unpack_from('<I', d, at + 4)[0])
            else:
                name = d[at:at + 8].rstrip(b'\0').decode('latin-1')
            value, section, kind, storage, aux = struct.unpack_from(
                symbol_format, d, at + 8)
            symbol = Symbol(name, value, section, kind, storage)
            self.symbols[i] = symbol
            if 0 < section < len(self.sections):
                target = self.sections[section]
                if (storage == IMAGE_SYM_CLASS_STATIC and aux and value == 0
                        and name == target.name):
                    symbol.is_section = True
                    aux_at = at + symbol_size
                    number, selection = struct.unpack_from('<HB', d,
                                                           aux_at + 12)
                    if big:
                        number |= struct.unpack_from('<H', d,
                                                     aux_at + 16)[0] << 16
                    target.selection = selection
                    target.associated = number
                else:
                    target.named_symbols += 1
                    if target.leader is None:
                        target.leader = name
            i += 1 + aux

    def functions(self):
        """Yield (names, section, associated sections) for every code section
        that holds one function."""
        associated = collections.defaultdict(list)
        for section in self.sections[1:]:
            if (section.selection == IMAGE_COMDAT_SELECT_ASSOCIATIVE and
                    not section.name.startswith('.debug')):
                associated[section.associated].append(section)
        names = collections.defaultdict(list)
        for symbol in self.symbols.values():
            if (symbol.kind == 0x20 and not symbol.is_section and
                    0 < symbol.section < len(self.sections) and
                    symbol.storage in (IMAGE_SYM_CLASS_EXTERNAL,
                                       IMAGE_SYM_CLASS_STATIC)):
                names[symbol.section].append(symbol)
        for index, symbols in names.items():
            section = self.sections[index]
            if not section.characteristics & IMAGE_SCN_CNT_CODE:
                continue
            if len(symbols) != 1 or symbols[0].value != 0:
                yield None, section, []
                continue
            yield symbols[0].name, section, associated.get(index, [])

    def content_hash(self, section):
        """Hash a section that holds one private symbol, such as a lookup
        table: such a symbol has no identity but its content."""
        if section.content is None:
            h = hashlib.blake2b(digest_size=16)
            h.update(bytes(section.data))
            h.update(repr([(offset, kind, self.symbols[index].name)
                           for offset, index, kind in section.relocations])
                     .encode())
            section.content = h.hexdigest()
        return section.content

    def code_hash(self, primary, others):
        """Hash the code of a function. Returns the hash, its size and
        whether it refers to a section that the object shares."""
        members = [primary] + others
        position = {s.index: i for i, s in enumerate(members)}
        h = hashlib.blake2b(digest_size=16)
        size = 0
        shared = False
        for section in members:
            data = bytearray(section.data)
            size += len(data)
            targets = []
            for offset, index, kind in section.relocations:
                symbol = self.symbols[index]
                if symbol.section in position:
                    target = ('own', position[symbol.section], symbol.value)
                elif (0 < symbol.section < len(self.sections) and
                      symbol.is_section):
                    other = self.sections[symbol.section]
                    if other.characteristics & IMAGE_SCN_LNK_COMDAT:
                        leader = other.leader
                        if (other.selection == IMAGE_COMDAT_SELECT_ASSOCIATIVE
                                and other.associated < len(self.sections)):
                            leader = self.sections[other.associated].leader
                        target = ('comdat', other.name, leader)
                    else:
                        # Where its data is in a shared section depends on the
                        # rest of the object.
                        target = ('shared', other.name)
                        shared = True
                        width = RELOCATION_SIZE.get(kind, 4)
                        data[offset:offset + width] = bytes(width)
                elif (0 < symbol.section < len(self.sections) and
                      symbol.storage == IMAGE_SYM_CLASS_STATIC and
                      symbol.kind != 0x20):
                    other = self.sections[symbol.section]
                    if other.characteristics & IMAGE_SCN_MEM_WRITE:
                        # A variable of this object. Its name is its identity:
                        # what it holds is not part of the code that uses it.
                        target = ('name', symbol.name)
                    # A private constant. The optimizer merges identical
                    # private constants, so its name can be that of another
                    # function's constant: its content is its identity.
                    elif other.named_symbols == 1 and symbol.value == 0:
                        target = ('data', other.name.split('$')[0],
                                  self.content_hash(other))
                    else:
                        target = ('shared', other.name)
                        shared = True
                        width = RELOCATION_SIZE.get(kind, 4)
                        data[offset:offset + width] = bytes(width)
                else:
                    target = ('name', symbol.name)
                targets.append((offset, kind, target))
            h.update(repr((section.name, section.characteristics, len(data),
                           targets)).encode())
            h.update(bytes(data))
        return h.hexdigest(), size, shared


class Instance:
    __slots__ = ('unit', 'name', 'digest', 'local', 'linkage', 'instructions',
                 'flags', 'code', 'size', 'shared', 'masked', 'debug')


# What stands for the debug info of a function that has none: its size, its
# flags and ten keys, as llvm-cvpack function-keys writes them.
NO_DEBUG = ['0', '0'] + ['-'] * 10


def read_debug_keys(path):
    """Map the number of a code section to the keys of its debug info."""
    result = {}
    if os.path.exists(path):
        with open(path, encoding='latin-1') as f:
            for line in f:
                fields = line.rstrip('\r\n').split('\t')
                result[int(fields[0])] = fields[1:13]
    return result


def read_digests(path):
    header = {}
    functions = {}
    with open(path, encoding='latin-1') as f:
        for line in f:
            fields = line.rstrip('\r\n').split('\t')
            if fields[0] == 'F':
                name = fields[7].lstrip('\x01')
                # The digest without assertion line numbers comes last, when
                # the compiler was asked for it.
                functions[name] = fields[1:7] + [fields[8] if len(fields) > 8
                                                 else '-']
            elif len(fields) == 2:
                header[fields[0]] = fields[1]
    return header, functions


def percent(part, whole):
    return '%.1f%%' % (100.0 * part / whole) if whole else 'n/a'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory')
    parser.add_argument('--top', type=int, default=10,
                        help='how many examples to print')
    parser.add_argument('--codegen', action='store_true',
                        help='audit the digests computed before code '
                             'generation')
    parser.add_argument('--export',
                        help='write one line per function with code to this '
                             'file, for compare-builds.py')
    args = parser.parse_args()

    seconds = {}
    sources = {}
    index_path = os.path.join(args.directory, 'index.tsv')
    if os.path.exists(index_path):
        with open(index_path, encoding='utf-8') as f:
            for line in f:
                fields = line.rstrip('\n').split('\t')
                seconds[int(fields[0])] = float(fields[2])
                sources[int(fields[0])] = fields[3]

    instances = []
    environments = collections.Counter()
    units = 0
    digest_ns = 0
    compile_seconds = 0.0
    listed = 0
    not_isolated = 0
    without_digest = 0
    ir_instructions = 0
    extension = '.cgdig' if args.codegen else '.fndig'
    for digest_path in sorted(glob.glob(os.path.join(args.directory,
                                                     '*' + extension))):
        unit = int(os.path.basename(digest_path).split('.')[0])
        obj_path = digest_path[:-len(extension)] + '.obj'
        if not os.path.exists(obj_path):
            continue
        header, functions = read_digests(digest_path)
        units += 1
        environments[header.get('environment')] += 1
        digest_ns += int(header.get('nanoseconds', 0))
        ir_instructions += int(header.get('instructions', 0))
        compile_seconds += seconds.get(unit, 0.0)
        listed += len(functions)
        obj = Object(obj_path)
        debug_keys = read_debug_keys(digest_path[:-len(extension)] +
                                     '.dbgkeys')
        for name, section, others in obj.functions():
            if name is None:
                not_isolated += 1
                continue
            entry = functions.get(name)
            if entry is None:
                without_digest += 1
                continue
            instance = Instance()
            instance.unit = unit
            instance.name = name
            instance.digest, instance.local, instance.linkage = entry[0:3]
            instance.instructions = int(entry[3])
            instance.flags = entry[5]
            instance.masked = entry[6]
            instance.debug = debug_keys.get(section.index, NO_DEBUG)
            instance.code, instance.size, instance.shared = obj.code_hash(
                section, others)
            instances.append(instance)

    if args.export:
        with open(args.export, 'w', encoding='utf-8', newline='\n') as f:
            for i in instances:
                f.write('\t'.join([str(i.unit), sources.get(i.unit, ''),
                                   i.name, i.digest, i.local, i.linkage,
                                   str(i.instructions), i.flags, i.code,
                                   str(i.size), i.masked] + i.debug) + '\n')

    total = len(instances)
    total_size = sum(i.size for i in instances)
    total_instructions = sum(i.instructions for i in instances)
    print('Translation units: %d, environments: %d' % (units,
                                                       len(environments)))
    print('Digest time: %.2f s of %.1f s of compiler time (%s), '
          '%.0f ns per IR instruction' % (
              digest_ns / 1e9, compile_seconds,
              percent(digest_ns / 1e9, compile_seconds),
              digest_ns / max(ir_instructions, 1)))
    print('Functions with a digest: %d, of which %d have code in the objects '
          '(%.1f MB)' % (listed, total, total_size / 1e6))
    print('Code sections without a digest: %d, shared by several functions: %d'
          % (without_digest, not_isolated))

    # Soundness: one digest, one code.
    by_digest = collections.defaultdict(list)
    for instance in instances:
        by_digest[instance.digest].append(instance)
    mismatched = []
    recognized = 0
    recognized_size = 0
    recognized_instructions = 0
    for digest, group in by_digest.items():
        codes = collections.Counter(i.code for i in group)
        if len(codes) > 1:
            mismatched.append(group)
        recognized += len(group) - 1
        recognized_size += sum(i.size for i in group[1:])
        recognized_instructions += sum(i.instructions for i in group[1:])

    # Potential: the same code under the same name, generated again.
    by_code = collections.defaultdict(list)
    for instance in instances:
        by_code[(instance.name, instance.code)].append(instance)
    repeated = 0
    repeated_size = 0
    repeated_instructions = 0
    missed = 0
    missed_closure = 0
    missed_groups = []
    for key, group in by_code.items():
        repeated += len(group) - 1
        repeated_size += sum(i.size for i in group[1:])
        repeated_instructions += sum(i.instructions for i in group[1:])
        digests = set(i.digest for i in group)
        if len(digests) > 1:
            missed += len(digests) - 1
            if len(set(i.local for i in group)) == 1:
                missed_closure += len(digests) - 1
            missed_groups.append(group)

    print()
    print('Generated again with the same code: %d of %d functions (%s), '
          '%s of the code bytes, %s of the IR instructions' % (
              repeated, total, percent(repeated, total),
              percent(repeated_size, total_size),
              percent(repeated_instructions, total_instructions)))
    print('Recognized by the digest:           %d of %d functions (%s), '
          '%s of the code bytes, %s of the IR instructions' % (
              recognized, total, percent(recognized, total),
              percent(recognized_size, total_size),
              percent(recognized_instructions, total_instructions)))
    print('Same code, another digest: %d; with the same local digest, so '
          'because of what the function refers to: %d' % (missed,
                                                           missed_closure))
    flags = collections.Counter(i.flags for i in instances)
    print('Digest covers a local symbol: %d; specific to its module: %d; '
          'refers to shared data: %d' % (
              sum(v for k, v in flags.items() if 'L' in k),
              sum(v for k, v in flags.items() if 'M' in k),
              sum(1 for i in instances if i.shared)))
    by_linkage = collections.Counter(i.linkage for i in instances)
    print('By linkage: ' + ', '.join('%s %d' % kv
                                     for kv in by_linkage.most_common()))

    print()
    print('Same digest, different code: %d digests, %d functions' % (
        len(mismatched), sum(len(g) for g in mismatched)))
    mismatched.sort(key=lambda g: -len(g))
    for group in mismatched[:args.top]:
        codes = collections.Counter(i.code for i in group)
        print('  %s %s: %d instances, %d codes, sizes %s, units %s' % (
            group[0].digest[:12], group[0].name[:90], len(group), len(codes),
            sorted(set(i.size for i in group))[:4],
            [i.unit for i in group][:6]))

    if missed_groups:
        print()
        print('Same code, another digest, the most repeated:')
        missed_groups.sort(key=lambda g: -len(set(i.digest for i in g)))
        for group in missed_groups[:args.top]:
            print('  %s: %d instances, %d digests, %d local digests, '
                  'units %s' % (
                      group[0].name[:90], len(group),
                      len(set(i.digest for i in group)),
                      len(set(i.local for i in group)),
                      [i.unit for i in group][:6]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
