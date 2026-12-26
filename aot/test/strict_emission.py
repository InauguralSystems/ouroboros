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
           "aot_tensor_add", "aot_tensor_matmul"}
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


def statements(tokens):
    """Yield (position, file, line) of each statement. It notes its line only,
    the file is that of the innermost frame: a function's, a loaded file's or
    a module's."""
    files = {}
    frames = []  # (file, depth of the block that it ends with, or None)
    depth = 0
    for i, token in enumerate(tokens):
        if token == "{":
            depth += 1
        elif token == "}":
            depth -= 1
            while frames and frames[-1][1] is not None and frames[-1][1] > depth:
                frames.pop()
        elif token == "AOT_SOURCE" and tokens[i - 1:i] == ["="]:
            files[tokens[i - 2]] = tokens[i + 2]
        elif token in ("aot_frame_enter", "aot_enter_scope", "aot_file_enter", "aot_boot"):
            name = next(t for t in tokens[i:] if t.startswith("__file_"))
            # `load_file` is spliced in without a block of its own.
            loaded = token == "aot_file_enter" and tokens[i - 1] in (";", "}")
            frames.append((files[name], None if loaded else depth))
        elif token == "aot_file_leave" and tokens[i + 1:i + 3] == ["(", "NULL"]:
            frames.pop()
        elif token == "aot_set_line" and frames:
            stamp = tokens[i:i + 4]
            if len(stamp) == 4 and stamp[1] == "(" and stamp[2].isdigit() and stamp[3] == ")":
                yield i, Path(frames[-1][0].strip('"')).resolve(), int(stamp[2])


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
    sites = list(statements(tokens))
    seen = {}
    expected_file = path.resolve()
    ends = [site[0] for site in sites[1:]] + [len(tokens)]
    for (begin, file, line), end in zip(sites, ends):
        if file == expected_file and line in wanted:
            seen.setdefault(line, set()).update(operations(tokens[begin + 4:end]))
    for line, required in wanted.items():
        missing = required - seen.get(line, set())
        if missing:
            raise ValueError(f"{path}:{line}: missing emitted {' '.join(sorted(missing))}")


def selftest():
    path = Path("strict.eigs")
    source = "d is x / y  # strict-site: aot_div\nreturn sqrt of d  # strict-site: sqrt"
    files = ('EigsSrcBuf __file_1 = AOT_SOURCE("strict.eigs", NULL); '
             'EigsSrcBuf __file_2 = AOT_SOURCE("setup.eigs", NULL); ')
    begin = 'int f(void) { int frame = (aot_frame_enter("f", &__file_1), 0); '
    scalar = 'aot_set_line(1); aot_div(x, y);'
    sqrt = ('aot_set_line(2); '
            'fn = aot_call_resolve(__eigs_g, "sqrt", &cache); aot_call_dispatch(fn, arg);')
    module = '{ int m = (aot_file_enter(&__file_2, e), 0); aot_set_line(9); } '
    loaded = 'aot_file_enter(&__file_2, NULL); aot_set_line(9); aot_file_leave(NULL); '
    check(path, source, files + begin + scalar + sqrt + '}')
    check(path, source, files + begin + module + scalar + loaded + sqrt + '}')
    for plant in (begin + scalar.replace("aot_div(x, y)", 'aot_str("aot_div(x, y)")') + sqrt,
                  begin + scalar.replace("aot_div(x, y)", "/* aot_div(x, y) */ print(x)") + sqrt,
                  begin.replace("__file_1", "__file_2") + scalar + sqrt,
                  begin + module.replace("aot_set_line(9);", scalar) + sqrt,
                  begin + loaded.replace("aot_set_line(9);", scalar) + sqrt,
                  begin + scalar.replace("(1)", "(2)") + sqrt,
                  begin + scalar + sqrt.replace('"sqrt"', '"print"'),
                  begin + scalar + sqrt.replace("dispatch(fn,", "dispatch(other,")):
        try:
            check(path, source, files + plant + '}')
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
