#!/usr/bin/env bash
# Idempotent development environment setup for pllvm.
set -euo pipefail

LLVM_VERSION="${LLVM_VERSION:-24}"
LLVM_CHANNEL="${LLVM_CHANNEL:-nightly}"
PREVIOUS_LLVM_VERSION="${PLLVM_PREVIOUS_LLVM_VERSION:-}"
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
  SUDO=()
elif command -v sudo >/dev/null 2>&1; then
  SUDO=(sudo)
else
  die "sudo is required to install packages"
fi

[ -r /etc/os-release ] || die "/etc/os-release not found"
# shellcheck disable=SC1091
. /etc/os-release
case "${ID:-}" in
  ubuntu|debian) ;;
  *) die "unsupported distribution: ${ID:-unknown}" ;;
esac
CODENAME="${VERSION_CODENAME:-${UBUNTU_CODENAME:-}}"
[ -n "$CODENAME" ] || die "cannot determine distribution codename"

log "Installing base packages"
# This setup owns the LLVM apt source; drop stale entries before updating so a
# removed repository cannot break apt.
"${SUDO[@]}" rm -f /etc/apt/sources.list.d/apt.llvm.org.list
"${SUDO[@]}" apt-get update
"${SUDO[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  build-essential ninja-build cmake sudo ccache wget curl jq git ca-certificates \
  python3 python3-venv software-properties-common ripgrep tmux vim \
  apt-transport-https gnupg lsb-release xz-utils \
  libzstd-dev libgtest-dev

case "$LLVM_CHANNEL" in
  nightly|release) ;;
  *) die "LLVM_CHANNEL must be nightly or release, got '${LLVM_CHANNEL}'" ;;
esac

log "Configuring apt.llvm.org for LLVM ${LLVM_VERSION} (${LLVM_CHANNEL})"
KEYRING=/etc/apt/keyrings/apt.llvm.org.asc
"${SUDO[@]}" install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
  | "${SUDO[@]}" tee "$KEYRING" >/dev/null

# The unversioned llvm-toolchain-<codename> repository is apt.llvm.org's
# development/nightly branch. Versioned packages such as llvm-24/clang-24 from
# that repository are the nightly snapshots; the unversioned meta packages can
# point at a stable release, so install the versioned packages explicitly.
if [ "$LLVM_CHANNEL" = "release" ]; then
  REPO="llvm-toolchain-${CODENAME}-${LLVM_VERSION}"
else
  REPO="llvm-toolchain-${CODENAME}"
fi
SOURCE_LINE="deb [signed-by=${KEYRING}] http://apt.llvm.org/${CODENAME}/ ${REPO} main"
SOURCE_FILE=/etc/apt/sources.list.d/apt.llvm.org.list
if [ ! -f "$SOURCE_FILE" ] || [ "$(cat "$SOURCE_FILE")" != "$SOURCE_LINE" ]; then
  printf '%s\n' "$SOURCE_LINE" | "${SUDO[@]}" tee "$SOURCE_FILE" >/dev/null
fi
PREVIOUS_SOURCE_FILE=/etc/apt/sources.list.d/apt.llvm.org-previous.list
if [ -n "$PREVIOUS_LLVM_VERSION" ]; then
  PREVIOUS_REPO="llvm-toolchain-${CODENAME}-${PREVIOUS_LLVM_VERSION}"
  PREVIOUS_SOURCE_LINE="deb [signed-by=${KEYRING}] http://apt.llvm.org/${CODENAME}/ ${PREVIOUS_REPO} main"
  if [ ! -f "$PREVIOUS_SOURCE_FILE" ] || [ "$(cat "$PREVIOUS_SOURCE_FILE")" != "$PREVIOUS_SOURCE_LINE" ]; then
    printf '%s\n' "$PREVIOUS_SOURCE_LINE" | "${SUDO[@]}" tee "$PREVIOUS_SOURCE_FILE" >/dev/null
  fi
else
  "${SUDO[@]}" rm -f "$PREVIOUS_SOURCE_FILE"
fi
"${SUDO[@]}" apt-get update

log "Installing LLVM/clang ${LLVM_CHANNEL} ${LLVM_VERSION} packages"
"${SUDO[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  "llvm-${LLVM_VERSION}" \
  "llvm-${LLVM_VERSION}-dev" \
  "clang-${LLVM_VERSION}" \
  "libclang-${LLVM_VERSION}-dev" \
  "libclang-common-${LLVM_VERSION}-dev" \
  "lld-${LLVM_VERSION}" \
  "clang-format-${LLVM_VERSION}" \
  "clang-tidy-${LLVM_VERSION}" \
  "clang-tools-${LLVM_VERSION}" \
  "libfuzzer-${LLVM_VERSION}-dev" \
  "libclang-rt-${LLVM_VERSION}-dev" \
  "libmlir-${LLVM_VERSION}-dev" \
  "mlir-${LLVM_VERSION}-tools"

