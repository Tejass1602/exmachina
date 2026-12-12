/* ─── Keyword Spotter: TFLite Micro int8 Wake-Word Inference ─── */
/* Matches micro_speech_quantized.tflite: input [1, 1960] int8 (49×40), output [1, 4] int8 [silence, unknown, yes, no] */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/ring_buffer.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <new>  // for std::nothrow

#include "kws.h"
#include "kws_model_data.h"

/* External declarations */
extern struct ring_buf audio_rb;

/* TFLM headers */
#include <tensorflow/lite/micro/micro_interpreter.h>
#include <tensorflow/lite/micro/micro_mutable_op_resolver.h>
#include <tensorflow/lite/micro/micro_log.h>
#include <tensorflow/lite/micro/system_setup.h>
#include <tensorflow/lite/micro/schema/schema_generated.h>
#include <tensorflow/lite/micro/c/common.h>

LOG_MODULE_REGISTER(kws, LOG_LEVEL_INF);

/* ─── Configuration ─── */
#define KWS_FRAME_SIZE        160        /* 10ms @ 16kHz */
#define KWS_SAMPLE_RATE       16000
#define KWS_COOLDOWN_MS       2000       /* 2 second cooldown after trigger */

/* Audio frontend: 40-bin log-mel spectrogram */
#define KWS_NUM_MEL_BINS      40
#define KWS_WINDOW_MS         30
#define KWS_STRIDE_MS         10
#define KWS_WINDOW_SIZE       (KWS_SAMPLE_RATE * KWS_WINDOW_MS / 1000)  /* 480 samples */
#define KWS_STRIDE_SIZE       (KWS_SAMPLE_RATE * KWS_STRIDE_MS / 1000)  /* 160 samples */

/* micro_speech model: 49 frames × 40 mel bins = 1960 elements */
#define KWS_SPEC_FRAMES       49
#define KWS_SPEC_SIZE         (KWS_SPEC_FRAMES * KWS_NUM_MEL_BINS)  /* 1960 */

/* Tensor arena size (16-byte aligned) */
#define KWS_TENSOR_ARENA_SIZE (64 * 1024)  /* 64 KB */

/* Model input/output tensor indices */
#define KWS_INPUT_TENSOR_IDX  0
#define KWS_OUTPUT_TENSOR_IDX 0

/* Output class indices for micro_speech */
#define KWS_CLASS_SILENCE     0
#define KWS_CLASS_UNKNOWN     1
#define KWS_CLASS_YES         2
#define KWS_CLASS_NO          3

/* ─── Static State ─── */
static struct {
    /* Audio ring buffer for collecting 30ms windows */
    int16_t audio_window[KWS_WINDOW_SIZE];
    int audio_window_pos;
    int audio_window_filled;

    /* Mel filterbank state */
    float mel_filters[KWS_NUM_MEL_BINS][KWS_WINDOW_SIZE / 2 + 1];
    float window_fn[KWS_WINDOW_SIZE];
    bool mel_filters_init;

    /* Spectrogram rolling buffer: 49 frames × 40 mel bins (int8 quantized) */
    int8_t spec_ring[KWS_SPEC_FRAMES][KWS_NUM_MEL_BINS];
    int spec_write_idx;
    int spec_filled_frames;

    /* TFLM interpreter */
    tflite::MicroInterpreter *interpreter;
    TfLiteTensor *input_tensor;
    TfLiteTensor *output_tensor;
    uint8_t tensor_arena[KWS_TENSOR_ARENA_SIZE] __attribute__((aligned(16)));

    /* Op resolver */
    tflite::MicroMutableOpResolver<20> *op_resolver;

    /* Initialization state */
    bool tflm_initialized;
    bool init_failed;

    /* Cooldown timer */
    int64_t last_trigger_time;
    uint32_t frames_processed;
    uint32_t mel_frames_computed;
    uint32_t triggers;
} kws_state;

