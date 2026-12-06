#include <pebble.h>
#include "message_keys.auto.h"

// =====================================================================
// Lotus Breathwork — WATCHAPP version
// Differences from the watchface:
//   * Breath starts with the SELECT button or by tapping the on-screen
//     "Start" pill (touch only on touchscreen watches, PBL_TOUCH).
//     No accelerometer shake/tap.
//   * Optional reminders (15 / 30 / 60 min) use the Wakeup API: the watch
//     opens this app at the interval, buzzes, and shows the Start prompt.
//     If ignored, the app closes itself and returns to the watchface.
//   * BACK during a breath cancels the breath; BACK otherwise exits.
// =====================================================================

// ---------- Globals ----------
static Window *s_main_window;
static Layer  *s_canvas_layer;

static GFont s_time_font;
static GFont s_date_font;
static GFont s_label_font;
static GFont s_small_font;

static int  s_batt_pct = 100;
static bool s_bt_connected = true;
static struct tm s_last_time;
static bool s_qt_active = false;

static bool s_launched_by_wakeup = false;
static bool s_completed_this_session = false;

// Battery % at or below this turns red with a trailing "!"
#define BATT_LOW_THRESHOLD 14

// Prompt stays up this long; on a reminder launch the app then closes.
#define PROMPT_TIMEOUT_MS      55000
// After finishing a breath from a reminder launch, close after this long.
#define POST_BREATH_EXIT_MS    30000

#define WAKEUP_COOKIE_REMINDER 1

#if defined(PBL_HEALTH)
static int s_hr_bpm = 0;   // 0 = no reading yet / no sensor on this device
#endif

// ---------- Palette ----------
typedef enum {
  PALETTE_BLOOM  = 0,
  PALETTE_SAND   = 1,
  PALETTE_FOREST = 2,
  PALETTE_FROST  = 3,
  PALETTE_EMBER  = 4
} ColorPalette;

// ---------- Settings ----------
typedef enum {
  HAPTIC_FREQ_HOURLY         = 0,
  HAPTIC_FREQ_HALF_HOURLY    = 1,
  HAPTIC_FREQ_QUARTER_HOURLY = 2
} HapticFrequency;

typedef enum {
  BREATH_PATTERN_478 = 0,  // 4 in, 7 hold, 8 out (default)
  BREATH_PATTERN_55  = 1,  // 5 in, 5 out
  BREATH_PATTERN_BOX = 2   // 4 in, 4 hold, 4 out, 4 hold
} BreathPattern;

typedef struct {
  HapticFrequency haptic_frequency;   // reminder interval
  ColorPalette    palette;
  BreathPattern   breath_pattern;
  bool            haptic_enabled;     // vibration on/off
  bool            reminders_enabled;  // scheduled reminders on/off
} Settings;

static Settings s_settings;

// ---------- Breath tracking / UI state ----------
typedef enum {
  MODE_READY  = 0,   // idle, Start button showing
  MODE_PROMPT = 1,   // reminder fired, Start button + "Breath break time"
  MODE_BREATH = 2    // breath sequence running
} UiMode;

typedef enum {
  PHASE_IN    = 0,
  PHASE_HOLD  = 1,
  PHASE_OUT   = 2,
  PHASE_HOLD2 = 3   // Box breath: hold after exhale
} BreathPhase;

static UiMode s_mode = MODE_READY;

static int s_breath_count_today = 0;
static int s_last_yyyymmdd = 0;

static AppTimer *s_prompt_timer = NULL;   // prompt timeout / auto-exit
static AppTimer *s_breath_timer = NULL;
static BreathPhase s_phase = PHASE_IN;
static int s_phase_remaining = 0;

// ---------- Persistence keys ----------
enum {
  PERSIST_KEY_SETTINGS   = 1,
  PERSIST_KEY_BREATH_CNT = 2,
  PERSIST_KEY_LAST_DATE  = 3
};

// ---------- Utilities ----------
static int prv_date_yyyymmdd(const struct tm *t) {
  return (t->tm_year + 1900) * 10000 + (t->tm_mon + 1) * 100 + t->tm_mday;
}

static void prv_default_settings(void) {
  s_settings.haptic_frequency  = HAPTIC_FREQ_QUARTER_HOURLY;
  s_settings.palette           = PALETTE_BLOOM;
  s_settings.breath_pattern    = BREATH_PATTERN_478;
  s_settings.haptic_enabled    = true;
  s_settings.reminders_enabled = false;   // opt-in: the app should not pop up uninvited
}

static void prv_load_settings(void) {
  prv_default_settings();
  if (!persist_exists(PERSIST_KEY_SETTINGS)) return;

  if (persist_get_size(PERSIST_KEY_SETTINGS) != (int)sizeof(s_settings)) return;  // layout changed
  persist_read_data(PERSIST_KEY_SETTINGS, &s_settings, sizeof(s_settings));

  int hf = (int)s_settings.haptic_frequency;
  if (hf < (int)HAPTIC_FREQ_HOURLY || hf > (int)HAPTIC_FREQ_QUARTER_HOURLY) {
    prv_default_settings();
    return;
  }
  int p = (int)s_settings.palette;
  if (p < (int)PALETTE_BLOOM || p > (int)PALETTE_EMBER) {
    s_settings.palette = PALETTE_BLOOM;
  }
  int bp = (int)s_settings.breath_pattern;
  if (bp < (int)BREATH_PATTERN_478 || bp > (int)BREATH_PATTERN_BOX) {
    s_settings.breath_pattern = BREATH_PATTERN_478;
  }
}

