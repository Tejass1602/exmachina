/* ─── ExMachina Smart Bench Probe Firmware ─── */
/* Target: Raspberry Pi Pico 2 W (RP2350A, Cortex-M33) */
/* Implements: I2C scan, Rail probe, USB CDC + HMAC intent signing, KWS */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/usb/usb_device.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>

#include "../../shared/exm_packet.h"
#include "kws.h"

/* ─── Logging ─── */
LOG_MODULE_REGISTER(exm_probe, LOG_LEVEL_INF);

/* ─── Pin Definitions ─── */
#define I2C0_NODE           DT_NODELABEL(i2c0)
#define ADC_NODE            DT_NODELABEL(adc)
#define STATUS_LED_PIN      23  /* WL_GPIO0 */
#define ADC0_CHANNEL        0   /* GP26 */
#define ADC1_CHANNEL        1   /* GP27 */

/* ─── USB CDC ─── */
#define CDC_ACM_CLASS       0x02
#define USB_BUF_SIZE        512

/* ─── Audio Ring Buffer (>= 100ms = 1600 samples = 3200 bytes) ─── */
#define AUDIO_RING_SIZE     3200   /* 100ms @ 16kHz 16-bit mono = 1600 samples = 3200 bytes */
static uint8_t audio_ring_buf[AUDIO_RING_SIZE];
static struct ring_buf audio_rb;

/* ─── Global State ─── */
static const struct device *i2c0_dev;
static const struct device *adc_dev;
static const struct device *uart_dev;
static struct gpio_dt_spec status_led = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led0), gpios, {0});
static struct k_work_q probe_work_q;
static uint32_t seq_num = 0;
static uint32_t last_heartbeat = 0;
static uint8_t hmac_key[32];  /* EXM_DEV_HMAC_KEY - OTP in production */

/* ─── HMAC-SHA256 (simplified for firmware - use mbedTLS in production) ─── */
static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i*4] << 24) | ((uint32_t)block[i*4+1] << 16) |
               ((uint32_t)block[i*4+2] << 8) | (uint32_t)block[i*4+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=state[0], b=state[1], c=state[2], d=state[3];
    uint32_t e=state[4], f=state[5], g=state[6], h=state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
    state[4]+=e; state[5]+=f; state[6]+=g; state[7]+=h;
}

static void sha256_oneshot(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t state[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    uint8_t buf[64];
    size_t pos = 0;
    while (pos + 64 <= len) {
        sha256_transform(state, data + pos);
        pos += 64;
    }
    size_t rem = len - pos;
    memset(buf, 0, sizeof(buf));
    memcpy(buf, data + pos, rem);
    buf[rem] = 0x80;
    if (rem >= 56) {
        sha256_transform(state, buf);
        memset(buf, 0, sizeof(buf));
    }
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) buf[56 + i] = (uint8_t)(bits >> (56 - i * 8));
    sha256_transform(state, buf);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(state[i] >> 24);
        out[i*4+1] = (uint8_t)(state[i] >> 16);
        out[i*4+2] = (uint8_t)(state[i] >> 8);
        out[i*4+3] = (uint8_t)(state[i]);
    }
}

static void hmac_sha256_fw(const uint8_t *key, size_t key_len,
                           const uint8_t *data, size_t data_len,
                           uint8_t *output) {
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key_len > 64) {
        sha256_oneshot(key, key_len, k_pad);
    } else {
        memcpy(k_pad, key, key_len);
    }
    uint8_t inner_buf[64 + 64];
    for (int i = 0; i < 64; i++) inner_buf[i] = k_pad[i] ^ 0x36;
    memcpy(inner_buf + 64, data, data_len);
    uint8_t inner_hash[32];
    sha256_oneshot(inner_buf, 64 + data_len, inner_hash);

    uint8_t outer_buf[64 + 32];
    for (int i = 0; i < 64; i++) outer_buf[i] = k_pad[i] ^ 0x5c;
    memcpy(outer_buf + 64, inner_hash, 32);
    sha256_oneshot(outer_buf, 96, output);
}

/* ─── CRC-16 ─── */
static uint16_t exm_fw_crc16(const uint8_t *data, size_t len) {
    return exm_crc16(data, len);
}

