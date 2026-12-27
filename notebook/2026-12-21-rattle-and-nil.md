# Feature switches and project reuse · 21 December 2026

Apply the same effective language switches during dependency discovery,
analysis and compilation. Reordering equivalent switches should preserve
reuse. Disabling proofs must prevent reuse of a successful build containing
a declared contract. The [project fixture](https://github.com/exec-software/exec-nil-framework/blob/master/tests/tools/feature_project_options.py)
also checks discovery and preservation of earlier results.

---

Source record · NIL Framework `22516aa` · `notebook/2026-12-21-rattle-and-nil.md`
