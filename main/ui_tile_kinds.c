/*
 * The tile renderers. One section each; all of them obey two rules:
 *
 *  - every write goes through a *_if_changed setter, because LVGL 8's style
 *    setters have no old-value compare and an unconditional write repaints;
 *  - no renderer does arithmetic on the metric. Values arrive formatted.
 */
#include "ui_layout.h"
#include "poller.h"
#include "ui_tile.h"
#include "ui_widgets.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Charts map float -> int16 through a fixed 0..CHART_SPAN domain, because
 * lv_coord_t is int16 and LV_USE_LARGE_COORD would widen every coordinate in
 * every object just to serve a few charts. */
#define CHART_SPAN 1000

/* --------------------------------------------------------------- helpers */

/*
 * The largest face whose text actually fits the space it is given.
 *
 * The span alone is not enough to choose by. Pinning a prefix and turning on
 * thousands separators can turn a three-character reading into thirteen
 * ("2,836,857,472"), and a face chosen from the span alone then ellipses a
 * number into nonsense. Stepping down one rung is far better than that, and
 * the reader loses stroke weight rather than digits.
 */
static const lv_font_t *fit_font(const lv_font_t *start, const char *txt,
                                 bool numeric_only, lv_coord_t avail)
{
    static const lv_font_t *const num_ladder[] = {
        FONT_NUM_XL, FONT_NUM_L, FONT_NUM_M, FONT_NUM_S,
    };
    static const lv_font_t *const txt_ladder[] = { FONT_XL, FONT_L, FONT_M };

    const lv_font_t *const *lad = numeric_only ? num_ladder : txt_ladder;
    int n = numeric_only ? 4 : 3;
    if (txt == NULL || txt[0] == '\0' || avail <= 0) return start;

    int i = 0;
    while (i < n && lad[i] != start) i++;
    if (i == n) i = 0;                       /* not on the ladder: start high */

    for (; i < n; i++) {
        lv_coord_t w = lv_txt_get_width(txt, (uint32_t)strlen(txt), lad[i], 0,
                                        LV_TEXT_FLAG_NONE);
        if (w <= avail) return lad[i];
    }
    return lad[n - 1];                       /* smallest we have; let it clip */
}

static const lv_font_t *num_font(const tile_inst_t *t, bool numeric_only)
{
    /* Durations ("3d 4h") and booleans ("UP") carry letters, which the
     * digits-only faces cannot draw -- they would render as nothing. */
    if (!numeric_only) {
        return (t->spec->w >= 2 && t->spec->h >= 2) ? FONT_XL : FONT_L;
    }
    if (t->spec->w >= 2 && t->spec->h >= 2) return FONT_NUM_XL;
    if (t->spec->w >= 2)                    return FONT_NUM_L;
    return FONT_NUM_M;
}

/* The extent of the finite values among n; false when there are none. A
 * multi-line chart records NAN for a line that had no reading, and one NAN
 * in a min/max scan poisons the whole range. */
static bool span_of(const float *v, int n, float *lo_out, float *hi_out)
{
    bool any = false;
    float lo = 0, hi = 0;
    for (int i = 0; i < n; i++) {
        if (!isfinite(v[i])) continue;
        if (!any || v[i] < lo) lo = v[i];
        if (!any || v[i] > hi) hi = v[i];
        any = true;
    }
    *lo_out = lo;
    *hi_out = hi;
    return any;
}

/* Snap a range to a 1/2/5 x 10^n ladder so the axis lands on readable
 * numbers, with headroom so the line does not touch the frame. */
static void nice_from(float lo, float hi, float *lo_out, float *hi_out)
{
    if (lo > 0 && lo < hi * 0.5f) lo = 0;      /* prefer a zero baseline */
    if (hi == lo) { hi = lo + (lo == 0 ? 1.0f : fabsf(lo) * 0.1f); }

    float span = hi - lo;
    span *= 1.08f;                              /* headroom */

    float mag  = powf(10.0f, floorf(log10f(span)));
    float norm = span / mag;
    float step = (norm <= 1.0f) ? 1.0f : (norm <= 2.0f) ? 2.0f
               : (norm <= 5.0f) ? 5.0f : 10.0f;
    float nice = step * mag;

    *lo_out = floorf(lo / (nice / 4.0f)) * (nice / 4.0f);
    *hi_out = *lo_out + nice;
    if (*hi_out <= *lo_out) *hi_out = *lo_out + 1.0f;
}

typedef struct {
    lv_obj_t        *chart;
    lv_chart_series_t *ser;
    /* Axis geometry, for the chart tile only (the sparkline has no axis).
     * The gutter is re-fitted to the widest tick label whenever the range
     * changes, so "100,000" gets the room it needs and "500" does not pay
     * for it. */
    lv_obj_t        *cap;
    lv_coord_t       w, h, gutter;
    bool             axis;
    lv_obj_t        *val, *suf;
    float            lo, hi;
    int              stale_range;   /* samples the range has been too wide */
    /* The tile's pinned prefix, kept here because the axis is drawn from a
     * callback that has no access to the refresh data. An axis reading "k"
     * above a value reading plain units would be worse than no axis. */
    int8_t           scale;
    bool             group;
    fmt_mode_t       fmt;        /* for the axis's base, not its unit */

    /* Where the plot starts: under the value, or under the legend. */
    lv_coord_t       top;

    /*
     * A multi-line chart. sers[0] is ser; n_ser is 1 on every other chart.
     * In own-axis mode each line keeps its own range, with the same
     * hysteresis the shared one has, and `own` is the mode the gutter was
     * last fitted for.
     */
    uint8_t            n_ser;
    lv_chart_series_t *sers[TILE_LINES_MAX];
    float              own_lo[TILE_LINES_MAX], own_hi[TILE_LINES_MAX];
    int                own_stale[TILE_LINES_MAX];
    bool               own;
    lv_coord_t         leg_w;                 /* one legend entry's width */
    lv_obj_t          *leg_bar[TILE_LINES_MAX];
    lv_obj_t          *leg_name[TILE_LINES_MAX];
    lv_obj_t          *leg_val[TILE_LINES_MAX];

    /*
     * The right-hand axis, for lines the spec puts there: its own range and
     * hysteresis, its own gutter, and its labels in the colour of its line
     * so it is plain which line it belongs to. `right` is whether it was
     * last fitted as present.
     */
    bool               right;
    float              rlo, rhi;
    int                rstale;
    lv_coord_t         rgutter;
    lv_color_t         rcol;
    bool               rcol_set;  /* one line on the right: label in its colour */
    /* Plotting growth since the left edge rather than the value; the
     * caption says so. */
    bool               growth;
} chart_priv_t;

#define CHART_TOP 68      /* the value occupies the top of a chart tile */
#define CAP_H     16      /* the "last 10 min" caption under the plot */
#define LEG_PITCH 28      /* one row of a multi-line chart's legend */

/*
 * Track a range against the data's extent [dlo, dhi]. Rescales only when a
 * value falls outside it, or when it has been more than 3x too wide for a
 * while: without the hysteresis the axis moves on nearly every poll and the
 * line jumps around inside a tile only 128px tall. True when it moved.
 */