static void prv_save_settings(void) {
  persist_write_data(PERSIST_KEY_SETTINGS, &s_settings, sizeof(s_settings));
  if (s_canvas_layer) {
    layer_mark_dirty(s_canvas_layer);
  }
}

static void prv_load_breath_state(const struct tm *now_tm) {
  int today = prv_date_yyyymmdd(now_tm);

  if (persist_exists(PERSIST_KEY_LAST_DATE)) {
    s_last_yyyymmdd = persist_read_int(PERSIST_KEY_LAST_DATE);
  } else {
    s_last_yyyymmdd = today;
    persist_write_int(PERSIST_KEY_LAST_DATE, s_last_yyyymmdd);
  }

  if (persist_exists(PERSIST_KEY_BREATH_CNT)) {
    s_breath_count_today = persist_read_int(PERSIST_KEY_BREATH_CNT);
  } else {
    s_breath_count_today = 0;
    persist_write_int(PERSIST_KEY_BREATH_CNT, 0);
  }

  if (s_last_yyyymmdd != today) {
    s_last_yyyymmdd = today;
    s_breath_count_today = 0;
    persist_write_int(PERSIST_KEY_LAST_DATE, s_last_yyyymmdd);
    persist_write_int(PERSIST_KEY_BREATH_CNT, s_breath_count_today);
  }
}

static void prv_maybe_rollover_day(const struct tm *now_tm) {
  int today = prv_date_yyyymmdd(now_tm);
  if (today != s_last_yyyymmdd) {
    s_last_yyyymmdd = today;
    s_breath_count_today = 0;
    persist_write_int(PERSIST_KEY_LAST_DATE, s_last_yyyymmdd);
    persist_write_int(PERSIST_KEY_BREATH_CNT, s_breath_count_today);
  }
}

static int prv_interval_minutes(void) {
  switch (s_settings.haptic_frequency) {
    case HAPTIC_FREQ_HOURLY:      return 60;
    case HAPTIC_FREQ_HALF_HOURLY: return 30;
    default:                      return 15;
  }
}

// ---------- Reminders (Wakeup API) ----------
// Keeps exactly one pending wakeup, aligned to the next :00/:15/:30/:45
// boundary (or :00/:30, or :00). Called on every launch, after every
// reminder, and whenever settings change.
static void prv_schedule_next_reminder(void) {
  wakeup_cancel_all();
  if (!s_settings.reminders_enabled) return;

  const int interval_s = prv_interval_minutes() * 60;
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  int into = (t->tm_min % prv_interval_minutes()) * 60 + t->tm_sec;
  time_t next = now - into + interval_s;
  if (next - now < 30) next += interval_s;   // don't re-fire for the boundary we're on

  // E_RANGE = another app already has a wakeup within 60s of this slot.
  // Nudge forward 90s and retry a couple of times.
  for (int attempt = 0; attempt < 3; attempt++) {
    WakeupId id = wakeup_schedule(next + attempt * 90, WAKEUP_COOKIE_REMINDER, false);
    if (id >= 0) {
      APP_LOG(APP_LOG_LEVEL_INFO, "Reminder scheduled (+%ds)", (int)(next + attempt * 90 - now));
      return;
    }
    APP_LOG(APP_LOG_LEVEL_WARNING, "wakeup_schedule failed: %d", (int)id);
  }
}

// ---------- Vibes ----------
static void prv_gentle_vibe(void) {
  static const uint32_t segments[] = { 80, 60, 80 };
  VibePattern pat = {
    .durations    = segments,
    .num_segments = ARRAY_LENGTH(segments),
  };
  vibes_enqueue_custom_pattern(pat);
}

static void prv_tiny_confirm_vibe(void) {
  static const uint32_t segments[] = { 40 };
  VibePattern pat = {
    .durations    = segments,
    .num_segments = ARRAY_LENGTH(segments),
  };
  vibes_enqueue_custom_pattern(pat);
}

static bool prv_vibes_allowed(void) {
  return s_settings.haptic_enabled && !quiet_time_is_active();
}

// ---------- Prompt / idle exit ----------
static void prv_cancel_prompt_timer(void) {
  if (s_prompt_timer) {
    app_timer_cancel(s_prompt_timer);
    s_prompt_timer = NULL;
  }
}

static void prv_prompt_timeout(void *data) {
  s_prompt_timer = NULL;
  if (s_mode == MODE_BREATH) return;

  if (s_launched_by_wakeup) {
    // Opened by a reminder and left alone: go back to the watchface.
    window_stack_pop_all(true);
    return;
  }
  if (s_mode == MODE_PROMPT) {
    s_mode = MODE_READY;
    layer_mark_dirty(s_canvas_layer);
  }
}

static void prv_arm_prompt_timer(uint32_t ms) {
  prv_cancel_prompt_timer();
  s_prompt_timer = app_timer_register(ms, prv_prompt_timeout, NULL);
}

