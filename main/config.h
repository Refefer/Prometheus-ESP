/*
 * Persisted configuration: a versioned JSON document on LittleFS.
 *
 * Chosen over NVS blobs because the payload grows with the number of selected
 * series (hundreds is plausible), because LittleFS gives an atomic rename
 * over an existing file -- the primitive that makes "survives a power cut"
 * true rather than probable -- and because `cat /cfg/config.json` over serial
 * is a usable escape hatch on a device with no web UI.
 *
 * Secrets are deliberately NOT here; they live in NVS (see secrets.h), so
 * this file stays safe to dump, screenshot or paste into a bug report.
 */
#pragma once

#include "esp_err.h"

#include <stdio.h>
#include "ui_fmt.h"
#include "ui_tile.h"

#include <stdbool.h>
#include <stdint.h>

#define CFG_SCHEMA_VERSION   3
#define CFG_MAX_TERMS        4
#define CFG_MAX_ENDPOINTS    8
/* A screen holds twelve 1x1 cells, so it cannot show more than twelve panels.
 * Keeping the cap at the real limit matters: poller_snap_t carries every slot
 * and three static copies of it live in internal SRAM (GET /status borrows a
 * fourth from PSRAM for the length of the request). */
#define CFG_MAX_PANELS      12
#define CFG_MAX_SCREENS      6
#define CFG_URL_MAX        192
#define CFG_NAME_MAX        24
/* A selector is the series' rendered identity, labels and all. 160 left a
 * five-label container series twelve bytes of headroom, and one that did not
 * fit vanished from the browser without a word. */
#define CFG_SEL_MAX        256
#define CFG_TITLE_MAX       32
/* A term's legend name on a multi-line chart. Short because four of them
 * share one row of a 380px tile. */
#define CFG_TERM_LABEL_MAX  16

typedef enum { EP_TEXT = 0, EP_PROMAPI } ep_kind_t;

/*
 * How a panel combines two series into one number.
 *
 * Deliberately four fixed shapes rather than an expression language: these
 * cover hit rates, error rates, shares and headroom, which is essentially
 * every ratio anyone puts on a panel, and each is one tap to choose rather
 * than a formula to type on a touchscreen.
 */
/*
 * How the several series a term matches collapse into one number.
 *
 * This is the "sum by()" of the config: a term selects a set with its
 * selector (label values may be globs) and a reducer turns that set into a
 * scalar. RED_FIRST preserves the old behaviour of binding to whichever
 * series appeared first, which is occasionally what you want and is never
 * what you want by accident.
 */
typedef enum {
    RED_SUM = 0,
    RED_AVG,
    RED_MIN,
    RED_MAX,
    RED_COUNT,
    RED_FIRST,
} reduce_t;

/*
 * One operand of a panel.
 *
 * Each term is independently aggregated and independently rated, so
 * rate(sum(a)) and sum(rate(a)) are both expressible and the panel's two
 * sides can use different windows if that is genuinely what is meant.
 */
typedef struct {
    char      sel[CFG_SEL_MAX];  /* metric{label="value"}; * in a value globs */
    uint8_t   reduce;            /* reduce_t */
    uint8_t   agg;               /* agg_mode_t: AGG_LAST or AGG_RATE */
    uint16_t  window_s;          /* 0 = one poll interval (or all-time for q) */
    float     q;                 /* >0: histogram quantile instead of a value */
    /* Legend name when the panel draws each term as a line; "" derives one
     * from the metric name. Presentation only. */
    char      label[CFG_TERM_LABEL_MAX];
    /* chart_side_t: the axis this term's line reads against. Presentation
     * only, and only meaningful under OP_LINES, where the parser checks it. */
    uint8_t   side;
} cfg_term_t;

typedef enum {
    OP_NONE = 0,   /* single series */
    OP_SHARE,      /* a / (a+b)  -- cache hit rate, error rate */
    OP_RATIO,      /* a / b      -- ratio against a total or a capacity */
    OP_DIFF,       /* a - b      -- headroom */
    OP_SUM,        /* a + b      -- combined throughput */
    /*
     * Not a combination: every term is drawn as its own line on one chart.
     * Only a chart can show that, so the parser refuses it on any other kind
     * and the tile editor will not change the kind out from under it.
     */
    OP_LINES,
} panel_op_t;
typedef enum { AUTH_NONE = 0, AUTH_BEARER, AUTH_BASIC } auth_kind_t;

