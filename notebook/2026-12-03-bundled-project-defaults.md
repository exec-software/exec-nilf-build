# Project output selection · 3 December 2026

`nilbuild build` and `nilbuild run` default to a binary-NIL bundle.
`--target vm` selects the same backend. `--no-bundle` selects loose text
NIL and also works with `build --target all`. Reject that switch with
native-only and non-build/run commands. Test-runner targets are unchanged.

| Project field | Windows | Linux and macOS |
| --- | --- | --- |
| `vmOutput` | `name.exe` | `name` |
| `nativeOutput` | `name.native.exe` | `name.native` |
| `nilOutput` | `name.nil` | `name.nil` |

Fixed staging names keep a project’s literal name independent of extension
inference. Fingerprint the exact runtime stub and pass it through the
compiler’s `--interpreter` option. A bad explicit override must fail.
Replacing the stub invalidates reuse even at equal size and timestamp.
Loose NIL has separate state and can build without a stub. The installed
project tests passed 97 checks for each library form.

---

Source record · NIL Framework `22516aa` · `notebook/2026-12-03-bundled-project-defaults.md`
