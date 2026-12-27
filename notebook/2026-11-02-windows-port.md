# Establishing Windows cache identity · November 2026

A reusable MSVC result needs the selected driver, helpers, search paths,
libraries and recursively selected `DEFAULTLIB` dependencies. Re-resolve
the inputs after the build. Incomplete or changing identity prevents reuse.

The collector checked the system `apphelp.dll` directly. A signed alias
could qualify only for the exact file. A changed copy with the original
size and modification time had to invalidate identity. Three repeats after
a transient sharing error succeeded. Its cause remained uncertain.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-02-windows-port.md`