static void prv_show_prompt(void) {
  s_mode = MODE_PROMPT;
  if (prv_vibes_allowed()) prv_gentle_vibe();
  prv_arm_prompt_timer(PROMPT_TIMEOUT_MS);
  layer_mark_dirty(s_canvas_layer);
}

// ---------- Breath sequence ----------
static void prv_breath_tick(void *data);

static void prv_start_breath_sequence(void) {
  if (s_mode == MODE_BREATH) return;   // ignore double triggers (button + touch)

  prv_cancel_prompt_timer();
  s_mode  = MODE_BREATH;
  s_phase = PHASE_IN;

  switch (s_settings.breath_pattern) {
    case BREATH_PATTERN_55:  s_phase_remaining = 5; break;
    case BREATH_PATTERN_BOX: s_phase_remaining = 4; break;
    default:                 s_phase_remaining = 4; break; // 4-7-8
  }

  if (s_breath_timer) {
    app_timer_cancel(s_breath_timer);
    s_breath_timer = NULL;
  }
  s_breath_timer = app_timer_register(1000, prv_breath_tick, NULL);

  if (prv_vibes_allowed()) prv_tiny_confirm_vibe();
  layer_mark_dirty(s_canvas_layer);
}

static void prv_cancel_breath_sequence(void) {
  if (s_breath_timer) {
    app_timer_cancel(s_breath_timer);
    s_breath_timer = NULL;
  }
  s_mode = MODE_READY;
  if (s_launched_by_wakeup) prv_arm_prompt_timer(POST_BREATH_EXIT_MS);
  layer_mark_dirty(s_canvas_layer);
}

static void prv_complete_breath_sequence(void) {
  s_breath_count_today++;
  persist_write_int(PERSIST_KEY_BREATH_CNT, s_breath_count_today);
  s_completed_this_session = true;

  if (prv_vibes_allowed()) prv_gentle_vibe();

  s_mode         = MODE_READY;
  s_breath_timer = NULL;
  if (s_launched_by_wakeup) prv_arm_prompt_timer(POST_BREATH_EXIT_MS);
  layer_mark_dirty(s_canvas_layer);
}

static void prv_breath_tick(void *data) {
  s_breath_timer = NULL;
  s_phase_remaining--;

  if (s_phase_remaining <= 0) {
    switch (s_settings.breath_pattern) {

      case BREATH_PATTERN_55:
        if (s_phase == PHASE_IN) {
          s_phase = PHASE_OUT; s_phase_remaining = 5;
        } else {
          prv_complete_breath_sequence(); return;
        }
        break;

      case BREATH_PATTERN_BOX:
        if (s_phase == PHASE_IN) {
          s_phase = PHASE_HOLD;  s_phase_remaining = 4;
        } else if (s_phase == PHASE_HOLD) {
          s_phase = PHASE_OUT;   s_phase_remaining = 4;
        } else if (s_phase == PHASE_OUT) {
          s_phase = PHASE_HOLD2; s_phase_remaining = 4;
        } else {
          prv_complete_breath_sequence(); return;
        }
        break;

      default: // BREATH_PATTERN_478
        if (s_phase == PHASE_IN) {
          s_phase = PHASE_HOLD; s_phase_remaining = 7;
        } else if (s_phase == PHASE_HOLD) {
          s_phase = PHASE_OUT;  s_phase_remaining = 8;
        } else {
          prv_complete_breath_sequence(); return;
        }
        break;
    }
  }

  layer_mark_dirty(s_canvas_layer);
  s_breath_timer = app_timer_register(1000, prv_breath_tick, NULL);
}

// ---------- AppMessage ----------
// Clay may send selects as strings and toggles as 1-byte ints; handle both.
static int prv_tuple_to_int(const Tuple *t) {
  if (t->type == TUPLE_CSTRING) return atoi(t->value->cstring);
  switch (t->length) {
    case 1:  return (t->type == TUPLE_INT) ? (int)t->value->int8  : (int)t->value->uint8;
    case 2:  return (t->type == TUPLE_INT) ? (int)t->value->int16 : (int)t->value->uint16;
    default: return (int)t->value->int32;
  }
}

