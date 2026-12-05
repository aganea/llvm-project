#!/usr/bin/env python3
"""PROTOTYPE. Compile an Unreal Engine target at a sequence of commits.

The Unreal Engine counterpart of run-sequence.py. For each label=commit:
check the commit out in a worktree, let UnrealBuildTool plan the build of the
target with clang and without precompiled headers, which generates the
reflection headers and the unity files and exports every compile action
(-WriteOutdatedActions), run the ISPC actions, whose headers the sources
include, then compile every C++ action with the compiler under test and
export one line per function, as run-sequence.py does.

Nothing is linked. The worktree needs the sources, the third-party headers
and the .NET SDK that GitDependencies downloads, and no library. Its objects
are never built, so every compile action stays out of date and is exported
each time.
"""

import argparse
import concurrent.futures
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def load_run_sequence():
    spec = importlib.util.spec_from_file_location(
        'run_sequence', os.path.join(HERE, 'run-sequence.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run_generators(actions_path, jobs):
    """Run the ISPC actions of an exported build, and the copies that give
    their headers the names that the sources include."""
    with open(actions_path, encoding='utf-8-sig') as f:
        actions = json.load(f)['Actions']
    ispc = [a for a in actions
            if os.path.basename(a['CommandPath']).lower() == 'ispc.exe']

    def run(action):
        for item in action['ProducedItems']:
            os.makedirs(os.path.dirname(item), exist_ok=True)
        result = subprocess.run(
            '"%s" %s' % (action['CommandPath'], action['CommandArguments']),
            cwd=action['WorkingDirectory'], stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)
        return result.returncode

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        failed = sum(1 for code in pool.map(run, ispc) if code != 0)
    copies = 0
    for action in actions:
        match = re.search(r'copy /Y "([^"]+)" "([^"]+)"',
                          action['CommandArguments'])
        if (action['Type'] == 'BuildProject' and match and
                os.path.exists(match.group(1))):
            shutil.copyfile(match.group(1), match.group(2))
            copies += 1
    return len(ispc), failed, copies


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--worktree', required=True)
    parser.add_argument('--target', default='UnrealGame')
    parser.add_argument('--platform', default='Win64')
    parser.add_argument('--configuration', default='Development')
    parser.add_argument('--ubt-arg', action='append', default=[],
                        help='another argument for UnrealBuildTool')
    parser.add_argument('--compiler', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--filter', action='append', default=[])
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    parser.add_argument('--keep-objects', action='store_true')
    parser.add_argument('--refs-for', action='append', default=[],
                        metavar='label')
    parser.add_argument('--line-callee', action='append', default=[])
    parser.add_argument('--debug-keys-tool')
    parser.add_argument('--extra', action='append', default=[],
                        help='an option to add to every compile command')
    parser.add_argument('--suffix', default='',
                        help='added to each label in the names of the '
                             'results, to keep another configuration apart')
    parser.add_argument('commits', nargs='+', metavar='label=commit')
    args = parser.parse_args()

    sequence = load_run_sequence()
    log = sequence.log
    args.out = os.path.abspath(args.out)
    os.makedirs(args.out, exist_ok=True)
    # The hooks of an Unreal Engine checkout download its dependencies.
    git = ['git', '-C', args.worktree, '-c',
           'core.hooksPath=' + os.path.join(args.out, 'no-hooks')]
    for item in args.commits:
        commit_label, _, commit = item.partition('=')
        label = commit_label + args.suffix
        if os.path.exists(os.path.join(args.out, label + '.tsv')):
            log('%s: already done' % label)
            continue
        log('%s: checking out %s' % (label, commit))
        code, out = sequence.run(git + ['checkout', '--quiet', '--detach',
                                        '--force', commit])
        if code != 0:
            log('checkout failed:\n' + out[-2000:])
            return 1

        actions = os.path.join(args.out, label + '.actions.json')
        if os.path.exists(actions):
            os.remove(actions)
        ubt = ('Engine\\Build\\BatchFiles\\RunUBT.bat %s %s %s -Compiler=Clang '
               '-NoPCH -NoUBA "-WriteOutdatedActions=%s" %s' % (
                   args.target, args.platform, args.configuration, actions,
                   ' '.join(args.ubt_arg)))
        code, out = sequence.run('cmd /c ' + ubt, cwd=args.worktree)
        with open(os.path.join(args.out, label + '.ubt.log'), 'w',
                  encoding='utf-8') as f:
            f.write(out)
        if code != 0 or not os.path.exists(actions):
            log('UnrealBuildTool failed:\n' + out[-3000:])
            return 1
        count, failed, copies = run_generators(actions, min(args.jobs, 8))
        log('%s: %d ISPC actions, %d failed, %d headers copied' % (
            label, count, failed, copies))

        code = sequence.compile_and_audit(
            args, label, args.extra, commit_label in args.refs_for,
            ['--ue-actions', actions])
        if code != 0:
            return code
    return 0


if __name__ == '__main__':
    sys.exit(main())
