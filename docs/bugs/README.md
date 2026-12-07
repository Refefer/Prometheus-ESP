# Open items from the QA sweep of 2026-12-06

Eight read-only reports audited the firmware at `a137b68`. The findings that were
confirmed were fixed in `98e5223..f772a48`; those and the ones judged not to be
bugs have been removed from this directory. What is left is below. Line numbers
in the reports are against `a137b68`.

## Still open

| Item | Report | State |
|---|---|---|
| LVGL task stack headroom on the theme-change path | [05 §9](05-ui-tiles.md) | Suspected; not measured |
| `s_front` may point mid-framebuffer for `/screenshot` | [08 §23](08-contracts.md) | Suspected; not investigated |
| README memory baseline does not add up | [08 §15](08-contracts.md) | Real; needs re-measuring |
| `strncpy` copies in the poller with no follow-up NUL | [07 §10](07-security.md) | Fragile, not exploitable today |
| Inline-keyboard path is dead code | [04 §12](04-ui-core.md) | Left in place |
| QIO request in `sdkconfig.defaults` is inert | [08 §21](08-contracts.md) | Left in place |
| Display-init failures are asserts | [05 §8](05-ui-tiles.md) | Left on purpose: no display, nothing to degrade to |

## Fixed, not yet seen working on the glass

These need a person at the panel; the code is in, the behaviour is unobserved.

- Closing the metric browser while a scan is running.
- Layout switch saving unsaved changes as `autosave`.
- Bar tile track colour.
- Setup wizard: join timer on page change, scan flag when the task cannot start.

## Found while testing the fixes

- Internal heap low-water mark fell from 86 K to 65 K under 40 rapid config
  pushes with `/status` and `/metrics-seen` running alongside; it recovered.
- After a credential is stored with `POST /endpoints/<id>/auth`, the endpoint
  keeps its failure backoff, so the first retry can be up to 96 s away at a 3 s
  poll.
