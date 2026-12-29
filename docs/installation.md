# Installation and binary distributions

The native executable runs without Python, CMake, Ninja, Git or the source tree.
Scenarios and result paths are supplied by the caller; it does not search for
files in the build or installation directories.

## Install from source

Start in a RouteProof checkout. Building requires Git, CMake 3.25.2+, and a
C++20 compiler. Use GCC 12.5.0+, upstream Clang 18.1.8+, or Apple Clang
21.0.0+. CMake fetches the pinned dependencies. The example uses CMake's
default generator. Select Ninja with `-G Ninja` to use Ninja 1.11.1 or newer.

```sh
cmake -S . -B build/install -DCMAKE_BUILD_TYPE=Release
cmake --build build/install --config Release --parallel 4
cmake --install build/install --config Release --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
examples="$HOME/.local/share/routeproof/examples"
routeproof --version
routeproof validate "$examples/diamond-failures.yaml"
```

With a multi-config generator, omit `-DCMAKE_BUILD_TYPE=Release` at configure time.
The `--config Release` arguments select the configuration for build and install.

RouteProof and yaml-cpp use private precompiled headers to speed up builds.
To reduce build cache size or troubleshoot compiler issues, add
`-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON` to the CMake configure command.

Pass `-DBUILD_TESTING=ON` to enable the acceptance suite in a plain CMake build.
The test presets enable it by default. The suite and source workflow tools
require Python 3.9+. Tests that rely on Python assertions stop immediately
if optimization is enabled. Omit `-O` and `-OO` and unset `PYTHONOPTIMIZE`.

`--prefix` chooses the destination at installation time; `DESTDIR` staging and
the standard `CMAKE_INSTALL_BINDIR`, `CMAKE_INSTALL_DATADIR` and
`CMAKE_INSTALL_DOCDIR` settings are supported. Install rules copy the executable
and data, with no dependency headers, static libraries or development launcher.
Both the installed prefix and the executable can be relocated.

## Download an archive

Open [Binary distributions](https://github.com/saadshabir/RouteProof/actions/workflows/release.yml)
and choose a successful run for the desired revision on `main`. Sign in to
GitHub to download the artifact for your platform, for example
`routeproof-linux-x86_64`. Unzip the artifact to get the tarball and its
`.sha256` file. If the artifact has expired, build from source.

The [workflow](../.github/workflows/release.yml) also tests pull requests and
manual runs. Only a successful version-tag publication puts archives on
[GitHub Releases](https://github.com/saadshabir/RouteProof/releases).

| Archive suffix | Target |
| --- | --- |
| `linux-x86_64.tar.gz` | x86-64 Linux, Ubuntu 24.04 or compatible glibc 2.39+ |
| `linux-arm64.tar.gz` | ARM64 Linux, Ubuntu 24.04 or compatible glibc 2.39+ |
| `darwin-x86_64.tar.gz` | Intel macOS 15+ |
| `darwin-arm64.tar.gz` | Apple Silicon macOS 15+ |

Linux releases statically link the GCC C++ runtimes and still use the system
glibc. macOS releases use the system C++ runtime. These archives are unsigned.

From the directory containing both files, verify the checksum before extracting.
For example, on Linux, substitute the version and architecture in your filename.

```sh
sha256sum --check routeproof-0.1.0-linux-x86_64.tar.gz.sha256
tar -xzf routeproof-0.1.0-linux-x86_64.tar.gz
cd routeproof-0.1.0-linux-x86_64
export PATH="$PWD/bin:$PATH"
examples="$PWD/share/routeproof/examples"
routeproof --version
routeproof validate "$examples/diamond-failures.yaml"
routeproof routes "$examples/shared-downstream.yaml" --from r0 --to 10.0.2.1
```

On macOS use `shasum -a 256 --check FILE.sha256` and the `darwin` archive. You can
move the extracted directory afterwards, or copy just `bin/routeproof` into a
directory on `PATH`. Examples, schemas and licenses live under
`share/routeproof`; documentation is under `share/doc/RouteProof`.

## Package and verify locally

```sh
cpack --config build/install/CPackConfig.cmake -C Release -B build/packages
python3 tests/installation/check_install.py --archive build/packages/routeproof-0.1.0-darwin-arm64.tar.gz
```

CPack names archives using the project version, system and architecture, and
produces a `.tar.gz.sha256` checksum alongside each archive. Use the filename
printed by CPack for your platform. The smoke check relocates the archive into a
path containing spaces and exercises native commands with no tools on `PATH`.
The release workflow also hides the entire source/build checkout while checking
both a staged installation and the extracted archive.

## Source launcher and benchmarks

The development launcher `python3 tools/run.py` builds the Release executable
incrementally before dispatching commands. Custom presets and toolchains
should avoid using `PWD`, `OLDPWD`, `SHLVL`, `_` or `CODEX_TOOL_CALL_ID` as
build inputs. Changes to those variables alone skip reconfiguration.

`python3 tools/run.py test` enables the acceptance suite and forwards any
extra arguments to CTest. For example, `python3 tools/run.py test -j1 -R routing`
runs just the routing groups serially. An empty selection returns an error
by default. The launcher defaults to four test jobs. For clean builds,
`tools/verify_checkout.py` uses up to four test jobs based on `--jobs` and
runs sanitizer tests serially. Set `CTEST_PARALLEL_LEVEL` to override either
tool's test defaults.

Run benchmarks from a checkout with either command.

```sh
python3 tools/run.py bench --profile benchmarks/profiles/sparse-small.json --out results/bench
python3 tools/bench/run.py --binary /path/to/routeproof --profile benchmarks/profiles/sparse-small.json --out results/bench-other
```

The native `bench` command now prints these source-tool instructions and exits 2;
the Python harness is no longer embedded in the executable or installed. The
native `bench-sample` worker remains available without Python. Published
benchmark evidence still requires a Release build's CMake cache and source
provenance; testing an installed binary with `--allow-debug` is smoke-only. See
[benchmarks](benchmarks.md) for evidence requirements.
