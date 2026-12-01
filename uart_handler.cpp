#include "uart_handler.h"
#include "ui_handlers.h"   // set_switch_state
#include "meter.h"

// Live-screen repaint period (the bar/arc ballistics run at this rate).
#define LIVE_REFRESH_MS 33

// Owned by pa_ctl.ino. loop() auto-returns from ui_warning to ui_main only for
// alarm-driven warnings (it checks !warningDismissed). The comms-error screen
// below sets it true so that auto-return does not instantly swallow the error.
extern bool warningDismissed;

// ─── Forward declarations of data processors ─────────────────────────────────
static void processParsedData();
static void refreshLive();
static void processSettingsData();
static void processCalibrationData();
static void processAckResponse(ResponseType expectedResponse);
static bool parseAckResponse(const char* json, ResponseType expectedResponse);

// ─── Debug helpers ────────────────────────────────────────────────────────────

// These dumps are one-shot diagnostics (a settings/calibration frame just
// arrived, or a manual request completed). They are NOT called per status
// frame — that would flood the UART hot path. Each line is TRACE-gated, so at
// LOG_LEVEL < 3 the whole body compiles to nothing.
void debugSettingsData() {
    LOG_TRACE("=== SETTINGS DATA ===");
    LOG_TRACE("Max SWR: %d  Current: %d  Voltage: %d",
              settings.max_swr, settings.max_current, settings.max_voltage);
    LOG_TRACE("Temp max water/plate: %d/%d", settings.max_water_temp, settings.max_plate_temp);
    LOG_TRACE("Pump temp min/max: %d/%d", settings.min_pump_speed_temp, settings.max_pump_speed_temp);
    LOG_TRACE("Fan temp min/max: %d/%d", settings.min_fan_speed_temp, settings.max_fan_speed_temp);
    LOG_TRACE("Min Coeff: %d  Max input power: %d", settings.min_coeff, settings.max_input_power);
    LOG_TRACE("TX timeout: %d s", settings.tx_timeout);
    LOG_TRACE("SWR check from: %d W", settings.swr_min_power);
    LOG_TRACE("Autoband: %d  Default Band: %s", settings.autoband, settings.default_band);
    LOG_TRACE("====================");
}

void debugCalibrationData() {
    LOG_TRACE("=== CALIBRATION DATA ===");
    for (int b = 0; b < CAL_BAND_COUNT; b++) {
        LOG_TRACE("%-4s FWD/REV/IFWD: %.4f/%.4f/%.4f", CAL_BAND_NAMES[b],
                  calibration.band_fwd[b], calibration.band_rev[b], calibration.band_ifwd[b]);
    }
    LOG_TRACE("Voltage: %.4f  Current: %.4f  Reserve: %.4f",
              calibration.voltage_coeff, calibration.current_coeff, calibration.rsrv_coeff);
    LOG_TRACE("ACS zero/sens: %.4f/%.4f", calibration.acs_zero, calibration.acs_sens);
    LOG_TRACE("=======================");
}

// ─── Backend-access gating ────────────────────────────────────────────────────
// The backend goes deaf for ~1s while it commits settings/calibration to EEPROM.
// These predicates replace the old blocking delay()s: instead of freezing the
// whole controller, every user/web action that talks to the backend checks them
// first and simply declines when it is not safe to send.

bool backendBusy() {
    // A transaction is already outstanding — don't start another one.
    return waitingForResponse != RESPONSE_NONE;
}

bool backendDeaf() {
    // Backend is mid EEPROM write; anything sent now is lost.
    return waitingForResponse == RESPONSE_SETTINGS_SEND ||
           waitingForResponse == RESPONSE_CALIBRATION_SEND;
}

bool isTransmitting() {
    // While keyed, configuration *changes* (settings/calibration save, band,
    // amp enable) are refused. Telemetry RX, config reads and PTT control are
    // still allowed.
    return state.ptt || status.ptt;
}

// ─── ACK parser ───────────────────────────────────────────────────────────────

static bool parseAckResponse(const char* json, ResponseType expectedResponse) {
    if (strstr(json, "\"response\":\"settings updated\"") != NULL) {
        LOG_TRACE("ACK: settings updated");
        return expectedResponse == RESPONSE_SETTINGS_SEND;
    }
    if (strstr(json, "\"response\":\"state updated\"") != NULL) {
        LOG_TRACE("ACK: state updated");
        // The backend answers any {"state":{...}} packet with this one string, so it
        // acknowledges the debug-only send as well as a full state send.
        return expectedResponse == RESPONSE_STATE_SEND ||
               expectedResponse == RESPONSE_DEBUG_SEND ||
               expectedResponse == RESPONSE_PROTECTION_SEND;
    }
    if (strstr(json, "\"response\":\"calibration updated\"") != NULL) {
        LOG_TRACE("ACK: calibration updated");
        return expectedResponse == RESPONSE_CALIBRATION_SEND;
    }
    return false;
}

