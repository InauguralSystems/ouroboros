#!/usr/bin/env python3
"""What calls and loops over numbers cost, in instructions (#422).

A program in test/cost/ names the files /call-cost/begin and /call-cost/end
around its work. cost/count_steps.c runs it compiled and counts every
instruction between the two, so this needs neither perf nor valgrind. The
counts are compared with ../call_budget.txt, in both directions. Programs
called *_strict run with EIGS_STRICT=1.

Exit status: 0 all in the budget, 1 not, 2 nothing was measured.
"""
import contextlib
import io
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

AOT = Path(__file__).resolve().parents[1]
COST = AOT / 'test' / 'cost'
BUDGET = AOT / 'call_budget.txt'


class NotMeasured(Exception):
    pass


def read_budget(text, lanes):
    """{name: (instructions, tolerance)}; `lanes` is 4 or 2 (see lanes_of)."""
    rows = {}
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith('#'):
            continue
        parts = line.split(None, 3)
        if len(parts) < 4:
            raise NotMeasured(f'budget line {number}: a row is NAME INSTRUCTIONS TOLERANCE% BASIS')
        name, counts, tolerance = parts[0], [int(part) for part in parts[1].split('/')], int(parts[2])
        declared = counts[0 if lanes == 4 else -1]
        if name in rows or len(counts) > 2 or min(counts) <= 0 or not 0 < tolerance < 50:
            raise NotMeasured(f'budget line {number}: {name} is there twice or its numbers are out of range')
        rows[name] = (declared, tolerance)
    if not rows:
        raise NotMeasured('the budget has no rows')
    return rows


def compare(rows, counts):
    """Print a line for each row; return how many are out of the budget."""
    if set(rows) != set(counts):
        raise NotMeasured(f'the budget and test/cost/ differ: {sorted(set(rows) ^ set(counts))}')
    bad = 0
    for name, (declared, tolerance) in rows.items():
        off = (counts[name] - declared) * 100 / declared
        out = abs(off) > tolerance
        bad += out
        print(f'{"FAIL" if out else "ok"}: {name} declared {declared} measured {counts[name]} ({off:+.1f}%, allowed {tolerance}%)')
    return bad


def run(command, **more):
    try:
        return subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=300, **more)
    except subprocess.TimeoutExpired:
        raise NotMeasured(f'{Path(command[0]).name} {Path(command[-1]).name} took more than 300 seconds') from None


def lanes_of(env):
    """How many numbers a vector holds in what build.sh compiles (AOT_VW)."""
    macros = run(['gcc', *(env.get('AOT_ARCH') or '-march=native').split(), '-dM', '-E', '-x', 'c', os.devnull])
    if '__SSE2__' not in macros.stdout:
        raise NotMeasured('gcc -dM: ' + (macros.stderr or 'no __SSE2__')[:400])
    return 4 if '__AVX2__' in macros.stdout else 2


def measure(eig, env):
    if (platform.system(), platform.machine()) != ('Linux', 'x86_64'):
        raise NotMeasured('counting instructions needs Linux on x86-64')
    counts = {}
    with tempfile.TemporaryDirectory() as tmp:
        counter = Path(tmp) / 'count_steps'
        built = run(['gcc', '-O2', '-o', counter, COST / 'count_steps.c'])
        if built.returncode:
            raise NotMeasured('count_steps.c: ' + built.stderr[:400])
        for source in sorted(COST.glob('*.eigs')):
            binary = Path(tmp) / source.stem
            built = run(['bash', 'build.sh', source, binary], cwd=AOT, env=env)
            if built.returncode or not binary.is_file():
                raise NotMeasured(f'{source.stem}: build.sh: ' + (built.stdout + built.stderr)[-400:])
            mode = {'env': dict(os.environ, EIGS_STRICT='1')} if source.stem.endswith('_strict') else {}
            here, vm = run([binary], **mode), run([eig, source], **mode)
            if not vm.stdout or (here.stdout, here.returncode) != (vm.stdout, vm.returncode):
                raise NotMeasured(f'{source.stem}: the output is {here.stdout!r}, on the VM {vm.stdout!r}')
            steps = run([counter, binary], **mode)
            if steps.returncode or not steps.stdout.strip().isdigit():
                raise NotMeasured(f'{source.stem}: ' + (steps.stdout + steps.stderr)[:400])
            counts[source.stem] = int(steps.stdout)
    return counts


def selftest():
    text = '# a comment\nfirst 1000 10 because\nsecond 50/90 20 of this\n'
    assert read_budget(text, 2) == {'first': (1000, 10), 'second': (90, 20)}
    rows = read_budget(text, 4)
    assert rows == {'first': (1000, 10), 'second': (50, 20)}
    assert lanes_of({'AOT_ARCH': '-march=x86-64'}) == 2 and lanes_of({'AOT_ARCH': '-march=x86-64-v3'}) == 4
    cases = 4
    for counts, bad in [({'first': 1000, 'second': 50}, 0), ({'first': 1100, 'second': 40}, 0),
                        ({'first': 1101, 'second': 50}, 1), ({'first': 899, 'second': 50}, 1),
                        ({'first': 5000, 'second': 1}, 2)]:
        with contextlib.redirect_stdout(io.StringIO()):      # no FAIL lines in the log
            found = compare(rows, counts)
        assert found == bad, counts
        cases += 1
    for fault in ['', '# only a comment', 'first 1000 10', 'first 1000 10 a\nfirst 1000 10 b',
                  'first 0 10 zero', 'first 1000 0 none', 'first 1000 90 wide', 'first 1000/0 10 zero',
                  'first 1000/2000/3000 10 three']:
        try:
            read_budget(fault, 4)
        except NotMeasured:
            cases += 1
        else:
            raise AssertionError(f'accepted the budget {fault!r}')
    for counts in [{}, {'first': 1000}, {'first': 1000, 'second': 50, 'third': 1}]:
        try:
            compare(rows, counts)
        except NotMeasured:
            cases += 1
        else:
            raise AssertionError(f'accepted the programs {sorted(counts)}')
    print(f'PASS: call cost selftests cases={cases}')


def main():
    if sys.argv[1:] == ['--selftest']:
        selftest()
        return 0
    if sys.argv[1:]:
        raise NotMeasured('usage: call_cost.py [--selftest]')
    env = {key: value for key, value in os.environ.items() if key != 'AOT_SAN'}
    runtime = (AOT / env.get('EIGS_DIR', '../../EigenScript')).resolve()
    env['EIGS_DIR'] = str(runtime)
    eig = env.get('EIGS', str(runtime / 'src/eigenscript'))
    if '/' in eig:
        eig = str((AOT / eig).resolve())
    env['EIGS'] = eig
    rows = read_budget(BUDGET.read_text(), lanes_of(env))
    counts = measure(eig, env)
    bad = compare(rows, counts)
    print(f'{"FAIL" if bad else "PASS"}: call cost programs={len(counts)} out_of_budget={bad}')
    return 1 if bad else 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except NotMeasured as reason:
        print(f'NOT MEASURED: call cost: {reason}', file=sys.stderr)
        sys.exit(2)
