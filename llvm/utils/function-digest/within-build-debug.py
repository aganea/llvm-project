#!/usr/bin/env python3
"""PROTOTYPE. Within one build: when a function is generated again with a
digest that an earlier file already had, is its debug info the same too?

Reads a file written by audit.py --export from objects whose debug info was
keyed (run-corpus.py --debug-keys-tool), and prints, for each way to compare
debug info, the share of the repeated functions whose debug info an earlier
copy already had.
"""

import collections
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def load_compare_builds():
    spec = importlib.util.spec_from_file_location(
        'compare_builds', os.path.join(HERE, 'compare-builds.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    cb = load_compare_builds()
    rows = cb.read(sys.argv[1])
    if not rows or rows[0].debug_keys is None:
        sys.exit('no debug keys in ' + sys.argv[1])
    seen = [collections.defaultdict(set) for _ in range(cb.DEBUG_KEYS)]
    digests = set()
    repeats = []
    same = [[] for _ in range(cb.DEBUG_KEYS)]
    for r in rows:
        if r.digest in digests:
            repeats.append(r)
            for key in range(cb.DEBUG_KEYS):
                if r.debug_keys[key] in seen[key][r.digest]:
                    same[key].append(r)
        digests.add(r.digest)
        for key in range(cb.DEBUG_KEYS):
            seen[key][r.digest].add(r.debug_keys[key])

    print('%d functions, of which %d have a digest that an earlier file '
          'had' % (len(rows), len(repeats)))
    places = len(cb.DEBUG_PLACES)
    for title, weight in (('functions', lambda r: 1),
                          ('debug info bytes', lambda r: r.debug_size)):
        whole = sum(weight(r) for r in repeats)
        print('With debug info that an earlier copy had, by share of %s:'
              % title)
        print('  %-18s' % '' + ''.join('%16s' % p for p in cb.DEBUG_PLACES))
        for t, types in enumerate(cb.DEBUG_TYPES):
            cells = [cb.percent(sum(weight(r) for r in same[t * places + p]),
                                whole) for p in range(places)]
            print('  %-18s' % types + ''.join('%16s' % c for c in cells))
        print('  by content, exact, inlined functions in the order of the '
              'object: %s' % cb.percent(sum(weight(r) for r in same[-1]),
                                       whole).strip())
    print('Without debug info: %d; with debug info that could not be keyed '
          'in full: %d' % (sum(1 for r in repeats if r.debug_size == 0),
                           sum(1 for r in repeats if r.debug_flags)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