/* ─── Packet Send ─── */
static int send_packet(uint8_t type, uint8_t flags, const void *payload, size_t payload_len) {
    if (payload_len > 512) return -EINVAL;

    ExmHeader hdr = {
        .magic = 0x4558,
        .type = type,
        .flags = flags,
        .payload_len = (uint16_t)payload_len,
        .crc16 = 0
    };

    uint8_t crc_buf[6 + 512];
    memcpy(crc_buf, &hdr, 6);
    memcpy(crc_buf + 6, payload, payload_len);
    hdr.crc16 = exm_fw_crc16(crc_buf, 6 + payload_len);

    uint8_t packet[8 + 512];
    memcpy(packet, &hdr, 8);
    memcpy(packet + 8, payload, payload_len);

    for (size_t i = 0; i < 8 + payload_len; i++) { uart_poll_out(uart_dev, packet[i]); }
    return (int)(8 + payload_len);
}

/* ─── Probe: I2C Scan ─── */
static void probe_scan_i2c(void) {
    ExmProbeIntent intent = {0};
    intent.intent_id = INTENT_SCAN_BUS;
    intent.confidence = 255;
    intent.seq_num = ++seq_num;

    uint8_t found_addrs[8] = {0};
    uint8_t count = 0;

    LOG_INF("Scanning I2C bus 0x08..0x77");
    for (uint8_t addr = 0x08; addr <= 0x77 && count < 8; addr++) {
        uint8_t dummy;
        int ret = i2c_read(i2c0_dev, &dummy, 1, addr);
        if (ret == 0) {
            found_addrs[count++] = addr;
            LOG_INF("Found device at 0x%02X", addr);
        }
    }

    intent.i2c_count = count;
    memcpy(intent.i2c_addrs, found_addrs, count);

    /* Try common WHO_AM_I registers for first device */
    if (count > 0) {
        uint8_t who_am_i = 0;
        for (int i = 0; i < 3; i++) {
            static const uint8_t who_regs[3] = {0x0F, 0x75, 0xD0};
            uint8_t reg = who_regs[i];
            int ret = i2c_write_read(i2c0_dev, found_addrs[0], &reg, 1, &who_am_i, 1);
            if (ret == 0) {
                intent.who_am_i = who_am_i;
                LOG_INF("Device 0x%02X WHO_AM_I = 0x%02X", found_addrs[0], who_am_i);
                break;
            }
        }
    }

    /* Compute HMAC over first 20 bytes */
    hmac_sha256_fw(hmac_key, 32, (uint8_t *)&intent, 20, intent.hmac_sha256);

    send_packet(PKT_PROBE_INTENT, FLAG_HMAC_SIGNED, &intent, sizeof(intent));
}

/* ─── Probe: Rail Voltage ─── */
static void probe_read_rail(void) {
    ExmProbeIntent intent = {0};
    intent.intent_id = INTENT_CHECK_RAIL;
    intent.confidence = 200;
    intent.seq_num = ++seq_num;

    /* ADC setup for GP26 (ADC0) */
    struct adc_channel_cfg cfg = {
        .gain = ADC_GAIN_1,
        .reference = ADC_REF_INTERNAL,
        .acquisition_time = ADC_ACQ_TIME_DEFAULT,
        .channel_id = ADC0_CHANNEL,
        .differential = 0
    };
    adc_channel_setup(adc_dev, &cfg);

    /* Sample 256 times */
    int16_t samples[256];
    struct adc_sequence seq = {
        .channels = BIT(ADC0_CHANNEL),
        .buffer = samples,
        .buffer_size = sizeof(samples),
        .resolution = 12,
        .oversampling = 0,
        .calibrate = true
    };

    int sum = 0;
    int min_val = 4095, max_val = 0;

    for (int i = 0; i < 256; i++) {
        adc_read(adc_dev, &seq);
        int val = samples[0];
        sum += val;
        if (val < min_val) min_val = val;
        if (val > max_val) max_val = val;
        k_usleep(8);  /* ~2ms total */
    }

    /* Convert to mV: 12-bit ADC, 3.3V ref, 10:1 divider = *11 */
    int mean = sum / 256;
    intent.rail_mv = (uint16_t)((mean * 3300 * 11) / 4096);
    intent.ripple_mv = (uint16_t)(((max_val - min_val) * 3300 * 11) / 4096);

    LOG_INF("Rail: %dmV, Ripple: %dmV", intent.rail_mv, intent.ripple_mv);

    hmac_sha256_fw(hmac_key, 32, (uint8_t *)&intent, 20, intent.hmac_sha256);
    send_packet(PKT_PROBE_INTENT, FLAG_HMAC_SIGNED, &intent, sizeof(intent));
}

