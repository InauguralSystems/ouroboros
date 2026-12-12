"""Regression tests for build.sh's compiler argv boundary using fake tools."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


BUILD = Path(__file__).resolve().parents[1] / "build.sh"


class Tests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="aot-build-argv-")
        self.root = Path(self.temp.name)
        self.aot = self.root / "aot"
        self.aot.mkdir()
        shutil.copyfile(BUILD, self.aot / "build.sh")
        (self.aot / "compile.eigs").write_text("synthetic compiler\n")

        self.runtime = self.root / "runtime with spaces"
        source = self.runtime / "src"
        source.mkdir(parents=True)
        (source / "runtime.c").write_text("/* synthetic runtime */\n")
        (source / "runtime.h").write_text("/* synthetic runtime */\n")

        self.tools = self.root / "fake tools"
        self.tools.mkdir()
        sources = " ".join(f"src/unit{i:02d}.c" for i in range(25))
        cli_only = " ".join(f"src/unit{i:02d}.c" for i in range(20, 25))
        self.write_tool(
            "make",
            "#!/usr/bin/env python3\n"
            f"print({('SOURCES := ' + sources)!r})\n"
            f"print({('CLI_ONLY := ' + cli_only)!r})\n",
        )
        self.write_tool(
            "gcc",
            """#!/usr/bin/env python3
import json
import os
from pathlib import Path
import sys
args = sys.argv[1:]
with Path(os.environ["ARGV_LOG"]).open("a") as stream:
    stream.write(json.dumps(args) + "\\n")
output = Path(args[args.index("-o") + 1])
output.write_text("synthetic compiler output\\n")
""",
        )
        self.write_tool(
            "ar",
            """#!/usr/bin/env python3
from pathlib import Path
import sys
Path(sys.argv[2]).write_text("synthetic archive\\n")
""",
        )
        self.transpiler = self.tools / "eigenscript"
        self.write_tool(
            "eigenscript",
            "#!/usr/bin/env python3\nprint('int main(void) { return 0; }')\n",
        )
        self.log = self.root / "gcc-argv.jsonl"
        self.env = os.environ.copy()
        self.env.update(
            EIGS_DIR=str(self.runtime),
            EIGS=str(self.transpiler),
            PATH=str(self.tools) + os.pathsep + self.env["PATH"],
            ARGV_LOG=str(self.log),
        )
        self.env.pop("AOT_SAN", None)
        self.env.pop("AOT_TRANSPILE_CWD", None)

    def tearDown(self):
        self.temp.cleanup()

    def write_tool(self, name, source):
        path = self.tools / name
        path.write_text(source)
        path.chmod(0o755)

    def run_build(self, program, output, arch):
        return subprocess.run(
            ["bash", str(self.aot / "build.sh"), str(program), str(output)],
            cwd=self.root,
            env={**self.env, "AOT_ARCH": arch},
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=10,
        )

    def test_paths_remain_single_arguments(self):
        project = self.root / "project with spaces'$(touch source-pwned)'"
        project.mkdir()
        program = project / "program.eigs"
        program.write_text("print of 1\n")
        output = self.aot / "binary with spaces $(touch output-pwned)"

        result = self.run_build(program, output, "-msse2 -mno-avx")

        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertTrue(output.is_file())
        self.assertFalse((self.aot / "source-pwned").exists())
        self.assertFalse((self.aot / "output-pwned").exists())
        calls = [json.loads(line) for line in self.log.read_text().splitlines()]
        final = calls[-1]
        self.assertNotIn("-c", final)
        self.assertIn("-msse2", final)
        self.assertIn("-mno-avx", final)
        # Each path is one C literal with a three-digit octal escape per byte.
        for name, path in (("AOT_SCRIPT_DIR", project), ("AOT_EXE_DIR", self.runtime / "src")):
            prefix = f"-D{name}="
            encoded = "".join(f"\\{byte:03o}" for byte in os.fsencode(path.resolve()))
            self.assertEqual([arg for arg in final if arg.startswith(prefix)], [f'{prefix}"{encoded}"'])
        self.assertIn("-DEIGENSCRIPT_VERSION=\"aot\"", final)
        self.assertIn("-I" + str(self.runtime / "src"), final)
        self.assertEqual(final[final.index("-o") + 1], str(output))

    def test_non_machine_architecture_flag_is_rejected(self):
        program = self.root / "program.eigs"
        program.write_text("print of 1\n")
        output = self.root / "program"

        result = self.run_build(program, output, "-march=native;touch arch-pwned")

        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("unsupported AOT_ARCH option", result.stdout)
        self.assertFalse(self.log.exists())
        self.assertFalse((self.aot / "arch-pwned").exists())
        self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
