# NIL-0305: Select test providers from a project

- **Status** Implemented January 1, 2027
- **Scope** `nilbuild test` in `exec-nilf-build`

## Context

Projects need the same named service replacements as standalone tests.
Rebuilding the command manually risks using a different SDK or import graph.
An explicit project selection could also change a recorded failure.

## Decision

Allow repeated `--provider NAME` and a single `--services` on
`nilbuild test`. Forward them to `niltest run` as separate arguments.
Keep provider validation and sorting in the runner. Preserve project
paths, language options and target selection.

Extend the [project replay contract](NIL-0299-project-replay.md) so
`--replay` rejects explicit providers. A replay token carries the complete
selection. The service report describes the current build, so accept
`--services` with or without replay.

## Tradeoffs

The project driver remains independent of token versions and provider
syntax. It requires a matching runner and compiler. Providers apply to
one test invocation and never persist in project manifests or build outputs.

## Verification

Run the following with testing enabled in a paired framework checkout.

```sh
ctest --test-dir .execute/djinn-void/cmake --output-on-failure --no-tests=error -R '^nilbuild[.]project-replay$'
```

The fixture checks default and selected implementations on the VM and,
when enabled, the native route. A replay must restore both named providers
and a fixed clock. The fixture checks identical service reports, conflicting
selections and attempts to use test controls in ordinary builds.
