#pragma once
#include "globals.h"

// Display ballistics for the power bar / power arc.
//
// The backend sends PEP over each ~450 ms telemetry frame, so on SSB the bar would jump
// at ~2 Hz. meterUpdate() (called at the ~30 Hz repaint rate) gives meter.fwd a PEP-meter
// movement: fast attack (~100 ms to a new peak), slow release (~2 s to zero).
//
// GRAPHICS ONLY. Every number keeps the raw frame value: numbers re-rendered at 30 Hz
// while a value glides spin and are unreadable (tried, rejected on the panel). Debug mode
// (raw detector volts) is not smoothed.
typedef struct {
    float fwd;
} MeterData;

extern MeterData meter;

void meterUpdate();   // call at the repaint rate (it measures its own dt)
