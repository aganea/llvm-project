#!/usr/bin/env python3
"""PROTOTYPE. Across several builds: does one digest ever come with two codes?

Reads files written by audit.py --export, each given as label=file. A digest
that two builds give to functions with different code would make a compiler
reuse the wrong code.
"""

import collections
import sys


def main():
    codes = collections.defaultdict(lambda: collections.defaultdict(set))
    names = {}
    instances = collections.Counter()
    rows = 0
    labels = []
    for item in sys.argv[1:]:
        label, _, path = item.partition('=')
        labels.append(label)
        with open(path, encoding='utf-8') as f:
            for line in f:
                x = line.rstrip('\n').split('\t')
                codes[x[3]][x[8]].add(label)
                names.setdefault(x[3], (x[2], x[1]))
                instances[x[3]] += 1
                rows += 1
    bad = [d for d, c in codes.items() if len(c) > 1]
    print('%d function instances in %d builds, %d digests' % (
        rows, len(labels), len(codes)))
    print('Digests with more than one code: %d (%d function instances)' % (
        len(bad), sum(instances[d] for d in bad)))
    pairs = collections.Counter()
    for d in bad:
        groups = [tuple(sorted(v)) for v in codes[d].values()]
        pairs[' | '.join(','.join(g) for g in sorted(groups))] += 1
    for key, count in pairs.most_common(12):
        print('  %4d  builds by code: %s' % (count, key))
    for d in bad[:8]:
        print('  %s %s  %s' % (d, names[d][0][:100], names[d][1]))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
