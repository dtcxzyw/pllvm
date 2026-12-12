#!/usr/bin/env bash
# Build and install pllvm into a prefix.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

PREFIX="${PREFIX:-$HOME/.pllvm}"
PREFIX_SET=0
PRESET="${PLLVM_INSTALL_PRESET:-release}"
SKIP_BUILD="${PLLVM_INSTALL_SKIP_BUILD:-0}"

usage() {
  cat <<EOF
usage: $0 [PREFIX] [options]

Build a preset and install the compiler, Python package tool, and bundled
library sources under PREFIX.

Options:
  --prefix DIR       install prefix (default: \$PREFIX or ~/.pllvm)
  --preset NAME      CMake preset to build (default: release)
  --skip-build       install the existing build/<preset> tree
  -h, --help         show this help

Environment:
  PREFIX                    default install prefix, default ~/.pllvm
  PLLVM_INSTALL_PRESET      build preset, default release
  PLLVM_INSTALL_SKIP_BUILD  set to 1 to skip the build
  PLLVM_PYTHON              Python 3.11+ interpreter for package commands
EOF
}

die() {
  printf 'install.sh: %s\n' "$*" >&2
  exit 1
}

while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    --prefix)
      [ $# -ge 2 ] || die "--prefix requires a directory"
      [ "$PREFIX_SET" = 0 ] || die "install prefix specified twice"
      PREFIX="$2"
      PREFIX_SET=1
      shift 2
      ;;
    --prefix=*)
      [ "$PREFIX_SET" = 0 ] || die "install prefix specified twice"
      PREFIX="${1#*=}"
      PREFIX_SET=1
      shift
      ;;
    --preset)
      [ $# -ge 2 ] || die "--preset requires a name"
      PRESET="$2"
      shift 2
      ;;
    --preset=*)
      PRESET="${1#*=}"
      shift
      ;;
    --skip-build)
      SKIP_BUILD=1
      shift
      ;;
    -*)
      die "unknown option '$1' (try --help)"
      ;;
    *)
      [ "$PREFIX_SET" = 0 ] || die "install prefix specified twice"
      PREFIX="$1"
      PREFIX_SET=1
      shift
      ;;
  esac
done

BUILD_DIR="$ROOT_DIR/build/$PRESET"

if [ "$SKIP_BUILD" != 1 ]; then
  cmake --preset "$PRESET"
  cmake --build --preset "$PRESET"
fi
[ -x "$BUILD_DIR/bin/pllvm" ] \
  || die "no compiler at $BUILD_DIR/bin/pllvm; build preset '$PRESET' first"

mkdir -p "$PREFIX" \
  || die "cannot create $PREFIX; choose a writable prefix or use sudo"
[ -w "$PREFIX" ] \
  || die "$PREFIX is not writable; choose another prefix or use sudo"

command -v uv >/dev/null 2>&1 \
  || die "uv is required to install the Python package dependencies"

PYTHON_BIN="${PLLVM_PYTHON:-}"
if [ -z "$PYTHON_BIN" ]; then
  if command -v python3 >/dev/null 2>&1; then
    PYTHON_BIN=python3
  elif command -v python >/dev/null 2>&1; then
    PYTHON_BIN=python
  else
    die "Python 3.11 or newer is required for package commands"
  fi
fi
"$PYTHON_BIN" -c 'import sys; raise SystemExit(0 if sys.version_info >= (3, 11) else 1)' \
  || die "'$PYTHON_BIN' is not Python 3.11 or newer"

cmake --install "$BUILD_DIR" --prefix "$PREFIX"

PYTHON_DIR="$PREFIX/share/pllvm/python"
REQUIREMENTS="$(mktemp)"
trap 'rm -f "$REQUIREMENTS"' EXIT
(
  cd "$ROOT_DIR"
  uv export --format requirements-txt --no-dev --locked > "$REQUIREMENTS"
)
uv pip install --target "$PYTHON_DIR" --require-hashes \
  --requirements "$REQUIREMENTS"

printf '\ninstalled pllvm to %s\n' "$PREFIX"
printf '  compiler: %s/bin/pllvm\n' "$PREFIX"
if [ -x "$PREFIX/bin/llubi-ext" ]; then
  printf '  llubi-ext: %s/bin/llubi-ext\n' "$PREFIX"
fi
printf '  portc:    %s/bin/portc\n' "$PREFIX"
printf '  library:  %s/share/pllvm/library\n' "$PREFIX"
printf '  tooling:  %s\n' "$PYTHON_DIR"
