#!/usr/bin/env bash
# Idempotent development environment setup for pllvm on Linux and macOS.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

if [ -z "${LLVM_VERSION:-}" ] && [ -f "$ROOT_DIR/llvm-version.txt" ]; then
  LLVM_VERSION="$(sed -e 's/#.*//' "$ROOT_DIR/llvm-version.txt" | tr -d '[:space:]')"
fi
LLVM_VERSION="${LLVM_VERSION:-24}"
LLVM_CHANNEL="${LLVM_CHANNEL:-nightly}"
HOST_OS="$(uname -s)"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

if [ -n "${PLLVM_LLVM_PREFIX:-}" ]; then
  LLVM_PREFIX="$PLLVM_LLVM_PREFIX"
elif [ -n "${LLVM_PREFIX:-}" ]; then
  LLVM_PREFIX="$LLVM_PREFIX"
else
  LLVM_PREFIX=""
fi

verify_llvm() {
  local prefix="$1"
  LLVM_BIN="$prefix/bin"
  [ -x "$LLVM_BIN/llvm-config" ] \
    || die "llvm-config not found at $LLVM_BIN"
  local version
  version="$("$LLVM_BIN/llvm-config" --version)"
  case "$version" in
    "${LLVM_VERSION}".*) ;;
    *)
      die "LLVM ${LLVM_VERSION} is required, but $LLVM_BIN provides ${version}"
      ;;
  esac
  [ -f "$prefix/lib/cmake/clang/ClangConfig.cmake" ] \
    || die "Clang CMake config not found under $prefix"
  LLVM_BIN="$prefix/bin"
}

# Keep the user's shell pointing at the selected toolchain. The block is
# idempotent and only added to a profile that already exists.
write_shell_profile() {
  local prefix="$1"
  local profile=""
  case "$HOST_OS" in
    Darwin)
      if [ -f "$HOME/.zprofile" ]; then
        profile="$HOME/.zprofile"
      elif [ -f "$HOME/.bash_profile" ]; then
        profile="$HOME/.bash_profile"
      else
        profile="$HOME/.zprofile"
      fi
      ;;
    *)
      return 0
      ;;
  esac
  python3 - "$profile" "$prefix" <<'PY'
import sys

path, prefix = sys.argv[1], sys.argv[2]
begin = "# >>> pllvm >>>"
end = "# <<< pllvm <<<"
block = (
    f"{begin}\n"
    f'export PLLVM_LLVM_PREFIX="{prefix}"\n'
    f'export PATH="{prefix}/bin:$PATH"\n'
    f"{end}\n"
)
try:
    with open(path) as stream:
        old = stream.read()
except FileNotFoundError:
    old = ""
lines = old.splitlines(keepends=True)
kept = []
skipping = False
for line in lines:
    if line.strip() == begin:
        skipping = True
        continue
    if skipping:
        if line.strip() == end:
            skipping = False
        continue
    kept.append(line)
text = "".join(kept)
if text and not text.endswith("\n"):
    text += "\n"
with open(path, "w") as stream:
    stream.write(text + block)
PY
  log "Updated $profile"
}

install_uv() {
  log "Installing uv"
  if ! command -v uv >/dev/null 2>&1; then
    # The installer only records its directory in the shell profiles when that
    # directory is not already on PATH, so extend PATH after it has run.
    curl -LsSf https://astral.sh/uv/install.sh | sh
  fi
  export PATH="$HOME/.local/bin:$PATH"
  command -v uv >/dev/null 2>&1 || die "uv installation failed"
}

sync_python_tooling() {
  log "Syncing Python tooling"
  [ -f "$ROOT_DIR/pyproject.toml" ] || die "pyproject.toml not found"
  [ -f "$ROOT_DIR/uv.lock" ] || die "uv.lock not found; run uv lock and commit it"
  (cd "$ROOT_DIR" && uv sync --locked)

  if [ -d "$ROOT_DIR/.git" ]; then
    log "Installing pre-commit hooks"
    (cd "$ROOT_DIR" && uv run pre-commit install)
  fi
}

