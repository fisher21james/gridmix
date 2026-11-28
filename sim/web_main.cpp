#include <time.h>
// Browser simulator: the real screen code (lib/gridui) compiled to WebAssembly with Emscripten.
// sim/web/index.html drives it: it sets the mix, time and plan, and draws the framebuffer on a canvas.
// Built by sim/build_web.sh (and on GitHub by the workflow).
#include <emscripten.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "gridui.h"
#include "parsers.h"
#include "us_grid.h"
#include "nz_grid.h"
#include "settings.h"
#include "schedule.h"
#include "../test/test_gridcore/fixtures.h"

using namespace gridcore;
using namespace gridui;

static const int W = 480, H = 272;
static uint16_t fb[W * H];
static uint32_t now_ms = 0;
static bool flushed = false;
static int ptr_x = 0, ptr_y = 0;
static bool ptr_down = false;
static bool press_seen = false;      // LVGL has read the current press
static bool release_pending = false; // the mouse came up before LVGL saw the press

// ---- everything the screen is built from (the page changes these)
static GridSnapshot snap;
static bool has_data = true;
static int weekday = 4, minute = 13 * 60 + 20;
static Settings settings;          // country, region and power plan, in the setup page's JSON format
static bool has_plan = true;
static bool view_country = false;
static char header[32] = "SA \xC2\xB7 Adelaide";
static char problem[64] = "";
static int data_age_min = 2;
static bool has_history = false;    // live data has no 24 h history, so the chart shows what the board shows on day one
static float history[HISTORY_POINTS];
static Model last;
static char out[1024];

static void flush_cb(lv_display_t *d, const lv_area_t *, uint8_t *) {
  flushed = true;
  lv_display_flush_ready(d);
}
static uint32_t tick_cb() { return now_ms; }
static void pointer_cb(lv_indev_t *, lv_indev_data_t *data) {
  data->point.x = ptr_x;
  data->point.y = ptr_y;
  data->state = ptr_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
  // A quick click can go down and up between two LVGL reads; make sure LVGL sees the press first
  if (ptr_down) {
    if (press_seen && release_pending) { ptr_down = false; release_pending = false; }
    press_seen = true;
  }
}

static void on_view(bool country) {
  view_country = country;
  EM_ASM({ if (Module.onEvent) Module.onEvent("view", $0); }, country);
}
static void on_scene() {
  EM_ASM({ if (Module.onEvent) Module.onEvent("scene", 0); });
}

static void js_escape(const char *in, char *o, size_t cap) {
  size_t n = 0;
  for (; *in && n + 7 < cap; in++) {
    const unsigned char c = (unsigned char)*in;
    if (c == '"' || c == '\\') { o[n++] = '\\'; o[n++] = c; }
    else if (c < 0x20) n += snprintf(o + n, cap - n, "\\u%04x", c);
    else o[n++] = c;
  }
  o[n] = 0;
}

