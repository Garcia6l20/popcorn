# Build

popcorn builds with pcons, a Python build system that generates Ninja files. The entry point is
`pcons-build.py` at the repository root. It reads helpers from `popcorn_build/`.

```sh
uv run pcons -B build -j10
```

## Requirements

`popcorn_build/config.py` refuses to configure without these:

- g++ 16.1 or later as `g++`, using `-std=gnu++26 -freflection -fcontracts` and
  `-Werror` with a fixed set of warnings.
- cmake, to build Unicorn, and ninja.
- Python 3.14 with its development headers.

arm-none-eabi-gcc is optional. Without it the tests and examples use their committed
prebuilt ELFs.

## Variants

`--variant` picks `release`, the default, `debug`, `asan` or `tsan`. The asan and tsan variants
compile with the sanitizer and build the native tests only: the Python extensions are skipped,
so the Python tests run in the release or debug build. The asan variant also builds with
`-fsanitize=undefined` and `-fno-sanitize-recover=undefined`, so an undefined construct aborts the
test program that hits it. The `null`, `nonnull-attribute` and `returns-nonnull-attribute` checks
are off, because GCC 16.2.1 cannot compile the sources with them.
An LTO build is on by default for a wheel build only, `POPCORN_ENABLE_LTO` switches it.

## The version

The version comes from the git tag through setuptools_scm, with `version_scheme =
"guess-next-dev"` and `local_scheme = "no-local-version"` under `[tool.setuptools_scm]`. A commit
tagged `v0.1.0` builds `0.1.0`. A later commit builds the next patch version with a dev segment
that counts the commits since the tag, `0.1.1.dev3`. The version has no local segment, so every
wheel is accepted by an index. Only tags of the form `v<version>` count, so tags such as
`fold-r12-pre` never reach the version (`[tool.setuptools_scm.tag]`). At a tagged commit, a
modified tracked file gives the next dev version, `0.1.1.dev0`. Untracked files leave the version
unchanged.

`popcorn_build.version.popcorn_version` computes it for the wheel and sdist metadata, `sdk.json`,
`popcorn.version()` and `pcons-build.py`. `python -m popcorn_build.version` prints it.
`[tool.pcons] version-provider` names it for `pcons.pyproject`, which calls it with the project
directory when `[project].version` is dynamic.

- `SETUPTOOLS_SCM_PRETEND_VERSION` sets the version for a tree without git metadata. The Docker
  build passes the version the workflow derived from the tags this way.
- An sdist carries its version in `PKG-INFO`, so a wheel built from it has the same version and
  needs no git. pcons reads `PKG-INFO` before it calls the version provider, so in a tree that has
  one the `PKG-INFO` version wins over `SETUPTOOLS_SCM_PRETEND_VERSION` in the package metadata.
- A source build from an sdist has no git checkout of `third_party/unicorn`, so it needs
  `POPCORN_UNICORN_COMMIT` set to the commit the submodule pins.
- `uv sync` rebuilds the editable install after a new commit or tag, through `cache-keys` in
  `[tool.uv]`.

The version reaches the native code through the generated header `popcorn_version_string.hpp`,
which only `native/src/core/version.cpp` includes. The plugin ABI tag carries the release segment,
`popcorn_build.version.release_version`: `0.4.1` for `0.4.1.dev26` and for the release `0.4.1`.
The generated SDK header `build_info.hpp` defines it as `POPCORN_ABI_VERSION`. A new commit
recompiles `version.cpp` and relinks what links it, the plugins and the tag stay the same. The
next release, or the next base version after a tag, changes the tag: a plugin built before it is
rebuilt or refused, like one built against other headers. pcons reads the version when it
generates the build, so a commit reaches `popcorn_version_string.hpp` at the next regeneration.

## What gets built

```mermaid
flowchart TD
    D[deps.toml<br/>fetch and checksum] --> C[configure]
    S[third_party submodules<br/>unicorn, reflex] --> C
    C --> L[libpopcorn_*.so and static twins]
    C --> E[extensions _core, _obs,<br/>devices._native]
    C --> P[staged python package]
    C --> T[native tests and firmware]
    L --> E
    P --> SDK[SDK tree and sdk.json]
    L --> SDK
```

- The shared libraries and their static twins, see [Architecture](architecture.md). A target
  that reaches both flavours of a library fails the build, `check_core_links` enforces it.
- The extensions and their `.pyi` stubs, generated with nanobind's stub generator into
  `build/popcorn`. The staged Python package lands in the same directory, so `build/popcorn` is
  the importable package. Documentation tools read it from there.
- `popcorn-describe-schema` and `popcorn-regs-gen`, build-time tools that write the part
  description schema and the Arm register definitions.
- The plugin SDK under `popcorn/sdk/`: the public headers, the nanobind runtime archive and
  `sdk.json`, which names the compiler and flags a plugin must build with.
- With tests on, the native doctest programs, the header check and the test firmware. With
  examples on, each example's firmware.

## The ABI tag and the SDK digest

