# NIL-0299: Replay generated tests from a project

- **Status** Implemented December 31, 2026
- **Scope** `nilbuild test` in `exec-nilf-build`

## Context

A standalone `niltest` command can reproduce a failing input. A project
also supplies an entry point, imports, SDK location and compiler options.
Reconstructing those by hand makes it easy to test a different program.
The project's default VM target can also conflict with a recorded native
run and trigger an unnecessary interpreter lookup.

## Decision

Accept `--seed N`, `--trials N`, `--clock-ms N`, `--no-shrink` and
`--replay TOKEN` only on `nilbuild test`. Pass each option and value as
separate process arguments to `niltest run`. Keep the project directory,
resolved source graph options, compiler and report settings. The runner
validates numeric ranges, token contents and the discovered case.

A replay supplies its own test ID, input, route and clock. Reject explicit
`--target` (even `vm`), `--filter`, `--test-id` and the four other new
options alongside `--replay`. Omit the implicit target as well. Resolve
an explicit interpreter override relative to the caller as usual. Otherwise
let the runner discover the interpreter only for routes that need one.

## Tradeoffs

The driver need not understand the replay format, generate values or
maintain a second set of numeric limits. A matching runner is required.
When tools live in separate directories, automatic interpreter discovery
during replay starts beside `niltest`. Use `--interpreter PATH` to select
another installation. A replay uses the current checkout and dependencies.
It does not snapshot project sources or external state.

## Verification

With the paired framework build and testing enabled, run

```sh
ctest --test-dir .execute/djinn-void/cmake --output-on-failure --no-tests=error -R '^nilbuild[.]project-replay$'
```

The Ny fixture runs a passing property and records a failing one with a
fixed seed and clock. Replay must repeat just that failure with the same
input, route and timestamp. The fixture checks VM execution and adds
native execution when LLVM is enabled. On Linux it separates the builder
and runner from the interpreter and removes it from their search path.
It also checks conflicting options, use outside `test` and the runner's
structured error for an invalid trial count.
