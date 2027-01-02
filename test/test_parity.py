"""Faults through the production byte comparator and its process boundary."""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile
import unittest

import parity


def diagnostic(message, line, name="f", file="t.eigs"):
    return dict(message=message, line=line, column=1,
                frames=[dict(function=name, file=file, line=line)])


class ParityTests(unittest.TestCase):
    def test_binary_output(self):
        # Capture real pipes. Both shells used to accept all three faults
        # after removing NULs and trailing newlines (#515).
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            oracle = root / "fake vm"
            oracle.write_text(
                '#!/bin/sh\nif [ "$1" = ouroboros.eigs ]; then cat candidate; '
                'else cat reference; fi\n')
            native = root / "fake aot"
            native.write_text("#!/bin/sh\ncat candidate\n")
            oracle.chmod(0o700)
            native.chmod(0o700)
            original = b"a\0b\xff\n"
            (root / "reference").write_bytes(original)
            for mode in ("self", "aot"):
                cmd = [sys.executable, "-B", "-S", str(Path(parity.__file__).resolve()),
                       str(oracle), "bytes.eigs"]
                if mode == "aot":
                    cmd.append(str(native))
                for data in (original, b"ab\xff\n", original[:-1], original + b"\n"):
                    with self.subTest(mode=mode, data=data):
                        (root / "candidate").write_bytes(data)
                        run = subprocess.run(cmd, cwd=root, capture_output=True, timeout=10)
                        if data == original:
                            self.assertEqual((run.returncode, run.stdout, run.stderr),
                                             (0, b"MATCH\n", b""))
                        else:
                            self.assertEqual(run.returncode, 1)
                            self.assertIn(b"output differs at byte", run.stderr)
                            self.assertEqual(run.stdout, b"")

    def test_status_and_content(self):
        for native in (False, True):
            for rc, data in [(0, b""), (0, b"\n"), (1, b"error")]:
                with self.assertRaises(parity.Mismatch):
                    parity.compare("x.eigs", native, (rc, data), (rc, data))
            for a, b in ((1, 0), (0, 1), (0, 0)):
                with self.assertRaises(parity.Mismatch):
                    parity.compare("x_err.eigs", native, (a, b""), (b, b""))
            parity.compare("x_err.eigs", native, (1, b""), (1, b""))
        for name in ("x_err.eigs", "x_die.eigs"):
            with self.assertRaises(parity.Mismatch):
                parity.compare(name, True, (1, b""), (2, b""))
            with self.assertRaises(parity.Mismatch):
                parity.compare(name, True, (1, b"before\0"), (1, b"before"))
        with self.assertRaisesRegex(parity.Mismatch, "timed out"):
            parity.run(["sh", "-c", "sleep 30 & wait"], "0.1", os.environ, True)
        with self.assertRaises(parity.Mismatch):
            parity.run(["sh", "-c", "kill -TERM $$"], "5", os.environ, True)
        for code in (124, 137, 200):
            self.assertEqual(parity.run(["sh", "-c", f"exit {code}"], "5", os.environ, True),
                             (code, b""))

    def test_diagnostic_bytes(self):
        prefix = b"  2 | stdout\n    | ^\n\0\nError x:2: failure\n"
        vm = (1, prefix + b"     2 | f()\n       | ^\n  at f (x.eigs:2)\n")
        native = (1, prefix + b"  at f (x.eigs:2)\n")
        reports = [diagnostic("failure", 2, file="x.eigs")]
        parity.compare("x_err.eigs", True, vm, native, reports)
        for changed in (native[1].replace(b"\0", b""), b"Error x:2: failure\n  at f (x.eigs:2)\n",
                        native[1][:-1], native[1].replace(b"failure", b"oops")):
            with self.assertRaises(parity.Mismatch):
                parity.compare("x_err.eigs", True, vm, (1, changed), reports)
        for name in ("t902_wrap_err.eigs", "t903_rethrow_err.eigs"):
            with self.assertRaises(parity.Mismatch):
                parity.compare(name, True, vm, native, reports)

    def test_thrown_value_excerpts(self):
        # A thrown value need not start with "Error". A worker and its
        # join can each print a report. Only stderr gets the exemption.
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            vm, native = root / "vm", root / "aot"
            for exe in (vm, native):
                exe.write_text('#!/bin/sh\nif [ "$1" = --json ]; then cat "$0.json" >&2; '
                               'else cat "$0.out"; cat "$0.err" >&2; fi\nexit 1\n')
                exe.chmod(0o700)
            vm.with_suffix(".json").write_text((json.dumps(diagnostic("5", 8, "throws")) + "\n") * 2)
            excerpt = b"     8 |     throw of x\n       |           ^\n"
            frame = b"  at throws (t.eigs:8)\n"
            out = b"before\0\n" + excerpt + frame
            for exe in (vm, native):
                exe.with_suffix(".out").write_bytes(out)
            vm.with_suffix(".err").write_bytes((b"5\n" + excerpt + frame) * 2)
            error = (b"5\n" + frame) * 2
            native.with_suffix(".err").write_bytes(error)
            parity.check(str(vm), "worker_err.eigs", str(native))
            for stdout, stderr in ((out.replace(excerpt, b""), error),
                                   (out, error.replace(b"5", b"6")),
                                   (out, error.replace(b":8", b":9")),
                                   (out, error[:-1]), (out + error, b"")):
                native.with_suffix(".out").write_bytes(stdout)
                native.with_suffix(".err").write_bytes(stderr)
                with self.assertRaises(parity.Mismatch):
                    parity.check(str(vm), "worker_err.eigs", str(native))

    def test_lookalike_in_thrown_message(self):
        head = b"hello\n     1 | # user data\n       | ^\n  at <module> (t.eigs:1)\n"
        excerpt = b"     8 | throw of message\n       |       ^\n"
        frame = b"  at f (t.eigs:8)\n"
        vm = (1, head + excerpt + frame)
        reports = [diagnostic(head[:-1].decode(), 8)]
        parity.compare("t_err.eigs", True, vm, (1, head + frame), reports)
        with self.assertRaises(parity.Mismatch):
            parity.compare("t_err.eigs", True, vm,
                           (1, b"hello\n  at <module> (t.eigs:1)\n" + frame), reports)

    def test_mixed_worker_reports(self):
        line = b"     8 | throw of x\n       |       ^\n"
        frame = b"  at f (t.eigs:8)\n"
        shared = b"bad\n     1 | [1][2]\n       |    ^\n  at <module> (<eval>:1)\n"
        vm = (1, b"5\n" + line + frame + shared)
        got = b"5\n" + frame + shared
        reports = [diagnostic("5", 8), diagnostic("bad", 1, "<module>", "<eval>")]
        parity.compare("t_err.eigs", True, vm, (1, got), reports)
        with self.assertRaises(parity.Mismatch):
            parity.compare("t_err.eigs", True, vm, (1, got.replace(b"[1]", b"[9]")), reports)

    def test_moving_stdout_to_stderr_is_not_a_match(self):
        with tempfile.TemporaryDirectory() as folder:
            vm, native = Path(folder) / "vm", Path(folder) / "native"
            for exe, redirect in ((vm, ""), (native, " >&2")):
                exe.write_text('#!/bin/sh\nprintf "123%s\\n" "$EIGS_STRICT"' + redirect + '\n')
                exe.chmod(0o700)
            for name in ("x.eigs", "x_tol.eigs", "x_strict.eigs"):
                with self.subTest(name=name), self.assertRaises(parity.Mismatch):
                    parity.check(str(vm), name, str(native))

    def test_tolerance_only_on_numbers(self):
        vm = (0, b"x\0=1.0\n")
        parity.compare("x_tol.eigs", True, vm, (0, b"x\0=1.0000000001\n"))
        for data in (b"x=1.0\n", b"x\0=1.0", b"x\0=1.1\n", b"x\0=1.0 1\n"):
            with self.assertRaises(parity.Mismatch):
                parity.compare("x_tol.eigs", True, vm, (0, data))
        with self.assertRaises(parity.Mismatch):
            parity.compare("x_tol_more.eigs", True, vm, (0, b"x\0=1.0000000001\n"))

    def test_strict_uses_both_settings_and_requires_a_difference(self):
        with tempfile.TemporaryDirectory() as folder:
            vm = Path(folder) / "vm"
            native = Path(folder) / "native"
            for exe in (vm, native):
                exe.write_text('#!/bin/sh\nprintf "%s\\n" "${EIGS_STRICT-unset}"\n')
                exe.chmod(0o700)
            parity.check(str(vm), "x_strict.eigs", str(native))
            # A missing newline in just one mode must fail.
            native.write_text('#!/bin/sh\nif [ "${EIGS_STRICT-}" = 1 ]; then '
                              'printf 1; else echo unset; fi\n')
            with self.assertRaisesRegex(parity.Mismatch, "output differs"):
                parity.check(str(vm), "x_strict.eigs", str(native))
            for exe in (vm, native):
                exe.write_text("#!/bin/sh\necho constant\n")
            with self.assertRaisesRegex(parity.Mismatch, "identical"):
                parity.check(str(vm), "x_strict.eigs", str(native))

    def test_native_fatal_diagnostic_is_the_only_exemption(self):
        with tempfile.TemporaryDirectory() as folder:
            vm = Path(folder) / "vm"
            native = Path(folder) / "native"
            for exe in (vm, native):
                exe.write_text(f"#!/bin/sh\necho start\necho {exe.name} >&2\nexit 1\n")
                exe.chmod(0o700)
            parity.check(str(vm), "x_die.eigs", str(native))
            with self.assertRaises(parity.Mismatch):
                parity.check(str(vm), "x_err.eigs", str(native))
            native.write_text("#!/bin/sh\necho start\necho\nexit 1\n")
            with self.assertRaises(parity.Mismatch):
                parity.check(str(vm), "x_die.eigs", str(native))


if __name__ == "__main__":
    unittest.main()
