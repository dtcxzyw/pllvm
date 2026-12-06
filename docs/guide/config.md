# Configuration

pllvm reads Cargo-style configuration from `.pllvm/config.toml` files and from
`$PLLVM_HOME/config.toml`, where `PLLVM_HOME` defaults to `~/.pllvm`. The file
controls default build settings, target runners, environment variables,
command aliases, and output formatting.

## Discovery and precedence

Configuration is collected in this order:

1. `$PLLVM_HOME/config.toml`, if it exists.
2. `.pllvm/config.toml` in every parent of the working directory, from the
   filesystem root down to the working directory.

Files closer to the working directory override files farther away. Scalar
values use the closest definition; `compile-flags` lists are concatenated with
higher-precedence entries appended after lower-precedence ones. Environment
variables override file values, and repeatable `--config KEY=VALUE` options
override both. `--target-dir` overrides `[build] target-dir`.

Relative paths in a config file are resolved against the directory that
contains the `.pllvm` directory. For example, `pkg/.pllvm/config.toml` resolves
paths against `pkg/`. Paths in environment variables and `--config` values are
resolved against the working directory.

Unknown keys in the tables below, and values of the wrong type, are rejected.

## Build settings

```toml
[build]
target-dir = "artifacts"
jobs = 8
target = "aarch64-unknown-linux-gnu"
compile-flags = ["-g", "-Dpllvm_config"]
```

| Key | Meaning |
|---|---|
| `target-dir` | Base output directory. Defaults to `build/` at the package or workspace root. |
| `jobs` | Default number of concurrent compiler invocations. |
| `target` | Default target triple. `--target` overrides it. |
| `compile-flags` | Extra flags appended to every compiler invocation. A string is split with shell quoting; a list is used as written. |

The build directory layout below `target-dir` is unchanged: the profile,
optional target triple, and package name are still appended.

## Target settings

```toml
[target.aarch64-unknown-linux-gnu]
linker = "aarch64-linux-gnu-ld"
ar = "aarch64-linux-gnu-ar"
runner = "qemu-aarch64 -L /usr/aarch64-linux-gnu"
compile-flags = ["--target-feature=+neon"]
```

The table name is the exact target triple passed to `--target`, or the host
triple when no target is selected. `--target` selects which table applies.

| Key | Meaning |
|---|---|
| `linker` | Linker program. It is passed to clang as `--ld-path=<linker>`. |
| `ar` | Archiver used for `staticlib` artifacts. When unset, pllvm writes the archive in-process. |
| `runner` | Command used by `pllvm run`, `pllvm test`, and `pllvm bench` to execute the built target. The command is split with shell quoting and the binary path is appended. |
| `compile-flags` | Extra flags appended to compiler invocations for this target. |

A runner receives the binary and its arguments, so a cross-compiled test runs
as `qemu-aarch64 -L /usr/aarch64-linux-gnu path/to/test --flag`.

## Environment

`[env]` adds variables to compiler, build-script, and run environments:

```toml
[env]
OPENSSL_DIR = "/opt/openssl"
TMPDIR = { value = "tmp", force = true, relative = true }
```

A bare string is shorthand for `{ value = "..." }`. An existing environment
variable is kept unless `force = true`. With `relative = true`, a relative value
is resolved against the directory that contains the `.pllvm` directory and is
exported as an absolute path.

Values support `$NAME` and `${NAME}` interpolation from the process
environment; `$$` produces a literal `$`. An undefined name is an error.

## Aliases

`[alias]` expands the first argument before the command line is parsed:

```toml
[alias]
b = "build --release"
t = "test --all-targets"
```

```sh
pllvm b            # pllvm build --release
pllvm b --quiet    # pllvm build --release --quiet
```

Aliases can invoke other aliases. A leading `pllvm` token is accepted and
removed, so both `b = "build --release"` and `b = "pllvm build --release"` work.
Cycles are reported as errors, and the `alias` command itself cannot be
aliased.

## Network and terminal

```toml
[net]
offline = true

[term]
color = "never"
verbose = false
quiet = false
```

`net.offline` behaves like `--offline`. `term.color` accepts `auto`, `always`,
or `never`. `term.verbose` and `term.quiet` set the defaults for the matching
command-line flags.

## Command-line options

Package commands accept these options:

| Option | Meaning |
|---|---|
| `--manifest-path <path>` | Use this `pllvm.toml` instead of searching from the working directory. |
| `--target-dir <dir>` | Output base directory; overrides config and `PLLVM_TARGET_DIR`. |
| `--config KEY=VALUE` | Override one configuration value. Repeatable. |
| `--locked` | Fail if `pllvm.lock` is missing or does not match the manifests. |
| `--frozen` | Shorthand for `--locked --offline`. |
| `--offline` | Do not access the network. |
| `--quiet` | Suppress progress output. |
| `--color <mode>` | `auto`, `always`, or `never`. |
| `--keep-going` | Continue with remaining work after a target fails where supported. |
| `--message-format <format>` | `human` or `json` for `build`, `check`, `run`, `test`, and `bench`. |

Environment variables mirror the main settings: `PLLVM_TARGET_DIR`,
`PLLVM_TARGET`, `PLLVM_JOBS`, `PLLVM_OFFLINE`, and `PLLVM_COLOR`.

## JSON messages

With `--message-format json`, build commands write one JSON object per line to
standard output. Human diagnostics, including progress and runner output, go to
standard error. Every object has a `reason` field:

| Reason | Fields |
|---|---|
| `target-started` | `package_id`, `manifest_path`, `target` |
| `target-finished` | `package_id`, `manifest_path`, `target`, `success`, `status`, `fresh`, `filenames`, `executable` |
| `build-finished` | `success`, `target_directory` |

`status` is `built`, `cached`, `checked`, or `failed`. `target` contains `name`,
`kind`, and `src_path`. `filenames` lists compiler artifacts such as the binary
and generated header; `executable` is set for runnable targets. For example:

```json
{"reason":"target-started","package_id":"app 0.1.0 (path+file:///src/app)","manifest_path":"/src/app/pllvm.toml","target":{"name":"app","kind":["bin"],"src_path":"/src/app/src/main.pll"}}
{"reason":"target-finished","package_id":"app 0.1.0 (path+file:///src/app)","manifest_path":"/src/app/pllvm.toml","target":{"name":"app","kind":["bin"],"src_path":"/src/app/src/main.pll"},"success":true,"status":"built","fresh":false,"filenames":["/src/app/build/dev/app"],"executable":"/src/app/build/dev/app"}
{"reason":"build-finished","success":true,"target_directory":"/src/app/build"}
```

See [Packages](packages.md) for manifests and build profiles, and
[Toolchain](toolchain.md) for compiler-level target options.
