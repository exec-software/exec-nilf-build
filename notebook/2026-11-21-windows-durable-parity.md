# Windows cache inputs and workspace depth · 21 November 2026

Include the Windows security import library in the native toolchain input
closure. Check a content change with the timestamp restored, then remove
the library and require the cache to reject reuse.

An installed qualification exposed a separate path-budget problem. With
a 224-character parent, a native probe created a 245-character final path
but failed at 263 and 266. Use a shallow execution workspace and verify
the retained evidence copy independently. This harness correction left
production path semantics unchanged.

---

Source record · NIL Framework `22516aa` · `notebook/2026-11-21-windows-durable-parity.md`