static void inbox_received_callback(DictionaryIterator *iter, void *context) {
  Tuple *freq_t = dict_find(iter, MESSAGE_KEY_HapticFrequency);
  if (freq_t) {
    int v = prv_tuple_to_int(freq_t);
    APP_LOG(APP_LOG_LEVEL_INFO, "Received HapticFrequency=%d", v);
    if (v >= (int)HAPTIC_FREQ_HOURLY && v <= (int)HAPTIC_FREQ_QUARTER_HOURLY) {
      s_settings.haptic_frequency = (HapticFrequency)v;
    }
  }

  Tuple *pal_t = dict_find(iter, MESSAGE_KEY_Palette);
  if (pal_t) {
    int v = prv_tuple_to_int(pal_t);
    APP_LOG(APP_LOG_LEVEL_INFO, "Received Palette=%d", v);
    if (v >= (int)PALETTE_BLOOM && v <= (int)PALETTE_EMBER) {
      s_settings.palette = (ColorPalette)v;
    }
  }

  Tuple *bp_t = dict_find(iter, MESSAGE_KEY_BreathPattern);
  if (bp_t) {
    int v = prv_tuple_to_int(bp_t);
    APP_LOG(APP_LOG_LEVEL_INFO, "Received BreathPattern=%d", v);
    if (v >= (int)BREATH_PATTERN_478 && v <= (int)BREATH_PATTERN_BOX) {
      s_settings.breath_pattern = (BreathPattern)v;
    }
  }

  Tuple *he_t = dict_find(iter, MESSAGE_KEY_HapticEnabled);
  if (he_t) {
    s_settings.haptic_enabled = prv_tuple_to_int(he_t) != 0;
    APP_LOG(APP_LOG_LEVEL_INFO, "Received HapticEnabled=%d", (int)s_settings.haptic_enabled);
  }

  Tuple *re_t = dict_find(iter, MESSAGE_KEY_RemindersEnabled);
  if (re_t) {
    s_settings.reminders_enabled = prv_tuple_to_int(re_t) != 0;
    APP_LOG(APP_LOG_LEVEL_INFO, "Received RemindersEnabled=%d", (int)s_settings.reminders_enabled);
  }

  prv_save_settings();
  prv_schedule_next_reminder();   // apply on/off + interval immediately
}

// ---------- Color helpers ----------
static inline GColor color_bg(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorWhite;
    case PALETTE_FOREST: return GColorWhite;
    case PALETTE_FROST:  return GColorFromRGB(85, 170, 170);
    case PALETTE_EMBER:  return GColorFromRGB( 30,  25,  20);
    default:             return GColorWhite;                   // BLOOM
  }
#else
  return GColorWhite;
#endif
}

static inline GColor color_accent(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(170, 85, 0);
    case PALETTE_FOREST: return GColorFromRGB(85, 85, 0);
    case PALETTE_FROST:  return GColorFromRGB(0, 0, 85);
    case PALETTE_EMBER:  return GColorFromRGB(220, 120,  30);
    default:             return GColorFromRGB( 88,  43, 128); // BLOOM purple
  }
#else
  return GColorBlack;
#endif
}

static inline GColor color_outline(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(85, 85, 0);
    case PALETTE_FOREST: return GColorFromRGB(85, 85, 0);
    case PALETTE_FROST:  return GColorFromRGB(0, 0, 85);
    case PALETTE_EMBER:  return GColorFromRGB(160,  90,  10);
    default:             return GColorFromRGB( 80,  30, 130); // BLOOM
  }
#else
  return GColorBlack;
#endif
}

static inline GColor color_petal_light(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(255, 255, 170);
    case PALETTE_FOREST: return GColorFromRGB(170, 170, 85);
    case PALETTE_FROST:  return GColorFromRGB(85, 170, 255);
    case PALETTE_EMBER:  return GColorFromRGB(255, 210, 100);
    default:             return GColorFromRGB(255, 140, 200); // BLOOM light pink
  }
#else
  return GColorLightGray;
#endif
}

static inline GColor color_petal_mid(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(255, 170, 85);
    case PALETTE_FOREST: return GColorFromRGB(85, 85, 0);
    case PALETTE_FROST:  return GColorFromRGB(170, 170, 170);
    case PALETTE_EMBER:  return GColorFromRGB(220, 120,  30);
    default:             return GColorFromRGB(235,  90, 170); // BLOOM mid pink
  }
#else
  return GColorDarkGray;
#endif
}

static inline GColor color_petal_dark(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(170, 85, 0);
    case PALETTE_FOREST: return GColorFromRGB(0, 85, 0);
    case PALETTE_FROST:  return GColorFromRGB(245, 248, 252);
    case PALETTE_EMBER:  return GColorFromRGB(190,  70,  10);
    default:             return GColorFromRGB(180,  70, 150); // BLOOM dark pink
  }
#else
  return GColorBlack;
#endif
}

static inline GColor color_petal_center(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(85, 85, 0);
    case PALETTE_FOREST: return GColorFromRGB(85, 0, 0);
    case PALETTE_FROST:  return GColorFromRGB(0, 0, 85);
    case PALETTE_EMBER:  return GColorFromRGB(0, 0, 85);
    default:             return GColorFromRGB(120,  40, 120); // BLOOM
  }
#else
  return GColorBlack;
#endif
}

static inline GColor color_leaf(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(170, 170, 85);
    case PALETTE_FOREST: return GColorFromRGB(0, 85, 0);
    case PALETTE_FROST:  return GColorFromRGB(80, 175, 170);
    case PALETTE_EMBER:  return GColorFromRGB(100,  70,  30);
    default:             return GColorFromRGB( 40, 200,  90); // BLOOM green
  }
#else
  return GColorDarkGray;
#endif
}

static inline GColor color_leaf_dark(void) {
#if defined(PBL_COLOR)
  switch (s_settings.palette) {
    case PALETTE_SAND:   return GColorFromRGB(85, 85, 0);
    case PALETTE_FOREST: return GColorFromRGB(0, 85, 0);
    case PALETTE_FROST:  return GColorFromRGB(245, 248, 252);
    case PALETTE_EMBER:  return GColorFromRGB( 60,  40,  10);
    default:             return GColorFromRGB( 20, 140,  70); // BLOOM
  }
#else
  return GColorBlack;
#endif
}