// A settings/calibration save the backend refused or could not complete:
//   {"error":"busy_tx"} — armed or keyed, FLASH erase forbidden;
//   {"error":"flash"}   — erase/program/verify failed; the new values are live in the
//                         backend's RAM but will NOT survive a reset.
// Both are final answers, not lost packets: retrying would re-erase the FLASH sector
// (busy_tx just repeats the refusal), so stop waiting and tell the user.
static bool handleSaveError(const char* json) {
    if (waitingForResponse != RESPONSE_SETTINGS_SEND &&
        waitingForResponse != RESPONSE_CALIBRATION_SEND) return false;
    if (strstr(json, "\"error\":") == NULL) return false;

    const char* what = (waitingForResponse == RESPONSE_SETTINGS_SEND) ? "Settings" : "Calibration";
    String msg;
    if (strstr(json, "\"error\":\"flash\"") != NULL) {
        msg = String(what) + " NOT saved: flash write failed (active until reset)";
    } else if (strstr(json, "\"error\":\"busy_tx\"") != NULL) {
        msg = String(what) + " NOT saved: amplifier enabled / transmitting";
    } else {
        msg = String(what) + " NOT saved: backend error";   // never echo raw JSON: it ends up inside /events JSON
    }
    LOG_WARN("%s", msg.c_str());

    webErrorMessage = msg;
    hasWebError     = true;
    lv_label_set_text(ui_alertReason, msg.c_str());
    lv_scr_load(ui_warning);
    // Same as the max-retries path: keep loop()'s alarm-return logic from wiping it.
    warningDismissed = true;

    waitingForResponse = RESPONSE_NONE;
    responseRetryCount = 0;
    return true;
}

// ─── Send functions ───────────────────────────────────────────────────────────

void sendStatusRequest() {
    // Fires several times a second — TRACE only, never INFO.
    LOG_TRACE("Sending status request");
    Serial1.println("{\"command\":{\"value\":\"status\"}}");
}

void sendSettingsCommand() {
    LOG_INFO("Sending settings request");
    Serial1.println("{\"command\":{\"value\":\"settings\"}}");
    waitingForResponse   = RESPONSE_SETTINGS_REQUEST;
    responseRequestTime  = millis();
}

void sendSettingsData() {
    LOG_INFO("Sending settings data");

    memcpy(&pendingSettings, &settings, sizeof(SettingsData));

    // tx_timeout only once it has been read from the backend: a 0 here would be clamped
    // up to the 10 s minimum and silently replace the configured timer.
    char tot[32] = "";
    if (settings.tx_timeout > 0)
        snprintf(tot, sizeof(tot), "\"tx_timeout\":%d,", settings.tx_timeout);
    // swr_min_power: same rule — never send an unread 0 (it would clamp to 10 W).
    char smp[32] = "";
    if (settings.swr_min_power > 0)
        snprintf(smp, sizeof(smp), "\"swr_min_power\":%d,", settings.swr_min_power);

    char json[768];
    snprintf(json, sizeof(json),
        "{\"settings\":{"
        "\"max_swr\":%d,"
        "\"max_current\":%d,"
        "\"max_voltage\":%d,"
        "\"max_water_temp\":%d,"
        "\"max_plate_temp\":%d,"
        "\"max_pump_speed_temp\":%d,"
        "\"min_pump_speed_temp\":%d,"
        "\"max_fan_speed_temp\":%d,"
        "\"min_fan_speed_temp\":%d,"
        "\"max_input_power\":%d,"
        "\"min_coeff\":%d,"
        "%s"
        "%s"
        "\"autoband\":%s,"
        "\"default_band\":\"%s\"}}",
        settings.max_swr,
        settings.max_current,
        settings.max_voltage,
        settings.max_water_temp,
        settings.max_plate_temp,
        settings.max_pump_speed_temp,
        settings.min_pump_speed_temp,
        settings.max_fan_speed_temp,
        settings.min_fan_speed_temp,
        settings.max_input_power,
        settings.min_coeff,
        tot,
        smp,
        settings.autoband ? "true" : "false",
        settings.default_band
    );

    LOG_TRACE("Settings JSON: %s", json);
    Serial1.println(json);
    waitingForResponse  = RESPONSE_SETTINGS_SEND;
    responseRequestTime = millis();
    // No blocking delay here: the backend's ~1s EEPROM commit is absorbed by
    // SEND_RETRY_INTERVAL in handleResponseRetry(), and new commands are held
    // off by the backendBusy() guard at every entry point instead of by freezing
    // the whole controller.
}