typedef struct {
    uint16_t    id;
    char        name[CFG_NAME_MAX];
    ep_kind_t   kind;
    char        url[CFG_URL_MAX];
    uint16_t    poll_s;          /* 0 => use device.poll_default_s */
    uint16_t    timeout_ms;
    auth_kind_t auth;            /* the secret itself is in NVS, keyed by id */
    bool        insecure_tls;
    bool        enabled;
} cfg_endpoint_t;

typedef struct {
    uint16_t    id;
    /*
     * No endpoint here: a panel reads whichever endpoint its screen is bound
     * to (config_panel_ep). Schema 2 carried "ep" per panel, which let one
     * screen mix endpoints; it is migrated onto the screen on load.
     *
     * Operands. A plain panel has one term; a derived panel has two and an
     * op. Schema 1 carried sel/sel_b/op/q/agg/window_s directly on the panel
     * and is migrated into this shape on load.
     */
    cfg_term_t  terms[CFG_MAX_TERMS];
    uint8_t     n_terms;
    panel_op_t  op;

    /* Mirrors terms[0] so the touch UI and the browser can keep working in
     * terms of "the panel's metric" without unpacking the array. */
    char        sel[CFG_SEL_MAX];
    char        title[CFG_TITLE_MAX];/* "" => derive from the metric name */
    tile_kind_t kind;
    fmt_mode_t  fmt;
    char        unit[8];
    float       vmin, vmax;          /* NAN => auto */
    float       warn, crit;          /* NAN => no threshold */
    bool        lower_is_worse;
    /*
     * Pinned SI/IEC prefix, or FMT_PIN_AUTO. Presentation only: it changes
     * how a number is written, never what it is, so it is deliberately not
     * part of a panel's data fingerprint.
     */
    int8_t      scale;
    /* Thousands separators. Presentation only, like scale -- it changes how
     * the number is written, never what it is. */
    bool        group;
    /* Free text wrapped around the value -- "$", " EUR" -- for labels the SI
     * ladder cannot express. Presentation only, like scale and group. */
    char        prefix[8];
    char        suffix[8];
    /* How the indicator is coloured: one theme colour, or a ramp across the
     * range. Presentation only. */
    uint8_t     ramp;
    /* chart_axis_t: whether a multi-line chart's lines share one y range or
     * each fill the plot on its own. Presentation only. */
    uint8_t     axis;
    /* chart_plot_t: a chart's values, or each line's growth across the
     * plot. Presentation only; ignored by every kind but chart. */
    uint8_t     plot;
    uint8_t     screen;              /* index into screens[] */
    uint8_t     col, row, w, h;
    /* A multi-series panel matches every series of its metric rather than one,
     * so its selector carries only the labels that narrow the set. */
    bool        multi;
} cfg_panel_t;

typedef struct {
    char    title[CFG_NAME_MAX];
    bool    pinned;      /* the auto-packer leaves a pinned screen alone */
    /*
     * The one endpoint every tile on this screen reads. Always a real
     * endpoint id once any endpoint exists, and 0 only while none does --
     * an omitted "ep" is resolved to the first endpoint at parse time, so
     * nothing downstream has to interpret 0.
     */
    uint16_t ep_id;
} cfg_screen_t;

/*
 * A rejection reason. Long enough to quote a selector in full or list every
 * accepted value of an enum, because a truncated reason is one you have to
 * guess at -- and the whole point of refusing is to say what to fix.
 */
#define CFG_ERR_MAX 320

#define CFG_LAYOUT_NAME_MAX 24
#define CFG_MAX_LAYOUTS     12

typedef struct {
    char     theme[16];
    /* POSIX TZ string, e.g. "UTC0" or "PST8PDT,M3.2.0,M11.1.0". The header
     * clock is the only thing that reads it -- every measurement in this app
     * is taken against the monotonic clock instead. */
    char     tz[40];
    uint16_t poll_default_s;
    bool     rotate_enabled;
    uint16_t rotate_dwell_s;
} cfg_device_t;

typedef struct {
    uint16_t       schema;
    cfg_device_t   device;
    cfg_endpoint_t endpoints[CFG_MAX_ENDPOINTS];
    uint8_t        n_endpoints;
    cfg_panel_t    panels[CFG_MAX_PANELS];
    uint8_t        n_panels;
    cfg_screen_t   screens[CFG_MAX_SCREENS];
    uint8_t        n_screens;
    uint16_t       next_id;

    /*
     * The layout currently on screen. Layouts are separate files holding just
     * screens and panels; endpoints and device settings stay here, because
     * the same exporter URL can serve entirely different metrics depending on
     * what is running behind it -- an sglang layout and a vllm layout point at
     * the same host and share nothing else.
     */
    char           active_layout[CFG_LAYOUT_NAME_MAX];
} config_t;

