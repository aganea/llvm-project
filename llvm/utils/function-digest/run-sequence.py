#!/usr/bin/env python3
"""PROTOTYPE. Compile the same files at a sequence of commits.

For each label=commit: check the commit out in a worktree of its own, build
the headers that its build generates, compile the selected files with the
compiler under test (run-corpus.py), and keep one line per generated function
(audit.py --export): <label>.tsv with the digests computed before
optimization, <label>.codegen.tsv with those computed before code generation.
compare-builds.py then tells how many functions of one
build were already in another.

The worktree has a build folder, configured once by hand, whose
compile_commands.json gives the commands. Only its generated headers are
built: the objects come from the compiler under test.

With --ndebug, each commit is compiled a second time with NDEBUG defined, to
<label>.ndebug.tsv and <label>.ndebug.codegen.tsv.
"""

import argparse
import glob
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
GENERATED = ('.inc', '.h', '.def', '.gen')


def log(message):
    print('[%s] %s' % (time.strftime('%H:%M:%S'), message), flush=True)


def run(command, **kwargs):
    result = subprocess.run(command, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, **kwargs)
    return result.returncode, result.stdout.decode('utf-8', 'replace')


def build_generated_headers(build):
    """Build every header that a custom command of the build generates."""
    # Run CMake again first if the checkout changed its files: the targets
    # listed below must be those of this commit.
    code, out = run(['ninja', '-C', build, 'build.ninja'])
    if code != 0:
        return code, out[-3000:]
    code, out = run(['ninja', '-C', build, '-t', 'targets', 'all'])
    if code != 0:
        return code, out
    targets = []
    for line in out.splitlines():
        output, _, rule = line.rpartition(': ')
        if rule.strip() == 'CUSTOM_COMMAND' and output.endswith(GENERATED):
            targets.append(output)
    log('%d generated headers' % len(targets))
    for start in range(0, len(targets), 80):
        code, out = run(['ninja', '-C', build] + targets[start:start + 80])
        if code != 0:
            return code, out[-3000:]
    return 0, ''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--worktree', required=True)
    parser.add_argument('--build', required=True)
    parser.add_argument('--compiler', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--filter', action='append', default=[])
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    parser.add_argument('--keep-objects', action='store_true')
    parser.add_argument('--ndebug', action='store_true',
                        help='also compile each commit with NDEBUG defined')
    parser.add_argument('--refs-for', action='append', default=[],
                        metavar='label',
                        help='keep <n>.fnref, what each global refers to, '
                             'for this commit')
    parser.add_argument('--line-callee', action='append', default=[])
    parser.add_argument('--debug-keys-tool')
    parser.add_argument('commits', nargs='+', metavar='label=commit')
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    variants = [('', [])]
    if args.ndebug:
        variants.append(('.ndebug', ['/DNDEBUG']))
    for item in args.commits:
        commit_label, _, commit = item.partition('=')
        todo = [(commit_label + suffix, extra) for suffix, extra in variants
                if not os.path.exists(os.path.join(
                    args.out, commit_label + suffix + '.tsv'))]
        if not todo:
            log('%s: already done' % commit_label)
            continue
        label = commit_label
        log('%s: checking out %s' % (label, commit))
        code, out = run(['git', '-C', args.worktree, 'checkout', '--detach',
                         '--force', commit])
        if code != 0:
            log('checkout failed:\n' + out)
            return 1
        code, out = build_generated_headers(args.build)
        if code != 0:
            log('generated headers failed:\n' + out)
            return 1
        source = ['--compile-commands',
                  os.path.join(args.build, 'compile_commands.json')]
        for label, extra in todo:
            code = compile_and_audit(args, label, extra,
                                     commit_label in args.refs_for, source)
            if code != 0:
                return code
    return 0


def compile_and_audit(args, label, extra, refs, source):
    """Compile the files to the directory of a label, and export one line
    per function. The commands come from source, options of run-corpus.py."""
    directory = os.path.join(args.out, label)
    command = [sys.executable, os.path.join(HERE, 'run-corpus.py')] + source
    command += ['--compiler', args.compiler, '--out', directory,
                '--jobs', str(args.jobs)]
    for value in args.filter:
        command += ['--filter', value]
    for value in extra:
        command += ['--extra=' + value]
    for value in args.line_callee:
        command += ['--line-callee', value]
    if refs:
        command += ['--refs']
    if args.debug_keys_tool:
        command += ['--debug-keys-tool', args.debug_keys_tool]
    code, out = run(command)
    log('%s: %s' % (label, out.strip()))
    if code != 0:
        return 1
    # The file that marks the label as done is written last.
    for suffix, option in (('.codegen', ['--codegen']), ('', [])):
        code, out = run([sys.executable, os.path.join(HERE, 'audit.py'),
                         directory, '--top', '3', '--export',
                         os.path.join(args.out, label + suffix + '.tsv')]
                        + option)
        with open(os.path.join(args.out, label + suffix + '.audit.txt'),
                  'w', encoding='utf-8') as f:
            f.write(out)
        if code != 0:
            log('audit failed:\n' + out[-2000:])
            return 1
    if not args.keep_objects:
        for pattern in ('*.obj', '*.fndig', '*.cgdig', '*.dbgkeys', '*.rsp'):
            for path in glob.glob(os.path.join(directory, pattern)):
                os.remove(path)
    log('%s: done' % label)
    return 0


if __name__ == '__main__':
    sys.exit(main())
