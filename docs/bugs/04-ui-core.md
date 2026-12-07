# Bug report 04 — UI core: browser, endpoints, formatting, keyboard, layouts

Trimmed 2026-12-06: findings fixed or rejected as of `f772a48` have been removed.
What remains is still open. Line numbers are against `a137b68`.

## 12. LOW — the whole inline-keyboard path is dead code, and would leak a shrunk page if wired up

**`main/ui_kbd.c:228-234`** (`ui_kbd_attach`), with state at **`:81-82`**, restore paths at **`:170-173`**, **`:182-185`**, **`:217-226`**

`grep -rn "ui_kbd_attach" main/ components/` finds only the declaration (`ui_kbd.h:63`) and the definition. All seven text-entry sites use `ui_kbd_edit` (`ui_browser.c:726`, `ui_endpoints.c:218/373/400`, `ui_layouts.c:223`, `ui_panelcfg.c:525`, `ui_setup.c:258`), so `ta_focus_cb`/`ta_defocus_cb` and the `s_inline_page`/`s_inline_h` state machine are unreachable. Latent defects if anyone calls it: `s_inline_page` is only overwritten when `page != s_inline_page` (`:207-210`), so focusing field A on page P1 then field B on page P2 without an intervening DEFOCUSED loses P1's height forever; and `ta_defocus_cb`'s restore is gated on `lv_keyboard_get_textarea(s_kb) == target` (`:220`), which is false for every defocus after any `kb_hide()` — `kb_hide` NULLs the textarea at `:124`. `ui_kbd.h:61-63` still documents `page` as required while `:230-231` casts it to void.

**Fix:** delete the inline path, or finish it (clear `s_inline_page` on `LV_EVENT_DELETE` of the page, and restore from a saved height rather than comparing against the keyboard's textarea).

---