// ---------- Lotus geometry ----------
static int openness_for_breaths(int breaths_today) {
  if (breaths_today <= 0) return 0;

  int denom;
  switch (s_settings.haptic_frequency) {
    case HAPTIC_FREQ_QUARTER_HOURLY: denom = 24; break;
    case HAPTIC_FREQ_HALF_HOURLY:    denom = 12; break;
    case HAPTIC_FREQ_HOURLY:         denom =  6; break;
    default:                         denom = 24; break;
  }

  if (breaths_today >= denom) return 100;
  return (breaths_today * 100) / denom;
}

static void draw_triangle(GContext *ctx, GPoint p0, GPoint p1, GPoint p2, GColor fill, GColor edge) {
  GPoint pts[3] = { p0, p1, p2 };
  GPathInfo info = { .num_points = 3, .points = pts };

  GPath *path = gpath_create(&info);
  graphics_context_set_fill_color(ctx, fill);
  gpath_draw_filled(ctx, path);
  graphics_context_set_stroke_color(ctx, edge);
  gpath_draw_outline(ctx, path);
  gpath_destroy(path);
}

static void draw_lotus_open(GContext *ctx, int cx, int cy, int o /*0..100*/) {
  if (o < 0) o = 0;
  if (o > 100) o = 100;

  const int backBase  = 58;
  const int backBaseY = cy + 30;
  const int backTipY  = cy - 18;
  const int backLift  = (o * 10) / 100;

  const int sideBaseOutX = 58;
  const int sideBaseY    = cy + 35;
  const int sideFootX    = 6;
  const int sideFootY    = cy + 44;
  const int sideTipBaseX = 30;
  const int sideTipOutX  = sideTipBaseX + (o * 26) / 100;
  const int sideTipBaseY = cy + 8;
  const int sideTipUp    = (o * 12) / 100;

  const int centerBase  = 22;
  const int centerBaseY = cy + 38;
  const int centerTipY  = cy + 10;
  const int centerTipUp = (o * 10) / 100;

  const int frontBaseY    = cy + 44;
  const int frontInnerGap = 2;
  const int frontOuterX   = 40;
  const int frontTipY     = cy + 12;
  const int frontTipUp    = (o * 10) / 100;
  const int frontTipOut   = (o * 22) / 100;

  const int leafW = 62;
  const int leafH = 12;
  const int leafY = cy + 28;

  const GColor outline = color_outline();

  // Leaves
  graphics_context_set_fill_color(ctx, color_leaf());
  graphics_fill_rect(ctx, GRect(cx - leafW - 8, leafY, leafW, leafH), 0, GCornerNone);
  graphics_fill_rect(ctx, GRect(cx + 8,         leafY, leafW, leafH), 0, GCornerNone);

  graphics_context_set_fill_color(ctx, color_leaf_dark());
  graphics_fill_rect(ctx, GRect(cx - leafW - 8, leafY,             leafW, 2), 0, GCornerNone);
  graphics_fill_rect(ctx, GRect(cx - leafW - 8, leafY + leafH - 2, leafW, 2), 0, GCornerNone);
  graphics_fill_rect(ctx, GRect(cx + 8,         leafY,             leafW, 2), 0, GCornerNone);
  graphics_fill_rect(ctx, GRect(cx + 8,         leafY + leafH - 2, leafW, 2), 0, GCornerNone);

  // Back petal
  draw_triangle(ctx,
    GPoint(cx - backBase, backBaseY),
    GPoint(cx,            backTipY - backLift),
    GPoint(cx + backBase, backBaseY),
    color_petal_light(), outline);

  // Side petals
  draw_triangle(ctx,
    GPoint(cx - sideBaseOutX, sideBaseY),
    GPoint(cx - sideTipOutX,  sideTipBaseY - sideTipUp),
    GPoint(cx + sideFootX,    sideFootY),
    color_petal_mid(), outline);

  draw_triangle(ctx,
    GPoint(cx + sideBaseOutX, sideBaseY),
    GPoint(cx + sideTipOutX,  sideTipBaseY - sideTipUp),
    GPoint(cx - sideFootX,    sideFootY),
    color_petal_mid(), outline);

  // Center petal
  draw_triangle(ctx,
    GPoint(cx - centerBase, centerBaseY),
    GPoint(cx,              centerTipY - centerTipUp),
    GPoint(cx + centerBase, centerBaseY),
    color_petal_center(), outline);

#if defined(PBL_COLOR)
  // Yellow center stamen — rises as lotus opens
  if (o > 25) {
    int yo    = (o - 25);
    int h     = 4 + (yo * 10) / 75;
    int w     = 3 + (yo * 8)  / 75;
    int baseY = cy + 38 - (yo * 12) / 75;
    int tipY  = baseY - h;

    GColor stamen;
    switch (s_settings.palette) {
      case PALETTE_SAND:   stamen = GColorYellow;               break;
      case PALETTE_FOREST: stamen = GColorFromRGB(255, 170, 0); break;
      case PALETTE_FROST:  stamen = GColorFromRGB(255, 170, 0); break;
      case PALETTE_EMBER:  stamen = GColorYellow;               break;
      default:             stamen = GColorYellow;               break;
    }
    draw_triangle(ctx,
      GPoint(cx - w, baseY),
      GPoint(cx,     tipY),
      GPoint(cx + w, baseY),
      stamen, outline);
  }
#endif

  // Front split petals
  draw_triangle(ctx,
    GPoint(cx - frontOuterX,       frontBaseY),
    GPoint(cx - (frontTipOut + 6), frontTipY - frontTipUp),
    GPoint(cx - frontInnerGap,     frontBaseY),
    color_petal_dark(), outline);

  draw_triangle(ctx,
    GPoint(cx + frontInnerGap,     frontBaseY),
    GPoint(cx + (frontTipOut + 6), frontTipY - frontTipUp),
    GPoint(cx + frontOuterX,       frontBaseY),
    color_petal_dark(), outline);
}

