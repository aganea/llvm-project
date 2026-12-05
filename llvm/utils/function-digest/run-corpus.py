#!/usr/bin/env python3
"""PROTOTYPE. Compile a set of translation units with function digests.

Takes the commands of a compile_commands.json, runs them with another
compiler, and writes for each one <n>.obj, <n>.fndig (the digests before
optimization) and <n>.cgdig (before code generation) to a directory, for
audit.py. Precompiled headers are not used: they belong to the compiler that
made them. Every function gets its own section, so that its code can be told
apart in the object.

The commands can also be the compile actions that UnrealBuildTool exports
with -WriteOutdatedActions=<file> (--ue-actions). Their arguments are in a
response file, so each one is run from a response file of its own, <n>.rsp.

For measurements, it can also write <n>.fnref, what each global of the module
refers to before optimization; a second digest of each function without the
line numbers passed to assertion handlers; and <n>.dbgkeys, keys of the debug
info of each function (llvm-cvpack function-keys).
"""

import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import time

# Options of the original command that name its outputs, or its precompiled
# header.
REMOVED = [
    r'/Yu\S+',
    r'/Fp\S+',
    r'/FI\S*cmake_pch\S*',
    r'/Fd\S+',
    r'/Fo\S+',
    r'-clang:-MD',
    r'-clang:-MT\S+',
    r'-clang:-MF\S+',
    r'/Zi',
]


def rewrite(command, compiler, obj, digest, codegen_digest, extra,
            with_digest, refs=None, line_callees=()):
    command = re.sub(r'^("[^"]+"|\S+)', lambda m: '"%s"' % compiler, command,
                     count=1)
    for pattern in REMOVED:
        command = re.sub(r'(?<=\s)' + pattern + r'(?=\s)', '', command)
    added = ['/Fo' + obj, '/Z7', '/Gy']
    if with_digest:
        added += ['-mllvm', '-function-digest-out=' + digest,
                  '-mllvm', '-function-digest-codegen-out=' + codegen_digest]
        if refs:
            added += ['-mllvm', '-function-digest-refs-out=' + refs]
        if line_callees:
            added += ['-mllvm', '-function-digest-line-callee=' +
                      ','.join(line_callees)]
    added += extra
    # The source file follows "--".
    head, separator, tail = command.rpartition(' -- ')
    if not separator:
        raise ValueError('no "--" in ' + command)
    return head + ' ' + ' '.join(added) + ' -- ' + tail


# Arguments of an Unreal Engine compile action that name its outputs or its
# precompiled header, or choose where its debug info goes.
UE_REMOVED = re.compile(
    r'^(/Fo|/Fp|/Fd|/Fi|/Fa|/Yu|/Yc|/clang:-MD|/clang:-MF|/sourceDependencies'
    r'|/experimental:log|/analyze:log)|^(/Zi|/Z7|/FAs|-ftime-trace)$')


def read_ue_actions(path):
    """The compile actions of a file written by UnrealBuildTool, as entries
    like those of a compile_commands.json, with their arguments."""
    with open(path, encoding='utf-8-sig') as f:
        actions = json.load(f)['Actions']
    entries = []
    for action in actions:
        if action.get('Type') != 'Compile' or \
                'clang' not in os.path.basename(action['CommandPath']):
            continue
        # The response file on disk holds more than the exported action.
        directory = action['WorkingDirectory']
        match = re.match(r'\s*@"?([^"]+)"?\s*$', action['CommandArguments'])
        if not match:
            continue
        response = os.path.join(directory, match.group(1))
        if not os.path.exists(response):
            continue
        with open(response, encoding='utf-8-sig') as f:
            arguments = [line.strip() for line in f if line.strip()]
        if any(a.startswith('/Yc') for a in arguments):
            continue
        sources = [a.strip('"') for a in arguments
                   if a[:1] not in '/-@' and
                   a.strip('"').lower().endswith(('.cpp', '.cc', '.c'))]
        if len(sources) != 1:
            continue
        entries.append({
            'file': os.path.normpath(os.path.join(directory, sources[0])),
            'directory': directory,
            'arguments': arguments,
        })
    return entries


def rewrite_ue(entry, compiler, response, added):
    """Write the arguments of an Unreal Engine compile action, with other
    outputs, to a response file, and return the command that uses it."""
    kept = [a for a in entry['arguments'] if not UE_REMOVED.match(a)]
    with open(response, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(kept + added) + '\n')
    return '"%s" @"%s"' % (compiler, response)


