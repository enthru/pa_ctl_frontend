#ifndef JSONPARSER_H
#define JSONPARSER_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float fwd;
    float ref;
    float trxfwd;
    float swr;
    float current;
    float voltage;
    float water_temp;
    float plate_temp;
    float coeff;
    float rsrv;                 // debug mode only: reserve ADC channel (ch5) voltage
    bool alarm;
    char alert_reason[20];
    bool state;
    bool ptt;
    char band[10];
    int pwm_pump;
    int pwm_cooler;
    bool auto_pwm_pump;
    bool auto_pwm_fan;
    bool protection_enabled;
    // Backend diagnostic mode. While true, fwd/ref/trxfwd/voltage/current carry the RAW
    // ADC input voltages (volts at the backend MCU pin) instead of watts/volts/amps, and
    // rsrv carries the otherwise-unused reserve channel. swr/coeff read 0 — they are
    // derived and have no ADC input of their own. Temperatures are unaffected (DS18B20).
    bool debug;
    // Bands enabled on the backend (bit b = CAL_BAND_NAMES[b]); 0 = not yet received.
    // A disabled band cannot be selected and is never chosen by autoband.
    int bands;
} StatusData;

typedef struct {
    int max_swr;
    int max_current;
    int max_voltage;
    int max_water_temp;
    int max_plate_temp;
    int max_pump_speed_temp;
    int min_pump_speed_temp;
    int max_fan_speed_temp;
    int min_fan_speed_temp;
    int max_input_power;
    int min_coeff;
    // Backend TX time-out timer, seconds (10..1800). 0 = not yet read from the backend:
    // sendSettingsData() then omits the key so the backend keeps its stored value.
    int tx_timeout;
    // Backend: SWR protection only above this forward power, W (10..500). 0 = not yet read,
    // omitted from sendSettingsData() like tx_timeout.
    int swr_min_power;
    bool autoband;
    char default_band[10];
} SettingsData;

// Per-band power-detector calibration. Same band order as the backend's Band_t; on the
// wire each band is three flat keys "<band>_fwd" / "<band>_rev" / "<band>_ifwd".
#define CAL_BAND_COUNT 11
extern const char* const CAL_BAND_NAMES[CAL_BAND_COUNT];

typedef struct {
    float band_fwd[CAL_BAND_COUNT];
    float band_rev[CAL_BAND_COUNT];
    float band_ifwd[CAL_BAND_COUNT];
    float voltage_coeff;
    float current_coeff;
    float rsrv_coeff;
    float acs_zero;
    float acs_sens;
    // Enabled-band mask, same bits as StatusData.bands. 0 = not read yet: then
    // sendCalibrationData() omits the key and the backend keeps its stored mask.
    int band_mask;
} CalibrationData;

typedef struct {
    bool ptt;
    int pwm_pump;
    int pwm_cooler;
    char band[10];
    bool auto_pwm_pump;
    bool auto_pwm_fan;
    bool state;
    // One-shot operator alarm reset: sent as "alarm_reset":true only while set, cleared when
    // the backend acks the state packet (or the send gives up). The backend ignores a plain
    // "alarm" key, so an ordinary state packet can no longer clear an alarm.
    bool alarm_reset;
} StateData;

int parseStatusJson(char* jsonString);
int parseSettingsJson(char* jsonString);
int parseCalibrationJson(char* jsonString);

#ifdef __cplusplus
}
#endif

#endif