/* ─── Mel Filterbank Initialization ─── */
static void mel_filterbank_init(void) {
    if (kws_state.mel_filters_init) return;

    const int fft_size = KWS_WINDOW_SIZE;
    const int num_fft_bins = fft_size / 2 + 1;
    const float sample_rate = KWS_SAMPLE_RATE;
    const float min_hz = 20.0f;
    const float max_hz = sample_rate / 2.0f;

    /* Mel scale conversion */
    auto hz_to_mel = [](float hz) -> float {
        return 2595.0f * log10f(1.0f + hz / 700.0f);
    };
    auto mel_to_hz = [](float mel) -> float {
        return 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f);
    };

    float min_mel = hz_to_mel(min_hz);
    float max_mel = hz_to_mel(max_hz);

    /* Create mel filterbank */
    for (int m = 0; m < KWS_NUM_MEL_BINS; m++) {
        float mel_center = min_mel + (max_mel - min_mel) * (m + 1) / (KWS_NUM_MEL_BINS + 1);
        float hz_center = mel_to_hz(mel_center);
        float bin_center = hz_center * fft_size / sample_rate;

        float left_mel = min_mel + (max_mel - min_mel) * m / (KWS_NUM_MEL_BINS + 1);
        float right_mel = min_mel + (max_mel - min_mel) * (m + 2) / (KWS_NUM_MEL_BINS + 1);
        float left_hz = mel_to_hz(left_mel);
        float right_hz = mel_to_hz(right_mel);
        float left_bin = left_hz * fft_size / sample_rate;
        float right_bin = right_hz * fft_size / sample_rate;

        for (int k = 0; k < num_fft_bins; k++) {
            float weight = 0.0f;
            if (k >= left_bin && k <= bin_center) {
                weight = (k - left_bin) / (bin_center - left_bin);
            } else if (k > bin_center && k <= right_bin) {
                weight = (right_bin - k) / (right_bin - bin_center);
            }
            kws_state.mel_filters[m][k] = weight;
        }
    }

    /* Hann window - use acosf(-1.0f) for PI */
    const float pi = acosf(-1.0f);
    for (int i = 0; i < KWS_WINDOW_SIZE; i++) {
        kws_state.window_fn[i] = 0.5f * (1.0f - cosf(2.0f * pi * i / (KWS_WINDOW_SIZE - 1)));
    }

    kws_state.mel_filters_init = true;
    LOG_INF("Mel filterbank initialized: %d bins, %d FFT bins", KWS_NUM_MEL_BINS, num_fft_bins);
}

/* ─── Compute 40-bin log-mel spectrogram from 30ms window ─── */
static void compute_log_mel(const int16_t *window, float *output) {
    const int fft_size = KWS_WINDOW_SIZE;
    const int num_fft_bins = fft_size / 2 + 1;
    const float pi = acosf(-1.0f);

    /* Apply window function */
    float windowed[KWS_WINDOW_SIZE];
    for (int i = 0; i < fft_size; i++) {
        windowed[i] = window[i] * kws_state.window_fn[i];
    }

    /* Real FFT (simplified - using naive DFT for now) */
    float real[num_fft_bins];
    float imag[num_fft_bins];
    memset(real, 0, sizeof(real));
    memset(imag, 0, sizeof(imag));

    for (int k = 0; k < num_fft_bins; k++) {
        float sum_real = 0.0f;
        float sum_imag = 0.0f;
        for (int n = 0; n < fft_size; n++) {
            float angle = -2.0f * pi * k * n / fft_size;
            sum_real += windowed[n] * cosf(angle);
            sum_imag += windowed[n] * sinf(angle);
        }
        real[k] = sum_real;
        imag[k] = sum_imag;
    }

    /* Power spectrum */
    float power[num_fft_bins];
    for (int k = 0; k < num_fft_bins; k++) {
        power[k] = real[k] * real[k] + imag[k] * imag[k];
    }

    /* Apply mel filterbank */
    float mel_energies[KWS_NUM_MEL_BINS];
    for (int m = 0; m < KWS_NUM_MEL_BINS; m++) {
        float sum = 0.0f;
        for (int k = 0; k < num_fft_bins; k++) {
            sum += power[k] * kws_state.mel_filters[m][k];
        }
        mel_energies[m] = sum;
    }

    /* Log */
    for (int m = 0; m < KWS_NUM_MEL_BINS; m++) {
        output[m] = logf(mel_energies[m] + 1e-6f);
    }
}

