/* ─── Keyword Spotter: Voice-band RMS + Zero-Crossing Detector ─── */
/* Lightweight VAD for 16kHz 16-bit mono audio. */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <math.h>

#include "kws.h"

LOG_MODULE_REGISTER(kws, LOG_LEVEL_INF);

/* ─── Configuration ─── */
#define KWS_FRAME_SIZE        160        /* 10ms @ 16kHz */
#define KWS_SAMPLE_RATE       16000
#define KWS_COOLDOWN_MS       2000       /* 2 second cooldown after trigger */

/* Voice-band filter coefficients (approximate 300-3400 Hz bandpass) */
/* Simple IIR: 2nd order highpass @ 300Hz + 2nd order lowpass @ 3400Hz */
/* Pre-computed for 16kHz sample rate using bilinear transform */

/* Highpass @ 300Hz: w0 = 2*pi*300/16000 = 0.1178 */
#define HP_A1  -1.842756f
#define HP_A2   0.851756f
#define HP_B0   0.923622f
#define HP_B1  -1.847244f
#define HP_B2   0.923622f

/* Lowpass @ 3400Hz: w0 = 2*pi*3400/16000 = 1.3352 */
#define LP_A1  -0.467592f
#define LP_A2   0.236896f
#define LP_B0   0.118448f
#define LP_B1   0.236896f
#define LP_B2   0.118448f

/* Detection thresholds (tuned for typical speech) */
#define KWS_RMS_THRESHOLD     800       /* RMS threshold (0-32767 scale) */
#define KWS_ZC_RATE_MIN       800       /* Min zero-crossings per second */
#define KWS_ZC_RATE_MAX       4000      /* Max zero-crossings per second */

/* ─── State ─── */
static struct {
    /* Highpass filter state */
    float hp_x1, hp_x2, hp_y1, hp_y2;
    /* Lowpass filter state */
    float lp_x1, lp_x2, lp_y1, lp_y2;
    /* Cooldown timer */
    int64_t last_trigger_time;
    /* Statistics */
    uint32_t frames_processed;
    uint32_t triggers;
} kws_state;

/* ─── Filter Functions ─── */
static inline float hp_filter(float x) {
    float y = HP_B0 * x + HP_B1 * kws_state.hp_x1 + HP_B2 * kws_state.hp_x2
            - HP_A1 * kws_state.hp_y1 - HP_A2 * kws_state.hp_y2;
    kws_state.hp_x2 = kws_state.hp_x1;
    kws_state.hp_x1 = x;
    kws_state.hp_y2 = kws_state.hp_y1;
    kws_state.hp_y1 = y;
    return y;
}

static inline float lp_filter(float x) {
    float y = LP_B0 * x + LP_B1 * kws_state.lp_x1 + LP_B2 * kws_state.lp_x2
            - LP_A1 * kws_state.lp_y1 - LP_A2 * kws_state.lp_y2;
    kws_state.lp_x2 = kws_state.lp_x1;
    kws_state.lp_x1 = x;
    kws_state.lp_y2 = kws_state.lp_y1;
    kws_state.lp_y1 = y;
    return y;
}

static inline float voice_band_filter(float x) {
    return lp_filter(hp_filter(x));
}

/* ─── KWS Processing ─── */
bool kws_process_frame(const int16_t *pcm, size_t n) {
    if (!pcm || n != KWS_FRAME_SIZE) {
        return false;
    }

    kws_state.frames_processed++;

    /* Check cooldown */
    int64_t now = k_uptime_get();
    if (now - kws_state.last_trigger_time < KWS_COOLDOWN_MS) {
        return false;
    }

    /* Process frame through voice-band filter, compute RMS and zero-crossings */
    float sum_sq = 0.0f;
    int zero_crossings = 0;
    float prev_filtered = 0.0f;
    bool first = true;

    for (size_t i = 0; i < n; i++) {
        float x = (float)pcm[i];
        float filtered = voice_band_filter(x);
        
        sum_sq += filtered * filtered;

        if (!first) {
            if ((prev_filtered >= 0.0f && filtered < 0.0f) ||
                (prev_filtered < 0.0f && filtered >= 0.0f)) {
                zero_crossings++;
            }
        } else {
            first = false;
        }
        prev_filtered = filtered;
    }

    float rms = sqrtf(sum_sq / (float)n);
    int zc_rate = (zero_crossings * KWS_SAMPLE_RATE) / KWS_FRAME_SIZE;  /* per second */

    /* Detection logic: voice-band energy + reasonable zero-crossing rate */
    bool voice_detected = (rms > KWS_RMS_THRESHOLD) &&
                          (zc_rate >= KWS_ZC_RATE_MIN) &&
                          (zc_rate <= KWS_ZC_RATE_MAX);

    if (voice_detected) {
        kws_state.last_trigger_time = now;
        kws_state.triggers++;
        LOG_INF("KWS TRIGGER: frame=%u, rms=%.1f, zc_rate=%d, triggers=%u",
                kws_state.frames_processed, (double)rms, zc_rate, kws_state.triggers);
        return true;
    }

    return false;
}

/* ─── Initialization ─── */
void kws_init(void) {
    memset(&kws_state, 0, sizeof(kws_state));
    kws_state.last_trigger_time = -KWS_COOLDOWN_MS;  /* Allow immediate first trigger */
    LOG_INF("KWS initialized: frame_size=%d, cooldown=%dms, rms_thresh=%d, zc_range=[%d,%d]",
            KWS_FRAME_SIZE, KWS_COOLDOWN_MS, KWS_RMS_THRESHOLD, KWS_ZC_RATE_MIN, KWS_ZC_RATE_MAX);
}