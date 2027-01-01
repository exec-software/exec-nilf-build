# NIL-0308: Include refinement policy in project build identity

- **Status** Implemented January 1, 2027
- **Scope** Project builds in `exec-nilf-build`

## Context

A project compiled with integer ranges enabled can already have a complete
artifact set when a caller asks to disable the feature. Reusing that set
would skip the required diagnostic for an imported or local declaration.

## Decision

Forward `--refinements` and `--no-refinements` with the existing ordered
compiler options. Include the effective boolean in the feature object used
for the build key. The last setting wins. The default is enabled for every
new command. A disabled check rejects declarations that use the feature.

## Tradeoffs

Changing the setting may recheck a project with no ranges. Including the
setting in the existing key avoids a second scanner for transitive source
and compiled library interfaces. It also refreshes older cache entries
once without changing the project manifest.

## Verification

Run the following in a paired framework build.

```sh
ctest --test-dir .execute/djinn-void/cmake --no-tests=error --output-on-failure -R '^nilbuild[.]feature-project-options$'
```

The test checks option forwarding, builds a project with a ranged
record, then disables refinements with the previous artifacts present.
The compiler must run again and reject the declaration.