/* ─── Quantize log-mel to int8 using tensor quantization params ─── */
static void quantize_mel_to_int8(const float *mel, int8_t *output) {
    float scale = kws_state.input_tensor->params.scale;
    int32_t zero_point = kws_state.input_tensor->params.zero_point;

    for (int i = 0; i < KWS_NUM_MEL_BINS; i++) {
        float val = mel[i] / scale + zero_point;
        int ival = (int)roundf(val);
        if (ival > 127) ival = 127;
        if (ival < -128) ival = -128;
        output[i] = (int8_t)ival;
    }
}

/* ─── TFLM Model Initialization ─── */
static void tflm_init(void) {
    /* Create op resolver - use nothrow to handle OOM */
    kws_state.op_resolver = new (std::nothrow) tflite::MicroMutableOpResolver<20>();
    if (!kws_state.op_resolver) {
        LOG_ERR("Failed to allocate op resolver (OOM)");
        kws_state.init_failed = true;
        return;
    }

    /* Add required ops for micro_speech model */
    kws_state.op_resolver->AddConv2D();
    kws_state.op_resolver->AddDepthwiseConv2D();
    kws_state.op_resolver->AddFullyConnected();
    kws_state.op_resolver->AddMaxPool2D();
    kws_state.op_resolver->AddAveragePool2D();
    kws_state.op_resolver->AddReshape();
    kws_state.op_resolver->AddSoftmax();
    kws_state.op_resolver->AddRelu();
    kws_state.op_resolver->AddAdd();
    kws_state.op_resolver->AddMul();
    kws_state.op_resolver->AddConcatenation();
    kws_state.op_resolver->AddTranspose();
    kws_state.op_resolver->AddQuantize();
    kws_state.op_resolver->AddDequantize();

    /* Parse model */
    const tflite::Model *model = tflite::GetModel(g_kws_model_data);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        LOG_ERR("Model schema version mismatch: %d vs %d", model->version(), TFLITE_SCHEMA_VERSION);
        kws_state.init_failed = true;
        return;
    }

    /* Create interpreter using simple API - use nothrow for OOM safety */
    kws_state.interpreter = new (std::nothrow) tflite::MicroInterpreter(
        model, *kws_state.op_resolver, kws_state.tensor_arena, KWS_TENSOR_ARENA_SIZE);
    if (!kws_state.interpreter) {
        LOG_ERR("Failed to allocate MicroInterpreter (OOM)");
        kws_state.init_failed = true;
        return;
    }

    /* Allocate tensors */
    TfLiteStatus status = kws_state.interpreter->AllocateTensors();
    if (status != kTfLiteOk) {
        LOG_ERR("AllocateTensors failed");
        kws_state.init_failed = true;
        return;
    }

    /* Get input/output tensors */
    kws_state.input_tensor = kws_state.interpreter->input(KWS_INPUT_TENSOR_IDX);
    kws_state.output_tensor = kws_state.interpreter->output(KWS_OUTPUT_TENSOR_IDX);

    /* Verify tensor shapes match micro_speech expectations */
    if (kws_state.input_tensor->dims->data[1] != KWS_SPEC_SIZE) {
        LOG_ERR("Input tensor size mismatch: expected %d, got %d", KWS_SPEC_SIZE, kws_state.input_tensor->dims->data[1]);
        kws_state.init_failed = true;
        return;
    }
    if (kws_state.output_tensor->dims->data[1] != 4) {
        LOG_ERR("Output tensor size mismatch: expected 4, got %d", kws_state.output_tensor->dims->data[1]);
        kws_state.init_failed = true;
        return;
    }

    kws_state.tflm_initialized = true;
    LOG_INF("TFLM initialized: input=%dx%d (expected 1x%d), output=%dx%d (expected 1x4)",
            kws_state.input_tensor->dims->data[0], kws_state.input_tensor->dims->data[1], KWS_SPEC_SIZE,
            kws_state.output_tensor->dims->data[0], kws_state.output_tensor->dims->data[1]);
    LOG_INF("Input quantization: scale=%.6f, zero_point=%d",
            kws_state.input_tensor->params.scale, kws_state.input_tensor->params.zero_point);
}

