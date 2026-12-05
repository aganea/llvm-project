#!/usr/bin/env python3
"""PROTOTYPE. Which functions could a compiler leave out before optimizing?

A function whose digest before optimization is in the base (a hit) needs no
optimization of its own. But the optimizer can still look into it from a
function that it does have to compile (a miss): to inline it, or to deduce
something about it. Only a hit that no miss can reach, through calls and
through the data that a miss refers to, can be left out of the module.

Reads the files that audit.py --export wrote for a base and a new build, and
the <n>.fnref files of the new build (run-corpus.py --refs), and counts, in
the files of the new build that changed:
 - the hits that no miss reaches, which skip the optimizer and the code
   generator;
 - with --base-codegen and --new-codegen, the other functions whose digest
   before code generation is in the base, which skip the code generator only.
"""

import argparse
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


def read_refs(path):
    """Return the node of each function with a digest, and what each node
    refers to."""
    nodes = {}
    edges = {}
    with open(path, encoding='latin-1') as f:
        for line in f:
            fields = line.rstrip('\r\n').split('\t')
            if fields[0] == 'F':
                nodes[fields[2].lstrip('\x01')] = int(fields[1])
            elif fields[0] == 'E':
                edges[int(fields[1])] = [int(x) for x in fields[2].split()]
    return nodes, edges


def reached_from(roots, edges):
    seen = set(roots)
    work = list(roots)
    while work:
        node = work.pop()
        for target in edges.get(node, ()):
            if target not in seen:
                seen.add(target)
                work.append(target)
    return seen


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', required=True)
    parser.add_argument('--new', required=True)
    parser.add_argument('--refs', required=True,
                        help='the directory of the new build')
    parser.add_argument('--base-codegen')
    parser.add_argument('--new-codegen')
    # Shares of compile time, to turn the counts into a ceiling.
    parser.add_argument('--optimizer', type=float, default=0.0)
    parser.add_argument('--code-generator', type=float, default=0.0)
    args = parser.parse_args()

    cb = load_compare_builds()
    base = cb.read(args.base)
    new = cb.read(args.new)
    base_digests = set(r.digest for r in base)
    changed, _, _ = cb.changed_files(base, new)

    by_unit = collections.defaultdict(list)
    for r in changed:
        by_unit[r.unit].append(r)

    hits = []
    free = []        # hits that no miss reaches
    unknown = 0
    for unit, rows in by_unit.items():
        path = os.path.join(args.refs, unit + '.fnref')
        if not os.path.exists(path):
            unknown += len(rows)
            continue
        nodes, edges = read_refs(path)
        roots = [nodes[r.name] for r in rows
                 if r.digest not in base_digests and r.name in nodes]
        reached = reached_from(roots, edges)
        for r in rows:
            if r.digest not in base_digests:
                continue
            hits.append(r)
            if r.name in nodes and nodes[r.name] not in reached:
                free.append(r)

    print('Changed files: %d functions in %d files' % (len(changed),
                                                        len(by_unit)))
    if unknown:
        print('  without a reference graph: %d functions' % unknown)
    print('  digest before optimization in the base: ' +
          cb.share(changed, hits))
    print('  of which no miss can reach:             ' +
          cb.share(changed, free))
    print('  hits that no miss can reach, as a share of the hits: ' +
          cb.share(hits, free))

    if not (args.base_codegen and args.new_codegen):
        return 0
    base_late = set(r.digest for r in cb.read(args.base_codegen))
    late = {(r.unit, r.name): r for r in cb.read(args.new_codegen)}
    changed_late = [late[(r.unit, r.name)] for r in changed
                    if (r.unit, r.name) in late]
    free_keys = set((r.unit, r.name) for r in free)
    skipped_late = [r for r in changed_late
                    if (r.unit, r.name) in free_keys or r.digest in base_late]
    only_late = [r for r in skipped_late
                 if (r.unit, r.name) not in free_keys]
    print('After optimization (%d functions, counted with their code as the '
          'code generator gets it)' % len(changed_late))
    print('  skip the code generator, in all:         ' +
          cb.share(changed_late, skipped_late))
    print('  of which skip the code generator only:   ' +
          cb.share(changed_late, only_late))
    if args.optimizer or args.code_generator:
        before = sum(r.instructions for r in changed)
        after = sum(r.instructions for r in changed_late)
        optimizer = sum(r.instructions for r in free) / before
        generator = sum(r.instructions for r in skipped_late) / after
        late_only = sum(r.instructions for r in changed_late
                        if r.digest in base_late) / after
        early_all = sum(r.instructions for r in hits) / before
        early_late = {(r.unit, r.name) for r in hits}
        early_generator = sum(r.instructions for r in changed_late
                              if (r.unit, r.name) in early_late) / after
        either = sum(r.instructions for r in changed_late
                     if (r.unit, r.name) in early_late or
                     r.digest in base_late) / after
        print('Ceiling on the compile time saved, with the optimizer at '
              '%.1f%% and the code generator at %.1f%% of it, by share of IR '
              'instructions:' % (100 * args.optimizer,
                                 100 * args.code_generator))
        print('  digest after optimization alone:               %5.1f%%' % (
            100 * args.code_generator * late_only))
        print('  digest before optimization alone, every hit:    %5.1f%%' % (
            100 * (args.optimizer * early_all +
                   args.code_generator * early_generator)))
        print('  both, the optimizer skipped for every hit:      %5.1f%%' % (
            100 * (args.optimizer * early_all +
                   args.code_generator * either)))
        print('  both, the optimizer skipped where no miss '
              'reaches: %5.1f%%' % (
                  100 * (args.optimizer * optimizer +
                         args.code_generator * generator)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