if [ -n "$PREVIOUS_LLVM_VERSION" ]; then
  log "Installing previous LLVM ${PREVIOUS_LLVM_VERSION} packages"
  "${SUDO[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    "llvm-${PREVIOUS_LLVM_VERSION}"
  PREVIOUS_LLVM_BIN="/usr/lib/llvm-${PREVIOUS_LLVM_VERSION}/bin"
  [ -x "$PREVIOUS_LLVM_BIN/llvm-as" ] \
    || die "previous llvm-as not found at $PREVIOUS_LLVM_BIN"
  [ -x "$PREVIOUS_LLVM_BIN/llvm-dis" ] \
    || die "previous llvm-dis not found at $PREVIOUS_LLVM_BIN"
fi

LLVM_BIN="/usr/lib/llvm-${LLVM_VERSION}/bin"
[ -x "$LLVM_BIN/llvm-config" ] || die "llvm-config not found at $LLVM_BIN"
"$LLVM_BIN/llvm-config" --version | grep -q "^${LLVM_VERSION}\\." \
  || die "installed LLVM is not version ${LLVM_VERSION}"
LLVM_PACKAGE_VERSION="$(dpkg-query -W -f='${Version}' "llvm-${LLVM_VERSION}")"
if [ "$LLVM_CHANNEL" = "nightly" ]; then
  case "$LLVM_PACKAGE_VERSION" in
    *++*) ;;
    *) die "llvm-${LLVM_VERSION} is not a nightly package: ${LLVM_PACKAGE_VERSION}" ;;
  esac
fi
[ -f "/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/mlir/MLIRConfig.cmake" ] \
  || die "MLIR CMake config not found (needed by ClangIR)"

log "Working around incomplete MLIR APT packages"
"${SUDO[@]}" python3 - "$LLVM_VERSION" <<'PY'
import glob
import os
import re
import sys

version = sys.argv[1]
prefix = f"/usr/lib/llvm-{version}"
for path in glob.glob(f"{prefix}/lib/cmake/*/*Targets*.cmake"):
    with open(path) as stream:
        text = stream.read().replace("${_IMPORT_PREFIX}", prefix)
    for ref in sorted(set(re.findall(r'"([^"]+)"', text))):
        if ref.startswith(f"{prefix}/bin/") and not os.path.exists(ref):
            print(f"Creating placeholder for {ref}")
            os.makedirs(os.path.dirname(ref), exist_ok=True)
            open(ref, "w").close()
PY

log "Linking LLVM tools into /usr/local/bin"
for tool in \
  clang clang++ clang-format clang-tidy clangd \
  llvm-config llvm-profdata llvm-cov llvm-dwarfdump llvm-symbolizer \
  llvm-ar llvm-link llvm-objdump llvm-readelf \
  opt llc lli lld ld.lld \
  mlir-opt mlir-translate \
  FileCheck not count; do
  if [ -x "$LLVM_BIN/$tool" ]; then
    "${SUDO[@]}" ln -sfn "$LLVM_BIN/$tool" "/usr/local/bin/$tool"
  fi
done

log "Writing LLVM environment profile"
PROFILE=/etc/profile.d/llvm-${LLVM_VERSION}.sh
PROFILE_CONTENT="# pllvm: LLVM ${LLVM_VERSION}
export LLVM_DIR=\"/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/llvm\"
export Clang_DIR=\"/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/clang\"
export MLIR_DIR=\"/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/mlir\"
export PATH=\"${LLVM_BIN}:\$PATH\""
if [ ! -f "$PROFILE" ] || [ "$(cat "$PROFILE")" != "$PROFILE_CONTENT" ]; then
  printf '%s\n' "$PROFILE_CONTENT" | "${SUDO[@]}" tee "$PROFILE" >/dev/null
fi

log "Installing uv"
export PATH="$HOME/.local/bin:$PATH"
if ! command -v uv >/dev/null 2>&1; then
  curl -LsSf https://astral.sh/uv/install.sh | sh
  export PATH="$HOME/.local/bin:$PATH"
fi
command -v uv >/dev/null 2>&1 || die "uv installation failed"

log "Syncing Python tooling"
[ -f "$ROOT_DIR/pyproject.toml" ] || die "pyproject.toml not found"
[ -f "$ROOT_DIR/uv.lock" ] || die "uv.lock not found; run uv lock and commit it"
(cd "$ROOT_DIR" && uv sync --locked)

if [ -d "$ROOT_DIR/.git" ]; then
  log "Installing pre-commit hooks"
  (cd "$ROOT_DIR" && uv run pre-commit install)
fi

log "Verifying toolchain"
"$LLVM_BIN/llvm-config" --version
clang --version | head -n 1
clang++ --version | head -n 1
clang-format --version
cmake --version | head -n 1
ninja --version
uv --version

log "Setup complete"
cat <<EOF

LLVM ${LLVM_VERSION} nightly: ${LLVM_BIN}
  LLVM_DIR=/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/llvm
  Clang_DIR=/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/clang
  MLIR_DIR=/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/mlir

Python tooling:
  uv sync
  uv run pre-commit run --all-files
EOF
