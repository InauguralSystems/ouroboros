"""Compare one self-hosted or native program with the pinned bytecode VM.

Only a success token crosses the shell boundary. Command substitution
discards embedded NULs and trailing newlines (#515).
"""
import json
import math
import os
import re
import signal
import subprocess
import sys


class Mismatch(Exception):
    pass


def run(command, seconds, env, diagnostics, *, split=False):
    # A program can deliberately exit with any byte, including 124.
    # Time the process directly and stop its group on expiry.
    limit = float(seconds)
    if not math.isfinite(limit) or limit <= 0:
        raise Mismatch(f"invalid timeout: {seconds!r}")
    errors = subprocess.STDOUT if diagnostics else subprocess.DEVNULL
    with subprocess.Popen(command, env=env, start_new_session=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE if split else errors) as proc:
        try:
            out, err = proc.communicate(timeout=limit)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.communicate()
            raise Mismatch(f"{command!r} timed out after {seconds}s")
    rc = proc.returncode
    if rc < 0:
        raise Mismatch(f"{command!r} died on signal {-rc}")
    if split:
        return rc, out, err
    return rc, out


NUMBER = re.compile(rb"-?\d+\.?\d*(?:[eE][-+]?\d+)?")


def close_numbers(vm, native):
    # Only dot reductions may reassociate. Compare all other bytes,
    # including the gaps between numbers (#104).
    if NUMBER.split(vm) != NUMBER.split(native):
        return False
    for a, b in zip(NUMBER.findall(vm), NUMBER.findall(native)):
        x, y = float(a), float(b)
        if not math.isfinite(x) or not math.isfinite(y):
            return False
        if abs(x - y) > 1e-9 * max(1.0, abs(x)):
            return False
    return True


# The VM prints a source line and caret before the stack (#268), even
# when the message is a thrown value like "5". Match the two lines
# emitted by eigs_print_caret_src, never the message or a frame.
EXCERPT = re.compile(rb"(?m)^  [ ]*(\d+) \| [^\n]*\n       \| [ \t\r\v\f]*\^\n"
                     rb"(?=  at [^\n]+ \([^\n]+:\1\)\n)")


def omit_vm_excerpts(ref, got, reports):
    # A worker can report a native error and an interpreted eval error
    # in the same run (t967). Keep shared excerpts byte for byte. Even
    # an entire apparent stack frame can be part of a thrown string.
    # Require the pinned VM's full message, source line and first frame
    # around each omission, in the order reported by --json.
    pending = [r for r in reports if r.get("column") and r.get("frames")]
    chunks = []
    start = skipped = 0
    for match in EXCERPT.finditer(ref):
        if not pending:
            break
        record = pending[0]
        top = record["frames"][0]
        frame = "  at {function} ({file}:{line})\n".format(**top).encode()
        if (int(match[1]) != record["line"] or
                not ref.endswith(record["message"].encode() + b"\n", 0, match.start()) or
                not ref.startswith(frame, match.end())):
            continue
        pending.pop(0)
        if got.startswith(match[0], match.start() - skipped):
            continue
        chunks.append(ref[start:match.start()])
        skipped += match.end() - match.start()
        start = match.end()
    return b"".join(chunks) + ref[start:]


def compare(name, native, reference, actual, reports=()):
    ref_rc, ref = reference
    got_rc, got = actual
    raises = name.endswith("_err.eigs") or (native and name.endswith("_die.eigs"))
    if raises:
        # #101: two silent exits cannot prove an expected error. Native
        # errors must also have exactly the VM's death code (#103).
        if not ref_rc or not got_rc or (native and got_rc != ref_rc):
            raise Mismatch(f"expected an error, VM rc={ref_rc}, candidate rc={got_rc}")
    elif ref_rc or got_rc or not ref.rstrip(b"\n"):
        raise Mismatch(f"expected a clean nonempty run, VM rc={ref_rc} "
                       f"({len(ref)} bytes), candidate rc={got_rc}")
    if ref == got:
        return
    if native and name.endswith("_tol.eigs") and close_numbers(ref, got):
        return
    if native and name.endswith("_err.eigs") and name not in (
            "t902_wrap_err.eigs", "t903_rethrow_err.eigs"):
        # Preserved errors above carry their own frames and source lines.
        ref = omit_vm_excerpts(ref, got, reports)
        if ref == got:
            return
    pos = next((i for i, (a, b) in enumerate(zip(ref, got)) if a != b),
               min(len(ref), len(got)))
    raise Mismatch(f"output differs at byte {pos}, VM ({len(ref)} bytes) "
                   f"{ref[pos:pos+64]!r}, candidate ({len(got)} bytes) {got[pos:pos+64]!r}")


def check(vm, source, binary=None):
    name = os.path.basename(source)
    native = binary is not None
    candidate = [binary] if native else [vm, "ouroboros.eigs", source]
    seconds = (os.environ.get("AOT_TEST_TIMEOUT") or "300") if native else "120"
    # Self-host parity compares stdout. Native _die fixtures have their
    # own fatal diagnostic, so compare pre-error stdout and exit codes.
    diagnostics = native and not name.endswith("_die.eigs")

    def pair(env):
        if not diagnostics:
            ref = run([vm, source], seconds, env, False)
            got = run(candidate, seconds, env, False)
            compare(name, native, ref, got)
            return ref[1]

        # A program can print a complete lookalike excerpt. Compare
        # stdout literally and allow the VM-only excerpt on stderr.
        rr, out, err = run([vm, source], seconds, env, True, split=True)
        gr, actual, report = run(candidate, seconds, env, True, split=True)
        reports = []
        if name.endswith("_err.eigs"):
            if out != actual:
                raise Mismatch(f"stdout differs: VM {out[:64]!r}, candidate {actual[:64]!r}")
            if err != report and EXCERPT.search(err):
                rc, _, raw = run([vm, "--json", source], seconds, env, True, split=True)
                if rc != rr:
                    raise Mismatch("VM exit status changed under --json")
                reports = [json.loads(line) for line in raw.splitlines()]
            compare(name, True, (rr, err), (gr, report), reports)
        else:
            compare(name, True, (rr, out), (gr, actual))
            if err != report:
                raise Mismatch(f"stderr differs: VM {err[:64]!r}, candidate {report[:64]!r}")
        if out and err:
            # Retain the merged-stream order check when both have data.
            ref = run([vm, source], seconds, env, True)
            got = run(candidate, seconds, env, True)
            if ref[0] != rr or got[0] != gr:
                raise Mismatch("exit status changed on combined output run")
            compare(name, True, ref, got, reports)
        return out

    pair(os.environ)
    if native and name.endswith("_strict.eigs"):
        # #1361: the SAME binary must match both settings, and the
        # fixture must actually distinguish them on the VM.
        env = dict(os.environ, EIGS_STRICT="1")
        strict = pair(env)
        del env["EIGS_STRICT"]
        if strict == pair(env):
            raise Mismatch("VM output identical with EIGS_STRICT=1 and unset")


if __name__ == "__main__":
    try:
        check(*sys.argv[1:])
    except (Mismatch, OSError, ValueError) as exc:
        sys.exit(str(exc))
    print("MATCH")
