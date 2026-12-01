#include "ui_handlers.h"
#include "meter.h"
#include "uart_handler.h"
#include "wifi_manager.h"

// PINS_JC4827W543.h defines gfx, bus, GFX_BL — included ONLY in this file.
// All display operations go through initDisplay() and the callbacks below.
#include <PINS_JC4827W543.h>

extern bool warningDismissed;

// ─── Display init ─────────────────────────────────────────────────────────────

bool initDisplay() {
    if (!gfx->begin()) {
        LOG_WARN("gfx->begin() failed!");
        return false;
    }
    pinMode(GFX_BL, OUTPUT);
    digitalWrite(GFX_BL, HIGH);
    gfx->fillScreen(RGB565_BLACK);
    return true;
}

// ─── Band button table ────────────────────────────────────────────────────────
// Single source of truth for the band-selection buttons. The addresses of the
// ui_Button* globals are stable (the pointers themselves are populated by
// ui_init()), so both bandOpened() and set_band() iterate this one table.
// The caption is a separate sibling label laid over the button (SquareLine output), so it
// is listed too: a disabled band hides both, and the remaining bands are packed into the
// grid slots in order.
struct BandButton { lv_obj_t** btn; lv_obj_t** label; const char* band; };
static const BandButton BAND_BUTTONS[] = {
    {&ui_Button160m, &ui_Label30, "160m"}, {&ui_Button80m, &ui_Label31, "80m"},
    {&ui_Button60m,  &ui_Label32, "60m"},  {&ui_Button40m, &ui_Label33, "40m"},
    {&ui_Button30m,  &ui_Label34, "30m"},  {&ui_Button20m, &ui_Label35, "20m"},
    {&ui_Button17m,  &ui_Label36, "17m"},  {&ui_Button15m, &ui_Label37, "15m"},
    {&ui_Button12m,  &ui_Label38, "12m"},  {&ui_Button10m, &ui_Label40, "10m"},
    {&ui_Button6m,   &ui_Label41, "6m"},
};
// Grid slots of the bands screen (LV_ALIGN_CENTER offsets), row-major; the 12th slot
// (bottom right) is the BACK button.
static const int16_t BAND_SLOT_X[4] = {-183, -60, 63, 183};
static const int16_t BAND_SLOT_Y[3] = {-26, 36, 100};

// ─── LVGL display callbacks ───────────────────────────────────────────────────

void my_print(lv_log_level_t level, const char *buf) {
    LV_UNUSED(level);
    if (waitingForResponse == RESPONSE_NONE) {
        Serial.println(buf);
        Serial.flush();
    }
}

uint32_t millis_cb(void) { return millis(); }

void my_disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    uint32_t w = lv_area_get_width(area);
    uint32_t h = lv_area_get_height(area);
    gfx->draw16bitRGBBitmap(area->x1, area->y1, (uint16_t *)px_map, w, h);
    lv_disp_flush_ready(disp);
}

