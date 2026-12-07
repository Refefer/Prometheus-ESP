# Bug report 07 — Security audit (attack surface)

Trimmed 2026-12-06: findings fixed or rejected as of `f772a48` have been removed.
What remains is still open. Line numbers are against `a137b68`.

## 10. LOW — `strncpy(dst, src, N-1)` with no follow-up NUL in the poller's copies. **CONFIRMED fragile, not exploitable today**

`main/poller.c:320`
```c
strncpy(w->sc_child_label[slot], key, POLLER_CHILD_LABEL - 1);
```
also `poller.c:1106` (`strncpy(ep->url, ce->url, sizeof(ep->url) - 1);`), `:517`, `:542`. These are safe *only* because every destination is `heap_caps_calloc`'d (`poller.c:1089`) or `memset`'d (`poller.c:1175`), and because `child_label_of` caps output at 19 chars. Contrast `main/ui_endpoints.c:353-354`, which does it correctly. Any refactor that reuses a non-zeroed slot turns this into a NUL-less string flowing into `strcmp`/`url_hash`/`host_of`.

**Fix:** use `safe_copy()` (`main/ui_fmt.c:35-43`), which already terminates correctly.

---
