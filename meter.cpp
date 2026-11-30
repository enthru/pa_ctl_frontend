#include "meter.h"
#include <math.h>

MeterData meter = {0};

#define TAU_ATTACK_MS   40.0f    // rise: ~100 ms to a new peak
#define TAU_RELEASE_MS 700.0f    // fall: ~2 s from full scale to near zero

void meterUpdate() {
    static uint32_t last = 0;
    static bool primed = false, lastDbg = false;
    uint32_t now = millis();
    float dt = (float)(now - last);
    last = now;

    if (status.debug || !primed || lastDbg) {
        // Debug: raw volts, no smoothing. Also seeds on the first call and re-seeds after
        // leaving debug, so watts don't "release" from a detector-volt value.
        meter.fwd = status.fwd;
        primed = true;
        lastDbg = status.debug;
        return;
    }
    if (dt > 500.0f) dt = 500.0f;   // after a stall, move but don't jump

    float x = status.fwd;
    float tau = (x > meter.fwd) ? TAU_ATTACK_MS : TAU_RELEASE_MS;
    meter.fwd += (x - meter.fwd) * (1.0f - expf(-dt / tau));
    // Land exactly once within a pixel's worth: an exponential never arrives.
    if (fabsf(x - meter.fwd) < 0.5f) meter.fwd = x;
}