void my_touchpad_read(lv_indev_t *indev, lv_indev_data_t *data) {
    touchController.read();
    if (touchController.isTouched && touchController.touches > 0) {
        data->point.x = touchController.points[0].x;
        data->point.y = touchController.points[0].y;
        data->state   = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

// ─── Utility ─────────────────────────────────────────────────────────────────

void set_switch_state(lv_obj_t *sw, bool st) {
    if (st) lv_obj_add_state(sw, LV_STATE_CHECKED);
    else    lv_obj_clear_state(sw, LV_STATE_CHECKED);
}

void dropdown_set_by_text(lv_obj_t *dropdown, const char *text) {
    const char *options      = lv_dropdown_get_options(dropdown);
    uint16_t    option_count = lv_dropdown_get_option_count(dropdown);
    for (uint16_t i = 0; i < option_count; i++) {
        const char *option_start = options;
        while (*options != '\n' && *options != '\0') options++;
        size_t len = options - option_start;
        if (strlen(text) == len && strncmp(option_start, text, len) == 0) {
            lv_dropdown_set_selected(dropdown, i);
            return;
        }
        if (*options == '\n') options++;
    }
}

String getUptime() {
    unsigned long up = millis() / 1000;
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%lud %02lu:%02lu:%02lu",
             up / 86400, (up % 86400) / 3600, (up % 3600) / 60, up % 60);
    return String(buffer);
}

// ─── Screen event handlers ────────────────────────────────────────────────────

// ─── ui_mainRight: system info ───────────────────────────────────────────────

// Session peaks since boot (or the last long-press reset). -1 = nothing seen yet.
static float pkWater = -1, pkPlate = -1, pkSwr = -1, pkPwr = -1;

// Called for every status frame. Temperatures come from the DS18B20s and are
// real in debug mode too; power and SWR are skipped there (fwd is a detector
// voltage, swr reads 0). SWR is only meaningful under drive, so it is sampled
// only while the backend reports PTT — otherwise idle noise would set the peak.
void trackPeaks(void) {
    if (status.water_temp > pkWater) pkWater = status.water_temp;
    if (status.plate_temp > pkPlate) pkPlate = status.plate_temp;
    if (status.debug) return;
    if (status.fwd > pkPwr) pkPwr = status.fwd;
    if (status.ptt && status.swr > pkSwr) pkSwr = status.swr;
}

static void labelSetIfChanged(lv_obj_t *l, const char *txt) {
    if (strcmp(lv_label_get_text(l), txt) != 0) lv_label_set_text(l, txt);
}

static void infoRefresh() {
    if (!ui_mainRight || lv_scr_act() != ui_mainRight) return;
    char b[40];
    const bool up = WiFi.status() == WL_CONNECTED;

    labelSetIfChanged(ui_SSID, up ? WiFi.SSID().c_str()
                                  : (ssid.length() ? ssid.c_str() : "not set"));
    labelSetIfChanged(ui_ipADDR, up ? WiFi.localIP().toString().c_str() : "--");
    if (up) snprintf(b, sizeof(b), "%ld dBm", (long)WiFi.RSSI());
    labelSetIfChanged(ui_rssi, up ? b : "offline");
    lv_obj_set_style_text_color(ui_rssi, lv_color_hex(up ? 0x202020 : 0xE00000), LV_PART_MAIN);
    labelSetIfChanged(ui_uptime, getUptime().c_str());

    if (pkWater < 0) strcpy(b, "--"); else snprintf(b, sizeof(b), "%.1f C", pkWater);
    labelSetIfChanged(ui_pkWater, b);
    if (pkPlate < 0) strcpy(b, "--"); else snprintf(b, sizeof(b), "%.1f C", pkPlate);
    labelSetIfChanged(ui_pkPlate, b);
    if (pkSwr < 0)   strcpy(b, "--"); else snprintf(b, sizeof(b), "%.2f", pkSwr);
    labelSetIfChanged(ui_pkSwr, b);
    if (pkPwr < 0)   strcpy(b, "--"); else snprintf(b, sizeof(b), "%.0f W", pkPwr);
    labelSetIfChanged(ui_pkPwr, b);
}

// Frontend "version" is the build timestamp, reformatted from __DATE__
// ("Nov  1 2026") / __TIME__ ("17:42:03") to "2026-11-01 17:42".
static const char* frontendVersion() {
    static char v[24];
    if (!v[0]) {
        static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
        const char *d = __DATE__;
        int mon = (strstr(months, String(d).substring(0, 3).c_str()) - months) / 3 + 1;
        snprintf(v, sizeof(v), "%.4s-%02d-%02d %.5s", d + 7, mon, atoi(d + 4), __TIME__);
    }
    return v;
}

void mainRightLoaded(lv_event_t * /*e*/) {
    lv_label_set_text(ui_feVer, frontendVersion());
    // Backend version is not reported over UART yet — ui_beVer stays "--".
    infoRefresh();
    // Uptime/RSSI tick on their own, independent of UART traffic. One timer for
    // the program lifetime; it is a no-op while another screen is active.
    static lv_timer_t *t = nullptr;
    if (!t) t = lv_timer_create([](lv_timer_t *) { infoRefresh(); }, 1000, nullptr);
}

void resetPeaks(lv_event_t * /*e*/) {
    pkWater = pkPlate = pkSwr = pkPwr = -1;
    infoRefresh();
}

// Set when the TX-timeout slider on the second settings screen is moved after the
// screen was filled from the backend (see protectionOpened / saveSettings).
static bool txTimeoutTouched = false;
// Same for the SWR-check power floor slider on the first settings screen.
static bool swrMinPwrTouched = false;

void protectionOpened(lv_event_t * /*e*/) {
    LOG_INFO("Opening protection screen, requesting settings");
    if (!requestAndWaitForSettings(300)) return;

    lv_label_set_text(ui_maxSWR,          String(settings.max_swr).c_str());
    lv_slider_set_value(ui_swrSlider,     settings.max_swr, LV_ANIM_OFF);
    lv_label_set_text(ui_maxCurr,         String(settings.max_current).c_str());
    lv_slider_set_value(ui_currentSlider, settings.max_current, LV_ANIM_OFF);
    lv_label_set_text(ui_maxVoltage,      String(settings.max_voltage).c_str());
    lv_slider_set_value(ui_voltageSlider, settings.max_voltage, LV_ANIM_OFF);
    lv_label_set_text(ui_maxPlateTemp,    String(settings.max_plate_temp).c_str());
    lv_slider_set_value(ui_plateTmpSlider,settings.max_plate_temp, LV_ANIM_OFF);
    lv_label_set_text(ui_maxWaterTemp,    String(settings.max_water_temp).c_str());
    lv_slider_set_value(ui_waterTmpSlider,settings.max_water_temp, LV_ANIM_OFF);

    lv_label_set_text(ui_maxPumpSpeedTmp,         String(settings.max_pump_speed_temp).c_str());
    lv_slider_set_value(ui_maxPumpSpdTmpSlider,   settings.max_pump_speed_temp, LV_ANIM_OFF);
    lv_label_set_text(ui_minPumpSpeedTmp,         String(settings.min_pump_speed_temp).c_str());
    lv_slider_set_value(ui_minPumpSpdTmpSlider,   settings.min_pump_speed_temp, LV_ANIM_OFF);
    lv_label_set_text(ui_maxFanSpeedTmp,          String(settings.max_fan_speed_temp).c_str());
    lv_slider_set_value(ui_maxFanSpdTmpSlider,    settings.max_fan_speed_temp, LV_ANIM_OFF);
    lv_label_set_text(ui_minFanSpeedTmp,          String(settings.min_fan_speed_temp).c_str());
    lv_slider_set_value(ui_minFanSpdTmpSlider,    settings.min_fan_speed_temp, LV_ANIM_OFF);

    lv_label_set_text(ui_minCoeff,        String(settings.min_coeff).c_str());
    lv_slider_set_value(ui_minCoeffSlider,settings.min_coeff, LV_ANIM_OFF);
    lv_label_set_text(ui_maxIPWR,         String(settings.max_input_power).c_str());
    lv_slider_set_value(ui_maxIPWRSlider, settings.max_input_power, LV_ANIM_OFF);

    set_switch_state(ui_protectionSwitch, status.protection_enabled);
    // Only enabled bands are offered as the default (the backend refuses a disabled one).
    {
        char opts[64] = "";
        for (auto &m : BAND_BUTTONS) {
            if (!bandAllowed(m.band)) continue;
            if (opts[0]) strcat(opts, "\n");
            strcat(opts, m.band);
        }
        lv_dropdown_set_options(ui_defaultBandDropdown, opts);
    }
    dropdown_set_by_text(ui_defaultBandDropdown, settings.default_band);

    // Slider is in 30 s units; the caption shows the backend's exact value (it may have
    // been set to a non-multiple of 30 from the web UI). saveSettings() writes the slider
    // back only if the user actually moved it, so an untouched slider never rounds it.
    txTimeoutTouched = false;
    if (settings.tx_timeout > 0) {
        int v = (settings.tx_timeout + 15) / 30;
        if (v < 1) v = 1;
        if (v > 60) v = 60;
        lv_slider_set_value(ui_txTimeoutSlider, v, LV_ANIM_OFF);
        lv_label_set_text_fmt(ui_txTimeout, "TX timeout: %d s", settings.tx_timeout);
    } else {
        lv_label_set_text(ui_txTimeout, "TX timeout: -- s");
    }

    // 10 W slider units; caption shows the exact backend value, written back only if moved.
    swrMinPwrTouched = false;
    if (settings.swr_min_power > 0) {
        int v = (settings.swr_min_power + 5) / 10;
        if (v < 1) v = 1;
        if (v > 50) v = 50;
        lv_slider_set_value(ui_swrMinPwrSlider, v, LV_ANIM_OFF);
        lv_label_set_text_fmt(ui_swrMinPwr, "SWR from: %d W", settings.swr_min_power);
    } else {
        lv_label_set_text(ui_swrMinPwr, "SWR from: -- W");
    }
}

void swrMinPowerChanged(lv_event_t *e) {
    lv_obj_t *s = lv_event_get_target_obj(e);
    swrMinPwrTouched = true;
    lv_label_set_text_fmt(ui_swrMinPwr, "SWR from: %d W", (int)lv_slider_get_value(s) * 10);
}

void txTimeoutChanged(lv_event_t *e) {
    lv_obj_t *s = lv_event_get_target_obj(e);
    txTimeoutTouched = true;
    lv_label_set_text_fmt(ui_txTimeout, "TX timeout: %d s", (int)lv_slider_get_value(s) * 30);
}

void bandOpened(lv_event_t * /*e*/) {
    // Bands disabled on the calibration page are not shown at all; the enabled ones are
    // packed into the grid slots in band order.
    int slot = 0;
    for (auto &m : BAND_BUTTONS) {
        if (!bandAllowed(m.band)) {
            lv_obj_add_flag(*m.btn,   LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(*m.label, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        int16_t x = BAND_SLOT_X[slot % 4], y = BAND_SLOT_Y[slot / 4];
        slot++;
        lv_obj_remove_flag(*m.btn,   LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(*m.label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(*m.btn,   x, y);
        lv_obj_set_pos(*m.label, x, y);
        bool active = strcmp(state.band, m.band) == 0;
        lv_obj_set_style_bg_color(*m.btn,
            active ? lv_color_hex(0xC00000) : lv_color_hex(0x2196F3), LV_PART_MAIN);
    }
    if (requestAndWaitForSettings(300))
        set_switch_state(ui_autoSelectSwitch, settings.autoband);
}

void resetAlert(lv_event_t *e) {
    lv_obj_t *btn = lv_event_get_target_obj(e);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_CLICKABLE);

    if (status.alarm) {
        state.alarm_reset = true;  status.alarm = false;
        status.ptt   = false;  state.ptt     = false;
        state.state  = false;  status.state  = false;
        sendStateData();
    }

    warningDismissed = true;
    lv_label_set_text(ui_alertReason, "Delaying...");

    lv_timer_t *t = lv_timer_create([](lv_timer_t *timer) {
        lv_obj_t *b = (lv_obj_t *)lv_timer_get_user_data(timer);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);  // восстановить
        lv_timer_del(timer);
        if (!status.alarm) {
            lv_scr_load(ui_main);
        }
    }, 1000, btn);
    lv_timer_set_repeat_count(t, 1);
}

// ─── Settings UI handlers ─────────────────────────────────────────────────────

void settingsNext(lv_event_t * /*e*/) {
    settings.max_swr         = lv_slider_get_value(ui_swrSlider);
    settings.max_current     = lv_slider_get_value(ui_currentSlider);
    settings.max_voltage     = lv_slider_get_value(ui_voltageSlider);
    settings.max_plate_temp  = lv_slider_get_value(ui_plateTmpSlider);
    settings.max_water_temp  = lv_slider_get_value(ui_waterTmpSlider);
    settings.max_input_power = lv_slider_get_value(ui_maxIPWRSlider);
    if (swrMinPwrTouched && settings.swr_min_power > 0)
        settings.swr_min_power = lv_slider_get_value(ui_swrMinPwrSlider) * 10;
}

void saveSettings(lv_event_t * /*e*/) {
    if (backendBusy() || isTransmitting()) return;   // EEPROM write: not while busy or transmitting
    settings.max_pump_speed_temp = lv_slider_get_value(ui_maxPumpSpdTmpSlider);
    settings.min_pump_speed_temp = lv_slider_get_value(ui_minPumpSpdTmpSlider);
    settings.max_fan_speed_temp  = lv_slider_get_value(ui_maxFanSpdTmpSlider);
    settings.min_fan_speed_temp  = lv_slider_get_value(ui_minFanSpdTmpSlider);
    settings.min_coeff           = lv_slider_get_value(ui_minCoeffSlider);
    // Only a value read from the backend (> 0) is ever sent; overwrite it only if moved.
    if (txTimeoutTouched && settings.tx_timeout > 0)
        settings.tx_timeout      = lv_slider_get_value(ui_txTimeoutSlider) * 30;
    // protection_enabled is not part of the save: the switch applies itself (toggleProtection).
    lv_dropdown_get_selected_str(ui_defaultBandDropdown, settings.default_band, sizeof(settings.default_band));

    if (settings.max_pump_speed_temp < settings.min_pump_speed_temp)
        settings.max_pump_speed_temp = settings.min_pump_speed_temp;
    if (settings.max_fan_speed_temp < settings.min_fan_speed_temp)
        settings.max_fan_speed_temp = settings.min_fan_speed_temp;

    LOG_INFO("Settings saved from UI, pushing to backend");
    sendStateData(false);   // fire-and-forget; the settings send below is tracked
    sendSettingsData();
}

// Protection switch on ui_protection2 — applied at once, not with "Save". Switching ON is
// allowed in any state, also while transmitting (it only adds checks; the backend starts
// them from clean counters). Switching OFF only in standby: refused while the amp is enabled
// or keyed, here and in the backend.
void toggleProtection(lv_event_t *e) {
    lv_obj_t *sw = lv_event_get_target_obj(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (backendBusy() || (!on && (isTransmitting() || status.state))) {
        set_switch_state(sw, status.protection_enabled);   // revert the visual toggle
        return;
    }
    status.protection_enabled = on;
    sendProtectionState(on);
}

void toggleAutoBand(lv_event_t * /*e*/) {
    if (backendBusy() || isTransmitting()) {
        set_switch_state(ui_autoSelectSwitch, settings.autoband);   // revert the visual toggle
        return;
    }
    settings.autoband = lv_obj_get_state(ui_autoSelectSwitch) & LV_STATE_CHECKED;
    sendSettingsData();
}

// ─── Control event handlers ───────────────────────────────────────────────────

void set_band(lv_event_t *e) {
    lv_obj_t *target = lv_event_get_target_obj(e);
    if (backendBusy() || isTransmitting()) return;   // no band change mid-transaction or during TX

    for (auto &m : BAND_BUTTONS) {
        if (target == *m.btn) {
            if (!bandAllowed(m.band)) return;            // disabled band (backend refuses it too)
            memset(state.band, 0, sizeof(state.band));
            strncpy(state.band, m.band, sizeof(state.band) - 1);
            LOG_INFO("Band set: %s", state.band);
            sendStateData();
            return;
        }
    }
    LOG_WARN("Unknown band button!");
}

void enableAmp(lv_event_t *e) {
    lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);
    if (backendBusy() || isTransmitting()) {
        set_switch_state(sw, state.state);   // revert the visual toggle
        return;
    }
    state.state  = lv_obj_has_state(sw, LV_STATE_CHECKED);
    LOG_INFO("Amplifier: %s", state.state ? "ON" : "OFF");
    sendStateData();
}

void togglePTT(lv_event_t *e) {
    lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);

    // PTT is the TX control itself, so it is NOT blocked during TX — you must
    // always be able to unkey. Only refuse while the backend is mid EEPROM
    // write, when the command would be lost anyway.
    if (backendDeaf()) return;

    if (state.ptt) {
        state.ptt = false;
        lv_obj_set_style_bg_color(sw, lv_color_hex(0x2196F3), LV_PART_INDICATOR);
        LOG_INFO("PTT: OFF");
    } else if (state.state) {
        state.ptt = true;
        lv_obj_set_style_bg_color(sw, lv_color_hex(0xFF0000), LV_PART_INDICATOR);
        LOG_INFO("PTT: ON");
    }
    sendStateData();
}

// ─── WiFi UI ──────────────────────────────────────────────────────────────────

static void saveWiFiSettingsEventHandler(lv_event_t *e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        const char* ssid_text     = lv_textarea_get_text(ui_TextArea1);
        const char* password_text = lv_textarea_get_text(ui_TextArea3);
        saveWiFiCredentials(ssid_text, password_text);
        connectToWiFi();
        LOG_INFO("WiFi settings saved via LVGL button");
    }
}

void setupLVGLButtonHandler() {
    lv_obj_add_event_cb(ui_Button10, saveWiFiSettingsEventHandler, LV_EVENT_CLICKED, NULL);
}

// ui_mainLeft gauge dashboard

// Recolour a gauge's arc (or a readout's text) as its value nears (amber) /
// crosses (red) its protection limit; green arc / dark text otherwise.
// state: -1 uninit, 0 ok, 1 warn, 2 alarm. alarmAt<=0 means the limit isn't
// known yet (settings not received) -> ok.
static void colorArc(lv_obj_t* obj, int8_t* state, float v, float warnAt, float alarmAt, bool text = false) {
    int8_t s = (alarmAt <= 0) ? 0 : (v >= alarmAt) ? 2 : (v >= warnAt) ? 1 : 0;
    if (s != *state) {
        *state = s;
        lv_color_t c = (s == 2) ? lv_color_hex(0xE00000)
                     : (s == 1) ? lv_color_hex(0xE07000)
                     : lv_color_hex(text ? 0x202020 : 0x00A000);
        if (text) lv_obj_set_style_text_color(obj, c, LV_PART_MAIN);
        else      lv_obj_set_style_arc_color(obj, c, LV_PART_INDICATOR);
    }
}

// Push the live telemetry onto the ui_mainLeft gauge dashboard. Each figure is
// gated on its last value so a static reading (e.g. during RX) does no work.
void updateGauges(bool force) {
    if (!ui_mainLeft) return;
    char b[24];
    static float lPwr = -1, lSwr = -1, lWat = -1, lPlt = -1, lCur = -1, lVol = -1, lCoe = -1;
    static int8_t sSwr = -1, sWat = -1, sPlt = -1;
    // On (re)open force a full repaint: a value unchanged since the screen was
    // last shown would otherwise be gated out, leaving the labels stale.
    if (force) { lPwr = lSwr = lWat = lPlt = lCur = lVol = lCoe = -1; sSwr = sWat = sPlt = -1; }

    // Same rule as the ui_main readouts: in debug mode fwd/current/voltage are raw ADC
    // volts, so retag them and blank the derived SWR/efficiency readouts rather than let a
    // dial read "2 W" or "1.70" for what is actually a detector voltage.
    const bool dbg = status.debug;
    // Debug flips the meaning of the cached values, so force one full repaint on entry
    // and exit — otherwise an unchanged number keeps its stale unit suffix.
    static int lDbg = -1;
    if ((int)dbg != lDbg) { lDbg = dbg; lPwr = lSwr = lWat = lPlt = lCur = lVol = lCoe = -1; sSwr = -1; }

    // The arc glides with the smoothed meter.fwd (repainted at ~30 Hz); the number below
    // it stays on the raw frame value — a number that glides is unreadable.
    lv_arc_set_value(ui_gPwr, (int)(dbg ? meter.fwd * (1200.0f / 3.3f) : meter.fwd));
    if (status.fwd != lPwr) {
        lPwr = status.fwd;
        if (dbg) {
            snprintf(b, sizeof(b), "%.3f", status.fwd);
        } else {
            snprintf(b, sizeof(b), "%.0f", status.fwd);
        }
        labelSetIfChanged(ui_gPwrVal, b);
        labelSetIfChanged(ui_gPwrUnit, dbg ? "V" : "W");
    }
    if (status.swr != lSwr) {
        lSwr = status.swr;
        if (dbg) { labelSetIfChanged(ui_gSwrVal, "--"); }
        else { snprintf(b, sizeof(b), "%.2f", status.swr); labelSetIfChanged(ui_gSwrVal, b); }
    }
    colorArc(ui_gSwrVal, &sSwr, dbg ? 0.0f : status.swr, 0.8f * settings.max_swr, settings.max_swr, true);
    if (status.water_temp != lWat) {
        lWat = status.water_temp;
        lv_arc_set_value(ui_gWater, (int)status.water_temp);
        snprintf(b, sizeof(b), "%.0f", status.water_temp); labelSetIfChanged(ui_gWaterVal, b);
    }
    colorArc(ui_gWater, &sWat, status.water_temp, 0.9f * settings.max_water_temp, settings.max_water_temp);
    if (status.plate_temp != lPlt) {
        lPlt = status.plate_temp;
        lv_arc_set_value(ui_gPlate, (int)status.plate_temp);
        snprintf(b, sizeof(b), "%.0f", status.plate_temp); labelSetIfChanged(ui_gPlateVal, b);
    }
    colorArc(ui_gPlate, &sPlt, status.plate_temp, 0.9f * settings.max_plate_temp, settings.max_plate_temp);
    if (status.current != lCur) {
        lCur = status.current;
        if (dbg) { snprintf(b, sizeof(b), "%.3f V", status.current); }
        else     { snprintf(b, sizeof(b), "%.1f A", status.current); }
        labelSetIfChanged(ui_gCur, b);
    }
    if (status.voltage != lVol) {
        lVol = status.voltage;
        if (dbg) { snprintf(b, sizeof(b), "%.3f V", status.voltage); }
        else     { snprintf(b, sizeof(b), "%.1f V", status.voltage); }
        labelSetIfChanged(ui_gVol, b);
    }
    if (status.coeff != lCoe) {
        lCoe = status.coeff;
        if (dbg) { labelSetIfChanged(ui_gCoeff, "--"); }
        else { snprintf(b, sizeof(b), "%.0f %%", status.coeff); labelSetIfChanged(ui_gCoeff, b); }
    }
}

// Append the latest telemetry sample to the three trend sparklines. Called at
// ~1 Hz from the UART path so ~100 s of history scrolls across each chart. The
// charts live for the whole program lifetime, so they keep accruing even while
// ui_mainLeft isn't the active screen and are already current when swiped to.
void pushSparklines(void) {
    if (!ui_spPwr) return;
    // Don't feed the trends while debug mode is on: status.fwd is a detector voltage
    // then, and a handful of ~2 "watt" samples would leave a fake dip sitting in the
    // 100 s history long after the mode is switched back off. The charts simply hold.
    if (status.debug) return;
    lv_chart_series_t* s;
    s = lv_chart_get_series_next(ui_spPwr,   NULL); if (s) lv_chart_set_next_value(ui_spPwr,   s, (int32_t)status.fwd);
    s = lv_chart_get_series_next(ui_spWater, NULL); if (s) lv_chart_set_next_value(ui_spWater, s, (int32_t)status.water_temp);
    s = lv_chart_get_series_next(ui_spPlate, NULL); if (s) lv_chart_set_next_value(ui_spPlate, s, (int32_t)status.plate_temp);
}

// Bound to ui_mainLeft's SCREEN_LOADED: paint current values immediately so the
// gauges aren't blank until the next UART frame.
void graphOpened(lv_event_t * /*e*/) {
    updateGauges(true);
}