// ---------- Text helpers ----------
static void draw_text_center(GContext *ctx, const char *text, GFont font, GColor color, int y) {
  GRect bounds = layer_get_bounds(s_canvas_layer);
  graphics_context_set_text_color(ctx, color);
  graphics_draw_text(
    ctx, text, font,
    GRect(0, y, bounds.size.w, 50),
    GTextOverflowModeTrailingEllipsis,
    GTextAlignmentCenter,
    NULL
  );
}

// ---------- Start button ----------
// A rounded pill at the top of the screen, where the "Breathe" label used to be.
#define START_BTN_W 76
#define START_BTN_H 24

static GRect prv_start_button_rect(GRect bounds) {
  return GRect((bounds.size.w - START_BTN_W) / 2, PBL_IF_ROUND_ELSE(22, 2),
               START_BTN_W, START_BTN_H);
}

static void draw_start_button(GContext *ctx, GRect bounds) {
  GRect r = prv_start_button_rect(bounds);
  graphics_context_set_fill_color(ctx, color_accent());
  graphics_fill_rect(ctx, r, START_BTN_H / 2, GCornersAll);

  graphics_context_set_text_color(ctx, color_bg());
  graphics_draw_text(ctx, s_completed_this_session ? "Again" : "Start", s_label_font,
                     GRect(r.origin.x, r.origin.y - 2, r.size.w, r.size.h),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}

// ---------- Quiet Time ----------
static void prv_update_qt_and_redraw(void) {
  bool qt = quiet_time_is_active();
  if (qt != s_qt_active) {
    s_qt_active = qt;
    layer_mark_dirty(s_canvas_layer);
  }
}

// ---------- BT icon ----------
static void draw_bt_off_icon(GContext *ctx, int slot_x, int slot_w, int bt_y, GColor color) {
  const int sx = slot_x + slot_w / 2;
  const int ty = bt_y + 3;
  const int by = bt_y + 17;
  const int q1 = bt_y + 6;
  const int q3 = bt_y + 14;
  const int hw = 4;
  const int rx = sx + hw;
  const int lx = sx - hw;

  graphics_context_set_stroke_color(ctx, color);

  graphics_draw_line(ctx, GPoint(sx, ty), GPoint(sx, by));
  graphics_draw_line(ctx, GPoint(sx, ty), GPoint(rx, q1));
  graphics_draw_line(ctx, GPoint(rx, q3), GPoint(sx, by));
  graphics_draw_line(ctx, GPoint(rx, q1), GPoint(lx, q3));
  graphics_draw_line(ctx, GPoint(lx, q1), GPoint(rx, q3));

  graphics_draw_line(ctx, GPoint(rx + 2, ty - 1), GPoint(lx - 2, by + 1));
  graphics_draw_line(ctx, GPoint(rx + 1, ty - 1), GPoint(lx - 3, by + 1));
}

// ---------- QT icon ----------
static void draw_qt_mute_icon(GContext *ctx, int slot_x, int slot_w, int row_y, GColor color) {
  const int cxs = slot_x + slot_w / 2;
  const int sx  = cxs - 6;
  const int vy  = row_y + 10;

  graphics_context_set_fill_color(ctx, color);
  graphics_fill_rect(ctx, GRect(sx, vy - 3, 4, 6), 0, GCornerNone);

  GPoint cone[4] = {
    GPoint(sx + 4,  vy - 3),
    GPoint(sx + 12, vy - 7),
    GPoint(sx + 12, vy + 7),
    GPoint(sx + 4,  vy + 3),
  };
  GPathInfo cone_info = { .num_points = 4, .points = cone };
  GPath *cone_path = gpath_create(&cone_info);
  gpath_draw_filled(ctx, cone_path);
  gpath_destroy(cone_path);

  graphics_context_set_stroke_color(ctx, color);
  graphics_draw_line(ctx, GPoint(sx + 14, vy - 8), GPoint(sx - 2, vy + 8));
  graphics_draw_line(ctx, GPoint(sx + 13, vy - 8), GPoint(sx - 3, vy + 8));
}

// ---------- Bottom indicators ----------
static void draw_bottom_indicators(GContext *ctx) {
  GRect bounds = layer_get_bounds(s_canvas_layer);

  const bool batt_low = (s_batt_pct <= BATT_LOW_THRESHOLD);
  char batt[8];
  if (batt_low) {
    snprintf(batt, sizeof(batt), "%d%%!", s_batt_pct);
  } else {
    snprintf(batt, sizeof(batt), "%d%%", s_batt_pct);
  }
  char cnt[16];
  snprintf(cnt, sizeof(cnt), "%d", s_breath_count_today);

  GColor accent = color_accent();
  const GColor batt_color = batt_low ? PBL_IF_COLOR_ELSE(GColorRed, accent) : accent;
  graphics_context_set_text_color(ctx, accent);

#if defined(PBL_ROUND)
  const int row_y  = bounds.size.h - 60;
  const int inset  = 38;
  const int row_w  = bounds.size.w - (inset * 2);

  graphics_context_set_text_color(ctx, batt_color);
  graphics_draw_text(ctx, batt, s_small_font,
                     GRect(inset, row_y, 72, 20),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_context_set_text_color(ctx, accent);

  graphics_draw_text(ctx, cnt, s_small_font,
                     GRect(inset + 60, row_y, row_w - 120, 20),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  const int bt_w_r = 25;
  const int bt_x_r = bounds.size.w - inset - bt_w_r;

  if (s_qt_active) {
    const int qt_w = 22;
    const int gap  = 2;
    draw_qt_mute_icon(ctx, bt_x_r - gap - qt_w, qt_w, row_y, accent);
  }
  if (!s_bt_connected) {
    draw_bt_off_icon(ctx, bt_x_r, bt_w_r, row_y, accent);
  }

#else
  const int padding = 8;
  const int bt_w = 25;
  const int bt_x = bounds.size.w - bt_w - padding;
  const int bt_y = bounds.size.h - 26;

  graphics_context_set_text_color(ctx, batt_color);
  graphics_draw_text(ctx, batt, s_small_font,
                     GRect(padding, bt_y, 60, 20),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_context_set_text_color(ctx, accent);

#if defined(PBL_HEALTH)
  if (s_hr_bpm > 0) {
    char hr[12];
    snprintf(hr, sizeof(hr), "%d", s_hr_bpm);
    graphics_draw_text(ctx, hr, s_small_font,
                       GRect(bounds.size.w - padding - 28, bt_y, 28, 20),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  }
#endif

  graphics_draw_text(ctx, cnt, s_small_font,
                     GRect(60, bt_y, bounds.size.w - 120, 20),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  if (s_qt_active) {
    const int qt_w = 22;
    const int gap  = 2;
    draw_qt_mute_icon(ctx, bt_x - gap - qt_w, qt_w, bt_y, accent);
  }
  if (!s_bt_connected) {
    draw_bt_off_icon(ctx, 36, 60, bt_y, accent);
  }
#endif
}

// ---------- Main draw ----------
static void canvas_update_proc(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);

  graphics_context_set_fill_color(ctx, color_bg());
  graphics_fill_rect(ctx, bounds, 0, GCornerNone);

  const int cx = bounds.size.w / 2;
  const int cy = (bounds.size.h / 2) - 35;

  int o = openness_for_breaths(s_breath_count_today);
  draw_lotus_open(ctx, cx, cy, o);

  GColor accent = color_accent();

  if (s_mode == MODE_BREATH) {
    const char *phase_text =
      (s_phase == PHASE_IN)                             ? "Breathe In"  :
      (s_phase == PHASE_OUT)                            ? "Breathe Out" :
      (s_phase == PHASE_HOLD || s_phase == PHASE_HOLD2) ? "Hold"        : "";
    draw_text_center(ctx, phase_text, s_label_font, accent, PBL_IF_ROUND_ELSE(24, 1));

    static char cd[8];
    snprintf(cd, sizeof(cd), "%ds", s_phase_remaining);
    draw_text_center(ctx, cd, s_date_font, accent, PBL_IF_ROUND_ELSE(46, 26));
  } else {
    // READY and PROMPT both show the Start button
    draw_start_button(ctx, bounds);
  }

  static char time_str[6];
  strftime(time_str, sizeof(time_str),
           clock_is_24h_style() ? "%H:%M" : "%I:%M",
           &s_last_time);
  draw_text_center(ctx, time_str, s_time_font, accent, (bounds.size.h / 2) + 10);

  static char date_str[20];
  if (s_mode == MODE_PROMPT) {
    snprintf(date_str, sizeof(date_str), "Breath break time");
  } else {
    strftime(date_str, sizeof(date_str), "%a %b %d", &s_last_time);
  }
  draw_text_center(ctx, date_str, s_date_font, accent, (bounds.size.h / 2) + 5 + 42 - 6);

  draw_bottom_indicators(ctx);
}

// ---------- Buttons ----------
static void select_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_mode != MODE_BREATH) prv_start_breath_sequence();
}

static void back_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (s_mode == MODE_BREATH) {
    prv_cancel_breath_sequence();     // Back mid-breath = stop, stay in app
  } else {
    window_stack_pop(true);           // Back otherwise = exit app
  }
}

static void click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_SELECT, select_click_handler);
  window_single_click_subscribe(BUTTON_ID_BACK,   back_click_handler);
}

