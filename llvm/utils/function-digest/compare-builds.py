#!/usr/bin/env python3
"""PROTOTYPE. How many functions of a build were already in an earlier one?

Reads two files written by audit.py --export, a base and a new build of the
same files at another commit, and counts the functions of the new build whose
digest the base holds: the functions that a compiler with that base would not
generate. A file whose functions all have the digests they had in the base is
counted apart, as unchanged: a cache of whole objects already covers it.

When the builds recorded them, it also counts:
 - the functions that the base holds once the line numbers passed to assertion
   handlers are left out of the digest;
 - of the functions that the base holds, those whose debug info it holds too,
   exactly and with less and less of it compared.
"""

import argparse
import collections
import sys

Row = collections.namedtuple(
    'Row', 'unit source name digest local linkage instructions flags code '
           'size masked debug_size debug_flags debug_keys')

# The keys of the debug info of a function, as llvm-cvpack function-keys
# writes them: three ways to compare types, times three ways to compare
# places in the source. Those take the list of the functions inlined into a
# function as a set. A last key, by content and exact, takes it in the order
# of the object.
DEBUG_TYPES = ['types by content', 'types by name', 'types left out']
DEBUG_PLACES = ['exact', 'no checksum', 'relative lines']
DEBUG_KEYS = len(DEBUG_TYPES) * len(DEBUG_PLACES) + 1


def read(path):
    rows = []
    with open(path, encoding='utf-8') as f:
        for line in f:
            fields = line.rstrip('\n').split('\t')
            extended = len(fields) >= 13 + DEBUG_KEYS
            rows.append(Row(
                fields[0], fields[1], fields[2], fields[3], fields[4],
                fields[5], int(fields[6]), fields[7], fields[8],
                int(fields[9]),
                fields[10] if len(fields) > 10 else '-',
                int(fields[11]) if extended else 0,
                int(fields[12]) if extended else 0,
                tuple(fields[13:13 + DEBUG_KEYS]) if extended else None))
    return rows


def percent(part, whole):
    return '%5.1f%%' % (100.0 * part / whole) if whole else '  n/a'


def share(rows, selected):
    """Shares of the functions, of the code bytes and of the IR."""
    return '%s of functions, %s of code bytes, %s of IR instructions' % (
        percent(len(selected), len(rows)),
        percent(sum(r.size for r in selected), sum(r.size for r in rows)),
        percent(sum(r.instructions for r in selected),
                sum(r.instructions for r in rows)))


def changed_files(base, new):
    """The rows of the files of the new build in which a function has
    another digest than in the base, and the other files."""
    def by_source(rows):
        result = collections.defaultdict(list)
        for r in rows:
            result[r.source].append((r.name, r.digest))
        return {source: sorted(v) for source, v in result.items()}

    base_files = by_source(base)
    new_files = by_source(new)
    unchanged = set(source for source, functions in new_files.items()
                    if base_files.get(source) == functions)
    return [r for r in new if r.source not in unchanged], unchanged, new_files


def debug_report(base, hits):
    """Of the functions that the base holds, those whose debug info it holds
    too."""
    if not hits or hits[0].debug_keys is None or not base or             base[0].debug_keys is None:
        return
    held = [set((r.digest, r.debug_keys[key]) for r in base)
            for key in range(DEBUG_KEYS)]
    same = [[r for r in hits if (r.digest, r.debug_keys[key]) in held[key]]
            for key in range(DEBUG_KEYS)]
    for title, weight in (
            ('functions', lambda r: 1),
            ('code bytes', lambda r: r.size),
            ('debug info bytes', lambda r: r.debug_size)):
        whole = sum(weight(r) for r in hits)
        print('  Of those %d functions, with debug info that the base holds '
              'too, by share of %s:' % (len(hits), title))
        print('    %-18s' % '' + ''.join('%16s' % p for p in DEBUG_PLACES))
        for t, types in enumerate(DEBUG_TYPES):
            cells = [percent(sum(weight(r) for r in
                                 same[t * len(DEBUG_PLACES) + p]), whole)
                     for p in range(len(DEBUG_PLACES))]
            print('    %-18s' % types + ''.join('%16s' % c for c in cells))
        print('    by content, exact, inlined functions in the order of the '
              'object: %s' % percent(sum(weight(r) for r in same[-1]),
                                     whole).strip())
    flagged = sum(1 for r in hits if r.debug_flags)
    without = sum(1 for r in hits if r.debug_size == 0)
    print('    without debug info: %d; with debug info that could not be '
          'keyed in full: %d' % (without, flagged))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', required=True)
    parser.add_argument('--new', required=True)
    args = parser.parse_args()

    base = read(args.base)
    new = read(args.new)
    base_digests = set(r.digest for r in base)
    base_local = set(r.local for r in base)
    base_code = set((r.name, r.code) for r in base)
    changed_rows, unchanged, new_files = changed_files(base, new)

    print('New build: %d functions in %d files; base: %d functions in %d '
          'files' % (len(new), len(new_files), len(base),
                     len(set(r.source for r in base))))
    print('Files whose functions all kept their digest: %d of %d (%s of the '
          'code bytes)' % (len(unchanged), len(new_files),
                           percent(sum(r.size for r in new
                                       if r.source in unchanged),
                                   sum(r.size for r in new)).strip()))
    print()
    print('All files')
    print('  digest in the base:           ' +
          share(new, [r for r in new if r.digest in base_digests]))
    print('  same name and code in base:   ' +
          share(new, [r for r in new if (r.name, r.code) in base_code]))
    print('Changed files only (%d functions)' % len(changed_rows))
    hits = [r for r in changed_rows if r.digest in base_digests]
    print('  digest in the base:           ' + share(changed_rows, hits))
    # Not a safe key: the function alone, without what it refers to.
    print('  own digest in the base:       ' +
          share(changed_rows,
                [r for r in changed_rows if r.local in base_local]))
    print('  same name and code in base:   ' +
          share(changed_rows,
                [r for r in changed_rows if (r.name, r.code) in base_code]))

    # With the base, or generated earlier in this build.
    seen = set(base_digests)
    skipped = []
    for r in changed_rows:
        if r.digest in seen:
            skipped.append(r)
        seen.add(r.digest)
    print('  in the base, or generated earlier in this build: ' +
          share(changed_rows, skipped))

    if any(r.masked != '-' for r in new):
        base_masked = set(r.masked for r in base)
        print('  digest in the base, assertion line numbers left out: ' +
              share(changed_rows,
                    [r for r in changed_rows if r.masked in base_masked]))
    debug_report(base, hits)
    return 0


if __name__ == '__main__':
    sys.exit(main())