extern "C" {

EMSCRIPTEN_KEEPALIVE void gm_init() {
  lv_init();
  lv_tick_set_cb(tick_cb);
  lv_display_t *d = lv_display_create(W, H);
  lv_display_set_flush_cb(d, flush_cb);
  lv_display_set_buffers(d, fb, nullptr, sizeof fb, LV_DISPLAY_RENDER_MODE_DIRECT);
  lv_indev_t *in = lv_indev_create();
  lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(in, pointer_cb);
  Callbacks cb;
  cb.view_changed = on_view;
  cb.scene_tapped = on_scene;
  create(cb);
  settings.tou = demo_tariff();
}

// Advances the clock and runs LVGL. Returns 1 if the picture changed.
EMSCRIPTEN_KEEPALIVE int gm_tick(int ms) {
  flushed = false;
  for (int t = 0; t < ms; t += 5) { now_ms += 5; lv_timer_handler(); }
  return flushed;
}
EMSCRIPTEN_KEEPALIVE uint16_t *gm_fb() { return fb; }
EMSCRIPTEN_KEEPALIVE void gm_pointer(int x, int y, int down) {
  ptr_x = x;
  ptr_y = y;
  if (down) {
    if (!ptr_down) press_seen = false;
    ptr_down = true;
    release_pending = false;
  } else if (ptr_down && !press_seen) {
    release_pending = true;   // released next read, after LVGL has seen the press
  } else {
    ptr_down = false;
  }
}

// ---- inputs
EMSCRIPTEN_KEEPALIVE void gm_set_mw(int src, float mw) { if (src >= 0 && src < SOURCE_COUNT) snap.mw[src] = mw < 0 ? 0 : mw; snap.valid = true; }
EMSCRIPTEN_KEEPALIVE void gm_set_charging(float mw) { snap.battery_charging = mw < 0 ? 0 : mw; }
EMSCRIPTEN_KEEPALIVE void gm_set_time(int wd, int min) { weekday = wd; minute = min; }
EMSCRIPTEN_KEEPALIVE void gm_set_has_data(int b) { has_data = b; }
EMSCRIPTEN_KEEPALIVE void gm_set_header(const char *s) { snprintf(header, sizeof header, "%s", s); }
EMSCRIPTEN_KEEPALIVE void gm_set_problem(const char *s) { snprintf(problem, sizeof problem, "%s", s); }
EMSCRIPTEN_KEEPALIVE void gm_set_age(int minutes) { data_age_min = minutes; }
EMSCRIPTEN_KEEPALIVE void gm_set_has_plan(int b) { has_plan = b; }
EMSCRIPTEN_KEEPALIVE void gm_set_view(int country) { view_country = country; }
// 0 = sample curve (for the sample scenes), 1 = none yet (live data, like a freshly set up display)
EMSCRIPTEN_KEEPALIVE void gm_set_history_mode(int live) {
  has_history = live;
  for (float &h : history) h = NAN;
  if (live && has_data) history[HISTORY_POINTS - 1] = snap.renewable_pct();
}

// Settings JSON as the setup page saves it (gridmix.local/api/settings). Returns "" or the reason it was refused.
EMSCRIPTEN_KEEPALIVE const char *gm_set_settings(const char *json) {
  char err[96];
  if (!settings_from_json(json, strlen(json), settings, err, sizeof err)) { snprintf(out, sizeof out, "%s", err); return out; }
  out[0] = 0;
  return out;
}
EMSCRIPTEN_KEEPALIVE const char *gm_get_settings() {
  if (!settings_to_json(settings, true, out, sizeof out)) out[0] = 0;
  return out;
}

// Paste a real API answer. kind: 0 = Open Electricity generation, 1 = Open Electricity market, 2 = EIA,
// 4 = Carbon Intensity (Great Britain), 6 = RTE (France).
EMSCRIPTEN_KEEPALIVE const char *gm_parse(int kind, const char *json) {
  const size_t len = strlen(json);
  if (kind == 1) {
    MarketInfo mk;
    if (!parse_openelectricity_market(json, len, snap.data_time, mk)) { snprintf(out, sizeof out, "Couldn't read that as Open Electricity market data."); return out; }
    merge_market(snap, mk);
    snprintf(out, sizeof out, "Rooftop solar estimate %s.", mk.has_rooftop_forecast ? "added" : "not in this answer");
    return out;
  }
  GridSnapshot s;
  const bool ok = kind == 0 ? parse_openelectricity(json, len, s) : kind == 4 ? parse_carbon_intensity(json, len, s)
                : kind == 6 ? parse_rte(json, len, s)
                : kind == 8 ? parse_us(settings.region, json, len, (int64_t)time(nullptr), s)
                : kind == 10 ? parse_nz(json, len, feed_for(settings.country, settings.region, view_country).region, s)
                             : parse_eia(json, len, s);
  if (!ok) { snprintf(out, sizeof out, "Couldn't read that as %s data.", kind == 0 ? "Open Electricity generation" : "EIA"); return out; }
  snap = s;
  has_data = true;
  snprintf(out, sizeof out, "Read OK: %.0f MW total, %.0f%% renewable%s.", s.total(), s.renewable_pct(), s.estimated ? " (part estimated)" : "");
  return out;
}

// The exact request the display would send (same code as the firmware).
// kind: 0 = generation, 1 = market, 2 = EIA, 3 = 24-hour history, 4 = GB now, 5 = GB 24-hour history,
// 6 = France now, 7 = France 24-hour history, 8 = US grid now, 9 = US grid 24-hour history (Midwest only).
// The EIA URL ends with "api_key=" for the page to add the key.
EMSCRIPTEN_KEEPALIVE const char *gm_url(int kind, const char *country, const char *region, int country_view, double now_utc) {
  const Feed f = feed_for(country, region, country_view);
  size_t n = 0;
  if (kind == 2) n = f.source == SRC_EIA ? eia_url(f, out, sizeof out) : 0;
  else if (kind == 4) n = f.source == SRC_CARBON_INTENSITY ? ci_url(f, out, sizeof out) : 0;
  else if (kind == 5) n = f.source == SRC_CARBON_INTENSITY ? ci_history_url(f, (int64_t)now_utc, out, sizeof out) : 0;
  else if (kind == 6) n = f.source == SRC_RTE ? rte_url(out, sizeof out) : 0;
  else if (kind == 7) n = f.source == SRC_RTE ? rte_history_url((int64_t)now_utc, out, sizeof out) : 0;
  else if (kind == 8) n = f.source == SRC_US ? us_url(f.region, (int64_t)now_utc, out, sizeof out) : 0;
  else if (kind == 9) n = f.source == SRC_US ? us_history_url(f.region, (int64_t)now_utc, out, sizeof out) : 0;
  else if (f.source == SRC_OPEN_ELECTRICITY) {
    if (kind == 0) n = oe_power_url(f, (int64_t)now_utc, out, sizeof out);
    else if (kind == 3) n = oe_history_url(f, (int64_t)now_utc, out, sizeof out);
    else if (f.has_market) n = oe_market_url(f, (int64_t)now_utc, out, sizeof out);
  }
  if (!n) out[0] = 0;
  return out;
}

// Form body to POST for the US grid (New England), or "" for a plain GET
EMSCRIPTEN_KEEPALIVE const char *gm_post_body(const char *region) {
  const char *b = us_post_body(region);
  snprintf(out, sizeof out, "%s", b ? b : "");
  return out;
}

// The 24-hour history answer (same request the display makes after start-up). Call after the mix.
EMSCRIPTEN_KEEPALIVE const char *gm_load_history(const char *json) {
  static HistoryPoint pts[64];
  // Open Electricity hourly, or Carbon Intensity half-hourly (it has "generationmix")
  const int n = !strcmp(settings.country, "US") ? parse_us_history(settings.region, json, strlen(json), (int64_t)time(nullptr), pts, 48)
              : strstr(json, "generationmix") ? parse_carbon_intensity_history(json, strlen(json), pts, 64)
              : strstr(json, "date_heure")    ? parse_rte_history(json, strlen(json), pts, 64)
                                              : parse_openelectricity_history(json, strlen(json), pts, 64);
  if (!n) { snprintf(out, sizeof out, "Couldn't read the 24-hour history."); return out; }
  has_history = true;
  for (float &h : history) h = NAN;
  const int64_t end = snap.data_time / 1800;
  for (int i = 0; i < n; i++)
    for (int half = 0; half < 2; half++) {
      const int64_t idx = pts[i].time / 1800 + half - (end - (HISTORY_POINTS - 1));
      if (idx >= 0 && idx < HISTORY_POINTS) history[idx] = pts[i].renewable_pct;
    }
  if (has_data) history[HISTORY_POINTS - 1] = snap.renewable_pct();
  snprintf(out, sizeof out, "24-hour history: %d points.", n);
  return out;
}

// The two real captures the tests use
EMSCRIPTEN_KEEPALIVE void gm_load_real(int which) {
  GridSnapshot s;
  if (which == 0) {
    parse_openelectricity(OE_SA1_FUELTECH, strlen(OE_SA1_FUELTECH), s);
    MarketInfo mk;
    parse_openelectricity_market(OE_SA1_MARKET, strlen(OE_SA1_MARKET), s.data_time, mk);
    merge_market(s, mk);
  } else {
    parse_eia(EIA_ERCOT, strlen(EIA_ERCOT), s);
  }
  snap = s;
  has_data = true;
}

EMSCRIPTEN_KEEPALIVE void gm_load_demo(int i) {
  const DemoScene d = demo_scene(i);
  snap = demo_snapshot(d);
  has_data = true;
  weekday = d.weekday;
  minute = d.minute;
  snprintf(header, sizeof header, "%s", d.region);
}

// Builds the screen from the inputs, as the firmware does. Returns a JSON summary for the page.
EMSCRIPTEN_KEEPALIVE const char *gm_apply() {
  const CountryInfo &ci = country_info(settings.country);
  set_currency(ci.currency);   // before the rate is formatted
  set_language(settings.local_lang ? lang_from_code(ci.lang) : LANG_EN);
  const DataSource src = feed_for(settings.country, settings.region, view_country).source;
  const Tariff plan = settings.active_tariff();
  Model m = model_build(snap, has_data, header, weekday, minute, has_plan && settings.has_tariff() ? &plan : nullptr);
  m.view_country = view_country;
  m.show_imports = ci.imports;
  m.show_geothermal = ci.geothermal;
  m.single_view = ci.single_view;
  m.show_nuclear = !ci.no_nuclear;
  if (ci.single_view) m.view_country = false;
  char ago[48];
  snprintf(ago, sizeof ago, "%s", T("Waiting for data"));
  if (has_data) format_ago((int64_t)data_age_min * 60, ago, sizeof ago);
  const Freshness fresh = (Freshness)freshness_level(src, (int64_t)data_age_min * 60);
  m.freshness = fresh;
  if (!has_history) demo_history(m);
  else for (int i = 0; i < HISTORY_POINTS; i++) m.history[i] = history[i];
  char local_sub[56];
  snprintf(local_sub, sizeof local_sub, T("My region \xC2\xB7 %s"), T(ci.local_sub));
  model_views(m, region_label(settings.country, settings.region), local_sub, ci.name, T(ci.whole_sub), T(ci.freq), ago, fresh);
  if (problem[0] && !has_data) {
    snprintf(m.advice, sizeof m.advice, "%s", T(problem));
    m.tone = TONE_BAD;
  }
  update(m);
  last = m;

  char adv[160], per[40];
  js_escape(m.advice, adv, sizeof adv);
  js_escape(m.period, per, sizeof per);
  int n = snprintf(out, sizeof out,
                   "{\"renewable\":%.1f,\"total\":%.0f,\"has_rate\":%s,\"rate\":\"%s\",\"period\":\"%s\","
                   "\"band\":%d,\"advice\":\"%s\",\"tone\":%d,\"sky\":%d,\"clock\":\"%s\",\"estimated\":%s,\"shares\":[",
                   has_data ? snap.renewable_pct() : 0.0f, snap.total(),
                   m.has_rate ? "true" : "false", m.rate, per, (int)m.band, adv, (int)m.tone, (int)m.sky, m.clock,
                   snap.estimated ? "true" : "false");
  for (int i = 0; i < SOURCE_COUNT && n < (int)sizeof out - 16; i++)
    n += snprintf(out + n, sizeof out - n, "%s%.1f", i ? "," : "", has_data ? snap.share_pct((Source)i) : 0.0f);
  snprintf(out + n, sizeof out - n, "]}");
  return out;
}

// Current inputs, so the page's sliders can follow a pasted or sample scene
EMSCRIPTEN_KEEPALIVE const char *gm_state() {
  char h[64];
  js_escape(header, h, sizeof h);
  int n = snprintf(out, sizeof out, "{\"data_time\":%lld,\"estimated\":%s,\"weekday\":%d,\"minute\":%d,\"has_data\":%s,\"charging\":%.1f,\"header\":\"%s\",\"mw\":[",
                   (long long)snap.data_time, snap.estimated ? "true" : "false", weekday, minute, has_data ? "true" : "false", snap.battery_charging, h);
  for (int i = 0; i < SOURCE_COUNT; i++) n += snprintf(out + n, sizeof out - n, "%s%.1f", i ? "," : "", snap.mw[i]);
  snprintf(out + n, sizeof out - n, "]}");
  return out;
}

}  // extern "C"