static bool range_track(float *lo, float *hi, int *stale, float dlo, float dhi)
{
    float nlo, nhi;
    nice_from(dlo, dhi, &nlo, &nhi);
    bool outside = dlo < *lo || dhi > *hi;
    float used = nhi - nlo, have = *hi - *lo;
    if (have > 0 && used > 0 && have > used * 3.0f) (*stale)++;
    else *stale = 0;
    if (outside || have <= 0 || *stale > 10) {
        *lo = nlo; *hi = nhi; *stale = 0;
        return true;
    }
    return false;
}

/* Put the plot between a left and a right gutter, each axis with tick labels
 * or not. */
static void chart_place(chart_priv_t *p, lv_coord_t gl, lv_coord_t gr)
{
    if (gl == p->gutter && gr == p->rgutter) return;
    p->gutter  = gl;
    p->rgutter = gr;

    lv_obj_set_size(p->chart, p->w - gl - gr, p->h - p->top - CAP_H);
    lv_obj_set_pos(p->chart, gl, p->top);
    lv_chart_set_axis_tick(p->chart, LV_CHART_AXIS_PRIMARY_Y,
                           0, 0, 3, 1, !p->own, gl);
    /* A major count of 0 is how LVGL is told there is no axis at all. */
    lv_chart_set_axis_tick(p->chart, LV_CHART_AXIS_SECONDARY_Y,
                           0, 0, p->right ? 3 : 0, 1, p->right, gr);
    lv_obj_set_x(p->cap, gl);
}

/*
 * The gutter one axis needs for its labels. The three tick labels are known
 * once the range is: format them the way chart_tick_cb will and measure. A
 * fixed gutter was 44px, which "100,000" in the small face does not fit --
 * the leading digit fell off the tile's edge.
 */
static lv_coord_t axis_gutter(const chart_priv_t *p, float lo, float hi,
                              lv_coord_t label_gap)
{
    lv_coord_t widest = 0;
    for (int i = 0; i < 3; i++) {
        char txt[24];
        float v = lo + (hi - lo) * (float)i / 2.0f;
        fmt_style_t sy = { ui_fmt_magnitude(p->fmt), "", p->scale, p->group,
                           NULL, NULL };
        ui_fmt_axis(v, &sy, txt, sizeof(txt));
        lv_coord_t tw = lv_txt_get_width(txt, (uint32_t)strlen(txt), FONT_XS,
                                         0, LV_TEXT_FLAG_NONE);
        if (tw > widest) widest = tw;
    }
    /* Label sits label_gap off the plot; 4px more keeps it off the edge. */
    lv_coord_t g = widest + label_gap + 4;
    return g < 28 ? 28 : g;
}

/*
 * Size both gutters to the labels they carry. Lines on their own ranges
 * share no scale, so the left axis then has no numbers and gives its gutter
 * back to the plot; with no right-hand line the right gutter is a margin.
 */
static void chart_fit_axis(chart_priv_t *p)
{
    lv_coord_t gl = p->own ? 4
                  : axis_gutter(p, p->lo, p->hi,
                                lv_obj_get_style_pad_left(p->chart, LV_PART_TICKS));
    lv_coord_t gr = !p->right ? 4
                  : axis_gutter(p, p->rlo, p->rhi,
                                lv_obj_get_style_pad_right(p->chart, LV_PART_TICKS));
    chart_place(p, gl, gr);
}

/*
 * How many points make TILE_CHART_SPAN_S at this poll interval, bounded by
 * what a tile keeps. The caption is written from the result rather than
 * from the intent, so a poll too fast for the cap reads "last 200 s" and
 * not a ten minutes the plot does not contain.
 */
static int chart_points_for(uint16_t interval_s)
{
    if (interval_s == 0) interval_s = 10;
    int n = TILE_CHART_SPAN_S / interval_s;
    if (n > TILE_HIST_MAX) n = TILE_HIST_MAX;
    if (n < 2) n = 2;
    return n;
}

static void chart_caption(chart_priv_t *p, int points, uint16_t interval_s)
{
    if (interval_s == 0) interval_s = 10;
    int span = points * (int)interval_s;
    /* A growth plot's axis reads "added since the left edge", which the
     * caption is the only place to say. */
    const char *what = p->growth ? "added over last" : "last";
    if (span >= 60 && (span % 60 == 0 || span >= 540)) {
        label_set_fmt_if_changed(p->cap, "%s %d min", what, (span + 30) / 60);
    } else {
        label_set_fmt_if_changed(p->cap, "%s %d s", what, span);
    }
}

/* The first finite value of n, or NAN. */
static float first_finite(const float *v, int n)
{
    for (int i = 0; i < n; i++) if (isfinite(v[i])) return v[i];
    return NAN;
}

/* Widen [*a, *b] to take in [lo, hi]; *any says whether it holds anything. */
static void extent_add(float *a, float *b, bool *any, float lo, float hi)
{
    if (!*any || lo < *a) *a = lo;
    if (!*any || hi > *b) *b = hi;
    *any = true;
}

