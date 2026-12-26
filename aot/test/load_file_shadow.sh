#!/bin/bash
# ouroboros#147: literal load_file resolution is a property of the FILE, not
# of the process working directory. The issue's exact layout, driven from a
# temp dir and run from the SHADOWING cwd on both sides:
#   A/inc.eigs   print of "SCRIPTDIR-COPY"        A/prog.eigs  load_file of "inc.eigs"
#   B/inc.eigs   print of "CWD-COPY"              cd B && eigenscript ../A/prog.eigs
# Before EigenScript#1056 (pin c1684bc) the VM resolved cwd-first and printed
# CWD-COPY while the spliced binary printed SCRIPTDIR-COPY -- both rc 0, a
# silent wrong answer. Since v0.43.0 both print SCRIPTDIR-COPY. The layout
# also shadows the subdir and project-root (eigs.json) steps, so a splicer
# that consulted the cwd at ANY step goes red here.
#
# Eleven assertions, each with a stated failure mode:
#   1. the shadow is LIVE: a control program in B loading "inc.eigs" prints
#      CWD-COPY on the VM (a deleted/renamed shadow makes the diff vacuous);
#   2. the VM, run from B, prints the A copies (the pin's rule -- an oracle
#      that regressed to cwd-first fails here, by name);
#   3. the native binary, run from B, is byte-identical to the VM (rc too);
#   4. (round 2) the STDLIB step reached from a spliced child is not
#      base-independent: C/lib/test.eigs shadows the stdlib's for a load
#      from C, C/sub/child.eigs loads "lib/test.eigs" (from sub/ the chain
#      ends at the stdlib -- no eigs.json above the temp dir), and the
#      native binary, run from C itself (no cwd trick needed), must match
#      the VM. A splicer that left the child's literal as a runtime call
#      loaded C's decoy from the baked main directory instead: VM
#      `child-done|main-done` rc 0 vs AOT `MAIN-DIR-LIB-TEST|undefined
#      variable 'assert_eq'` rc 1 (and both rc 0 without the assert_eq
#      call -- the silent-wrong class). The C/control.eigs check keeps the
#      decoy provably live on the VM;
#   5. `import list` finds the runtime's own lib/list.eigs, although an
#      installed library in $HOME has a list.eigs, which the VM looks for
#      first (eigs_import_resolve). A module that only that library has is
#      found there;
#   6. the same program is called as `<link to a folder>/../prog.eigs`, which
#      is in the parent of that folder. Next to the link is another where.eigs,
#      which `cd` in the shell finds instead (build.sh needs `cd -P`);
#   7. a module of the program with the name of a library's module: the VM warns
#      on stderr, once. The library's folder is left out of the comparison: it is
#      the installed runtime's for the VM and $EIGS_DIR's for a compiled program;
#   8. such a module that is a link to the library's own file hides nothing, so
#      nobody warns. Each side gets a link to the library that it uses;
#   9. only a file that is loaded at run time imports a module that hides the
#      library's. The program imports the library's own and doesn't warn itself;
#  10. a file that isn't there when the program is built. The program runs without
#      it, and once it is there it finds the program's functions and variables,
#      and its questions get the VM's answers. It calls a function that uses one
#      which isn't defined yet;
#  11. such a file that another one loads. It could ask about any variable, but that
#      is no reason to refuse a function with more than 512 of them.
set -uo pipefail
cd "$(dirname "$0")/.."
EIG="${EIGS:-../../EigenScript/src/eigenscript}"
case "$EIG" in */*) EIG_ABS=$(cd "$(dirname "$EIG")" && pwd)/$(basename "$EIG");; *) EIG_ABS=$(command -v "$EIG" || true);; esac
[ -x "$EIG_ABS" ] || { echo "FAIL: load_file_shadow cannot resolve the VM from EIGS='$EIG'"; exit 1; }
T=$(mktemp -d /tmp/aot_lf_shadow.XXXXXX)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/A/sub" "$T/A/lib" "$T/B/sub" "$T/B/lib"
printf 'print of "SCRIPTDIR-COPY"\n' > "$T/A/inc.eigs"
printf 'print of "CWD-COPY"\n'       > "$T/B/inc.eigs"
printf 'print of "SCRIPTDIR-SUB"\nload_file of "lib/root_helper.eigs"\n' > "$T/A/sub/deep.eigs"
printf 'print of "CWD-SUB"\n'       > "$T/B/sub/deep.eigs"
printf 'print of "SCRIPTDIR-LIB"\ndefine helper(n) as:\n    return n + 1\n' > "$T/A/lib/root_helper.eigs"
printf 'print of "CWD-LIB"\ndefine helper(n) as:\n    return n - 1\n'       > "$T/B/lib/root_helper.eigs"
printf '{"name": "lf147", "version": "0.0.0", "deps": {}}\n' > "$T/A/eigs.json"
printf 'load_file of "inc.eigs"\nload_file of "sub/deep.eigs"\nprint of (helper of 20)\n' > "$T/A/prog.eigs"
printf 'load_file of "inc.eigs"\n' > "$T/B/control.eigs"
fail=0
# 1. the shadow is live
ctl=$(cd "$T/B" && timeout 60 "$EIG_ABS" control.eigs 2>&1)
if [ "$ctl" != "CWD-COPY" ]; then
  echo "FAIL: load_file_shadow (the B/inc.eigs shadow is not live on the VM: got '$ctl' -- the diff below would be vacuous)"; fail=1
fi
# 2. the VM from B resolves the A copies (file-relative + project root, no cwd step)
want=$(printf 'SCRIPTDIR-COPY\nSCRIPTDIR-SUB\nSCRIPTDIR-LIB\n21')
ref=$(cd "$T/B" && timeout 60 "$EIG_ABS" ../A/prog.eigs 2>&1); ref_rc=$?
if [ "$ref" != "$want" ] || [ "$ref_rc" -ne 0 ]; then
  echo "FAIL: load_file_shadow (VM from the shadowing cwd did not resolve file-relative: rc=$ref_rc, got '$(printf '%s' "$ref" | tr '\n' '|')')"; fail=1
fi
# 3. the native binary from B is byte-identical. The TRANSPILER runs from B
#    too (AOT_TRANSPILE_CWD, build.sh): a splicer that consulted the cwd at
#    any step would splice the B copies and print CWD-COPY here.
if ! AOT_TRANSPILE_CWD="$T/B" bash build.sh "$T/A/prog.eigs" "$T/prog_bin" >"$T/build.log" 2>&1; then
  echo "FAIL: load_file_shadow (BUILD FAIL)"; tail -3 "$T/build.log"; exit 1
fi
got=$(cd "$T/B" && timeout 60 "$T/prog_bin" 2>&1); got_rc=$?
if [ "$ref" != "$got" ] || [ "$ref_rc" -ne "$got_rc" ]; then
  echo "FAIL: load_file_shadow (VM vs AOT from the shadowing cwd differ: VM rc=$ref_rc '$(printf '%s' "$ref" | tr '\n' '|')' AOT rc=$got_rc '$(printf '%s' "$got" | tr '\n' '|')')"; fail=1
fi
# 4. stdlib step from a spliced child (no eigs.json anywhere above $T/C)
mkdir -p "$T/C/lib" "$T/C/sub"
printf 'print of "MAIN-DIR-LIB-TEST"\n' > "$T/C/lib/test.eigs"
printf 'load_file of "lib/test.eigs"\nassert_eq of [1, 1, "lf147-stdlib"]\nprint of "child-done"\n' > "$T/C/sub/child.eigs"
printf 'load_file of "sub/child.eigs"\nprint of "main-done"\n' > "$T/C/prog.eigs"
printf 'load_file of "lib/test.eigs"\n' > "$T/C/control.eigs"
ctl4=$(cd "$T/C" && timeout 60 "$EIG_ABS" control.eigs 2>&1)
if [ "$ctl4" != "MAIN-DIR-LIB-TEST" ]; then
  echo "FAIL: load_file_shadow (the C/lib/test.eigs stdlib decoy is not live on the VM: got '$ctl4' -- assertion 4 would be vacuous)"; fail=1
fi
want4=$(printf 'child-done\nmain-done')
ref4=$(cd "$T/C" && timeout 60 "$EIG_ABS" prog.eigs 2>&1); ref4_rc=$?
if [ "$ref4" != "$want4" ] || [ "$ref4_rc" -ne 0 ]; then
  echo "FAIL: load_file_shadow (VM did not reach the stdlib from the spliced child's directory: rc=$ref4_rc, got '$(printf '%s' "$ref4" | tr '\n' '|')')"; fail=1
fi
if ! bash build.sh "$T/C/prog.eigs" "$T/prog_c_bin" >"$T/build_c.log" 2>&1; then
  echo "FAIL: load_file_shadow (BUILD FAIL, stdlib-from-child layout)"; tail -3 "$T/build_c.log"; exit 1
fi
got4=$(cd "$T/C" && timeout 60 "$T/prog_c_bin" 2>&1); got4_rc=$?
if [ "$ref4" != "$got4" ] || [ "$ref4_rc" -ne "$got4_rc" ]; then
  echo "FAIL: load_file_shadow (stdlib step from a spliced child: VM rc=$ref4_rc '$(printf '%s' "$ref4" | tr '\n' '|')' AOT rc=$got4_rc '$(printf '%s' "$got4" | tr '\n' '|')' -- the child's literal was resolved from the MAIN directory)"; fail=1
fi
# 5. an installed library comes after the runtime's own
# 6. the program's folder for a path that goes up from a linked folder
mkdir -p "$T/D/sub" "$T/E" "$T/H/.local/lib/eigenscript"
ln -s "$T/D/sub" "$T/E/linked"
printf 'place is "RIGHT-FOLDER"\n' > "$T/D/where.eigs"
printf 'place is "BESIDE-THE-LINK"\n' > "$T/E/where.eigs"
printf 'define from_home(n) as:\n    return n\n' > "$T/H/.local/lib/eigenscript/list.eigs"
printf 'define where_from(n) as:\n    return "HOME-LIBRARY"\n' > "$T/H/.local/lib/eigenscript/only_there.eigs"
printf 'import only_there\nimport list\nprint of (only_there.where_from of 1)\nprint of (has_key of [list, "from_home"])\ndefine look(n) as:\n    load_file of "where.eigs"\n    return place\nprint of (look of 1)\n' > "$T/D/prog.eigs"
want5=$(printf 'HOME-LIBRARY\nfalse\nRIGHT-FOLDER')
ref5=$(cd "$T/D" && HOME="$T/H" timeout 60 "$EIG_ABS" "$T/E/linked/../prog.eigs" 2>&1); ref5_rc=$?
if [ "$ref5" != "$want5" ] || [ "$ref5_rc" -ne 0 ]; then
  echo "FAIL: load_file_shadow (VM: rc=$ref5_rc, got '$(printf '%s' "$ref5" | tr '\n' '|')' for modules of an installed library and a path through a link)"; fail=1
fi
if ! HOME="$T/H" bash build.sh "$T/E/linked/../prog.eigs" "$T/prog_d_bin" >"$T/build_d.log" 2>&1; then
  echo "FAIL: load_file_shadow (BUILD FAIL, installed library)"; tail -3 "$T/build_d.log"; exit 1
fi
got5=$(cd "$T/D" && HOME="$T/H" timeout 60 "$T/prog_d_bin" 2>&1); got5_rc=$?
if [ "$ref5" != "$got5" ] || [ "$ref5_rc" -ne "$got5_rc" ]; then
  echo "FAIL: load_file_shadow (installed library, path through a link: VM rc=$ref5_rc '$(printf '%s' "$ref5" | tr '\n' '|')' AOT rc=$got5_rc '$(printf '%s' "$got5" | tr '\n' '|')')"; fail=1
fi
# 7. the VM's warning about a module that hides a library's
mkdir -p "$T/F"
printf 'define first(l) as:\n    return ["own", l[0]]\n' > "$T/F/list.eigs"
printf 'print of "start"\nimport list\nprint of (list.first of [6, 5])\nimport list\nprint of "end"\n' > "$T/F/prog.eigs"
# The library that a source checkout uses is in lib/, an installed one in lib/eigenscript/.
library="s|shadowing '[^']*/\([^/']*\)'|shadowing 'LIBRARY/\1'|"
raw7=$(cd "$T/F" && timeout 60 "$EIG_ABS" prog.eigs 2>&1)
ref7=$(sed "$library" <<< "$raw7")
if [ "$(grep -c "^Warning: import 'list' .* shadowing 'LIBRARY/list.eigs'" <<< "$ref7")" -ne 1 ]; then
  echo "FAIL: load_file_shadow (the VM doesn't warn once about the shadowed module: got '$(printf '%s' "$ref7" | tr '\n' '|')')"; fail=1
fi
if ! bash build.sh "$T/F/prog.eigs" "$T/prog_f_bin" >"$T/build_f.log" 2>&1; then
  echo "FAIL: load_file_shadow (BUILD FAIL, shadowed library module)"; tail -3 "$T/build_f.log"; exit 1
fi
got7=$(cd "$T/F" && timeout 60 "$T/prog_f_bin" 2>&1 | sed "$library")
if [ "$ref7" != "$got7" ]; then
  echo "FAIL: load_file_shadow (warning about a shadowed module: VM '$(printf '%s' "$ref7" | tr '\n' '|')' AOT '$(printf '%s' "$got7" | tr '\n' '|')')"; fail=1
fi
# 8. a link to the library's file
vm_list=$(sed -n "s|^Warning: import 'list' .* shadowing '\([^']*\)'.*|\1|p" <<< "$raw7")
eigs_dir=$(cd -P "${EIGS_DIR:-../../EigenScript}" && pwd -P)
mkdir -p "$T/G/vm" "$T/G/aot"
if [ ! -f "$vm_list" ] || [ ! -f "$eigs_dir/lib/list.eigs" ]; then
  echo "FAIL: load_file_shadow (no library file to link to: VM '$vm_list', AOT '$eigs_dir/lib/list.eigs')"; exit 1
fi
ln -s "$vm_list" "$T/G/vm/list.eigs"
ln -s "$eigs_dir/lib/list.eigs" "$T/G/aot/list.eigs"
printf 'import list\nprint of (list.take of [[6, 5, 4], 2])\n' | tee "$T/G/vm/prog.eigs" > "$T/G/aot/prog.eigs"
ref8=$(cd "$T/G/vm" && timeout 60 "$EIG_ABS" prog.eigs 2>&1)
if [ "$ref8" != "[6, 5]" ]; then
  echo "FAIL: load_file_shadow (VM with a link to the library's file: got '$(printf '%s' "$ref8" | tr '\n' '|')')"; fail=1
fi
if ! bash build.sh "$T/G/aot/prog.eigs" "$T/prog_g_bin" >"$T/build_g.log" 2>&1; then
  echo "FAIL: load_file_shadow (BUILD FAIL, link to the library's file)"; tail -3 "$T/build_g.log"; exit 1
fi
got8=$(cd "$T/G/aot" && timeout 60 "$T/prog_g_bin" 2>&1)
if [ "$ref8" != "$got8" ]; then
  echo "FAIL: load_file_shadow (link to the library's file: VM '$(printf '%s' "$ref8" | tr '\n' '|')' AOT '$(printf '%s' "$got8" | tr '\n' '|')')"; fail=1
fi
# 9. a warning that belongs to a file loaded at run time
mkdir -p "$T/I/sub"
printf 'define go(x) as:\n    load_file of "sub/late.eigs"\n    return x\n' > "$T/I/helper.eigs"
printf 'import list\nprint of list.value\n' > "$T/I/sub/late.eigs"
printf 'value is "the sub folder has its own"\n' > "$T/I/sub/list.eigs"
printf 'import helper\nimport list\nprint of (type of list)\nprint of (helper.go of 1)\n' > "$T/I/prog.eigs"
ref9=$(cd "$T/I" && timeout 60 "$EIG_ABS" prog.eigs 2>&1 | sed "$library")
if [ "$(grep -c "^Warning: import 'list' " <<< "$ref9")" -ne 1 ]; then
  echo "FAIL: load_file_shadow (the VM doesn't warn once about the loaded file's module: got '$(printf '%s' "$ref9" | tr '\n' '|')')"; fail=1
fi
if ! bash build.sh "$T/I/prog.eigs" "$T/prog_i_bin" >"$T/build_i.log" 2>&1; then
  echo "FAIL: load_file_shadow (BUILD FAIL, a loaded file's module)"; tail -3 "$T/build_i.log"; exit 1
fi
got9=$(cd "$T/I" && timeout 60 "$T/prog_i_bin" 2>&1 | sed "$library")
if [ "$ref9" != "$got9" ]; then
  echo "FAIL: load_file_shadow (warning about a loaded file's module: VM '$(printf '%s' "$ref9" | tr '\n' '|')' AOT '$(printf '%s' "$got9" | tr '\n' '|')')"; fail=1
fi
# late FOLDER NUMBER TEXT WANT WANT_WITH: builds FOLDER/prog.eigs, then runs it before and after there is
# a made.eigs with TEXT beside it. The VM has to print WANT and WANT_WITH, and the program the same.
late() {
  if ! bash build.sh "$1/prog.eigs" "$1/prog_bin" >"$1/build.log" 2>&1; then
    echo "FAIL: load_file_shadow (BUILD FAIL, a file that isn't there yet, $2)"; tail -3 "$1/build.log"; exit 1
  fi
  local want="$4" made=absent ref got
  while :; do
    ref=$(cd "$1" && timeout 60 "$EIG_ABS" prog.eigs 2>&1)
    if [ "$ref" != "$want" ]; then
      echo "FAIL: load_file_shadow ($2: VM with a file that is $made: got '$(printf '%s' "$ref" | tr '\n' '|')')"; fail=1
    fi
    got=$(cd "$1" && timeout 60 ./prog_bin 2>&1)
    if [ "$ref" != "$got" ]; then
      echo "FAIL: load_file_shadow ($2: a file that isn't there at build time and is $made at run time: VM '$(printf '%s' "$ref" | tr '\n' '|')' AOT '$(printf '%s' "$got" | tr '\n' '|')')"; fail=1
    fi
    if [ "$made" = there ]; then return; fi
    made=there; want="$5"
    printf '%s\n' "$3" > "$1/made.eigs"
  done
}

# 10. a file that appears after the build
mkdir -p "$T/J" "$T/K"
cat > "$T/J/prog.eigs" <<'EIGS'
define double(n) as:
    return n * 2
define quad(n) as:
    return twice of (double of n)
x is 1.0
b is buffer of 3
for i in range of 60:
    x is x * 0.5
    b[1] is i
define look(n) as:
    load_file of "made.eigs"
    return double of n
try:
    print of (look of 1)
catch e:
    print of "no file"
define twice(n) as:
    return n + n
print of (quad of 2)
EIGS
late "$T/J" 10 'print of (double of b[1])
if stable:
    print of "stable"
else:
    print of "not stable"
try:
    print of (quad of 1)
catch e:
    print of e.message' 'no file
8' "118.0
stable
undefined variable 'twice'
2
8"

# 11. such a file that another one loads, in a program with a function that has more than 512 variables
{
  printf 'define double(n) as:\n    return n * 2\ndefine look(n) as:\n    load_file of "there.eigs"\n    return double of n\ndefine big(n) as:\n'
  for i in $(seq 0 519); do printf '    v%d is n + %d\n' "$i" "$i"; done
  printf '    return v519 + v0\ntry:\n    print of (look of 3)\ncatch e:\n    print of "no file"\nprint of (big of 1)\n'
} > "$T/K/prog.eigs"
printf 'load_file of "made.eigs"\n' > "$T/K/there.eigs"
late "$T/K" 11 'print of (double of 21)' 'no file
521' '42
6
521'
if [ "$fail" -eq 0 ]; then echo "PASS: load_file_shadow (A/B layout from the shadowing cwd, stdlib from a child, installed library, path through a link, shadowed module, files that appear after the build; 11 assertions)"; fi
exit "$fail"