/* ─── Probe: Pulse Stimulus (stub) ─── */
static void probe_pulse_stim(uint8_t param0, uint16_t param1) {
    LOG_INF("Pulse stim: param0=%u, param1=%u", param0, param1);
    /* TODO: Implement GPIO pulse on GP22 or similar */
}

/* ─── KWS Thread ─── */
#define KWS_THREAD_STACK_SIZE  4096
#define KWS_THREAD_PRIORITY    K_PRIO_COOP(6)

static void kws_thread_fn(void *arg1, void *arg2, void *arg3) {
    ARG_UNUSED(arg1);
    ARG_UNUSED(arg2);
    ARG_UNUSED(arg3);

    LOG_INF("KWS thread started");

    int16_t frame[160];
    uint8_t byte_buf[320];

    while (1) {
        /* Wait for a full frame (320 bytes = 160 int16 samples) */
        unsigned int key = irq_lock();
        size_t avail = ring_buf_size_get(&audio_rb);
        irq_unlock(key);

        if (avail >= 320) {
            key = irq_lock();
            size_t got = ring_buf_get(&audio_rb, byte_buf, 320);
            irq_unlock(key);

            if (got == 320) {
                /* Convert bytes to int16_t array (little-endian) */
                for (int i = 0; i < 160; i++) {
                    frame[i] = (int16_t)(byte_buf[i*2] | (byte_buf[i*2+1] << 8));
                }

                /* Process frame through KWS */
                if (kws_process_frame(frame, 160)) {
                    /* Voice detected - trigger rail probe */
                    LOG_INF("KWS trigger -> probe_read_rail()");
                    probe_read_rail();
                }
            }
        } else {
            /* No full frame available, sleep a bit */
            k_sleep(K_MSEC(5));
        }
    }
}

K_THREAD_DEFINE(kws_thread, KWS_THREAD_STACK_SIZE, kws_thread_fn, NULL, NULL, NULL,
                KWS_THREAD_PRIORITY, 0, 0);

/* ─── USB CDC RX Handler ─── */
static void cdc_acm_rx_cb(const struct device *dev, void *user_data) {
    static uint8_t rx_buf[8 + 512];
    static size_t rx_pos = 0;
    static ExmHeader hdr;
    static bool header_done = false;
    static size_t payload_needed = 0;

    while (uart_poll_in(dev, &rx_buf[rx_pos]) == 0) {
        if (!header_done) {
            if (rx_pos < sizeof(ExmHeader)) {
                rx_pos++;
                if (rx_pos == sizeof(ExmHeader)) {
                    memcpy(&hdr, rx_buf, sizeof(ExmHeader));
                    if (hdr.magic != 0x4558 || hdr.payload_len > 512) {
                        rx_pos = 0;
                        continue;
                    }
                    header_done = true;
                    payload_needed = hdr.payload_len;
                    rx_pos = 0;
                }
            }
        } else {
            if (rx_pos < payload_needed) {
                rx_pos++;
                if (rx_pos == payload_needed) {
                    /* Verify CRC */
                    uint8_t crc_buf[6 + 512];
                    memcpy(crc_buf, &hdr, 6);
                    memcpy(crc_buf + 6, rx_buf, payload_needed);
                    if (exm_fw_crc16(crc_buf, 6 + payload_needed) == hdr.crc16) {
                        /* Handle packet */
                        if (hdr.type == PKT_PROBE_CMD && payload_needed == sizeof(ExmProbeCmd)) {
                            ExmProbeCmd *cmd = (ExmProbeCmd *)rx_buf;
                            switch (cmd->probe_op) {
                                case PROBE_OP_SCAN_I2C:
                                    probe_scan_i2c();
                                    break;
                                case PROBE_OP_READ_RAIL:
                                    probe_read_rail();
                                    break;
                                case PROBE_OP_PULSE_STIM:
                                    probe_pulse_stim(cmd->param0, cmd->param1);
                                    break;
                            }
                        }
                        else if (hdr.type == PKT_AUDIO_FRAME && payload_needed == sizeof(ExmAudioFrame)) {
                            /* Push audio frame to ring buffer */
                            ExmAudioFrame *af = (ExmAudioFrame *)rx_buf;
                            unsigned int key = irq_lock();
                            size_t written = ring_buf_put(&audio_rb, (uint8_t *)af->pcm, sizeof(af->pcm));
                            irq_unlock(key);
                            if (written != sizeof(af->pcm)) {
                                LOG_WRN("Audio ring buffer overflow: wrote %zu/%zu", written, sizeof(af->pcm));
                            }
                        }
                    }
                    header_done = false;
                    rx_pos = 0;
                }
            }
        }
    }
}

