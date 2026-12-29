#!/usr/bin/env python3
"""The C that number kinds give to parameters, results and loops over lists (#422)."""
import os
from pathlib import Path
import re
import subprocess
import sys

FIXTURE = 't1083_number_prototypes.eigs'
# Every call passes the same kinds, and the body works without a box.
UNBOXED = {
    'fib': ('int64_t', ['int64_t']),
    'ffib': ('double', ['double']),
    'scan': ('int64_t', ['Value*', 'int64_t', 'double']),
    'total': ('int64_t', ['int64_t']),
}
# Something else can come in, or go out.
BOXED = {
    'both': ('Value*', ['Value*']),
    'any': ('Value*', ['Value*']),
    'maybe': ('Value*', ['int64_t']),
    'late': ('Value*', ['Value*', 'int64_t']),
}
# Where the numbers of a loop over a list are. Long lists on the C stack would end
# a deep recursion early (#466).
LISTS = {
    'literals': 'static const int64_t _v_item[5]',
    'few': '{ int64_t _v_item[3];',
    'many': 'make_list(33)',
}
BOX = r'\b(make_int|make_float|make_num|aot_get|aot_lv_get|aot_add|aot_sub|aot_lt)\b'

def check(rc, stdout, stderr):
    if rc or stderr:
        raise ValueError(f'transpile rc={rc}, stderr={len(stderr)}')
    code = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', ' ', stdout.decode(), flags=re.S)
    found = {}
    for result, name, params in re.findall(r'^static (\S+) \(eig_(\w+)\)\(([^)]*)\);', code, flags=re.M):
        found[name] = (result, [p.rsplit(' ', 1)[0].strip() for p in params.split(',')])
    for name, want in {**UNBOXED, **BOXED}.items():
        if found.get(name) != want:
            raise ValueError(f'{name}: expected {want}, got {found.get(name)}')
    for name in UNBOXED:
        body = re.search(r'^static \S+ \(eig_' + name + r'\)\([^)]*\) \{\n(.*?)^\}', code, flags=re.M | re.S)
        if not body:
            raise ValueError(f'{name}: no body')
        boxes = re.findall(BOX, body.group(1))
        if boxes:
            raise ValueError(f'{name}: the body calls {sorted(set(boxes))}')

    for name, want in LISTS.items():
        body = re.search(r'^static \S+ \(eig_' + name + r'\)\([^)]*\) \{\n(.*?)^\}', code, flags=re.M | re.S)
        if not body:
            raise ValueError(f'{name}: no body')
        if want not in body.group(1).replace('_v_eig_', '_v_'):
            raise ValueError(f'{name}: no {want}')

def sample():
    out = []
    for name, (result, params) in {**UNBOXED, **BOXED}.items():
        head = f'static {result} (eig_{name})(' + ', '.join(f'{p} eig_p{i}' for i, p in enumerate(params)) + ')'
        out.append(head + ';\n' + head + ' {\n    return 0;\n}\n')
    for name, text in LISTS.items():
        out.append(f'static int64_t (eig_{name})(int64_t eig_k) {{\n    {text}\n}}\n')
    return ''.join(out)

def selftest():
    good, cases = sample(), 1
    check(0, good.encode(), b'')
    faults = [(9, good, b''), (0, good, b'message'), (0, '', b'')]
    for name, (result, params) in {**UNBOXED, **BOXED}.items():
        other = 'Value*' if result != 'Value*' else 'double'
        faults.append((0, good.replace(f'static {result} (eig_{name})', f'static {other} (eig_{name})'), b''))
        first = 'Value*' if params[0] != 'Value*' else 'int64_t'
        faults.append((0, good.replace(f'(eig_{name})({params[0]} ', f'(eig_{name})({first} '), b''))
    for name, text in LISTS.items():
        faults.append((0, good.replace(text, '{ int64_t _v_item[33];'), b''))
        faults.append((0, good.replace(f'static int64_t (eig_{name})', f'static int64_t (eig_other_{name})'), b''))
    for name in UNBOXED:
        i = good.index('{\n', good.index(f'(eig_{name})')) + 2
        faults.append((0, good[:i] + '    make_int(1);\n' + good[i:], b''))
        faults.append((0, good[:i - 2] + ';\n' + good[i:], b''))
    for rc, code, message in faults:
        try:
            check(rc, code.encode(), message)
        except ValueError:
            cases += 1
        else:
            raise AssertionError('accepted planted emission fault')
    print(f'PASS: number kind emission selftests cases={cases}')

def main():
    if sys.argv[1:] == ['--selftest']:
        selftest()
        return
    if sys.argv[1:]:
        raise ValueError('usage: number_kind_emission.py [--selftest]')
    aot = Path(__file__).resolve().parents[1]
    rt = (aot / os.environ.get('EIGS_DIR', '../../EigenScript')).resolve()
    eig = os.environ.get('EIGS', str(rt / 'src/eigenscript'))
    if '/' in eig:
        eig = str((aot / eig).resolve())
    result = subprocess.run([eig, str(aot / 'compile.eigs'), str(aot / 'test' / FIXTURE), str(rt)], cwd=aot.parent, capture_output=True, timeout=60)
    check(result.returncode, result.stdout, result.stderr)
    print(f'PASS: number kind emission functions={len(UNBOXED) + len(BOXED) + len(LISTS)}')

if __name__ == '__main__':
    try:
        main()
    except (Exception, KeyboardInterrupt) as exc:
        print(f'FAIL: number kind emission: {exc}', file=sys.stderr)
        sys.exit(1)