verify_toolchain() {
  log "Verifying toolchain"
  "$LLVM_BIN/llvm-config" --version
  "$LLVM_BIN/clang" --version | head -n 1
  "$LLVM_BIN/clang++" --version | head -n 1
  command -v clang-format >/dev/null 2>&1 \
    && clang-format --version || "$LLVM_BIN/clang-format" --version
  cmake --version | head -n 1
  ninja --version
  uv --version
}

print_summary() {
  log "Setup complete"
  cat <<EOF

LLVM ${LLVM_VERSION} (${LLVM_CHANNEL}): ${LLVM_PREFIX}
  LLVM_DIR=${LLVM_PREFIX}/lib/cmake/llvm
  Clang_DIR=${LLVM_PREFIX}/lib/cmake/clang
  MLIR_DIR=${LLVM_PREFIX}/lib/cmake/mlir

Python tooling:
  uv sync
  uv run pre-commit run --all-files
EOF
}

# ---------------------------------------------------------------------------
# Linux (apt.llvm.org)
# ---------------------------------------------------------------------------
install_linux() {
  [ -r /etc/os-release ] || die "/etc/os-release not found"
  # shellcheck disable=SC1091
  . /etc/os-release
  case "${ID:-}" in
    ubuntu|debian) ;;
    *) die "unsupported distribution: ${ID:-unknown}" ;;
  esac
  local codename="${VERSION_CODENAME:-${UBUNTU_CODENAME:-}}"
  [ -n "$codename" ] || die "cannot determine distribution codename"

  local sudo=()
  if [ "$(id -u)" -eq 0 ]; then
    sudo=()
  elif command -v sudo >/dev/null 2>&1; then
    sudo=(sudo)
  else
    die "sudo is required to install packages"
  fi

  log "Installing base packages"
  # This setup owns the LLVM apt source; drop stale entries before updating so a
  # removed repository cannot break apt.
  "${sudo[@]}" rm -f /etc/apt/sources.list.d/apt.llvm.org.list
  "${sudo[@]}" apt-get update
  "${sudo[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y \
    --no-install-recommends \
    build-essential ninja-build cmake sudo ccache wget curl jq git \
    ca-certificates python3 python3-venv software-properties-common \
    ripgrep tmux vim apt-transport-https gnupg lsb-release xz-utils \
    libzstd-dev libgtest-dev

  case "$LLVM_CHANNEL" in
    nightly|release) ;;
    *) die "LLVM_CHANNEL must be nightly or release, got '${LLVM_CHANNEL}'" ;;
  esac

  log "Configuring apt.llvm.org for LLVM ${LLVM_VERSION} (${LLVM_CHANNEL})"
  local keyring=/etc/apt/keyrings/apt.llvm.org.asc
  "${sudo[@]}" install -d -m 0755 /etc/apt/keyrings
  curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
    | "${sudo[@]}" tee "$keyring" >/dev/null

  # The unversioned llvm-toolchain-<codename> repository is apt.llvm.org's
  # development/nightly branch. Versioned packages such as llvm-24/clang-24
  # from that repository are the nightly snapshots; the unversioned meta
  # packages can point at a stable release, so install the versioned packages
  # explicitly.
  local repo
  if [ "$LLVM_CHANNEL" = "release" ]; then
    repo="llvm-toolchain-${codename}-${LLVM_VERSION}"
  else
    repo="llvm-toolchain-${codename}"
  fi
  local source_line="deb [signed-by=${keyring}] http://apt.llvm.org/${codename}/ ${repo} main"
  local source_file=/etc/apt/sources.list.d/apt.llvm.org.list
  if [ ! -f "$source_file" ] || [ "$(cat "$source_file")" != "$source_line" ]; then
    printf '%s\n' "$source_line" | "${sudo[@]}" tee "$source_file" >/dev/null
  fi
  "${sudo[@]}" apt-get update

  log "Installing LLVM/clang ${LLVM_CHANNEL} ${LLVM_VERSION} packages"
  "${sudo[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y \
    --no-install-recommends \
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

  # shellcheck disable=SC2034
  LLVM_PREFIX="/usr/lib/llvm-${LLVM_VERSION}"
  verify_llvm "$LLVM_PREFIX"
  local package_version
  package_version="$(dpkg-query -W -f='${Version}' "llvm-${LLVM_VERSION}")"
  if [ "$LLVM_CHANNEL" = "nightly" ]; then
    case "$package_version" in
      *++*) ;;
      *) die "llvm-${LLVM_VERSION} is not a nightly package: ${package_version}" ;;
    esac
  fi
  [ -f "/usr/lib/llvm-${LLVM_VERSION}/lib/cmake/mlir/MLIRConfig.cmake" ] \
    || die "MLIR CMake config not found (needed by ClangIR)"

  log "Working around incomplete MLIR APT packages"
  "${sudo[@]}" python3 - "$LLVM_VERSION" <<'PY'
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
  local tool
  for tool in \
    clang clang++ clang-format clang-tidy clangd \
    llvm-config llvm-profdata llvm-cov llvm-dwarfdump llvm-symbolizer \
    llvm-ar llvm-link llvm-objdump llvm-readelf \
    opt llc lli lld ld.lld \
    mlir-opt mlir-translate \
    FileCheck not count; do
    if [ -x "$LLVM_BIN/$tool" ]; then
      "${sudo[@]}" ln -sfn "$LLVM_BIN/$tool" "/usr/local/bin/$tool"
    fi
  done

  log "Writing LLVM environment profile"
  local profile=/etc/profile.d/llvm-${LLVM_VERSION}.sh
  local profile_content="# pllvm: LLVM ${LLVM_VERSION}