def run(job):
    index, entry, args = job
    obj = os.path.join(args.out, '%d.obj' % index)
    digest = os.path.join(args.out, '%d.fndig' % index)
    codegen_digest = os.path.join(args.out, '%d.cgdig' % index)
    refs = os.path.join(args.out, '%d.fnref' % index) if args.refs else None
    if 'arguments' in entry:
        # An option and its value stay on one line: clang-cl takes the end
        # of a line of a response file as the end of an option.
        added = ['/Fo"%s"' % obj, '/Z7', '/Gy']
        if not args.no_digest:
            added += ['-mllvm -function-digest-out="%s"' % digest,
                      '-mllvm -function-digest-codegen-out="%s"'
                      % codegen_digest]
            if refs:
                added += ['-mllvm -function-digest-refs-out="%s"' % refs]
            if args.line_callee:
                added += ['-mllvm -function-digest-line-callee=' +
                          ','.join(args.line_callee)]
        command = rewrite_ue(entry, args.compiler,
                             os.path.join(args.out, '%d.rsp' % index),
                             added + args.extra)
    else:
        command = rewrite(entry['command'], args.compiler, obj, digest,
                          codegen_digest, args.extra, not args.no_digest,
                          refs, args.line_callee)
    start = time.perf_counter()
    result = subprocess.run(command, cwd=entry['directory'],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    seconds = time.perf_counter() - start
    if result.returncode == 0 and args.debug_keys_tool:
        keys = subprocess.run(
            [args.debug_keys_tool, 'function-keys', obj, '-o',
             os.path.join(args.out, '%d.dbgkeys' % index)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if keys.returncode != 0:
            with open(os.path.join(args.out, '%d.keys.log' % index),
                      'wb') as log:
                log.write(keys.stdout)
    if result.returncode != 0:
        with open(os.path.join(args.out, '%d.log' % index), 'wb') as log:
            log.write(command.encode() + b'\n' + result.stdout)
    return index, result.returncode, seconds, entry['file']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compile-commands')
    parser.add_argument('--ue-actions',
                        help='a file written by UnrealBuildTool '
                             '-WriteOutdatedActions=')
    parser.add_argument('--compiler', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--filter', action='append', default=[],
                        help='keep the files whose path contains this')
    parser.add_argument('--limit', type=int, default=0)
    parser.add_argument('--every', type=int, default=1,
                        help='keep one file in this many, for a sample')
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    parser.add_argument('--extra', action='append', default=[],
                        help='an option to add to every command')
    parser.add_argument('--no-digest', action='store_true')
    parser.add_argument('--refs', action='store_true',
                        help='write <n>.fnref, what each global refers to')
    parser.add_argument('--line-callee', action='append', default=[],
                        help='a part of the name of a function that takes a '
                             'line number, such as _wassert')
    parser.add_argument('--debug-keys-tool',
                        help='llvm-cvpack, to write <n>.dbgkeys')
    args = parser.parse_args()

    args.out = os.path.abspath(args.out)
    args.compiler = os.path.abspath(args.compiler)
    os.makedirs(args.out, exist_ok=True)
    if args.ue_actions:
        entries = read_ue_actions(args.ue_actions)
    else:
        with open(args.compile_commands, encoding='utf-8') as f:
            entries = json.load(f)
    selected = []
    for entry in entries:
        path = entry['file'].replace('\\', '/')
        if '/Yc' in entry.get('command', '') or not path.endswith('.cpp'):
            continue
        if args.filter and not any(f in path for f in args.filter):
            continue
        selected.append(entry)
    selected.sort(key=lambda e: e['file'])
    selected = selected[::max(args.every, 1)]
    if args.limit:
        selected = selected[:args.limit]

    jobs = [(i, e, args) for i, e in enumerate(selected)]
    failed = 0
    total = 0.0
    start = time.perf_counter()
    with open(os.path.join(args.out, 'index.tsv'), 'w',
              encoding='utf-8') as index:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for i, code, seconds, path in pool.map(run, jobs):
                index.write('%d\t%d\t%.3f\t%s\n' % (i, code, seconds, path))
                failed += code != 0
                total += seconds
    print('%d translation units, %d failed, %.1f s of compiler time, '
          '%.1f s elapsed' % (len(jobs), failed, total,
                              time.perf_counter() - start))
    return 0


if __name__ == '__main__':
    sys.exit(main())
