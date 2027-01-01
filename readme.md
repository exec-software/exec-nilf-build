# NIL Build

Build and run projects described by NIL project manifests.

The project reader uses the framework’s NILData implementation. Platform-specific toolchain discovery is tested alongside the SDK.

Use `nilbuild check --cfg-target=macos/arm64` to check a target-specific
branch, including project references. [Targeted builds](docs/tools/projects.md#check-and-build-for-another-target)
can emit loose NIL or a relocatable object in a separate output directory.
Windows MSVC and MinGW each have their own `.obj` output. Anomalous x86-64
object builds can request `--general-regs-only`.

## Component references

- [NIL-0313. Isolate targeted project builds](docs/design/NIL-0313-target-builds.md)
- [NIL-0308. Include refinement policy in project build identity](docs/design/NIL-0308-refinement-cache.md)
- [NIL-0305. Select test providers from a project](docs/design/NIL-0305-project-providers.md)
- [Engineering notes](notebook/README.md)
- [NIL-0022: Incremental project builds and NILData configuration](docs/design/NIL-0022-incremental-project-builds.md)
- [NIL-0032: Source packages](docs/design/NIL-0032-source-packages.md)
- [NIL-0225 · Guarded project and standalone builds](docs/design/NIL-0225-guarded-project-builds.md)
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
