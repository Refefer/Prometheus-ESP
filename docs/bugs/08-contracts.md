# Bug report 08 — Cross-module contracts & build integrity

Trimmed 2026-12-06: findings fixed or rejected as of `f772a48` have been removed.
What remains is still open. Line numbers are against `a137b68`.

## 15. LOW-MEDIUM — `README:662-676` memory baseline decomposes its own numbers incorrectly

```
SRAM 301K   PSRAM 6166K free (largest block 6016K)
```
> "Of the 8 MB of PSRAM, ~2 MB is already committed: two 800x480x2 framebuffers (1.5 MB) **plus the app's `.text`/`.rodata`, which live in PSRAM** because of `CONFIG_SPIRAM_FETCH_INSTRUCTIONS` / `CONFIG_SPIRAM_RODATA`."

`sdkconfig.defaults:15-17` puts `.text`/`.rodata` at "**~1.6MB of PSRAM**", and `build/prometheus_panel.bin` is 1,589,488 B. 1.5 MB + 1.6 MB ≈ **3.1 MB**, not ~2 MB. The measured 2026 K used (8192 − 6166) can only account for the framebuffers plus ~500 KB of heap — `.text`/`.rodata` is a *reserved linker region*, not heap, so `heap_caps_get_free_size(MALLOC_CAP_SPIRAM)` never sees it. The README's own measurement disproves its own explanation, and the advice at `:673-675` ("watch this number as the binary grows, since `.text` in PSRAM scales with it") is therefore unactionable against the stated baseline.

**Fix:** re-measure and separate "heap committed" from "PSRAM reserved by the linker".

---

## 21. LOW — `sdkconfig.defaults:9`'s QIO request is inert

`sdkconfig.defaults:9` sets `CONFIG_ESPTOOLPY_FLASHMODE_QIO=y`, but the generated `sdkconfig:552,557-558` resolves:
```
CONFIG_ESPTOOLPY_FLASH_MODE_AUTO_DETECT=y
CONFIG_ESPTOOLPY_FLASH_SAMPLE_MODE_STR=y
CONFIG_ESPTOOLPY_FLASHMODE="dio"
```
so the image header advertises DIO while the defaults ask for QIO. Harmless (auto-detect wins), but the QIO line has no effect and a clean rebuild would silently differ from the checked-in `sdkconfig`.

---

## 23. SUSPECTED — `s_front` may point mid-framebuffer, making `/screenshot` read past its end

**`main/lvgl_port.c:43-47`** · **`main/webcfg.c:703-704`**

```c
if (lv_disp_flush_is_last(drv)) {
    esp_lcd_panel_draw_bitmap(...);
    s_front = (const uint16_t *)color_map;
```
`s_front` is captured from the *last* flush's `color_map`. In LVGL v8 direct mode that is normally the framebuffer origin, so the shipping screenshots are correct — but if LVGL ever splits a refresh cycle, the last flush's `area` is a sub-region and `color_map` points **into the middle** of the buffer. `webcfg.c:704` then does `memcpy(out + HDR, fb, pixels)` with `pixels = 800*480*2 = 768,000` — reading up to 768,000 bytes **past the end of a 768,000-byte framebuffer**. I could not construct a reachable split-refresh trigger, so this is SUSPECTED, not CONFIRMED. The lock discipline itself is correct (`lvgl_port.h` "Hold the LVGL lock while reading it" is honoured at `webcfg.c:695-705`).

**Fix:** capture the framebuffer *base* from `esp_lcd_panel_get_frame_buffer` once at init rather than from `color_map` in the flush callback.

---
