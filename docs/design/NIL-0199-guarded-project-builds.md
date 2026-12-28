# NIL-0199 · Guarded project and standalone builds

- **Status** Proposed
- **Scope** Linux workspace operations in `exec-nilf-build`

## Context

A desktop may receive a directory selection long before a user opens a
project. Discovery, project references and outputs need to remain within
that selection. Debug sessions need their own source-mapped artifact and
a standalone source file may have no manifest. The existing project CLI
also builds portable VM bundles, resolves Git packages and supports native
and VM targets in one invocation.

## Decision

Make workspace checking explicit with `--workspace-root`. Treat the
selected directory identity as part of guarded initialization, standalone
files, native runs and debug sessions. Check the root and the selected
paths again around compiler work. Keep owner-only debugger artifacts
separate from normal outputs. Publish native output from a verified
staging directory and run the verified descriptor. Snapshot standalone
inputs and use sealed artifact bytes when running them.

Use loose NIL in a guarded VM workspace. Its project description reports
`<name>.nil` for the VM and `<name>` for native code. Apply that choice
to project references, cache keys, locking and publication. Outside a
workspace, keep the default VM bundle, `--no-bundle`, the `.native`
suffix and normal package fetch and lock behavior. Preserve feature flags
and Hivemind entry points across the build and analysis paths.

Refuse nonempty package dependencies before resolving them in a guarded
workspace. Resolution can use Git, update a user-wide cache and create a
lock file outside the builder's checked operations. Local project
references use the same guard throughout the graph.

## Tradeoffs

The two modes can use the same basename for different executable types.
Use the mode-specific description and separate output directories when
retaining both. Guarded native publication always rebuilds. Workspace
checks constrain project paths during a build. Running a program still
requires the caller to choose an appropriate execution environment.

## Verification

Configure the framework with `BUILD_TESTING=ON` and build the compiler,
interpreter, project driver and debugger. Enable LLVM to also exercise
the ELF route. From the framework root, run

```sh
ctest --test-dir build --output-on-failure -R '^nilbuild[.](workspace-|package-contract|project-contract|feature-project-options)'
```

The workspace layout fixture checks both naming modes and verifies that
guarded package requests leave Git, the lock and the package cache alone.
The project and standalone fixtures cover root identity, project creation,
VM and native builds, debugger maps and cancellation.