export PLLVM_LLVM_PREFIX=\"${LLVM_PREFIX}\"
export LLVM_DIR=\"${LLVM_PREFIX}/lib/cmake/llvm\"
export Clang_DIR=\"${LLVM_PREFIX}/lib/cmake/clang\"
export MLIR_DIR=\"${LLVM_PREFIX}/lib/cmake/mlir\"
export PATH=\"${LLVM_BIN}:\$PATH\""
  if [ ! -f "$profile" ] || [ "$(cat "$profile")" != "$profile_content" ]; then
    printf '%s\n' "$profile_content" | "${sudo[@]}" tee "$profile" >/dev/null
  fi
  export PLLVM_LLVM_PREFIX="$LLVM_PREFIX"
  export PATH="$LLVM_BIN:$PATH"
}

# ---------------------------------------------------------------------------
# macOS (Homebrew, or a downloaded nightly archive)
# ---------------------------------------------------------------------------
install_llvm_archive() {
  local url="$1"
  local destination="$ROOT_DIR/work/llvm-${LLVM_VERSION}"
  local archive="$ROOT_DIR/work/llvm-archive"
  mkdir -p "$ROOT_DIR/work"
  log "Downloading LLVM ${LLVM_VERSION} from $url"
  if [ ! -d "$destination" ]; then
    curl -fL --retry 3 --output "$archive" "$url"
    if [ -n "${LLVM_ARCHIVE_SHA256:-}" ]; then
      printf '%s  %s\n' "$LLVM_ARCHIVE_SHA256" "$archive" | shasum -a 256 -c -
    fi
    mkdir -p "$destination"
    case "$url" in
      *.zip) unzip -q "$archive" -d "$destination" ;;
      *.tar.xz) tar -xJf "$archive" -C "$destination" ;;
      *.tar.zst) tar --zstd -xf "$archive" -C "$destination" ;;
      *.tar.gz|*.tgz) tar -xzf "$archive" -C "$destination" ;;
      *) die "unsupported LLVM archive type: $url" ;;
    esac
    rm -f "$archive"
  fi
  local config
  config="$(find "$destination" -name llvm-config -type f -print -quit)"
  [ -n "$config" ] || die "llvm-config not found under $destination"
  LLVM_PREFIX="$(dirname "$(dirname "$config")")"
}

