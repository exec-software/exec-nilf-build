# NIL Build

Build and run projects described by NIL project manifests.

The project reader uses the framework’s NILData implementation. Platform-specific toolchain discovery is tested alongside the SDK.

## Portable source labels

Use `--source-prefix-map=FROM=TO` with `build` or `run` to give source
locations in compiled artifacts a portable name. Repeat the option for
each source root. For example, from a project directory on a POSIX host,
with `NIL_SDK` set to the installed SDK directory, run

```sh
nilbuild build --target all --sdk "$NIL_SDK" \
  "--source-prefix-map=$(pwd -P)=app" \
  "--source-prefix-map=$(cd "$NIL_SDK/nilstd" && pwd -P)=sdk/src"
```

`FROM` is an absolute source directory. Use a relative, slash-separated
label for `TO`, such as `app` or `sdk/src`. Keep each mapping in one
argument. The compiler validates the mapping. Analysis and diagnostics
keep local paths. Changing the mappings or their order triggers a rebuild.

## Component references

- [Engineering notes](notebook/README.md)
- [NIL-0022: Incremental project builds and NILData configuration](docs/design/NIL-0022-incremental-project-builds.md)
- [NIL-0032: Source packages](docs/design/NIL-0032-source-packages.md)
- [NIL-0243: Source prefix maps for project builds](docs/design/NIL-0243-source-prefix-map.md)
- [nypm: Ny package-manager proposal](docs/design/nypm.md)
- [Packages](docs/tools/packages.md)
- [Projects and the default analyzer](docs/tools/projects.md)

## Source package

[NIL Framework](https://github.com/exec-software/exec-nilf) mounts this
unit at `nilbuild`. The [Execute project](djinn.nilf-build.nildata) and
[version](version) identify the source archive independently of SDK releases.

With the [Execute starter kit](https://github.com/exec-software/exec) CMake
driver installed, set `DJINN` to its `.execute/djinn.an` launcher. Run these
commands from this repository to inspect the unit and package its sources.

```sh
"$DJINN" inspect --project .
"$DJINN" package --project .
```

Find the archive in `.execute/djinn-void/packages/`. For integration testing,
use a framework checkout that pins this revision. The CMake target is `nilbuild`.
Run the following from the framework root with its build prerequisites installed.

```sh
python3 scripts/nilf_units.py verify
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --target nilbuild
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
```

See the [source packaging decision](docs/design/NIL-0181-version-framework-source-units.md)
for provenance and compatibility checks. Submit source changes here and
update the framework pin in a separate review.

[Contributors](contributors.md) · [MIT license](LICENSE) · [Security](SECURITY.md) · [Support Execute Software on Ko-fi](https://ko-fi.com/execsoftware)
