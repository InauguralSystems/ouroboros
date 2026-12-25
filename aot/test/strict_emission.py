#!/usr/bin/env python3
"""Check the operations emitted at the marked EigenScript source statements."""
import re
import sys
from pathlib import Path

# Numeric and indexed reads can go through the shared VM operators, or through
# the checks on C doubles when the kinds are known (num_guard is the one for +
# and -). Tensor operations can also be lowered directly; sqrt and dot use
# named dispatch.
HELPERS = {"aot_add", "aot_sub", "aot_mul", "aot_div", "aot_index_get",
           "num_guard", "aot_mul_uf", "aot_ddiv_uf", "aot_buf_get_i_at",
           "aot_tensor_add", "aot_tensor_matmul", "aot_vprobe", "aot_vstore"}
BUILTINS = {"sqrt", "dot"}
TOKEN = re.compile(r'''/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\w+|[^\s]''', re.S)


def operations(tokens):
    found = set()
    targets = {}
    for i, token in enumerate(tokens):
        if tokens[i + 1:i + 2] != ["("]:
            continue
        if token in HELPERS:
            found.add(token)
        elif token == "aot_call_resolve" and i >= 2 and tokens[i - 1] == "=":
            if tokens[i + 2:i + 4] == ["__eigs_g", ","]:
                targets[tokens[i - 2]] = tokens[i + 4]
        elif token == "aot_call_dispatch" and tokens[i + 3:i + 4] == [","]:
            name = targets.get(tokens[i + 2])
            found.update(b for b in BUILTINS if name == '"' + b + '"')
    return found


def check(path, source, code):
    wanted = {}
    for line, statement in enumerate(source.splitlines(), 1):
        _, marker, names = statement.partition("# strict-site:")
        if marker:
            wanted[line] = set(names.split())
            if not wanted[line] or wanted[line] - HELPERS - BUILTINS:
                raise ValueError(f"{path}:{line}: invalid strict-site declaration")
    if not wanted:
        raise ValueError(f"{path}: missing strict-site declaration")

    tokens = [t for t in TOKEN.findall(code) if not t.startswith(("/*", "//"))]
    sites = []
    file = None
    for i, token in enumerate(tokens):
        if token == "aot_set_location":
            stamp = tokens[i:i + 6]
            if len(stamp) == 6 and stamp[1:6:2] == ["(", ",", ")"] and stamp[4].isdigit():
                file = Path(stamp[2].strip('"')).resolve()
                sites.append((i, file, int(stamp[4])))
        elif token == "g_trace_current_line" and tokens[i + 1:i + 4] == ["=", "__aot_ln", "="]:
            # Packed loops keep the file from the enclosing source location.
            if tokens[i + 5:i + 6] == [";"] and tokens[i + 4].isdigit():
                sites.append((i, file, int(tokens[i + 4])))
    seen = {}
    expected_file = path.resolve()
    ends = [site[0] for site in sites[1:]] + [len(tokens)]
    for (begin, file, line), end in zip(sites, ends):
        if file == expected_file and line in wanted:
            seen.setdefault(line, set()).update(operations(tokens[begin + 6:end]))
    for line, required in wanted.items():
        missing = required - seen.get(line, set())
        if missing:
            raise ValueError(f"{path}:{line}: missing emitted {' '.join(sorted(missing))}")


def selftest():
    path = Path("strict.eigs")
    source = "d is x / y  # strict-site: aot_div\nreturn sqrt of d  # strict-site: sqrt"
    scalar = 'aot_set_location("strict.eigs", 1); aot_div(x, y);'
    sqrt = ('aot_set_location("strict.eigs", 2); '
            'fn = aot_call_resolve(__eigs_g, "sqrt", &cache); aot_call_dispatch(fn, arg);')
    check(path, source, scalar + sqrt)
    packed = 'aot_set_location("strict.eigs", 1); g_trace_current_line = __aot_ln = 2; aot_vstore(p, aot_vprobe(v));'
    packed_source = "\nx[i] is z[i] * y[i]  # strict-site: aot_vprobe aot_vstore"
    check(path, packed_source, packed)
    for plant in (packed.replace("aot_vprobe(v)", "v"), packed.replace("__aot_ln = 2", "__aot_ln = 3")):
        try:
            check(path, packed_source, plant)
        except ValueError:
            continue
        raise AssertionError("accepted a scalarized or misplaced packed probe")
    for plant in (scalar.replace("aot_div(x, y)", 'aot_str("aot_div(x, y)")') + sqrt,
                  scalar.replace("aot_div(x, y)", "/* aot_div(x, y) */ print(x)") + sqrt,
                  scalar.replace("strict.eigs", "setup.eigs") + sqrt,
                  scalar.replace(", 1)", ", 2)") + sqrt,
                  scalar + sqrt.replace('"sqrt"', '"print"'),
                  scalar + sqrt.replace("dispatch(fn,", "dispatch(other,")):
        try:
            check(path, source, plant)
        except ValueError:
            continue
        raise AssertionError("accepted a planted strict-site regression")


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]:
        selftest()
    else:
        path = Path(sys.argv[1])
        try:
            check(path, path.read_text(), sys.stdin.read())
        except ValueError as exc:
            sys.exit(str(exc))