/* ─── Heartbeat Timer ─── */
static struct k_timer hb_timer;
static void heartbeat_timer(struct k_timer *timer) {
    (void)timer;
    ExmHeartbeat hb = {
        .uptime_ms = k_uptime_get_32(),
        .status_flags = 0x01
    };
    send_packet(PKT_HEARTBEAT, 0, &hb, sizeof(hb));

    /* Watchdog: if no host heartbeat for >2s, blink rapidly */
    if (k_uptime_get_32() - last_heartbeat > 2000) {
        if (status_led.port) { gpio_pin_toggle_dt(&status_led); }
    }
}

/* ─── Workqueue Stack ─── */
K_THREAD_STACK_DEFINE(probe_work_q_stack, 4096);

/* ─── Main ─── */
int main(void) {
    LOG_INF("ExMachina Smart Bench Probe starting...");

    memset(hmac_key, 0x42, sizeof(hmac_key));

    /* Initialize audio ring buffer */
    ring_buf_init(&audio_rb, AUDIO_RING_SIZE, audio_ring_buf);

    /* Initialize KWS */
    kws_init();

    /* Initialize timer */
    k_timer_init(&hb_timer, heartbeat_timer, NULL);

    /* Initialize devices */
    i2c0_dev = DEVICE_DT_GET(I2C0_NODE);
    adc_dev = DEVICE_DT_GET(ADC_NODE);
    uart_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

    if (!device_is_ready(i2c0_dev) || !device_is_ready(adc_dev) || !device_is_ready(uart_dev)) {
        LOG_ERR("Devices not ready");
        return -ENODEV;
    }

    /* Status LED */
    if (status_led.port && gpio_is_ready_dt(&status_led)) { gpio_pin_configure_dt(&status_led, GPIO_OUTPUT_ACTIVE); }

    /* USB CDC-ACM */
    int ret = usb_enable(NULL);
    if (ret != 0) {
        LOG_ERR("USB enable failed: %d", ret);
        return ret;
    }

    /* Set RX callback */
    uart_irq_callback_user_data_set(uart_dev, cdc_acm_rx_cb, NULL);
    uart_irq_rx_enable(uart_dev);

    /* Initialize workqueue */
    k_work_queue_start(&probe_work_q, probe_work_q_stack,
                       K_THREAD_STACK_SIZEOF(probe_work_q_stack),
                       K_PRIO_COOP(7), NULL);
    k_thread_name_set(k_work_queue_thread_get(&probe_work_q), "probe_wq");

    /* Start heartbeat timer (500ms) */
    k_timer_start(&hb_timer, K_MSEC(500), K_MSEC(500));

    LOG_INF("Probe ready on USB CDC (KWS active)");

    /* Demo NPN driver (GP14) & Hardware Trigger Button (GP15) */
    const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
    if (device_is_ready(gpio0)) {
        gpio_pin_configure(gpio0, 14, GPIO_OUTPUT_INACTIVE);
        gpio_pin_configure(gpio0, 15, GPIO_INPUT | GPIO_PULL_UP);
    }

    /* Main loop */
    uint32_t tick = 0;
    while (1) {
        k_sleep(K_MSEC(100));
        tick++;

        /* Toggle GP14 every 500ms to drive the NPN + LED1 demo load */
        if (device_is_ready(gpio0) && (tick % 5 == 0)) {
            gpio_pin_toggle(gpio0, 14);
        }

        /* Press GP15 button (active-low) to sample GP26 rail & send PKT_PROBE_INTENT */
        if (device_is_ready(gpio0) && gpio_pin_get(gpio0, 15) == 0) {
            probe_read_rail();
            k_sleep(K_MSEC(300)); /* debounce */
        }

        /* Blink status LED */
        if (status_led.port) { gpio_pin_toggle_dt(&status_led); }
    }
    return 0;
}