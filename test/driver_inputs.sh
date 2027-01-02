#!/usr/bin/env bash
# #390: the drivers must agree with the pinned VM on which sources run.
# Exercise the AOT driver directly, without build.sh's own -f check.
set -eu
cd "$(dirname "$0")/.."
dir=$(mktemp -d "${TMPDIR:-/tmp}/ouro-inputs.XXXXXX")
trap 'rm -rf "$dir"' EXIT
: > "$dir/empty"
printf 'print of 73\n' > "$dir/regular"
printf '73\n' > "$dir/expected"
ln -s regular "$dir/regular link"
ln -s /dev/null "$dir/device link"
mkfifo "$dir/fifo"
# The VM opens the FIFO before fstat. Keep a writer present so the
# check can run. A driver that tries to read instead will time out.
exec 9<> "$dir/fifo"

examined=0
for kind in missing directory device device-link fifo empty regular-link; do
  want=1
  case "$kind" in
    missing)      path="$dir/missing" ;;
    directory)    path="$dir" ;;
    device)       path=/dev/null ;;
    device-link)  path="$dir/device link" ;;
    fifo)         path="$dir/fifo" ;;
    empty)        path="$dir/empty"; want=0 ;;
    regular-link) path="$dir/regular link"; want=0 ;;
  esac
  for driver in vm self-host aot; do
    case "$driver" in
      vm)        args=("$path"); diagnostic="Error: cannot read file '$path'" ;;
      self-host) args=(ouroboros.eigs "$path"); diagnostic="ouroboros: cannot read source file '$path'" ;;
      aot)       args=(aot/compile.eigs "$path" .); diagnostic="AOT: cannot read source file '$path'" ;;
    esac
    rc=0
    timeout --kill-after=2 60 "$EIGS" "${args[@]}" > "$dir/out" 2> "$dir/err" || rc=$?
    if [ "$rc" -ne "$want" ]; then
      echo "FAIL: driver-input $driver $kind (want rc=$want, got $rc)"
      exit 1
    fi
    if [ "$want" -eq 1 ]; then
      [ ! -s "$dir/out" ] && grep -Fxq "$diagnostic" "$dir/err" || {
        echo "FAIL: driver-input $driver $kind (wrong refusal)"
        exit 1
      }
    elif [ "$driver" = aot ]; then
      # A parse failure everywhere cannot satisfy these positive controls.
      test -s "$dir/out" || { echo "FAIL: $kind emitted no C"; exit 1; }
    elif [ "$kind" = empty ]; then
      test ! -s "$dir/out" || { echo "FAIL: $driver empty output"; exit 1; }
    else
      cmp "$dir/expected" "$dir/out"
    fi
    examined=$((examined + 1))
  done
done
test "$examined" -eq 21
echo "PASS: driver-input tier ($examined probes)"