/* Refill the chart from the tile's history, rescaling if needed. */
static void chart_sync(tile_inst_t *t, chart_priv_t *p, int points)
{
    int n = t->hist_n < points ? t->hist_n : points;
    if (n <= 0) return;

    /* Line 0 is the tile's own history; the rest are in xhist, which is
     * absent if PSRAM ran out -- then the chart draws line 0 alone. */
    const float *src[TILE_LINES_MAX];
    int lines = 1;
    src[0] = t->hist + (t->hist_n - n);
    if (p->n_ser > 1 && t->xhist) {
        lines = p->n_ser;
        for (int k = 1; k < lines; k++) {
            src[k] = t->xhist + (size_t)(k - 1) * TILE_HIST_MAX
                   + (t->hist_n - n);
        }
    }

    /*
     * Modes are read from the spec on every pass: they are presentation, so
     * they can change under a tile that was adopted rather than rebuilt. The
     * sparkline (no axis) only ever plots its one value.
     */
    bool own    = p->axis && lines > 1 && t->spec->axis == CHART_AXIS_OWN;
    bool growth = p->axis && t->spec->plot == CHART_PLOT_GROWTH;
    uint8_t rmask = own ? 0
                  : (uint8_t)(t->spec->right_mask & ((1u << lines) - 1u));
    bool right  = p->axis && rmask != 0;

    bool refit = false;
    if (own != p->own || right != p->right) {
        p->own   = own;
        p->right = right;
        p->gutter = -1;               /* re-place even at the same widths:
                                       * tick labels come or go */
        refit = true;
    }
    if (growth != p->growth) {
        /* Another domain entirely: every range is re-derived. */
        p->growth = growth;
        p->hi = p->lo;
        p->rhi = p->rlo;
        for (int k = 0; k < TILE_LINES_MAX; k++) p->own_hi[k] = p->own_lo[k];
    }

    /* Growth is measured from each line's first reading on the plot. */
    float base[TILE_LINES_MAX];
    for (int k = 0; k < lines; k++) {
        base[k] = 0.0f;
        if (growth) {
            float b = first_finite(src[k], n);
            if (isfinite(b)) base[k] = b;
        }
    }

    float lo[TILE_LINES_MAX], hi[TILE_LINES_MAX];
    if (own) {
        for (int k = 0; k < lines; k++) {
            float a, b;
            if (span_of(src[k], n, &a, &b)) {
                range_track(&p->own_lo[k], &p->own_hi[k], &p->own_stale[k],
                            a - base[k], b - base[k]);
            }
            lo[k] = p->own_lo[k];
            hi[k] = p->own_hi[k];
        }
    } else {
        float la = 0, lb = 0, ra = 0, rb = 0;
        bool lany = false, rany = false;
        int n_right = 0, first_right = -1;
        for (int k = 0; k < lines; k++) {
            bool on_right = rmask & (1u << k);
            if (on_right) {
                n_right++;
                if (first_right < 0) first_right = k;
            }
            float a, b;
            if (!span_of(src[k], n, &a, &b)) continue;
            if (on_right) extent_add(&ra, &rb, &rany, a - base[k], b - base[k]);
            else          extent_add(&la, &lb, &lany, a - base[k], b - base[k]);
        }
        if (lany && range_track(&p->lo, &p->hi, &p->stale_range, la, lb)) {
            refit = true;
        }
        if (rany && range_track(&p->rlo, &p->rhi, &p->rstale, ra, rb)) {
            refit = true;
        }
        p->rcol_set = n_right == 1;
        if (p->rcol_set) p->rcol = COL_SERIES(first_right);
        for (int k = 0; k < lines; k++) {
            bool on_right = rmask & (1u << k);
            lo[k] = on_right ? p->rlo : p->lo;
            hi[k] = on_right ? p->rhi : p->hi;
        }
    }
    if (refit && p->axis) chart_fit_axis(p);

    lv_chart_set_point_count(p->chart, (uint16_t)points);
    for (int k = 0; k < lines; k++) {
        float span = hi[k] - lo[k];
        if (span <= 0) span = 1;
        for (int i = 0; i < points; i++) {
            lv_coord_t y = LV_CHART_POINT_NONE;   /* no history yet, or no
                                                   * reading: a gap, not a
                                                   * line pinned to the floor */
            if (i >= points - n) {
                float v = src[k][i - (points - n)];
                if (isfinite(v)) {
                    float f = (v - base[k] - lo[k]) / span;
                    if (f < 0) f = 0;
                    if (f > 1) f = 1;
                    y = (lv_coord_t)(f * CHART_SPAN);
                }
            }
            lv_chart_set_value_by_id(p->chart, p->sers[k], (uint16_t)i, y);
        }
    }
    lv_chart_refresh(p->chart);
}