void sendStateData(bool trackResponse) {
    LOG_INFO("Sending state data");

    memcpy(&pendingState, &state, sizeof(StateData));

    // 320, not 256: the frame is ~190 chars with "debug" added and these are unbounded
    // strcat()s, so keep clear headroom over the longest possible band/flag combination.
    char json[320];
    char temp[10];

    strcpy(json, "{\"state\":{");
    if (state.alarm_reset) strcat(json, "\"alarm_reset\":true,");
    strcat(json, "\"enabled\":"); strcat(json, state.state ? "true" : "false"); strcat(json, ",");
    strcat(json, "\"protection_enabled\":"); strcat(json, status.protection_enabled ? "true" : "false"); strcat(json, ",");
    strcat(json, "\"debug\":"); strcat(json, status.debug ? "true" : "false"); strcat(json, ",");
    strcat(json, "\"ptt\":"); strcat(json, state.ptt ? "true" : "false"); strcat(json, ",");
    strcat(json, "\"pwm_pump\":"); itoa(state.pwm_pump,   temp, 10); strcat(json, temp); strcat(json, ",");
    strcat(json, "\"pwm_cooler\":"); itoa(state.pwm_cooler, temp, 10); strcat(json, temp); strcat(json, ",");
    strcat(json, "\"band\":\""); strcat(json, state.band); strcat(json, "\",");
    strcat(json, "\"auto_pwm_pump\":"); strcat(json, status.auto_pwm_pump ? "true" : "false"); strcat(json, ",");
    strcat(json, "\"auto_pwm_fan\":"); strcat(json, status.auto_pwm_fan  ? "true" : "false");
    strcat(json, "}}");

    Serial1.println(json);
    LOG_TRACE("State JSON: %s", json);
    if (trackResponse) {
        waitingForResponse  = RESPONSE_STATE_SEND;
        responseRequestTime = millis();
    }
}

// Debug is the one state flag that must be settable while transmitting: it changes what
// the backend *reports*, not what it does, and the detector voltages are only worth
// looking at under drive. sendStateData() cannot be used for that — it re-asserts
// "enabled" and "ptt" from state.state/state.ptt, which are set by user actions and are
// not synced back from telemetry, so a stale copy (e.g. after an ESP reset while the amp
// stayed keyed) would unkey or disable a transmitting amplifier as a side effect of
// ticking a diagnostic box. This sends the single key instead; the backend's
// process_state() parses keys independently and leaves everything else untouched.
void sendDebugState() {
    LOG_INFO("Sending debug flag: %s", status.debug ? "ON" : "OFF");
    char json[48];
    snprintf(json, sizeof(json), "{\"state\":{\"debug\":%s}}", status.debug ? "true" : "false");
    Serial1.println(json);
    waitingForResponse  = RESPONSE_DEBUG_SEND;
    responseRequestTime = millis();
}

// Protection on/off as its own packet, for the same reason as sendDebugState(): switching
// protection ON must work while transmitting, and the full state packet would re-assert
// enabled/ptt/band. The requested value is kept for the retries — status.protection_enabled
// is overwritten by every telemetry frame, which may still show the old value.
static bool protectionRequest = false;

void sendProtectionState(bool on) {
    protectionRequest = on;
    LOG_INFO("Sending protection flag: %s", on ? "ON" : "OFF");
    char json[48];
    snprintf(json, sizeof(json), "{\"state\":{\"protection_enabled\":%s}}", on ? "true" : "false");
    Serial1.println(json);
    waitingForResponse  = RESPONSE_PROTECTION_SEND;
    responseRequestTime = millis();
}

bool bandAllowed(const char* band) {
    if (status.bands <= 0) return true;   // mask not received yet: the backend still checks
    for (int b = 0; b < CAL_BAND_COUNT; b++) {
        if (!strcmp(band, CAL_BAND_NAMES[b])) return (status.bands >> b) & 1;
    }
    return false;
}

void sendCalibrationCommand() {
    LOG_INFO("Sending calibration request");
    Serial1.println("{\"command\":{\"value\":\"calibration\"}}");
    waitingForResponse  = RESPONSE_CALIBRATION_REQUEST;
    responseRequestTime = millis();
}

