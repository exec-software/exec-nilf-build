# NIL-0243: Source prefix maps for project builds

- **Status:** Implemented
- **Scope:** `nilbuild build`, `nilbuild run` and the local artifact cache

## Context

Compiled applications can identify source locations in runtime messages
and profiling data. Absolute locations can expose a private checkout or a
temporary SDK directory. A project build needs the same control over those
labels as a direct compiler invocation. Reusing an artifact built with a
different mapping could silently ship the previous labels.

## Decision

Accept repeated `--source-prefix-map=FROM=TO` arguments on `build` and
`run`. Forward them in command-line order to each compilation in the
project graph, including referenced projects, bundled and loose VM output,
and native output. Keep them out of analysis so diagnostics, dependency
tracking and input checks continue to use real paths. Arguments following
`run --` still belong to the application.

The compiler validates the absolute source root and the portable label.
The label consists of nonempty components separated by forward slashes.
It excludes `.` and `..` components, backslashes, colons, equals signs and
control characters. For example, `sdk/src` is a valid label.

Hash the ordered argument list and each resolved directory as part of the
artifact's build key so retargeting an SDK symlink changes the key.
Omit it when empty so ordinary builds keep their previous compiler
arguments and cache inputs.

## Tradeoffs

Preserving spelling and order can rebuild an artifact for equivalent
mappings. It lets the driver follow the compiler's matching rules without
duplicating them. The option requires a compiler that understands it.
Source labels do not rewrite application string literals or build logs.

## Verification

Use a cacheable fixture that imports SDK code and records a source location.
Build both targets with the [two-root example](../../readme.md#portable-source-labels).
Check the compiled labels and run each output. Repeat the build and confirm
reuse, then change a label, reorder the maps and remove them in successive
builds. Each change must trigger compilation. Repeat with loose NIL.

Trace compiler arguments to confirm that both analysis passes omit the
maps and compilation receives each mapping once in order. Verify rejection
on `check` and `test`, rejection of the two-argument spelling, and compiler
errors for a relative root or an invalid label.