/* ─── KWS Lightweight Initialization (called from main, fast) ─── */
void kws_init(void) {
    memset(&kws_state, 0, sizeof(kws_state));
    kws_state.last_trigger_time = -KWS_COOLDOWN_MS;
    kws_state.audio_window_pos = 0;
    kws_state.audio_window_filled = 0;
    kws_state.spec_write_idx = 0;
    kws_state.spec_filled_frames = 0;
    kws_state.tflm_initialized = false;
    kws_state.init_failed = false;

    mel_filterbank_init();

    LOG_INF("KWS lightweight init done (window=%dms, stride=%dms, mel_bins=%d, spec_frames=%d, cooldown=%dms)",
            KWS_WINDOW_MS, KWS_STRIDE_MS, KWS_NUM_MEL_BINS, KWS_SPEC_FRAMES, KWS_COOLDOWN_MS);
}

/* ─── KWS Thread Entry Point ─── */
static void kws_thread_fn(void *arg1, void *arg2, void *arg3) {
    ARG_UNUSED(arg1);
    ARG_UNUSED(arg2);
    ARG_UNUSED(arg3);

    /* Wait for USB to fully enumerate before heavy TFLM init */
    k_sleep(K_MSEC(1000));

    LOG_INF("KWS thread starting TFLM initialization...");
    mel_filterbank_init();
    tflm_init();

    if (kws_state.init_failed) {
        LOG_ERR("TFLM initialization failed, KWS disabled");
        return;
    }

    LOG_INF("KWS thread ready");

    int16_t frame[KWS_FRAME_SIZE];
    uint8_t byte_buf[KWS_FRAME_SIZE * 2];

    while (1) {
        /* Wait for a full frame (320 bytes = 160 int16 samples) */
        unsigned int key = irq_lock();
        size_t avail = ring_buf_size_get(&audio_rb);
        irq_unlock(key);

        if (avail >= KWS_FRAME_SIZE * 2) {
            key = irq_lock();
            size_t got = ring_buf_get(&audio_rb, byte_buf, KWS_FRAME_SIZE * 2);
            irq_unlock(key);

            if (got == KWS_FRAME_SIZE * 2) {
                /* Convert bytes to int16_t array (little-endian) */
                for (int i = 0; i < KWS_FRAME_SIZE; i++) {
                    frame[i] = (int16_t)(byte_buf[i*2] | (byte_buf[i*2+1] << 8));
                }

                /* Process frame through KWS */
                if (kws_process_frame(frame, KWS_FRAME_SIZE)) {
                    /* Voice detected - trigger rail probe */
                    LOG_INF("KWS trigger -> probe_read_rail()");
                    probe_read_rail();
                }
                
                /* Yield to prevent starving USB CDC-ACM RX */
                k_yield();
            }
        } else {
            /* No full frame available, sleep a bit */
            k_sleep(K_MSEC(5));
        }
    }
}

/* ─── KWS Thread Definition ─── */
#define KWS_THREAD_STACK_SIZE  8192
/* Lower priority than main (which runs at K_PRIO_COOP(7) implicit in main loop) */
#define KWS_THREAD_PRIORITY    K_PRIO_PREEMPT(14)  /* Lowest preemptive priority */

K_THREAD_DEFINE(kws_thread, KWS_THREAD_STACK_SIZE, kws_thread_fn, NULL, NULL, NULL,
                KWS_THREAD_PRIORITY, 0, 0);