`popcorn_build/sdk.py` hashes the public headers under `native/include/popcorn` and every reflex
header they reach. The digest is the `;sdk` field of the plugin ABI tag, so a plugin built
against other headers is refused even when the version string is unchanged. The header list is
read when pcons configures, so a new header joins the digest at the next configure.

The digest covers each header's text after the compiler strips the comments. A directive line,
with its backslash continuations, keeps its ending newline and every other run of ASCII
whitespace, newlines included, is one space. The compiler runs
`g++ -fpreprocessed -dD -E -P -x c++ <header>`, which keeps directives and expands no macro or
include, so the text does not depend on include paths. The pcons build passes its C++ compiler to
`popcorn_build.sdk`, tests and direct callers use `g++` from `PATH`. A missing compiler, a failing
run or non-UTF-8 output stops the build with an error. Comments, doxygen blocks, indentation, line
breaks and blank lines do not reach the digest, so a documentation or clang-format edit keeps it
and keeps built plugins valid. Inline and template bodies, private members, default arguments,
macros, string literals and the spelling of operators and spaces count, so `a+b` and `a + b`
differ, `#define F(x)` and `#define F (x)` differ, and `#define A 1` followed by a line `B`
differs from `#define A 1 B`. Editing any of them changes the digest and makes dev plugins
rebuild. The compiler consumes `#pragma once`, `push_macro`, `pop_macro`, `GCC poison`,
`GCC system_header` and `GCC warning` under `-fpreprocessed`, so these pragmas are not in the
digest.

## Dependencies

`deps.toml` lists the sources that are fetched: URL, SHA-256, version and build mode. Fetching
goes through pcons' `fetch_package` and lands in `build/deps` with a description in
`build/pkg`. Unicorn and reflex are git submodules instead. Unicorn is built with CMake and
cached by its commit.

Two flags in an entry change when it is fetched:

- `firmware = true`: the package is used by test firmware only and is fetched only when
  arm-none-eabi-gcc is on PATH.
- `docs = true`: the package is used by the documentation build only. A configure never fetches
  it. The docs stage does.

## Firmware

`popcorn_build/firmware.py` builds the test firmware with the cross toolchain, or falls back to
the committed ELF in `prebuilt/`. When both exist, a
`firmware-check-<name>` target fails if the loadable content of the built ELF differs from the
committed one, so a source change that is not copied over is caught. The examples build the same
way with `popcorn_build/examples.py`, as an STM32 Cube project would.

Each CPU preset, `cortex_m33`, `cortex_m3` and `cortex_m4f`, builds in its own environment under
`build/firmware`, `build/firmware-m3` or `build/firmware-m4f`. A `Chipset` names its preset.

## The documentation build

```sh
uv run pcons -B build
uv run python -m popcorn_build.docs
```

The reference reads the package from `build/popcorn`, so the native build comes first. The docs
stage then:

1. Regenerates the support pages into `docs/support/generated`, the limits pages from the
   `@limits` blocks of the model class docs included.
2. Builds the SDK reference. Without doxygen on PATH it prints one warning, writes a stub page
   and fetches nothing, so it needs no network. With doxygen it first fetches the
   doxygen-awesome-css theme, which needs network access the first time. The download is kept
   in `build/deps`, so a later run works offline. If the fetch fails it prints one warning and
   doxygen keeps its default style. Then it runs doxygen on the SDK headers and writes the HTML
   to `docs/reference/sdk/api`. Any doxygen warning, an undocumented declaration included, fails
   the stage.
3. Runs `zensical build --strict` and fails on a griffe docstring warning.

The documentation dependencies are the `docs` dependency group of `pyproject.toml`.

## Build variables

A pcons build defaults both variables to `ON`. A wheel build, `uv build --wheel` or `pip install`,
defaults both to `OFF` and compiles the package only: pcons sets `PCONS_BUILD_WHEEL` in a wheel
build. The editable install of `uv sync` does not set it, so it configures `build/` with both `ON`.
An explicit value wins in both modes.

| Variable | Default | `OFF` skips |
| --- | --- | --- |
| `POPCORN_BUILD_TESTS` | `ON`, `OFF` in a wheel build | native tests, test firmware, the header check, `popcorn_testing._smoke`, the firmware packages of `deps.toml`, but doctest is still fetched |
| `POPCORN_BUILD_EXAMPLES` | `ON`, `OFF` in a wheel build | example firmware, and the firmware packages when tests are off too |

Each takes a pcons boolean: `1`, `on`, `yes`, `true`, `y` or `0`, `off`, `no`, `false`, `n`, in any case.
Anything else stops the configure.

pcons keeps a `KEY=value` variable in the build directory. `pcons run check` passes both `ON` itself.

The `release` variant, the default, builds Unicorn with `UC_LOAD_HELPER_NO_STACK_PROTECTOR`.
It drops the stack protector from Unicorn's guest load helper. The `debug`, `asan` and `tsan` variants and a Unicorn build outside popcorn keep it.