static lv_obj_t *make_chart(tile_inst_t *t, lv_obj_t *body, chart_priv_t *p,
                            int points, bool axes)
{
    p->chart = lv_chart_create(body);
    lv_chart_set_type(p->chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(p->chart, (uint16_t)points);
    lv_chart_set_update_mode(p->chart, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_div_line_count(p->chart, axes ? 3 : 0, 0);
    lv_obj_set_style_bg_opa(p->chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p->chart, 0, 0);
    lv_obj_set_style_pad_all(p->chart, 0, 0);
    lv_obj_set_style_line_color(p->chart, COL_LINE, LV_PART_MAIN);
    lv_obj_set_style_size(p->chart, 0, LV_PART_INDICATOR);   /* no point dots */
    lv_obj_clear_flag(p->chart, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(p->chart, LV_OBJ_FLAG_CLICKABLE);

    p->ser = lv_chart_add_series(p->chart, COL_ACCENT, LV_CHART_AXIS_PRIMARY_Y);
    p->sers[0] = p->ser;
    p->n_ser = 1;
    /* 3px: a 2px line is genuinely hard to see on this panel from across a
     * room, and the cost is nothing. */
    lv_obj_set_style_line_width(p->chart, 3, LV_PART_ITEMS);
    lv_chart_set_range(p->chart, LV_CHART_AXIS_PRIMARY_Y, 0, CHART_SPAN);
    return p->chart;
}

/* ------------------------------------------------------------- TILE_STAT */

typedef struct { lv_obj_t *val, *suf; } stat_priv_t;

static void stat_build(tile_inst_t *t, lv_obj_t *body)
{
    stat_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    p->val = make_label(body, FONT_NUM_M, COL_TEXT);
    lv_obj_set_pos(p->val, 0, 0);
    /*
     * Bounded, because a pinned prefix can be asked for a number far wider
     * than the tile -- pin a billion to plain units and it is ten digits. An
     * over-wide value ellipses, which reads as "too big to show here"; left
     * unbounded it is clipped mid-digit, which reads as a smaller number.
     * The ellipsis is three periods, which the digits-only face does have.
     *
     * Only this tile can do it: its unit label sits underneath at a fixed
     * position, where the chart and sparkline hang theirs off the right edge
     * of the number itself.
     */
    lv_obj_set_width(p->val, TILE_W(t->spec->w) - 2 * PAD_S);
    lv_label_set_long_mode(p->val, LV_LABEL_LONG_DOT);

    p->suf = make_label(body, FONT_M, COL_DIM);
    lv_obj_set_pos(p->suf, 0, TILE_H(t->spec->h) - 2 * PAD_S - 20 - 26);
}

/*
 * The text beside a value: its unit when there is a reading. A metric the
 * endpoint does not expose says so there, because "--" alone reads the same as
 * a scrape that has not happened yet, and only one of those fixes itself.
 */
static const char *suf_text(const tile_data_t *d)
{
    if (d->state == MS_OK)      return d->suffix;
    if (d->state == MS_MISSING) return tile_state_caption(d);
    return "";
}

static void stat_update(tile_inst_t *t, const tile_data_t *d)
{
    stat_priv_t *p = t->priv;
    if (p == NULL) return;
    const char *txt = d->state == MS_OK ? d->num : "--";
    const lv_font_t *f = fit_font(num_font(t, d->numeric_only), txt,
                                  d->numeric_only,
                                  TILE_W(t->spec->w) - 2 * PAD_S);
    if (lv_obj_get_style_text_font(p->val, 0) != f) {
        lv_obj_set_style_text_font(p->val, f, 0);
    }
    label_set_if_changed(p->val, d->state == MS_OK ? d->num : "--");
    label_set_if_changed(p->suf, d->state == MS_OK ? d->suffix
                                 : d->restarted ? "restarted"
                                 : tile_state_caption(d));
    text_color_if_changed(p->val, d->state == MS_OK ? app_theme_sev(t->last_sev) : COL_STALE);
}

static void stat_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_stat_vt = {
    "Big number", 1, 1, TILE_STAT, stat_build, stat_update, stat_destroy,
};

/* ------------------------------------------------------------ TILE_SPARK */

static void spark_build(tile_inst_t *t, lv_obj_t *body)
{
    chart_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    lv_coord_t w = TILE_W(t->spec->w) - 2 * PAD_S;
    lv_coord_t h = TILE_H(t->spec->h) - 2 * PAD_S - 20;

    p->val = make_label(body, num_font(t, true), COL_TEXT);
    /*
     * Left to size itself. The suffix is aligned to this label's right edge
     * (see the update below), so giving it a fixed width parks the unit
     * outside the tile and it vanishes -- which is exactly what a width bound
     * here did. The big-number tile can bound its value because its suffix
     * sits underneath at a fixed position; these cannot.
     */
    p->suf = make_label(body, FONT_M, COL_DIM);
    make_chart(t, body, p, 60, false);

    /*
     * A wide tile puts the sparkline beside the number, not under it: at 2x1
     * the body is only 96px tall and the 64px numeral would sit on top of the
     * chart. A square tile stacks them, with the numeral dropped to the
     * smaller face so the two do not collide there either.
     */
    if (t->spec->w >= 2) {
        lv_coord_t cw = w / 2 - 8;
        lv_obj_set_pos(p->val, 0, 6);
        lv_obj_set_size(p->chart, cw, h - 16);
        lv_obj_set_pos(p->chart, w - cw, 8);
    } else {
        lv_coord_t ch = h - 52;
        if (ch < 24) ch = 24;
        lv_obj_set_pos(p->val, 0, 0);
        lv_obj_set_size(p->chart, w, ch);
        lv_obj_set_pos(p->chart, 0, h - ch);
    }
}

static void spark_update(tile_inst_t *t, const tile_data_t *d)
{
    chart_priv_t *p = t->priv;
    if (p == NULL) return;
    const char *txt = d->state == MS_OK ? d->num : "--";
    /* At 2x1 and wider the sparkline takes half the body, so the value only
     * gets the other half. */
    lv_coord_t body_w = TILE_W(t->spec->w) - 2 * PAD_S;
    lv_coord_t avail  = t->spec->w >= 2 ? body_w / 2 - 8 : body_w;
    const lv_font_t *f = fit_font(num_font(t, d->numeric_only), txt,
                                  d->numeric_only, avail);
    if (lv_obj_get_style_text_font(p->val, 0) != f) {
        lv_obj_set_style_text_font(p->val, f, 0);
    }
    label_set_if_changed(p->val, d->state == MS_OK ? d->num : "--");
    text_color_if_changed(p->val, d->state == MS_OK ? app_theme_sev(t->last_sev) : COL_STALE);

    /* The suffix sits to the right of the value, so it has to move as the
     * value's width changes. */
    label_set_if_changed(p->suf, suf_text(d));
    lv_obj_align_to(p->suf, p->val, LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -6);

    chart_sync(t, p, 60);
}

static void chart_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_spark_vt = {
    "Sparkline", 1, 1, TILE_STAT, spark_build, spark_update, chart_destroy,
};

/* ------------------------------------------------------------ TILE_CHART */

/*
 * LVGL 8 prints raw chart values on the axis, which here would be our
 * internal 0..1000 domain. Rewriting dsc->text in LV_EVENT_DRAW_PART_BEGIN is
 * the only way to get real units on an axis in v8; the field is documented as
 * modifiable and text_length gives the buffer size.
 */
static void chart_tick_cb(lv_event_t *e)
{
    lv_obj_draw_part_dsc_t *dsc = lv_event_get_draw_part_dsc(e);
    if (!lv_obj_draw_part_check_type(dsc, &lv_chart_class,
                                     LV_CHART_DRAW_PART_TICK_LABEL)) return;

    tile_inst_t *t = lv_event_get_user_data(e);
    chart_priv_t *p = t->priv;
    if (p == NULL) return;
    if (dsc->text == NULL) return;

    if (dsc->id == LV_CHART_AXIS_PRIMARY_Y && p->own) {
        dsc->text[0] = '\0';      /* no one scale is true of every line */
    } else if (dsc->id == LV_CHART_AXIS_SECONDARY_Y) {
        if (!p->right) { dsc->text[0] = '\0'; return; }
        float frac = (float)dsc->value / (float)CHART_SPAN;
        float v = p->rlo + frac * (p->rhi - p->rlo);
        fmt_style_t sy = { ui_fmt_magnitude(p->fmt), "", p->scale, p->group,
                           NULL, NULL };
        ui_fmt_axis(v, &sy, dsc->text, (size_t)dsc->text_length);
        if (p->rcol_set && dsc->label_dsc) dsc->label_dsc->color = p->rcol;
    } else if (dsc->id == LV_CHART_AXIS_PRIMARY_Y) {
        float frac = (float)dsc->value / (float)CHART_SPAN;
        float v = p->lo + frac * (p->hi - p->lo);
        fmt_style_t sy = { ui_fmt_magnitude(p->fmt), "", p->scale, p->group,
                           NULL, NULL };
        ui_fmt_axis(v, &sy, dsc->text, (size_t)dsc->text_length);
    } else {
        dsc->text[0] = '\0';      /* x ticks are handled by the caption */
    }
}

/*
 * A multi-line chart: one series per line in the theme's categorical colours,
 * and a legend in place of the single value -- there is no one value. Two
 * entries a row on a 2-wide tile, four on a 4-wide one, and the plot starts
 * under however many rows that takes.
 */
static void lines_build(tile_inst_t *t, lv_obj_t *body, chart_priv_t *p)
{
    int n = t->spec->n_lines;
    if (n > TILE_LINES_MAX) n = TILE_LINES_MAX;
    p->n_ser = (uint8_t)n;
    lv_chart_set_series_color(p->chart, p->sers[0], COL_SERIES(0));
    for (int k = 1; k < n; k++) {
        p->sers[k] = lv_chart_add_series(p->chart, COL_SERIES(k),
                                         LV_CHART_AXIS_PRIMARY_Y);
    }

    lv_obj_add_flag(p->val, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->suf, LV_OBJ_FLAG_HIDDEN);

    int cols = p->w >= 700 ? TILE_LINES_MAX : 2;
    if (cols > n) cols = n;
    int rows = (n + cols - 1) / cols;
    p->leg_w = p->w / cols;
    for (int k = 0; k < n; k++) {
        lv_coord_t x = (lv_coord_t)((k % cols) * p->leg_w);
        lv_coord_t y = (lv_coord_t)((k / cols) * LEG_PITCH);

        /* A short bar rather than a dot: it reads as "this line". */
        lv_obj_t *bar = lv_obj_create(body);
        lv_obj_set_size(bar, 14, 4);
        lv_obj_set_pos(bar, x, y + 11);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, COL_SERIES(k), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_pad_all(bar, 0, 0);
        p->leg_bar[k] = bar;

        p->leg_name[k] = make_label(body, FONT_S, COL_DIM);
        lv_label_set_long_mode(p->leg_name[k], LV_LABEL_LONG_DOT);
        lv_label_set_text(p->leg_name[k], "");
        lv_obj_set_pos(p->leg_name[k], x + 20, y + 5);

        p->leg_val[k] = make_label(body, FONT_L, COL_TEXT);
        lv_label_set_text(p->leg_val[k], "--");
        lv_obj_set_pos(p->leg_val[k], x + 20, y);
    }
    p->top = (lv_coord_t)(rows * LEG_PITCH + 6);
}

/*
 * One legend entry: name, then value. The value is what the entry is for, so
 * it keeps its full width and the name gives way, down to a few letters.
 */
static void lines_legend(chart_priv_t *p, const tile_data_t *d)
{
    bool ok = d->state == MS_OK;
    for (int k = 0; k < p->n_ser; k++) {
        /* The names arrive with the first reading; until then, and through
         * a failed scrape, the last ones stay up. */
        if (ok && k < d->n_children) {
            label_set_if_changed(p->leg_name[k], d->child_label[k]);
        }
        const char *v = ok && k < d->n_children ? d->child_num[k] : "--";
        label_set_if_changed(p->leg_val[k], v);
        text_color_if_changed(p->leg_val[k], ok ? COL_TEXT : COL_STALE);

        const char *nm = lv_label_get_text(p->leg_name[k]);
        lv_coord_t vw = lv_txt_get_width(v, (uint32_t)strlen(v), FONT_L, 0,
                                         LV_TEXT_FLAG_NONE);
        lv_coord_t nw = lv_txt_get_width(nm, (uint32_t)strlen(nm), FONT_S, 0,
                                         LV_TEXT_FLAG_NONE);
        lv_coord_t room = p->leg_w - 20 - 8 - vw - 6;
        if (room < 24) room = 24;
        if (nw > room) nw = room;
        lv_obj_set_width(p->leg_name[k], nw);
        lv_coord_t x0 = lv_obj_get_x(p->leg_bar[k]);
        lv_obj_set_x(p->leg_val[k], x0 + 20 + nw + (nw ? 6 : 0));
    }
}

static void chartt_build(tile_inst_t *t, lv_obj_t *body)
{
    chart_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    lv_coord_t w = TILE_W(t->spec->w) - 2 * PAD_S;
    lv_coord_t h = TILE_H(t->spec->h) - 2 * PAD_S - 20;

    p->val = make_label(body, FONT_NUM_L, COL_TEXT);
    /*
     * Left to size itself. The suffix is aligned to this label's right edge
     * (see the update below), so giving it a fixed width parks the unit
     * outside the tile and it vanishes -- which is exactly what a width bound
     * here did. The big-number tile can bound its value because its suffix
     * sits underneath at a fixed position; these cannot.
     */
    lv_obj_set_pos(p->val, 0, 0);
    p->suf = make_label(body, FONT_M, COL_DIM);

    /*
     * Vertical budget, explicitly: the value occupies the top ~64px, the
     * caption needs CAP_H at the bottom, and the chart gets what is left.
     * Positioning the caption at h-4 put its TOP 4px from the bottom edge, so
     * its whole height overflowed the body -- which clips, so it vanished.
     */
    make_chart(t, body, p, TILE_HIST_MAX, true);
    lv_obj_set_style_text_font(p->chart, FONT_XS, LV_PART_TICKS);
    lv_obj_set_style_text_color(p->chart, COL_DIM, LV_PART_TICKS);
    lv_obj_add_event_cb(p->chart, chart_tick_cb, LV_EVENT_DRAW_PART_BEGIN, t);
    /* The right axis: values are mapped to 0..CHART_SPAN on both sides, and
     * its labels sit as far off the plot as the left ones do. */
    lv_chart_set_range(p->chart, LV_CHART_AXIS_SECONDARY_Y, 0, CHART_SPAN);
    lv_obj_set_style_pad_right(p->chart,
                               lv_obj_get_style_pad_left(p->chart, LV_PART_TICKS),
                               LV_PART_TICKS);

    p->cap = make_label(body, FONT_XS, COL_DIM);
    lv_label_set_text(p->cap, "");      /* written by the first update */
    lv_obj_set_pos(p->cap, 0, h - CAP_H + 1);

    /* Placed with a starting gutter; the first range fits it properly. */
    p->axis = true;
    p->w = w;
    p->h = h;
    p->top = CHART_TOP;
    p->gutter = 0;
    p->rgutter = 0;
    p->lo = 0;
    p->hi = 1;
    if (t->spec->n_lines > 1) lines_build(t, body, p);
    chart_fit_axis(p);
}

static void chartt_update(tile_inst_t *t, const tile_data_t *d)
{
    chart_priv_t *p = t->priv;
    if (p == NULL) return;
    p->scale = d->scale;
    p->group = d->group;
    p->fmt   = d->fmt;

    int points = chart_points_for(d->interval_s);
    if (p->n_ser > 1) {
        lines_legend(p, d);
        chart_sync(t, p, points);
        /* With no single value to sit beside, a state has nowhere to go
         * but the caption. */
        if (d->state == MS_OK) chart_caption(p, points, d->interval_s);
        else label_set_if_changed(p->cap, d->restarted ? "restarted"
                                          : tile_state_caption(d));
        return;
    }

    const char *txt = d->state == MS_OK ? d->num : "--";
    const lv_font_t *f = fit_font(d->numeric_only ? FONT_NUM_L : FONT_XL, txt,
                                  d->numeric_only,
                                  TILE_W(t->spec->w) - 2 * PAD_S);
    if (lv_obj_get_style_text_font(p->val, 0) != f) {
        lv_obj_set_style_text_font(p->val, f, 0);
    }
    label_set_if_changed(p->val, d->state == MS_OK ? d->num : "--");
    text_color_if_changed(p->val, d->state == MS_OK ? app_theme_sev(t->last_sev) : COL_STALE);
    label_set_if_changed(p->suf, suf_text(d));
    lv_obj_align_to(p->suf, p->val, LV_ALIGN_OUT_RIGHT_BOTTOM, 8, -8);

    chart_sync(t, p, points);         /* first: it settles p->growth */
    chart_caption(p, points, d->interval_s);
}

const tile_vt_t tile_chart_vt = {
    "Chart", 2, 2, TILE_SPARK, chartt_build, chartt_update, chart_destroy,
};

/*
 * The range a ratio widget spans when the panel does not say.
 *
 * vmin/vmax are in the SOURCE domain, not the displayed one: a panel whose
 * format is "percent" is fed a 0..1 ratio, so its full arc is 1.0, and
 * setting vmax to 100 there pins the needle near zero while the number above
 * it reads 99%. Defaulting from the format gets the common cases right
 * without anyone having to know that.
 */
static float ratio_hi(const tile_inst_t *t, const tile_data_t *d)
{
    if (!isnan(t->spec->vmax)) return t->spec->vmax;

    /*
     * vmin/vmax are in the DISPLAYED domain, not the source one: the poller
     * publishes a 0..1 ratio as 0..100 for a percent panel, so full scale is
     * 100 whatever the metric underneath reads. Getting this backwards gave a
     * percent gauge a range of 1 against a value of 98, and an arc that was
     * simply always full.
     */
    if (d->fmt == FMT_PCT_01 || d->fmt == FMT_PCT_100) return 100.0f;

    /*
     * Otherwise the highest reading so far. A gauge needs a full scale and
     * there is often nowhere to look one up -- an inference server does not
     * export its own concurrency limit -- so the peak is the only number
     * available that means anything. Before the first sample it is 1, which
     * is what the old default was for everything.
     */
    return (d->peak > 0.0f) ? d->peak : 1.0f;
}

/* -------------------------------------------------------------- TILE_BAR */

typedef struct {
    lv_obj_t  *bar, *val, *suf, *range;
    lv_color_t fill;          /* what the indicator was last painted */
    bool       has_fill;
} bar_priv_t;

static void bar_build(tile_inst_t *t, lv_obj_t *body)
{
    bar_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    lv_coord_t w = TILE_W(t->spec->w) - 2 * PAD_S;

    p->val = make_label(body, FONT_NUM_M, COL_TEXT);
    lv_obj_set_pos(p->val, 0, 0);
    p->suf = make_label(body, FONT_M, COL_DIM);

    p->bar = lv_bar_create(body);
    lv_obj_set_size(p->bar, w, 20);
    lv_obj_set_pos(p->bar, 0, TILE_H(t->spec->h) - 2 * PAD_S - 20 - 40);
    lv_bar_set_range(p->bar, 0, CHART_SPAN);
    lv_obj_set_style_bg_color(p->bar, COL_PANEL_ALT, LV_PART_MAIN);
    lv_obj_set_style_bg_color(p->bar, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(p->bar, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(p->bar, 3, LV_PART_INDICATOR);

    p->range = make_label(body, FONT_XS, COL_DIM);
    lv_obj_set_pos(p->range, 0, TILE_H(t->spec->h) - 2 * PAD_S - 20 - 16);
}

static void bar_update(tile_inst_t *t, const tile_data_t *d)
{
    bar_priv_t *p = t->priv;
    if (p == NULL) return;
    const lv_font_t *f = num_font(t, d->numeric_only);
    if (lv_obj_get_style_text_font(p->val, 0) != f) {
        lv_obj_set_style_text_font(p->val, f, 0);
    }
    label_set_if_changed(p->val, d->state == MS_OK ? d->num : "--");
    text_color_if_changed(p->val, d->state == MS_OK ? app_theme_sev(t->last_sev) : COL_STALE);
    label_set_if_changed(p->suf, suf_text(d));
    lv_obj_align_to(p->suf, p->val, LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -6);

    float lo = isnan(t->spec->vmin) ? 0.0f : t->spec->vmin;
    float hi = ratio_hi(t, d);
    if (hi <= lo) hi = lo + 1.0f;

    if (d->state == MS_OK) {
        float frac = (d->value - lo) / (hi - lo);
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        int32_t want = (int32_t)(frac * CHART_SPAN);
        /* lv_bar restarts its animation on every set, even to the same value. */
        if (lv_bar_get_value(p->bar) != want) {
            lv_bar_set_value(p->bar, want, LV_ANIM_OFF);
        }
        lv_color_t c = app_theme_ramp((ramp_t)t->spec->ramp, frac,
                                      app_theme_sev(t->last_sev));
        /* The indicator only. The track keeps the colour it was built with:
         * painted the same as the fill, every bar read as full. */
        if (!p->has_fill || p->fill.full != c.full) {
            lv_obj_set_style_bg_color(p->bar, c, LV_PART_INDICATOR);
            p->fill     = c;
            p->has_fill = true;
        }
    }

    char a[24], b[24];
    fmt_style_t rsy = { ui_fmt_magnitude(d->fmt), "", d->scale, d->group,
                        NULL, NULL };
    /* Same reasoning as the gauge's caption: a range describing whole numbers
     * should be written in whole numbers. */
    fmt_state_t rs = { 0 };
    rs.seen_fraction = d->seen_fraction;
    bool rn;
    char ra[16], rb[16];
    ui_fmt_value(lo, &rsy, &rs, a, sizeof(a), ra, sizeof(ra), &rn);
    rs.exp = 0; rs.valid = false;
    ui_fmt_value(hi, &rsy, &rs, b, sizeof(b), rb, sizeof(rb), &rn);
    label_set_fmt_if_changed(p->range, "%s  -  %s", a, b);
}

static void bar_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_bar_vt = {
    "Bar", 1, 1, TILE_STAT, bar_build, bar_update, bar_destroy,
};

/* ------------------------------------------------------------ TILE_GAUGE */

typedef struct { lv_obj_t *arc, *val, *suf; } gauge_priv_t;

static void gauge_build(tile_inst_t *t, lv_obj_t *body)
{
    gauge_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    lv_coord_t w = TILE_W(t->spec->w) - 2 * PAD_S;
    lv_coord_t h = TILE_H(t->spec->h) - 2 * PAD_S - 20;
    lv_coord_t d = (w < h ? w : h) - 4;

    /*
     * lv_arc, not lv_meter. A meter draws every tick as a rotated masked line
     * and lays out every tick label on each invalidation -- 31 masked draws
     * plus text layout per repaint, for twelve tiles on a PSRAM framebuffer.
     * An arc draws two strokes. lv_meter is worth it in the detail view,
     * where there is one and it repaints rarely.
     */
    p->arc = lv_arc_create(body);
    lv_obj_set_size(p->arc, d, d);
    lv_obj_align(p->arc, LV_ALIGN_CENTER, 0, 0);
    lv_arc_set_rotation(p->arc, 135);
    lv_arc_set_bg_angles(p->arc, 0, 270);
    lv_arc_set_range(p->arc, 0, CHART_SPAN);
    lv_arc_set_value(p->arc, 0);
    lv_obj_remove_style(p->arc, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(p->arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(p->arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(p->arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(p->arc, COL_PANEL_ALT, LV_PART_MAIN);
    lv_obj_set_style_arc_color(p->arc, COL_ACCENT, LV_PART_INDICATOR);

    p->val = make_label(body, FONT_NUM_M, COL_TEXT);
    lv_obj_align(p->val, LV_ALIGN_CENTER, 0, -4);
    p->suf = make_label(body, FONT_XS, COL_DIM);
    lv_obj_align(p->suf, LV_ALIGN_CENTER, 0, 22);
}

static void gauge_update(tile_inst_t *t, const tile_data_t *d)
{
    gauge_priv_t *p = t->priv;
    if (p == NULL) return;
    label_set_if_changed(p->val, d->state == MS_OK ? d->num : "--");
    text_color_if_changed(p->val, d->state == MS_OK ? app_theme_sev(t->last_sev) : COL_STALE);

    /*
     * On an auto-ranged gauge the caption says what full scale is, because
     * otherwise the needle is a fraction of a number the reader cannot see --
     * "5" against an invisible maximum tells you nothing.
     */
    if (d->state == MS_OK && isnan(t->spec->vmax) &&
        d->fmt != FMT_PCT_01 && d->fmt != FMT_PCT_100 && d->peak > 0.0f) {
        char pk[56], line[72];
        fmt_style_t psy = { d->fmt, d->unit ? d->unit : "", d->scale, d->group,
                            NULL, NULL };
        /*
         * Seeded with the series' integrality, not left blank: a caption
         * formatted from nothing falls back to three significant digits, so a
         * queue depth that has only ever been whole numbers read "6 of 6.00".
         * Fresh otherwise -- the value's prefix hysteresis is about the value,
         * and letting the peak steer it would drag the reading's scale around.
         */
        fmt_state_t ps = { 0 };
        ps.seen_fraction = d->seen_fraction;
        char num[32], suf[16]; bool numeric;
        ui_fmt_value(d->peak, &psy, &ps, num, sizeof(num),
                     suf, sizeof(suf), &numeric);
        snprintf(pk, sizeof(pk), "%s%s%s", num, suf[0] ? " " : "", suf);
        snprintf(line, sizeof(line), "of %s", pk);
        label_set_if_changed(p->suf, line);
    } else {
        label_set_if_changed(p->suf, suf_text(d));
    }
    lv_obj_align(p->val, LV_ALIGN_CENTER, 0, -4);
    lv_obj_align(p->suf, LV_ALIGN_CENTER, 0, 22);

    float lo = isnan(t->spec->vmin) ? 0.0f : t->spec->vmin;
    float hi = ratio_hi(t, d);
    if (hi <= lo) hi = lo + 1.0f;

    if (d->state == MS_OK) {
        float frac = (d->value - lo) / (hi - lo);
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        int16_t want = (int16_t)(frac * CHART_SPAN);
        if (lv_arc_get_value(p->arc) != want) lv_arc_set_value(p->arc, want);
        /* A ramp colours by position in the range; without one the arc takes
         * the threshold colour, which on a panel with no thresholds set is a
         * single colour forever. */
        lv_obj_set_style_arc_color(p->arc,
            app_theme_ramp((ramp_t)t->spec->ramp, frac,
                           app_theme_sev(t->last_sev)),
            LV_PART_INDICATOR);
    }
}

static void gauge_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_gauge_vt = {
    "Gauge", 1, 1, TILE_STAT, gauge_build, gauge_update, gauge_destroy,
};

/* ----------------------------------------------------------- TILE_STATUS */

typedef struct { lv_obj_t *dot, *word, *sub; } status_priv_t;

static void status_build(tile_inst_t *t, lv_obj_t *body)
{
    status_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    /* A filled circle, not LV_SYMBOL_OK: the symbol glyphs live in the text
     * faces and the numeric faces are digits-only, so a large tick would have
     * to drag a whole text face along for one character. */
    p->dot = make_dot(body, 44, COL_OK);
    lv_obj_align(p->dot, LV_ALIGN_TOP_MID, 0, 2);

    p->word = make_label(body, FONT_L, COL_TEXT);
    lv_obj_align(p->word, LV_ALIGN_TOP_MID, 0, 52);

    p->sub = make_label(body, FONT_XS, COL_DIM);
    lv_obj_align(p->sub, LV_ALIGN_TOP_MID, 0, 76);
}

static void status_update(tile_inst_t *t, const tile_data_t *d)
{
    status_priv_t *p = t->priv;
    if (p == NULL) return;
    bool up = d->state == MS_OK && d->value != 0.0f;

    bg_color_if_changed(p->dot, d->state != MS_OK ? COL_STALE : up ? COL_OK : COL_CRIT);
    label_set_if_changed(p->word, d->state != MS_OK ? "?" : up ? "UP" : "DOWN");
    text_color_if_changed(p->word, d->state != MS_OK ? COL_STALE : up ? COL_OK : COL_CRIT);
    label_set_if_changed(p->sub, tile_state_caption(d));
    lv_obj_align(p->word, LV_ALIGN_TOP_MID, 0, 52);
    lv_obj_align(p->sub, LV_ALIGN_TOP_MID, 0, 76);
}

static void status_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_status_vt = {
    "Status", 1, 1, TILE_STAT, status_build, status_update, status_destroy,
};

/* ------------------------------------------------------------- TILE_HIST */

/*
 * A histogram shown as a histogram.
 *
 * Reducing one to a single p99 throws away the shape, which is usually the
 * interesting part -- a bimodal latency distribution and a smooth one can
 * share a p99 and mean completely different things. Bars are the
 * NON-cumulative share per bucket; the exposition format gives cumulative
 * counts, and drawing those is a monotonic ramp that tells you nothing.
 */
typedef struct {
    lv_obj_t *chart;
    lv_chart_series_t *ser;
    lv_obj_t *lo_lbl, *hi_lbl;
    lv_obj_t *q_lbl[3];
    lv_obj_t *q_val[3];
} hist_priv_t;

static void hist_build(tile_inst_t *t, lv_obj_t *body)
{
    hist_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    lv_coord_t w = TILE_W(t->spec->w) - 2 * PAD_S;
    lv_coord_t h = TILE_H(t->spec->h) - 2 * PAD_S - 20;

    /* Quantile rows take a fixed strip at the bottom; the bars get the rest. */
    const lv_coord_t QROW = 20;
    lv_coord_t qh = 3 * QROW;
    lv_coord_t ch = h - qh - 14;
    if (ch < 30) ch = 30;

    p->chart = lv_chart_create(body);
    lv_chart_set_type(p->chart, LV_CHART_TYPE_BAR);
    lv_chart_set_div_line_count(p->chart, 0, 0);
    lv_chart_set_range(p->chart, LV_CHART_AXIS_PRIMARY_Y, 0, CHART_SPAN);
    lv_obj_set_size(p->chart, w, ch);
    lv_obj_set_pos(p->chart, 0, 0);
    lv_obj_set_style_bg_opa(p->chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p->chart, 0, 0);
    lv_obj_set_style_pad_all(p->chart, 0, 0);
    lv_obj_set_style_pad_column(p->chart, 2, LV_PART_ITEMS);
    lv_obj_clear_flag(p->chart, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(p->chart, LV_OBJ_FLAG_CLICKABLE);
    p->ser = lv_chart_add_series(p->chart, COL_ACCENT, LV_CHART_AXIS_PRIMARY_Y);

    /* The bounds of the range the bars span, so the shape has a scale. */
    p->lo_lbl = make_label(body, FONT_XS, COL_DIM);
    lv_obj_set_pos(p->lo_lbl, 0, ch + 1);
    p->hi_lbl = make_label(body, FONT_XS, COL_DIM);
    lv_obj_set_style_text_align(p->hi_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_width(p->hi_lbl, w / 2);
    lv_obj_set_pos(p->hi_lbl, w - w / 2, ch + 1);

    static const char *const names[3] = { "p50", "p90", "p99" };
    for (int i = 0; i < 3; i++) {
        p->q_lbl[i] = make_label(body, FONT_XS, COL_DIM);
        lv_label_set_text(p->q_lbl[i], names[i]);
        lv_obj_set_pos(p->q_lbl[i], 0, ch + 14 + i * QROW);

        p->q_val[i] = make_label(body, FONT_S, COL_TEXT);
        lv_obj_set_pos(p->q_val[i], 40, ch + 14 + i * QROW);
    }
}

static void hist_update(tile_inst_t *t, const tile_data_t *d)
{
    hist_priv_t *p = t->priv;
    if (p == NULL) return;

    if (d->state != MS_OK || !d->has_hist || d->n_buckets == 0) {
        /* The bars go with the numbers: left up, the tile said "no data"
         * over the last distribution it had drawn. */
        lv_obj_add_flag(p->chart, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < 3; i++) label_set_if_changed(p->q_val[i], "--");
        label_set_if_changed(p->lo_lbl, "");
        label_set_if_changed(p->hi_lbl, tile_state_caption(d));
        return;
    }

    /* Scale to the tallest bar rather than to 1.0: most buckets in a real
     * latency histogram hold a few percent, and a fixed 0..1 scale renders
     * them as invisible slivers. */
    float peak = 0;
    for (int i = 0; i < d->n_buckets; i++) {
        if (d->bucket_share[i] > peak) peak = d->bucket_share[i];
    }
    if (peak <= 0) peak = 1.0f;

    lv_obj_clear_flag(p->chart, LV_OBJ_FLAG_HIDDEN);
    lv_chart_set_point_count(p->chart, d->n_buckets);
    for (int i = 0; i < d->n_buckets; i++) {
        lv_coord_t v = (lv_coord_t)((d->bucket_share[i] / peak) * CHART_SPAN);
        lv_chart_set_value_by_id(p->chart, p->ser, (uint16_t)i, v);
    }
    lv_chart_refresh(p->chart);

    char buf[32];
    fmt_style_t hsy = { d->fmt, d->unit ? d->unit : "", d->scale, d->group,
                        NULL, NULL };
    ui_fmt_join(0.0, &hsy, buf, sizeof(buf));
    label_set_if_changed(p->lo_lbl, buf);

    /* The last bound is +Inf by construction, so label the highest finite
     * one -- "+Inf" as an axis label tells the reader nothing. */
    float hi = 0;
    for (int i = 0; i < d->n_buckets; i++) {
        if (isfinite(d->bucket_le[i])) hi = d->bucket_le[i];
    }
    ui_fmt_join(hi, &hsy, buf, sizeof(buf));
    label_set_if_changed(p->hi_lbl, buf);

    const float q[3] = { d->p50, d->p90, d->p99 };
    for (int i = 0; i < 3; i++) {
        if (isfinite(q[i])) {
            ui_fmt_join(q[i], &hsy, buf, sizeof(buf));
            label_set_if_changed(p->q_val[i], buf);
            text_color_if_changed(p->q_val[i], COL_TEXT);
        } else {
            label_set_if_changed(p->q_val[i], "--");
            text_color_if_changed(p->q_val[i], COL_STALE);
        }
    }
}

static void hist_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_hist_vt = {
    /* Needs a 2x2: three quantile rows plus bars will not fit in 128px, and
     * the fallback to a plain p99 number is the honest degradation. */
    "Histogram", 2, 2, TILE_STAT, hist_build, hist_update, hist_destroy,
};

/* ------------------------------------------------------------ TILE_MULTI */

/*
 * One metric across several label sets, as ranked bars.
 *
 * Deliberately bars and not small multiples: per-CPU or per-mode is
 * fundamentally a COMPARISON, and sorted bars answer "which one is hot"
 * instantly from across a room, where eight tiny sparklines answer nothing at
 * that distance.
 *
 * Row order is held steady for about a minute by the poller. Re-ranking every
 * poll makes rows leapfrog continuously and you cannot follow one long enough
 * to read it.
 */
#define MULTI_ROW_H 22

typedef struct {
    lv_obj_t *name[POLLER_ROWS_MAX];
    lv_obj_t *val[POLLER_ROWS_MAX];
    lv_obj_t *bar[POLLER_ROWS_MAX];
    lv_obj_t *more;
    int       rows;
} multi_priv_t;

static void multi_build(tile_inst_t *t, lv_obj_t *body)
{
    multi_priv_t *p = lv_mem_alloc(sizeof(*p));
    if (p == NULL) return;          /* out of memory: an empty tile */
    memset(p, 0, sizeof(*p));
    t->priv = p;

    lv_coord_t w = TILE_W(t->spec->w) - 2 * PAD_S;
    lv_coord_t h = TILE_H(t->spec->h) - 2 * PAD_S - 20;

    p->rows = (h - 14) / MULTI_ROW_H;
    if (p->rows > POLLER_ROWS_MAX) p->rows = POLLER_ROWS_MAX;
    if (p->rows < 1) p->rows = 1;

    lv_coord_t name_w = w < 260 ? 74 : 110;
    lv_coord_t val_w  = w < 260 ? 54 : 70;
    lv_coord_t bar_x  = name_w + val_w + 8;
    lv_coord_t bar_w  = w - bar_x;
    if (bar_w < 20) bar_w = 20;

    for (int r = 0; r < p->rows; r++) {
        lv_coord_t y = r * MULTI_ROW_H;

        p->name[r] = make_label(body, FONT_S, COL_DIM);
        lv_label_set_long_mode(p->name[r], LV_LABEL_LONG_DOT);
        lv_obj_set_width(p->name[r], name_w);
        lv_obj_set_pos(p->name[r], 0, y + 2);

        p->val[r] = make_label(body, FONT_S, COL_TEXT);
        lv_obj_set_style_text_align(p->val[r], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_width(p->val[r], val_w);
        lv_obj_set_pos(p->val[r], name_w, y + 2);

        p->bar[r] = lv_bar_create(body);
        lv_obj_set_size(p->bar[r], bar_w, 8);
        lv_obj_set_pos(p->bar[r], bar_x, y + 7);
        lv_bar_set_range(p->bar[r], 0, CHART_SPAN);
        lv_obj_set_style_bg_color(p->bar[r], COL_PANEL_ALT, LV_PART_MAIN);
        lv_obj_set_style_bg_color(p->bar[r], COL_ACCENT, LV_PART_INDICATOR);
        lv_obj_set_style_radius(p->bar[r], 2, LV_PART_MAIN);
        lv_obj_set_style_radius(p->bar[r], 2, LV_PART_INDICATOR);
    }

    p->more = make_label(body, FONT_XS, COL_DIM);
    lv_obj_set_pos(p->more, 0, p->rows * MULTI_ROW_H + 1);
}

static void multi_update(tile_inst_t *t, const tile_data_t *d)
{
    multi_priv_t *p = t->priv;
    if (p == NULL) return;

    if (d->state != MS_OK || d->n_children == 0) {
        for (int r = 0; r < p->rows; r++) {
            hidden_if_changed(p->name[r], true);
            hidden_if_changed(p->val[r], true);
            hidden_if_changed(p->bar[r], true);
        }
        label_set_if_changed(p->more, tile_state_caption(d));
        return;
    }

    /* Scale to the largest child, so the comparison fills the tile whatever
     * the absolute magnitudes happen to be. */
    float peak = 0;
    for (int i = 0; i < d->n_children; i++) {
        if (d->child_value[i] > peak) peak = d->child_value[i];
    }
    if (peak <= 0) peak = 1.0f;

    for (int r = 0; r < p->rows; r++) {
        if (r >= d->n_children) {
            hidden_if_changed(p->name[r], true);
            hidden_if_changed(p->val[r], true);
            hidden_if_changed(p->bar[r], true);
            continue;
        }
        hidden_if_changed(p->name[r], false);
        hidden_if_changed(p->val[r], false);
        hidden_if_changed(p->bar[r], false);

        int i = d->child_order ? d->child_order[r] : r;
        if (i >= d->n_children) i = r;

        label_set_if_changed(p->name[r], d->child_label[i]);
        label_set_if_changed(p->val[r], d->child_num[i]);

        int32_t want = (int32_t)((d->child_value[i] / peak) * CHART_SPAN);
        if (lv_bar_get_value(p->bar[r]) != want) {
            lv_bar_set_value(p->bar[r], want, LV_ANIM_OFF);
        }
    }

    if (d->n_matched > d->n_children) {
        label_set_fmt_if_changed(p->more, "+%u more",
                                 (unsigned)(d->n_matched - d->n_children));
    } else {
        label_set_if_changed(p->more, "");
    }
}

static void multi_destroy(tile_inst_t *t) { lv_mem_free(t->priv); t->priv = NULL; }

const tile_vt_t tile_multi_vt = {
    /* Needs the width for name + value + bar on one row. */
    "Multi-series", 2, 1, TILE_STAT, multi_build, multi_update, multi_destroy,
};