// ---------- Touch (touchscreen watches only) ----------
#if defined(PBL_TOUCH)
static bool s_touch_down_on_button = false;
static bool s_touch_subscribed = false;

static void touch_handler(const TouchEvent *event, void *context) {
  if (s_mode == MODE_BREATH) return;

  GRect hit = prv_start_button_rect(layer_get_bounds(s_canvas_layer));
  hit = grect_inset(hit, GEdgeInsets(-10));   // generous finger target
  GPoint p = GPoint(event->x, event->y);

  switch (event->type) {
    case TouchEvent_Touchdown:
      s_touch_down_on_button = grect_contains_point(&hit, &p);
      break;
    case TouchEvent_Liftoff:
      if (s_touch_down_on_button) prv_start_breath_sequence();
      s_touch_down_on_button = false;
      break;
    default:
      break;
  }
}
#endif

// ---------- Services ----------
static void tick_handler(struct tm *tick_time, TimeUnits units_changed) {
  s_last_time = *tick_time;
  prv_maybe_rollover_day(tick_time);
  prv_update_qt_and_redraw();
  layer_mark_dirty(s_canvas_layer);
}

static void battery_handler(BatteryChargeState state) {
  s_batt_pct = state.charge_percent;
  if (s_canvas_layer) layer_mark_dirty(s_canvas_layer);
}