void sendCalibrationData() {
    LOG_INFO("Sending calibration data");

    char json[1024];   // ~830 bytes with all 11 bands
    int n = snprintf(json, sizeof(json),
        "{\"calibration\":{"
        "\"voltage_coeff\":%.4f,"
        "\"current_coeff\":%.4f,"
        "\"rsrv_coeff\":%.4f,"
        "\"acs_zero\":%.4f,"
        "\"acs_sens\":%.4f",
        calibration.voltage_coeff,  calibration.current_coeff,  calibration.rsrv_coeff,
        calibration.acs_zero,       calibration.acs_sens);
    // Only a mask read from the backend (> 0) is ever sent.
    if (calibration.band_mask > 0 && n > 0 && n < (int)sizeof(json))
        n += snprintf(json + n, sizeof(json) - n, ",\"band_mask\":%d", calibration.band_mask);
    for (int b = 0; b < CAL_BAND_COUNT && n > 0 && n < (int)sizeof(json); b++) {
        n += snprintf(json + n, sizeof(json) - n,
            ",\"%s_fwd\":%.4f,\"%s_rev\":%.4f,\"%s_ifwd\":%.4f",
            CAL_BAND_NAMES[b], calibration.band_fwd[b],
            CAL_BAND_NAMES[b], calibration.band_rev[b],
            CAL_BAND_NAMES[b], calibration.band_ifwd[b]);
    }
    if (n <= 0 || n >= (int)sizeof(json) - 2) {
        LOG_WARN("Calibration JSON too long, not sent");
        return;
    }
    strcpy(json + n, "}}");

    LOG_TRACE("Calibration JSON: %s", json);
    Serial1.println(json);
    waitingForResponse  = RESPONSE_CALIBRATION_SEND;
    responseRequestTime = millis();
    // See sendSettingsData(): the EEPROM commit window is handled by
    // SEND_RETRY_INTERVAL + the backendBusy() guards, not by blocking here.
}

// ─── Blocking request helpers ─────────────────────────────────────────────────

bool requestAndWaitForSettings(unsigned long timeout) {
    LOG_TRACE("Starting settings request with waiting");
    waitingForResponse  = RESPONSE_NONE;
    responseRetryCount  = 0;
    settingsReceived    = false;
    sendSettingsCommand();

    unsigned long startTime = millis();
    while (millis() - startTime < timeout) {
        handleUARTData();
        if (settingsReceived) {
            LOG_INFO("Settings received");
            debugSettingsData();
            return true;
        }
        handleResponseRetry();
    }
    LOG_WARN("Settings request timeout after %lu ms", timeout);
    return false;
}

bool requestAndWaitForCalibration(unsigned long timeout) {
    LOG_TRACE("Starting calibration request with waiting");
    waitingForResponse  = RESPONSE_NONE;
    responseRetryCount  = 0;
    calibrationReceived = false;
    sendCalibrationCommand();

    unsigned long startTime = millis();
    while (millis() - startTime < timeout) {
        handleUARTData();
        if (calibrationReceived) {
            LOG_INFO("Calibration received");
            debugCalibrationData();
            return true;
        }
        handleResponseRetry();
    }
    LOG_WARN("Calibration request timeout after %lu ms", timeout);
    return false;
}

// ─── Data processors (internal) ───────────────────────────────────────────────

// Update a label only when its text actually changed. lv_label_set_text always
// reallocates the label's string and invalidates the widget (LVGL does not
// compare), so on the status hot path — where most values are static during RX
// — an unconditional set forces a needless repaint every frame. Caching the
// last text collapses those to zero work until a value moves. `cache` must be a
// static buffer per label of at least LABEL_CACHE bytes.
#define LABEL_CACHE 24
static void labelSetCached(lv_obj_t* obj, char* cache, const char* text) {
    if (strcmp(cache, text) != 0) {
        strncpy(cache, text, LABEL_CACHE - 1);
        cache[LABEL_CACHE - 1] = '\0';
        lv_label_set_text(obj, text);
    }
}

// How long the power-bar peak marker holds its highest reading before it decays
// back toward the live value.
#define PEAK_HOLD_MS 3000

// Recolour a readout as its value approaches / crosses a protection limit.
// state: -1 uninitialised, 0 ok, 1 warn, 2 alarm. def captures the label's theme
// colour on first use so "ok" restores it (the UI runs the light theme, so ok
// must not be forced to a fixed colour). alarmAt<=0 means the threshold is not
// known yet (settings not received) — stay neutral. lowBad flips the comparison
// for figures where a *low* value is the fault (e.g. efficiency coeff).
static void colorThresh(lv_obj_t* obj, int8_t* state, lv_color_t* def, bool* haveDef,
                        float v, float warnAt, float alarmAt, bool lowBad) {
    if (!*haveDef) { *def = lv_obj_get_style_text_color(obj, LV_PART_MAIN); *haveDef = true; }
    int8_t s;
    if (alarmAt <= 0)   s = 0;
    else if (lowBad)    s = (v <= alarmAt) ? 2 : (v <= warnAt) ? 1 : 0;
    else                s = (v >= alarmAt) ? 2 : (v >= warnAt) ? 1 : 0;
    if (s != *state) {
        *state = s;
        lv_color_t c = (s == 2) ? lv_color_hex(0xE00000)
                     : (s == 1) ? lv_color_hex(0xE07000) : *def;
        lv_obj_set_style_text_color(obj, c, LV_PART_MAIN | LV_STATE_DEFAULT);
    }
}

