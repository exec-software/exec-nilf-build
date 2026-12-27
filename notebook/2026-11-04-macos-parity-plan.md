# Darwin incremental builds · November 2026

Track `compilerFilesComplete` independently of the source dependency set.
A complete source graph cannot establish tool identity. Recheck the chosen
compiler, helpers and libraries after execution. Stale or incomplete
identity prevents cache reuse. A changed selection must be visible before
publishing a result.

The Intel `0c88d2f` retry still had one cache failure. See the later
[Darwin collector work](2026-11-11-web-runtime-parity.md) for the
shared-cache and SDK-image checks.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-04-macos-parity-plan.md`
