# NIL-0313: Keep project builds isolated by source target and artifact kind

- **Status** Implemented January 1, 2027
- **Scope** `nilbuild check` and `nilbuild build` in `exec-nilf-build`

## Context

A project can select different source for different operating systems
and processors. If analysis sees the host branch while compilation sees
a target branch, the reported imports and cached inputs can be wrong.
Sharing a filename can also replace a working host program or a different
platform's object before the new result is ready.

## Decision

Use the compiler's source target parser for one explicit
`--cfg-target=OS/ARCH`. Forward the canonical spelling during project
analysis, compilation and post-build input verification. Apply it to the
entire reference graph. Targeted checks visit dependencies before users.
Machine-readable checks emit one report for the first failure or the root.

Allow this switch on ordinary project checks, explicit loose NIL builds
and `build --target object`. Require the switch for an object build.
Only a matching compiler can select the object format and machine code.
The driver never links, bundles, invokes an interpreter or executes a
targeted result. Existing guarded commands keep their host-only contract.

Store outputs and state under `<outputDirectory>/<platform>-<architecture>`.
Select `.obj` for both Windows MSVC and MinGW. They use separate
`windows-x86_64` and `windows-gnu-x86_64` directories on x86-64. Other object
targets use `.o`. Loose NIL keeps `.nil`. Use a single plan for output locks, consumed-input checks, reference
digests, compilation and printed artifact paths. Continue to stage privately
and publish only after checking inputs again. Cache identity includes the
canonical target and artifact kind. A host build keeps its original paths.

Accept `--general-regs-only` only for an `anomalous/x86_64` object build.
This flag changes machine code generation. Forward it to each object
compilation and include the effective setting in the object cache key.
Analysis and input verification continue to use the same source target.

## Tradeoffs

This costs one directory per selected target and extra analysis for
explicit checks with project references. Aliases such as `darwin/aarch64`
and `macos/arm64` share an output and cache entry. Choosing a source branch
is possible even when the compiler lacks a matching object backend.
The destination SDK, runtime, linker and execution tests remain separate.

## Verification

Use a paired SDK with the following commands in a sample project.

```sh
nilcompiler --list-targets
nilbuild check --cfg-target=macos/arm64 --format json
nilbuild build --no-bundle --cfg-target=darwin/aarch64
nilbuild build --no-bundle --cfg-target=macos/arm64
nilbuild build --target object --cfg-target=macos/arm64
```

The loose builds print the same path and reuse a valid artifact when
compiler identity is complete. With the matching backend, inspect the
Mach-O object for arm64 and confirm both files remain present. Check a
failure in a referenced project, then confirm the prior output survives.
Without the backend, object emission must fail without host fallback.
Verify that `run`, `test`, bundles and guarded builds reject the override.

For the Anomalous target, build an integer-only program with and without
`--general-regs-only`. Switching the flag must rebuild the object. Repeating
the same settings permits reuse. Check the compiler arguments to confirm
that only object emission receives the register option. Verify that both
Windows profiles retain their own `.obj` file.