install_macos() {
  command -v brew >/dev/null 2>&1 \
    || die "Homebrew is required: https://brew.sh"

  log "Installing base packages"
  # Homebrew maps the host macOS release to a symbol when it resolves bottles
  # and requirements. A Homebrew that predates the host release maps it to
  # :dunno and cannot install packages, so refresh it first. The cached formula
  # data remains usable if the taps are unreachable.
  if ! brew update >/dev/null; then
    log "Homebrew update failed; continuing with the installed version"
  fi
  brew install cmake ninja ccache wget jq ripgrep googletest \
    >/dev/null
  if ! command -v python3 >/dev/null 2>&1; then
    brew install python >/dev/null
    local brew_prefix
    brew_prefix="$(brew --prefix)"
    export PATH="$brew_prefix/bin:$PATH"
  fi

  if [ -n "${LLVM_ARCHIVE_URL:-}" ]; then
    install_llvm_archive "$LLVM_ARCHIVE_URL"
  elif [ -z "$LLVM_PREFIX" ] && command -v llvm-config >/dev/null 2>&1; then
    local candidate
    candidate="$(cd "$(dirname "$(command -v llvm-config)")/.." && pwd)"
    case "$("$candidate/bin/llvm-config" --version)" in
      "${LLVM_VERSION}".*) LLVM_PREFIX="$candidate" ;;
      *) log "Ignoring llvm-config from $candidate" ;;
    esac
  fi

  if [ -z "$LLVM_PREFIX" ]; then
    # Versioned formulae appear once a release branch exists; fall back to the
    # stable llvm formula and let the version check report a mismatch.
    local formula="llvm@${LLVM_VERSION}"
    if ! brew info --formula "$formula" >/dev/null 2>&1; then
      formula="llvm"
    fi
    log "Installing Homebrew $formula"
    brew install "$formula" >/dev/null
    LLVM_PREFIX="$(brew --prefix "$formula")"
  fi

  verify_llvm "$LLVM_PREFIX"
  if [ ! -f "$LLVM_PREFIX/lib/cmake/mlir/MLIRConfig.cmake" ]; then
    log "MLIR CMake config not found; assuming a Clang without ClangIR"
  fi

  export PLLVM_LLVM_PREFIX="$LLVM_PREFIX"
  export PATH="$LLVM_BIN:$PATH"
  write_shell_profile "$LLVM_PREFIX"
}

case "$HOST_OS" in
  Linux)
    install_linux
    ;;
  Darwin)
    install_macos
    ;;
  *)
    die "unsupported host: $HOST_OS (expected Linux or Darwin)"
    ;;
esac

install_uv
sync_python_tooling
verify_toolchain

# Propagate the toolchain to later CI steps. Local shells use the profile
# written above instead.
if [ -n "${GITHUB_PATH:-}" ]; then
  printf '%s\n' "$LLVM_BIN" "$HOME/.local/bin" >> "$GITHUB_PATH"
fi
if [ -n "${GITHUB_ENV:-}" ]; then
  {
    printf 'PLLVM_LLVM_PREFIX=%s\n' "$LLVM_PREFIX"
    printf 'LLVM_DIR=%s\n' "$LLVM_PREFIX/lib/cmake/llvm"
    printf 'Clang_DIR=%s\n' "$LLVM_PREFIX/lib/cmake/clang"
    if [ -f "$LLVM_PREFIX/lib/cmake/mlir/MLIRConfig.cmake" ]; then
      printf 'MLIR_DIR=%s\n' "$LLVM_PREFIX/lib/cmake/mlir"
    fi
  } >> "$GITHUB_ENV"
fi

print_summary