/* ─── KWS Processing ─── */
/* Returns true if "yes" keyword detected */
extern "C" bool kws_process_frame(const int16_t *pcm, size_t n) {
    if (!pcm || n != KWS_FRAME_SIZE) {
        return false;
    }

    if (!kws_state.tflm_initialized || kws_state.init_failed) {
        return false;
    }

    if (!kws_state.interpreter || !kws_state.input_tensor || !kws_state.output_tensor) {
        return false;
    }

    kws_state.frames_processed++;

    /* Check cooldown */
    int64_t now = k_uptime_get();
    if (now - kws_state.last_trigger_time < KWS_COOLDOWN_MS) {
        return false;
    }

    /* Add samples to window buffer (30ms window) */
    for (size_t i = 0; i < n; i++) {
        kws_state.audio_window[kws_state.audio_window_pos++] = pcm[i];
        if (kws_state.audio_window_pos >= KWS_WINDOW_SIZE) {
            kws_state.audio_window_pos = 0;
            kws_state.audio_window_filled = 1;
        }
    }

    /* Need a full 30ms window to compute mel spectrogram */
    if (!kws_state.audio_window_filled) {
        return false;
    }

    /* Reconstruct contiguous window (handle wrap) */
    int16_t contiguous_window[KWS_WINDOW_SIZE];
    if (kws_state.audio_window_pos == 0) {
        memcpy(contiguous_window, kws_state.audio_window, sizeof(contiguous_window));
    } else {
        int first_part = KWS_WINDOW_SIZE - kws_state.audio_window_pos;
        memcpy(contiguous_window, kws_state.audio_window + kws_state.audio_window_pos, first_part * sizeof(int16_t));
        memcpy(contiguous_window + first_part, kws_state.audio_window, kws_state.audio_window_pos * sizeof(int16_t));
    }

    /* Compute log-mel spectrogram (40 bins) */
    float mel_features[KWS_NUM_MEL_BINS];
    compute_log_mel(contiguous_window, mel_features);

    /* Stride: compute mel every 20ms (every 2nd 10ms frame) */
    if (kws_state.frames_processed % 2 != 0) {
        return false;
    }

    /* Quantize to int8 using tensor quantization params and push to rolling buffer */
    int8_t quantized_mel[KWS_NUM_MEL_BINS];
    quantize_mel_to_int8(mel_features, quantized_mel);
    memcpy(kws_state.spec_ring[kws_state.spec_write_idx], quantized_mel, KWS_NUM_MEL_BINS);

    kws_state.spec_write_idx = (kws_state.spec_write_idx + 1) % KWS_SPEC_FRAMES;
    if (kws_state.spec_filled_frames < KWS_SPEC_FRAMES) {
        kws_state.spec_filled_frames++;
    }

    kws_state.mel_frames_computed++;

    /* Run inference every 10th frame (100ms / 10 Hz) */
    if (kws_state.frames_processed % 10 != 0) {
        return false;
    }

    /* Need full 49-frame spectrogram history */
    if (kws_state.spec_filled_frames < KWS_SPEC_FRAMES) {
        return false;
    }

    /* Copy 49 frames in chronological order (oldest first) into input tensor */
    int8_t *input_data = kws_state.input_tensor->data.int8;
    for (int i = 0; i < KWS_SPEC_FRAMES; i++) {
        int src_idx = (kws_state.spec_write_idx + i) % KWS_SPEC_FRAMES;
        memcpy(input_data + i * KWS_NUM_MEL_BINS, kws_state.spec_ring[src_idx], KWS_NUM_MEL_BINS);
    }

    /* Run inference */
    TfLiteStatus status = kws_state.interpreter->Invoke();
    if (status != kTfLiteOk) {
        LOG_WRN("Invoke failed");
        return false;
    }

    /* Read output: [silence, unknown, yes, no] */
    int8_t *output_data = kws_state.output_tensor->data.int8;
    int8_t silence_score = output_data[KWS_CLASS_SILENCE];
    int8_t unknown_score = output_data[KWS_CLASS_UNKNOWN];
    int8_t yes_score = output_data[KWS_CLASS_YES];
    int8_t no_score = output_data[KWS_CLASS_NO];

    /* Trigger if "yes" score > 60 AND is highest of all 4 classes */
    if (yes_score > 60 &&
        yes_score > silence_score &&
        yes_score > unknown_score &&
        yes_score > no_score) {
        kws_state.last_trigger_time = now;
        kws_state.triggers++;
        LOG_INF("KWS TRIGGER: frame=%u, yes=%d, silence=%d, unknown=%d, no=%d, triggers=%u",
                kws_state.frames_processed, yes_score, silence_score, unknown_score, no_score, kws_state.triggers);
        return true;
    }

    return false;
}