/*
 * How often an endpoint is actually scraped: its own poll_s, else the
 * device default, else 10. The poller schedules by this and a chart labels
 * its time axis by it, so the two cannot disagree about what a point is
 * worth.
 */
static inline uint16_t cfg_endpoint_interval_s(const config_t *c,
                                               const cfg_endpoint_t *e)
{
    if (e && e->poll_s) return e->poll_s;
    return (c && c->device.poll_default_s) ? c->device.poll_default_s : 10;
}

/* Load at boot: config.json, then config.bak, then factory defaults.
 * Returns ESP_OK only when a stored file was read -- a defaults fallback is
 * reported so the UI can say so rather than silently starting empty. */
esp_err_t config_load(void);

config_t *config_get(void);

/*
 * The lock the live config is read and changed under. It is the LVGL lock:
 * UI code holds it already, so only the tasks that are not the UI -- the
 * poller rebuilding its watch list, an HTTP handler -- need to take it, and
 * they must around any read that spans more than one field. Recursive.
 */
void config_lock(void);
void config_unlock(void);

/* Mark dirty; the flush happens a couple of seconds after the last change so
 * ticking forty checkboxes writes once, not forty times. */
void config_touch(void);

/*
 * Write now, atomically, ON A WORKER TASK.
 *
 * Never write from the LVGL task: LittleFS plus stdio needs several KB of
 * stack the LVGL task (10KB) does not have spare, and a
 * flash erase blocks for long enough to visibly stall rendering. Every caller
 * is a button handler or a timer running in that task, so this spawns a
 * short-lived writer and returns immediately.
 */
void config_flush(void);

/* Synchronous variant, for callers that are already off the LVGL task. */
esp_err_t config_flush_sync(void);

/*
 * Replace the whole configuration from a JSON document.
 *
 * Parsed into a scratch copy and only swapped in if it is whole: a push that
 * half-applied would leave the panel matching neither the old config nor the
 * new one, which is worse than rejecting it. On failure nothing changes and
 * `err` explains why in terms of the document, not of C.
 *
 * Safe to call from the HTTP task: the swap is made under config_lock(), and
 * the poller and the dashboard pick the change up via config_generation().
 */
esp_err_t config_apply_json(const char *json, size_t len,
                            char *err, size_t err_cap);

/*
 * Bumped whenever the configuration changes from any source. The poller and
 * the dashboard both poll it rather than being called back, so a push from
 * the HTTP task never runs UI code or rewrites the watch list underneath the
 * task that is reading it.
 */
uint32_t config_generation(void);

/* True when the last load fell back to defaults. */
bool config_was_reset(void);

/*
 * terms[0], created if the panel has none. Every panel has at least one term,
 * so the UI can treat this as "the panel's metric" without unpacking the
 * array -- and a pushed config with four terms still works underneath it.
 */
cfg_term_t *config_term0(cfg_panel_t *p);

cfg_panel_t *config_panel_add(void);
void         config_panel_remove(uint16_t id);
/* True if a selector from this endpoint is already on some screen -- the
 * browser shows ticks. */
bool         config_has_panel(uint16_t ep_id, const char *sel);

/* The endpoint a panel reads: its screen's. 0 if no endpoint exists yet. */
uint16_t     config_panel_ep(const cfg_panel_t *p);

/* A screen's endpoint, or 0 for a screen index that does not exist yet. */
uint16_t     config_screen_ep(uint8_t idx);

/* The endpoint new screens default to: the first one, or 0 if none. */
uint16_t     config_default_ep(void);

/*
 * The endpoint a screen shows -- or, for the empty page past the last screen,
 * the one it would show if a tile were placed there now: the screen before
 * it's. Falls back to the default. The header, the footer and the metric
 * browser all ask this, so they cannot disagree about what a page reads.
 */
uint16_t     config_screen_ep_for(uint8_t idx);

/*
 * Point a screen, and so every tile on it, at another endpoint. The tiles'
 * fingerprints change with it, so their rates and history start over.
 */
bool         config_screen_set_endpoint(uint8_t idx, uint16_t ep_id);

/* Bind every screen that has no endpoint (ep_id 0) to this one. Called when
 * the first endpoint is created, so no screen is left pointing at nothing. */
