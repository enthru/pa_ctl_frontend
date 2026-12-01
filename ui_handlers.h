#pragma once
#include "globals.h"

// ─── Display init (owns gfx/bus — PINS_JC4827W543.h included only here) ──────
bool initDisplay();

// ─── LVGL display callbacks ───────────────────────────────────────────────────
void my_print(lv_log_level_t level, const char *buf);
uint32_t millis_cb(void);
void my_disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map);
void my_touchpad_read(lv_indev_t *indev, lv_indev_data_t *data);

// ─── Utility ─────────────────────────────────────────────────────────────────
void set_switch_state(lv_obj_t *sw, bool state);
void dropdown_set_by_text(lv_obj_t *dropdown, const char *text);
String getUptime();

// ─── Screen event handlers ────────────────────────────────────────────────────
void mainRightLoaded(lv_event_t *e);
void resetPeaks(lv_event_t *e);       // long-press on the PEAKS card
void trackPeaks(void);                 // per status frame: update session maxima
void protectionOpened(lv_event_t *e);
void bandOpened(lv_event_t *e);
void resetAlert(lv_event_t *e);

// ─── Settings UI handlers ─────────────────────────────────────────────────────
void settingsNext(lv_event_t *e);
void saveSettings(lv_event_t *e);
void toggleAutoBand(lv_event_t *e);
void toggleProtection(lv_event_t *e);   // applies at once; ON allowed while keyed

// ─── Control event handlers ───────────────────────────────────────────────────
void set_band(lv_event_t *e);
void enableAmp(lv_event_t *e);
void togglePTT(lv_event_t *e);

// ─── WiFi UI ──────────────────────────────────────────────────────────────────
void setupLVGLButtonHandler();

// ui_mainLeft gauge dashboard
void graphOpened(lv_event_t *e);   // SCREEN_LOADED: initial paint
void updateGauges(bool force);     // live refresh from the UART status path
void pushSparklines(void);         // ~1 Hz trend sample for the sparklines

