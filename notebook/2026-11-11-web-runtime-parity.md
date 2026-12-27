# Darwin tool identity and cache reuse · November 2026

Inspect every tool slice, including the arm64e launcher, and consider
existing candidates from merged runpaths. A non-linkable SDK executable
or bundle can be omitted only if every slice is structurally valid.
Unknown, malformed or mixed images disable reuse.

Use the dyld UUID map to locate backing files and hash the selected bytes.
A UUID alone cannot identify a reusable build. Memoize common tools within
the collection pass, keeping sources, aliases and fresh verification
independent. Scope SQL library environment changes to execution and the
combined JIT route. Ordinary compilation and assembly retain their original
environment.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-11-web-runtime-parity.md`