static void processParsedData() {
    if (waitingForResponse != RESPONSE_NONE) return;

    trackPeaks();

    unsigned long nowMs = millis();
    // Sample the trend sparklines at ~1 Hz. Runs regardless of the active screen
    // so ~100 s of history has already accrued by the time ui_mainLeft is opened.
    static unsigned long lastSpark = 0;
    if (nowMs - lastSpark >= 1000) { lastSpark = nowMs; pushSparklines(); }

    static lv_timer_t* liveTimer = nullptr;
    if (!liveTimer) liveTimer = lv_timer_create([](lv_timer_t*) { refreshLive(); }, LIVE_REFRESH_MS, nullptr);
}

// Repaint the live screens. Runs from a ~30 Hz LVGL timer so the power bar can follow the
// smoothed meter.fwd (meter.h) between ~2 Hz status frames. Every NUMBER stays on the raw
// frame value: numbers re-rendered at 30 Hz while a value glides are unreadable (tried).
// Labels are cached, so they still change only when a frame changes them.
static void refreshLive() {
    meterUpdate();
    unsigned long nowMs = millis();

    // No per-frame dump here: status frames arrive several times a second and
    // dumping every one would flood serial and stall this hot path. Enable
    // LOG_LEVEL 3 and inspect the raw "RX:" trace line instead if you need it.
    // Direct pointer compare — avoids building a screen-name string and strcmp'ing it.
    if (lv_scr_act() == ui_main) {
        // Format into a stack buffer instead of temporary Arduino Strings to
        // avoid heap churn/fragmentation on this per-frame hot path.
        char buf[LABEL_CACHE];
        // One persistent cache per label; skips the repaint when text is unchanged.
        static char cPwr[LABEL_CACHE], cSwr[LABEL_CACHE], cRef[LABEL_CACHE],
                    cVol[LABEL_CACHE], cCur[LABEL_CACHE], cWater[LABEL_CACHE],
                    cPlate[LABEL_CACHE], cCoeff[LABEL_CACHE], cPump[LABEL_CACHE],
                    cFan[LABEL_CACHE], cBand[LABEL_CACHE], cIPwr[LABEL_CACHE],
                    cHeat[LABEL_CACHE], cTxrx[LABEL_CACHE];

        // Debug mode: fwd/ref/trxfwd/voltage/current carry RAW ADC volts, not watts,
        // volts and amps. Every readout below is retagged "V" and the derived SWR /
        // efficiency figures are blanked. Showing "1.70W" for what is really 1.70 V on a
        // kW amplifier would be worse than showing nothing. The checkbox that turns the
        // mode on lives in the web UI, so the operator at the panel may not know it is
        // active — the display has to say so on its own.
        const bool dbg = status.debug;

        if (dbg) {
            snprintf(buf, sizeof(buf), "%.4fV", status.fwd);    labelSetCached(ui_pwrTxt, cPwr, buf);
            // Bar spans 0..1200 W normally; rescale to the ADC's 0..3.3 V full scale.
            lv_bar_set_value(ui_pwrBar, int(meter.fwd * (1200.0f / 3.3f)), LV_ANIM_OFF);
        } else {
            snprintf(buf, sizeof(buf), "%.2fW", status.fwd);    labelSetCached(ui_pwrTxt, cPwr, buf);
            lv_bar_set_value(ui_pwrBar, int(meter.fwd), LV_ANIM_OFF);
        }

        // Peak-hold: remember the highest forward power seen in the last
        // PEAK_HOLD_MS, then let it decay back to the live reading. The marker is
        // a thin line positioned along the bar's on-screen x span (bar: left edge
        // x=-233, width 354, range 0..1200 -> right edge x=121).
        static float peakW = 0; static unsigned long peakAt = 0;
        if (dbg) { peakW = 0; peakAt = nowMs; }   // no meaningful peak power in debug
        else if (status.fwd >= peakW || nowMs - peakAt > PEAK_HOLD_MS) { peakW = status.fwd; peakAt = nowMs; }
        int peakX = -233 + (int)(peakW * (354.0f / 1200.0f));
        if (peakX > 121) peakX = 121;
        static int prevPeakX = -1000;
        if (peakX != prevPeakX) { prevPeakX = peakX; lv_obj_set_x(ui_pwrPeak, peakX); }

        // Dissipated power (heat) ~= DC input (V*I) minus RF output. Clamp at 0.
        if (dbg) {
            // V*I - fwd is meaningless when all three are raw detector volts.
            labelSetCached(ui_heatTxt, cHeat, "HEAT:--");
        } else {
            float heatW = status.voltage * status.current - status.fwd;
            if (heatW < 0) heatW = 0;
            snprintf(buf, sizeof(buf), "HEAT:%.0fW", heatW);    labelSetCached(ui_heatTxt, cHeat, buf);
        }

        // PTT rarely changes but status frames arrive several times a second.
        // lv_obj_set_style_bg_color invalidates + repaints unconditionally, so
        // only recolour the four widgets when the PTT state actually flips.
        static int prevPtt = -1;
        if ((int)status.ptt != prevPtt) {
            prevPtt = status.ptt;
            lv_color_t pttColor = status.ptt ? lv_color_hex(0xFF0000) : lv_color_hex(0x007AFF);
            lv_obj_set_style_bg_color(ui_pwrBar,  pttColor, LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(ui_menuBtn, pttColor, LV_PART_MAIN | LV_STATE_DEFAULT);
            lv_obj_set_style_bg_color(ui_Button1, pttColor, LV_PART_MAIN | LV_STATE_DEFAULT);
            lv_obj_set_style_bg_color(ui_Button2, pttColor, LV_PART_MAIN | LV_STATE_DEFAULT);
            // Status-strip TX/RX indicator (TX red, RX green).
            labelSetCached(ui_txrxTxt, cTxrx, status.ptt ? "TX" : "RX");
            lv_obj_set_style_text_color(ui_txrxTxt,
                status.ptt ? lv_color_hex(0xE00000) : lv_color_hex(0x00A000),
                LV_PART_MAIN | LV_STATE_DEFAULT);
        }

        // Status-strip protection state: ALARM (tripped), PROT: ON (armed), PROT: OFF (disabled).
        static int prevProt = -1;
        int protS = status.alarm ? 2 : (status.protection_enabled ? 1 : 0);
        if (protS != prevProt) {
            prevProt = protS;
            lv_label_set_text(ui_protTxt, protS == 2 ? "ALARM" : protS == 1 ? "PROT: ON" : "PROT: OFF");
            lv_obj_set_style_text_color(ui_protTxt,
                protS == 2 ? lv_color_hex(0xE00000) : protS == 1 ? lv_color_hex(0x00A000) : lv_color_hex(0x808080),
                LV_PART_MAIN | LV_STATE_DEFAULT);
        }

        if (dbg) {
            labelSetCached(ui_swrValue, cSwr, "--");            // derived, no raw input
            labelSetCached(ui_coeff,    cCoeff, "--");
            snprintf(buf, sizeof(buf), "%.4fV", status.ref);     labelSetCached(ui_refTxt,  cRef, buf);
            snprintf(buf, sizeof(buf), "%.4fV", status.voltage); labelSetCached(ui_volTxt,  cVol, buf);
            snprintf(buf, sizeof(buf), "%.4fV", status.current); labelSetCached(ui_current, cCur, buf);
        } else {
            snprintf(buf, sizeof(buf), "%.2f",  status.swr);    labelSetCached(ui_swrValue, cSwr,  buf);
            snprintf(buf, sizeof(buf), "%.2fW", status.ref);    labelSetCached(ui_refTxt,   cRef,  buf);
            snprintf(buf, sizeof(buf), "%.1fV", status.voltage);labelSetCached(ui_volTxt,   cVol,  buf);
            snprintf(buf, sizeof(buf), "%.1fA", status.current);labelSetCached(ui_current,  cCur,  buf);
            snprintf(buf, sizeof(buf), "%.1f%%",status.coeff);  labelSetCached(ui_coeff,    cCoeff,buf);
        }
        // Temperatures come from the DS18B20s, not the ADC — unaffected by debug mode.
        snprintf(buf, sizeof(buf), "%.1fC", status.water_temp); labelSetCached(ui_waterTmp, cWater,buf);
        snprintf(buf, sizeof(buf), "%.1fC", status.plate_temp); labelSetCached(ui_plateTmp, cPlate,buf);

        // Threshold colouring: warn as a reading nears its protection limit, red
        // once it crosses. Gated internally so styles are only touched on change.
        static int8_t thState[7] = {-1,-1,-1,-1,-1,-1,-1};
        static lv_color_t thDef[7]; static bool thHave[7] = {0};
        // Only the two temperatures keep their threshold colouring in debug mode. The rest
        // would be comparing raw volts against amp/volt/percent limits, painting a healthy
        // reading red (or a bad one green) — worse than no colour at all. Passing a value
        // safely below the warn point parks those five at their default colour.
        colorThresh(ui_swrValue, &thState[0], &thDef[0], &thHave[0], dbg ? 0.0f : status.swr,     0.8f*settings.max_swr,        settings.max_swr,        false);
        colorThresh(ui_current,  &thState[1], &thDef[1], &thHave[1], dbg ? 0.0f : status.current, 0.9f*settings.max_current,    settings.max_current,    false);
        colorThresh(ui_waterTmp, &thState[2], &thDef[2], &thHave[2], status.water_temp, 0.9f*settings.max_water_temp, settings.max_water_temp, false);
        colorThresh(ui_plateTmp, &thState[3], &thDef[3], &thHave[3], status.plate_temp, 0.9f*settings.max_plate_temp, settings.max_plate_temp, false);
        colorThresh(ui_volTxt,   &thState[4], &thDef[4], &thHave[4], dbg ? 0.0f : status.voltage, 0.95f*settings.max_voltage,   settings.max_voltage,    false);
        colorThresh(ui_iPWRTxt,  &thState[5], &thDef[5], &thHave[5], dbg ? 0.0f : status.trxfwd,  0.9f*settings.max_input_power,settings.max_input_power,false);
        // min_coeff is a *floor* (inverted=true), so a parked 0 would read as a violation.
        // Feed it a value comfortably above the limit instead.
        colorThresh(ui_coeff,    &thState[6], &thDef[6], &thHave[6], dbg ? 100.0f : status.coeff, 1.15f*settings.min_coeff,     settings.min_coeff,      true);
        snprintf(buf, sizeof(buf), "%d%%",  status.pwm_pump);   labelSetCached(ui_pumpSTxt, cPump, buf);
        snprintf(buf, sizeof(buf), "%d%%",  status.pwm_cooler); labelSetCached(ui_fanSTxt,  cFan,  buf);
        // Amp-enable switch flips rarely; set_switch_state add/clear_state is
        // unconditional, so gate it like the PTT recolor above.
        static int prevState = -1;
        if ((int)status.state != prevState) {
            prevState = status.state;
            set_switch_state(ui_mainSwitch, status.state);
        }
        labelSetCached(ui_Label2,   cBand, status.band);
        // Mirror band into state.band only when it actually changed.
        if (strcmp(state.band, status.band) != 0) {
            strncpy(state.band, status.band, sizeof(state.band) - 1);
            state.band[sizeof(state.band) - 1] = '\0';
        }
        if (dbg) { snprintf(buf, sizeof(buf), "%.4fV", status.trxfwd); }
        else     { snprintf(buf, sizeof(buf), "%.2fW", status.trxfwd); }
        labelSetCached(ui_iPWRTxt,  cIPwr, buf);
    }
    // Graphical dashboard: keep the arc gauges live while ui_mainLeft is shown.
    else if (lv_scr_act() == ui_mainLeft) {
        updateGauges(false);
    }
}

static void processSettingsData() {
    LOG_TRACE("Processing settings data");
    debugSettingsData();
    settingsReceived = true;
    if (waitingForResponse == RESPONSE_SETTINGS_REQUEST) {
        waitingForResponse = RESPONSE_NONE;
        responseRetryCount = 0;
    }
}

static void processCalibrationData() {
    LOG_TRACE("Processing calibration data");
    debugCalibrationData();
    calibrationReceived = true;
    if (waitingForResponse == RESPONSE_CALIBRATION_REQUEST) {
        waitingForResponse = RESPONSE_NONE;
        responseRetryCount = 0;
    }
}

static void processAckResponse(ResponseType expectedResponse) {
    LOG_TRACE("Received ACK confirmation");
    // The reset request has been delivered; later state packets must not repeat it (a
    // stale flag would clear the NEXT alarm with the next band change / Enable).
    if (expectedResponse == RESPONSE_STATE_SEND) state.alarm_reset = false;
    waitingForResponse = RESPONSE_NONE;
    responseRetryCount = 0;
}

// ─── UART receive loop ────────────────────────────────────────────────────────

void handleUARTData() {
    while (Serial1.available()) {
        char c = Serial1.read();

        if (c == '\n') {
            if (dataIndex > 0) {
                receivedData[dataIndex] = 0;
                LOG_TRACE("RX: %s", receivedData);
                // Check for ACK first
                if (waitingForResponse != RESPONSE_NONE) {
                    if (parseAckResponse(receivedData, waitingForResponse)) {
                        processAckResponse(waitingForResponse);
                        dataIndex = 0;
                        receivedData[0] = 0;
                        continue;
                    }
                    if (handleSaveError(receivedData)) {
                        dataIndex = 0;
                        receivedData[0] = 0;
                        continue;
                    }
                }

                // Parse data types. Status is by far the most frequent message,
                // so try it first to spare the common path two failed scans.
                if (parseStatusJson(receivedData)) {
                    processParsedData();
                } else if (parseSettingsJson(receivedData)) {
                    processSettingsData();
                } else if (parseCalibrationJson(receivedData)) {
                    processCalibrationData();
                } else {
                    // A frame from the backend that matched no known schema.
                    // Previously dropped silently — the single most useful thing
                    // to see when the link misbehaves, so surface it at WARN.
                    LOG_WARN("UART parse failed: %s", receivedData);
                }

                dataIndex = 0;
                receivedData[0] = 0;
            }
        } else if (c != '\r' && dataIndex < (int)sizeof(receivedData) - 1) {
            receivedData[dataIndex++] = c;
        }
    }
}

// ─── Retry state machine ──────────────────────────────────────────────────────

void handleResponseRetry() {
    if (waitingForResponse == RESPONSE_NONE) return;

    // EEPROM writes need the longer window; everything else uses the fast one.
    unsigned long interval =
        (waitingForResponse == RESPONSE_SETTINGS_SEND ||
         waitingForResponse == RESPONSE_CALIBRATION_SEND)
        ? SEND_RETRY_INTERVAL : RETRY_INTERVAL;

    if (millis() - responseRequestTime >= interval) {
        if (responseRetryCount < MAX_RETRIES) {
            responseRetryCount++;
            switch (waitingForResponse) {
                case RESPONSE_SETTINGS_REQUEST:   sendSettingsCommand();   ResponseTypeString = "settings request";   break;
                case RESPONSE_SETTINGS_SEND:      sendSettingsData();      ResponseTypeString = "settings send";      break;
                case RESPONSE_STATE_SEND:         sendStateData();         ResponseTypeString = "state send";         break;
                case RESPONSE_DEBUG_SEND:         sendDebugState();        ResponseTypeString = "debug send";         break;
                case RESPONSE_PROTECTION_SEND:    sendProtectionState(protectionRequest); ResponseTypeString = "protection send"; break;
                case RESPONSE_CALIBRATION_REQUEST:sendCalibrationCommand();ResponseTypeString = "calibration request";break;
                case RESPONSE_CALIBRATION_SEND:   sendCalibrationData();   ResponseTypeString = "calibration send";   break;
                default:
                    waitingForResponse = RESPONSE_NONE;
                    responseRetryCount = 0;
                    break;
            }
            // The backend missed a command — a real link anomaly worth seeing
            // even in production, not just under full trace.
            LOG_WARN("Retry %d/%d for %s", responseRetryCount, MAX_RETRIES, ResponseTypeString.c_str());
        } else {
            LOG_WARN("Max retries (%d) reached for %s, giving up", MAX_RETRIES, ResponseTypeString.c_str());
            webErrorMessage = "Max retries (" + String(MAX_RETRIES) + ") reached for " + ResponseTypeString;
            hasWebError     = true;
            // Only take over the physical screen for user-initiated sends.
            // Background read requests (settings/calibration) are also polled
            // from the web UI, and must not hijack the device display.
            if (waitingForResponse == RESPONSE_SETTINGS_SEND ||
                waitingForResponse == RESPONSE_STATE_SEND ||
                waitingForResponse == RESPONSE_CALIBRATION_SEND) {
                lv_label_set_text(ui_alertReason, ("Max retries for " + ResponseTypeString).c_str());
                lv_scr_load(ui_warning);
                // Mark dismissed so loop()'s alarm-return logic (which fires on
                // !warningDismissed && !status.alarm) doesn't wipe this comms
                // error off the screen on the very next iteration. It stays until
                // the user acknowledges it or a real alarm supersedes it.
                warningDismissed = true;
            }
            if (waitingForResponse == RESPONSE_STATE_SEND) state.alarm_reset = false;   // see processAckResponse
            waitingForResponse = RESPONSE_NONE;
            responseRetryCount = 0;
        }
    }
}

// ─── Test auto-requests ───────────────────────────────────────────────────────

void handleTestRequests() {
#if TEST_UART
    if (waitingForResponse != RESPONSE_NONE) return;
    if (millis() - lastTestRequest >= TEST_REQUEST_INTERVAL) {
        lastTestRequest = millis();
        LOG_TRACE("[TEST_UART] Sending automatic settings request");
        responseRetryCount = 0;
        sendSettingsCommand();
    }
#endif
}