void         config_bind_unbound_screens(uint16_t ep_id);

/* Place a new panel in the first free cell of its screen, or return false if
 * the screen is full. Spans come from the renderer's natural size. */
/*
 * Grows the screen list so `idx` names a real screen, and returns false if
 * that is beyond the limit. Panels may only name a screen that exists -- the
 * loader rejects a config where one does not -- so anything placing a panel
 * on a new screen has to call this first. Screens it creates are bound to
 * `ep_id`; a screen that already exists keeps its endpoint.
 */
/*
 * A fingerprint of everything that determines a panel's numbers: its terms,
 * how they are combined, and which endpoint they come from. Presentation --
 * title, widget, position, span, colours -- is deliberately excluded, so
 * moving or retitling a tile does not look like a different metric.
 *
 * Used to decide whether accumulated history is still about the same series.
 */
uint32_t config_panel_fingerprint(const cfg_panel_t *p);

bool config_ensure_screen(uint8_t idx, uint16_t ep_id);

bool config_place_panel(cfg_panel_t *p);

/*
 * Move a panel one cell in a direction.
 *
 * Moves into free space, and SWAPS with a single neighbour of the same span
 * rather than refusing -- reordering two tiles is the common case, and making
 * the user empty a cell first to do it would be tedious. Returns false when
 * neither is possible, so the caller can say why.
 */
bool config_nudge_panel(cfg_panel_t *p, int dcol, int drow);

/*
 * Can this panel sit with its top-left at (col,row)?
 *
 * The panel is excluded from the occupancy test, so "where it already is"
 * counts as free -- otherwise a tile could never be told to stay put, and
 * every overlap check would have to special-case itself.
 */
bool config_panel_fits(const cfg_panel_t *p, int col, int row);

/*
 * Place a panel at (col,row), swapping with a single same-size occupant if
 * there is one. Returns false if it neither fits nor swaps cleanly.
 */
bool config_move_panel(cfg_panel_t *p, int col, int row);

/* ---------------------------------------------------------------- layouts */

/*
 * A layout is the presentation half of the configuration -- screens and
 * panels -- saved under a name so the panel can be repurposed without
 * rebuilding it. Endpoint definitions and device settings are deliberately
 * NOT part of one: switching what you are looking at should not change what
 * you are connected to. Each screen does carry its endpoint's *id*, so a
 * layout only applies on a device that has those endpoints.
 */
int  config_layout_list(char names[][CFG_LAYOUT_NAME_MAX], int max);
esp_err_t config_layout_save(const char *name);
/* True when what is on screen is not what the active layout holds, so that
 * loading another would discard it. LVGL task only. */
bool config_layout_unsaved(void);
esp_err_t config_layout_load(const char *name);
esp_err_t config_layout_delete(const char *name);
/* Tiles in a stored layout, or -1 if it cannot be read. */
int  config_layout_panel_count(const char *name);
/* Writes the named layout's JSON, or the live screens/panels when name is
 * NULL. Returns false if the layout does not exist. */
bool config_layout_write_json(const char *name, FILE *f);
/* Replaces the live screens/panels from JSON, without touching endpoints. */
esp_err_t config_layout_apply_json(const char *json, size_t len,
                                   char *err, size_t err_cap);
const char *config_active_layout(void);

/*
 * Comma-separated legal values for an enum field, generated from the same
 * tables the parser uses.
 *
 * Generated rather than written out, so a documented value that the parser
 * would reject cannot exist -- which is the failure that makes a
 * self-describing API worse than no API at all.
 *
 * `which` is one of: kind, fmt, reduce, agg, op.
 *
 * Writes into a caller buffer rather than returning a static one: five calls
 * as arguments to a single printf all aliased the same storage, so every enum
 * came back as whichever was formatted last.
 */
void config_enum_values(const char *which, char *out, size_t cap);

cfg_endpoint_t *config_endpoint_by_id(uint16_t id);
cfg_endpoint_t *config_endpoint_add(void);
/* Refused (false) while any screen is bound to the endpoint: every screen
 * must name a real one. */
bool            config_endpoint_remove(uint16_t id);
/* The screens bound to an endpoint, as indexes. Returns how many. */
int             config_endpoint_screens(uint16_t id, uint8_t *out, int max);

/* Copy the live config to config.bak, once the UI is up and the config has
 * proven loadable. The backup is then a known-good-BOOT config rather than
 * merely the previous save. */
void config_mark_good_boot(void);