static void bt_handler(bool connected) {
  s_bt_connected = connected;
  if (s_canvas_layer) layer_mark_dirty(s_canvas_layer);
}

// Reminder fires while the app is already open
static void wakeup_handler(WakeupId id, int32_t cookie) {
  prv_schedule_next_reminder();
  if (s_mode != MODE_BREATH) prv_show_prompt();
}

#if defined(PBL_HEALTH)
static void health_handler(HealthEventType event, void *context) {
  if (event == HealthEventHeartRateUpdate ||
      event == HealthEventSignificantUpdate) {
    HealthValue v = health_service_peek_current_value(HealthMetricHeartRateBPM);
    s_hr_bpm = (v > 0) ? (int)v : 0;
    if (s_canvas_layer) layer_mark_dirty(s_canvas_layer);
  }
}
#endif

// ---------- Window lifecycle ----------
static void main_window_load(Window *window) {
  window_set_click_config_provider(window, click_config_provider);

#if defined(PBL_TOUCH)
  // We handle touches ourselves; don't let the OS translate them into buttons.
  window_set_touch_bridge_disabled(window, true);
#endif

  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);

  s_canvas_layer = layer_create(bounds);
  layer_set_update_proc(s_canvas_layer, canvas_update_proc);
  layer_add_child(root, s_canvas_layer);

  s_time_font  = fonts_get_system_font(FONT_KEY_BITHAM_34_MEDIUM_NUMBERS);
  s_date_font  = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
  s_label_font = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
  s_small_font = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
}

static void main_window_unload(Window *window) {
  layer_destroy(s_canvas_layer);
  s_canvas_layer = NULL;
}

// ---------- Init / Deinit ----------
static void init(void) {
  prv_load_settings();

  time_t now  = time(NULL);
  s_last_time = *localtime(&now);
  prv_load_breath_state(&s_last_time);

  s_main_window = window_create();
#if defined(PBL_COLOR)
  window_set_background_color(s_main_window, color_bg());
#endif
  window_set_window_handlers(s_main_window, (WindowHandlers){
    .load   = main_window_load,
    .unload = main_window_unload,
  });
  window_stack_push(s_main_window, true);

  app_message_register_inbox_received(inbox_received_callback);
  app_message_open(128, 64);

  tick_timer_service_subscribe(MINUTE_UNIT, tick_handler);
  battery_state_service_subscribe(battery_handler);
  connection_service_subscribe((ConnectionHandlers){
    .pebble_app_connection_handler = bt_handler
  });
  wakeup_service_subscribe(wakeup_handler);

#if defined(PBL_TOUCH)
  if (touch_service_is_enabled()) {
    touch_service_subscribe(touch_handler, NULL);
    s_touch_subscribed = true;
  }
#endif

#if defined(PBL_HEALTH)
  health_service_events_subscribe(health_handler, NULL);
  HealthValue hr0 = health_service_peek_current_value(HealthMetricHeartRateBPM);
  if (hr0 > 0) s_hr_bpm = (int)hr0;
#endif

  battery_handler(battery_state_service_peek());
  s_bt_connected = connection_service_peek_pebble_app_connection();
  s_qt_active    = quiet_time_is_active();

  // Keep the reminder chain alive (also cancels it if reminders are off)
  prv_schedule_next_reminder();

  if (launch_reason() == APP_LAUNCH_WAKEUP) {
    s_launched_by_wakeup = true;
    if (!s_settings.reminders_enabled || quiet_time_is_active()) {
      // Stale wakeup, or Quiet Time: close straight back to the watchface.
      window_stack_pop_all(false);
      return;
    }
    prv_show_prompt();
  }
}

static void deinit(void) {
  prv_cancel_prompt_timer();
  if (s_breath_timer) {
    app_timer_cancel(s_breath_timer);
    s_breath_timer = NULL;
  }

#if defined(PBL_TOUCH)
  if (s_touch_subscribed) {
    touch_service_unsubscribe();
  }
#endif

  connection_service_unsubscribe();
  battery_state_service_unsubscribe();
  tick_timer_service_unsubscribe();

#if defined(PBL_HEALTH)
  health_service_events_unsubscribe();
#endif

  window_destroy(s_main_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}