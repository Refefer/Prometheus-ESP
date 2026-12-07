# Bug report 05 — UI tiles, themes, widgets, LVGL port

Trimmed 2026-12-06: findings fixed or rejected as of `f772a48` have been removed.
What remains is still open. Line numbers are against `a137b68`.

### 8. LOW — `lvgl_port.c:94, 205, 209, 213` — display-init failures are asserts, i.e. a reboot loop with no diagnostic

```c
 94:    assert(buf1);      // heap_caps_malloc of the strip buffer
205:    assert(disp);       // lv_disp_drv_register
209:        assert(indev);
213:    assert(lvgl_mux);
```

`sdkconfig` has `CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_ENABLE=y` (`:604`) and `CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y` (`:1301`), so a transient allocation failure at boot is an abort → reboot → same failure, forever, with nothing but the assert text. The caller wraps this in `ESP_ERROR_CHECK` (`waveshare_rgb_lcd_port.c:178`), so there is no chance to degrade. Related: `tick_init()` (`lvgl_port.c:170-179`) creates its `esp_timer` into a function-local handle that is never stored, so it can never be stopped.

**Fix:** return `ESP_FAIL` from `lvgl_port_init` on these paths instead of asserting, and let the caller log and continue without a display.

---

### 9. SUSPECTED — `lvgl_port.h:29-32` — the LVGL task's stack headroom is thin on the theme-change path

The header's own comment says the measured high-water mark "left under 2KB of headroom" out of `10 * 1024`. The deepest nesting on that task is `lv_timer_handler` → `ui_restyle` (`main.c:767`) → `build_dashboard` → `build_tiles` (`main.c:352`), which puts `tile_inst_t *keep[12]`, `tile_spec_t had[12]`, `tile_spec_t want[12]` and `int adopt[12]` on the stack (`main.c:376-385`) — roughly 1.1 KB for `tile_spec_t` at ~40 B — and `dashboard_tick` separately adds `char buf[192]` via `label_set_fmt_if_changed` (`ui_widgets.c:22`) plus `ESP_LOGI`'s `vsnprintf` frame. I could not measure the actual peak from a read-only sandbox, so I am not calling this a confirmed overflow — but it is the one path where the file's own stated margin is least comfortable, and it is worth an `uxTaskGetStackHighWaterMark` check after a theme change with 12 tiles.

---
