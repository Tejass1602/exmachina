#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <vector>
#include <string>
#include <chrono>
#include <thread>
#include <atomic>
#include <csignal>
#include <cstdarg>
#include <sys/ioctl.h>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <curl/curl.h>

#include "../shared/exm_packet.h"
#include "daemon/hmac_sha256.h"
#include "daemon/sandbox.h"

/* ─── Configuration ─── */
struct ExmdConfig {
    const char* serial_port = "/dev/ttyACM0";
    int baud_rate = 921600;
    const char* llm_url = "http://127.0.0.1:8080/completion";
    const char* llm_model = "unsloth/Qwen3-4B-GGUF:Q4_K_M";
    bool mock_serial = false;
    bool enable_mic = false;
    const char* hmac_key = nullptr;
    size_t hmac_key_len = 0;
};

/* ─── Configuration Constants ─── */
static constexpr int EPLL_WAIT_TIMEOUT_MS = 100;    // epoll timeout (ms)
static constexpr long HTTP_CONNECT_TIMEOUT_MS = 1000;  // connect timeout (1s)
static constexpr long HTTP_TOTAL_TIMEOUT_MS = 5000;    // total timeout (5s)

/* ─── Global State ─── */
static ExmdConfig g_config;
static std::atomic<bool> g_running{true};
static int g_serial_fd = -1;
static int g_epoll_fd = -1;
static int g_timer_fd = -1;
static int g_mic_fd = -1;          /* arecord pipe fd */
static pid_t g_arecord_pid = -1;   /* arecord child PID for clean shutdown */
static uint32_t g_last_valid_seq = 0;
static uint8_t g_hmac_key[32];
static bool g_hmac_key_set = false;

/* ─── RX Buffer for robust packet framing ─── */
static std::vector<uint8_t> g_rx_buffer;  // persistent RX buffer for serial
static const uint16_t EXM_MAGIC = 0x4558; // "XE" magic bytes

/* ─── Audio Streaming Constants ─── */
#define AUDIO_FRAME_BYTES 320      /* 160 samples * 2 bytes = 320 bytes (10ms @ 16kHz 16-bit mono) */

/* ─── LLM Worker Thread (Latest-Wins Queue) ─── */
struct LlmJob {
    uint32_t seq;
    uint8_t intent_id;
    uint16_t rail_mv;
    uint16_t ripple_mv;
    std::chrono::steady_clock::time_point t_rx_steady;
};

static std::mutex g_job_mutex;
static std::condition_variable g_job_cv;
static std::optional<LlmJob> g_pending_job;
static std::thread g_llm_worker;
static std::atomic<bool> g_worker_running{true};

/* ─── Static System Prompt (identical every request for KV-cache) ─── */
static const char* const SYSTEM_PROMPT =
    "###system\n"
    "You are ExMachina, an embedded hardware fault-diagnosis instrument. "
    "Given rail voltage and ripple in mV, output 3 terse lines: FAULT, LIKELY CAUSE, NEXT STEP. "
    "###\n";

/* ─── libcurl SSE Write Callback State ─── */
struct SseParser {
    std::string buffer;
    bool first_token = true;
    std::chrono::steady_clock::time_point t_start;
    bool stop_seen = false;
    std::string full_response;  // for debugging
};

/* ─── Signal Handler ─── */
static void signal_handler(int /*sig*/) {
    g_running = false;
    g_worker_running = false;
    g_job_cv.notify_all();
}

/* ─── Serial Port ─── */
static int open_serial(const char* port, int baud) {
    int fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    
    struct termios tty;
    if (tcgetattr(fd, &tty) != 0) {
        close(fd);
        return -1;
    }
    
    cfmakeraw(&tty);
    // Explicitly ensure ICANON is off (cfmakeraw does this, but be explicit)
    tty.c_lflag &= ~ICANON;
    cfsetispeed(&tty, baud);
    cfsetospeed(&tty, baud);
    
    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;
    tty.c_cflag |= CREAD | CLOCAL;  // CLOCAL ignores modem status lines (DCD)
    
    tty.c_cc[VMIN] = 0;
    tty.c_cc[VTIME] = 0;
    
    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        close(fd);
        return -1;
    }
    
    // Assert DTR/RTS to ensure device is ready
    int status;
    ioctl(fd, TIOCMGET, &status);
    status |= TIOCM_DTR | TIOCM_RTS;
    ioctl(fd, TIOCMSET, &status);
    
    tcflush(fd, TCIFLUSH);
    return fd;
}

static void close_serial(int fd) {
    if (fd >= 0) close(fd);
}

static ssize_t read_exact(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    size_t total = 0;
    while (total < len) {
        ssize_t n = read(fd, p + total, len - total);
        if (n <= 0) return n;
        total += n;
    }
    return total;
}

static ssize_t write_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, p + total, len - total);
        if (n <= 0) return n;
        total += n;
    }
    return total;
}

/* ─── Packet I/O ─── */
static bool send_packet(int fd, uint8_t type, uint8_t flags, const void* payload, size_t payload_len) {
    if (payload_len > 512) return false;
    
    ExmHeader hdr;
    hdr.magic = 0x4558;
    hdr.type = type;
    hdr.flags = flags;
    hdr.payload_len = (uint16_t)payload_len;
    hdr.crc16 = 0;
    
    uint8_t crc_buf[6 + 512];
    std::memcpy(crc_buf, &hdr, 6);
    std::memcpy(crc_buf + 6, payload, payload_len);
    hdr.crc16 = exm_crc16(crc_buf, 6 + payload_len);
    
    uint8_t packet[8 + 512];
    std::memcpy(packet, &hdr, 8);
    std::memcpy(packet + 8, payload, payload_len);
    
    return write_all(fd, packet, 8 + payload_len) == (ssize_t)(8 + payload_len);
}

/* Try to extract one complete packet from the RX buffer.
 * Returns true if a complete valid packet was extracted and removed from buffer.
 * Returns false if no complete packet available or if buffer needs more data. */
static bool try_extract_packet(ExmHeader* hdr, uint8_t* payload, size_t max_payload) {
    // Need at least header (8 bytes)
    if (g_rx_buffer.size() < sizeof(ExmHeader)) {
        return false;
    }
    
    // Scan for magic bytes (0x4558 = "XE")
    size_t magic_pos = std::string::npos;
    for (size_t i = 0; i + 1 < g_rx_buffer.size(); ++i) {
        uint16_t magic = (uint16_t)g_rx_buffer[i] | ((uint16_t)g_rx_buffer[i + 1] << 8);
        if (magic == EXM_MAGIC) {
            magic_pos = i;
            break;
        }
    }
    
    if (magic_pos == std::string::npos) {
        // No magic found - keep last byte in case it's start of magic
        if (g_rx_buffer.size() > 1) {
            printf("[PARSE] No magic found, buffer size=%zu, resync: keeping last byte\n", g_rx_buffer.size());
            fflush(stdout);
            if (g_rx_buffer.size() > 1) {
                g_rx_buffer.erase(g_rx_buffer.begin(), g_rx_buffer.end() - 1);
            }
        }
        return false;
    }
    
    // Discard any prefix before magic
    if (magic_pos > 0) {
        printf("[PARSE] Resync: skipped %zu bytes before magic\n", magic_pos);
        fflush(stdout);
        g_rx_buffer.erase(g_rx_buffer.begin(), g_rx_buffer.begin() + magic_pos);
    }
    
    // Need at least full header
    if (g_rx_buffer.size() < sizeof(ExmHeader)) {
        return false;
    }
    
    // Parse header
    ExmHeader parsed_hdr;
    std::memcpy(&parsed_hdr, g_rx_buffer.data(), sizeof(ExmHeader));
    
    // Validate header
    if (parsed_hdr.magic != EXM_MAGIC) {
        // Corrupted - drop first byte and retry
        printf("[PARSE] Bad magic 0x%04x, dropping 1 byte\n", parsed_hdr.magic);
        fflush(stdout);
        g_rx_buffer.erase(g_rx_buffer.begin());
        return false;
    }
    if (parsed_hdr.payload_len > max_payload || parsed_hdr.payload_len > 512) {
        // Invalid payload length - drop header and resync
        printf("[PARSE] Invalid payload_len=%u (max=%zu), dropping header\n", 
               parsed_hdr.payload_len, max_payload);
        fflush(stdout);
        g_rx_buffer.erase(g_rx_buffer.begin(), g_rx_buffer.begin() + sizeof(ExmHeader));
        return false;
    }
    
    // Check if we have full payload
    size_t total_len = sizeof(ExmHeader) + parsed_hdr.payload_len;
    if (g_rx_buffer.size() < total_len) {
        return false; // Need more data
    }
    
    // Verify CRC
    uint8_t crc_buf[6 + 512];
    std::memcpy(crc_buf, g_rx_buffer.data(), 6);
    std::memcpy(crc_buf + 6, g_rx_buffer.data() + sizeof(ExmHeader), parsed_hdr.payload_len);
    uint16_t crc = exm_crc16(crc_buf, 6 + parsed_hdr.payload_len);
    if (crc != parsed_hdr.crc16) {
        // CRC mismatch - drop header and resync
        printf("[PARSE] CRC mismatch: got 0x%04x, expected 0x%04x, payload_len=%u\n",
               crc, parsed_hdr.crc16, parsed_hdr.payload_len);
        fflush(stdout);
        g_rx_buffer.erase(g_rx_buffer.begin(), g_rx_buffer.begin() + sizeof(ExmHeader));
        return false;
    }
    
    // Valid packet! Extract it - only log PROBE_INTENT and errors, not heartbeats
    if (parsed_hdr.type == PKT_PROBE_INTENT) {
        printf("[PARSE] OK: type=0x%02x, len=%u, seq=%u\n", 
               parsed_hdr.type, parsed_hdr.payload_len, 
               ((ExmProbeIntent*)(g_rx_buffer.data() + 8))->seq_num);
        fflush(stdout);
    }
    
    std::memcpy(hdr, &parsed_hdr, sizeof(ExmHeader));
    std::memcpy(payload, g_rx_buffer.data() + sizeof(ExmHeader), parsed_hdr.payload_len);
    
    // Remove packet from buffer
    g_rx_buffer.erase(g_rx_buffer.begin(), g_rx_buffer.begin() + total_len);
    return true;
}

/* Drain serial fd completely, then try to extract ALL complete packets.
 * Returns true if at least one complete valid packet was extracted. */
static bool recv_packet(int fd, ExmHeader* hdr, uint8_t* payload, size_t max_payload) {
    bool extracted_any = false;
    
    // Drain serial fd completely - loop until EAGAIN/EWOULDBLOCK
    while (true) {
        uint8_t temp_buf[256];
        ssize_t n = read(fd, temp_buf, sizeof(temp_buf));
        if (n > 0) {
            // Only log RX for non-heartbeat packets (type is at index 2)
            if (n >= 4 && temp_buf[2] != PKT_HEARTBEAT) {
                printf("[RX] got %zd bytes (first 4: %02x %02x %02x %02x)\n",
                       n, temp_buf[0], temp_buf[1], temp_buf[2], temp_buf[3]);
                fflush(stdout);
            }
            g_rx_buffer.insert(g_rx_buffer.end(), temp_buf, temp_buf + n);
        } else if (n == 0) {
            // No more data available right now (VMIN=0, VTIME=0)
            break;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;  // No more data available
        } else {
            perror("read serial");
            return false;
        }
    }
    
    // Try to extract ALL complete packets from buffer (no break!)
    while (try_extract_packet(hdr, payload, max_payload)) {
        extracted_any = true;
        // Continue looping to extract ALL packets from buffer
    }
    
    return extracted_any;
}

/* ─── HMAC Verification ─── */
static bool verify_probe_intent(const ExmProbeIntent* intent) {
    if (!g_hmac_key_set) return false;
    
    // Check sequence number
    if (intent->seq_num <= g_last_valid_seq) {
        return false;
    }
    
    // Verify HMAC over first 20 bytes
    uint8_t expected_hmac[32];
    exm_probe_intent_compute_hmac(g_hmac_key, 32, (const uint8_t*)intent, expected_hmac);
    
    if (exm_ct_memcmp(intent->hmac_sha256, expected_hmac, 32) != 0) {
        return false;
    }
    
    g_last_valid_seq = intent->seq_num;
    return true;
}

/* ─── Audio Frame Send (non-blocking) ─── */
static bool send_audio_frame(int serial_fd, uint32_t seq, const int16_t* pcm, size_t n) {
    if (n != 160) return false;
    
    // Check if serial TX buffer has space (POLLOUT) with 0 timeout
    // If not writable, drop frame cleanly before writing anything
    struct pollfd pfd = {serial_fd, POLLOUT, 0};
    if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLOUT)) {
        return false;  // TX buffer full, drop frame
    }
    
    ExmAudioFrame frame;
    frame.seq = seq;
    std::memcpy(frame.pcm, pcm, 160 * sizeof(int16_t));
    
    // Non-blocking send - if it would block, drop frame
    int flags = fcntl(serial_fd, F_GETFL, 0);
    if (flags < 0) return false;
    fcntl(serial_fd, F_SETFL, flags | O_NONBLOCK);
    
    bool ok = send_packet(serial_fd, PKT_AUDIO_FRAME, 0, &frame, sizeof(frame));
    
    fcntl(serial_fd, F_SETFL, flags);  // restore
    return ok;
}

/* ─── Mock Serial for Testing ─── */
static bool run_mock_tests() {
    printf("Running mock serial tests...\n");
    
    // Test 1: Valid signed PKT_PROBE_INTENT accepted
    {
        ExmProbeIntent intent = {};
        intent.intent_id = INTENT_SCAN_BUS;
        intent.confidence = 200;
        intent.seq_num = 1;
        intent.rail_mv = 3300;
        intent.ripple_mv = 50;
        intent.i2c_count = 0;
        intent.who_am_i = 0;
        
        // Compute HMAC
        exm_probe_intent_compute_hmac(g_hmac_key, 32, (const uint8_t*)&intent, intent.hmac_sha256);
        
        if (!verify_probe_intent(&intent)) {
            printf("  FAIL: Valid intent rejected\n");
            return false;
        }
        printf("  PASS: Valid signed PKT_PROBE_INTENT accepted\n");
    }
    
    // Test 2: Tampered HMAC rejected
    {
        ExmProbeIntent intent = {};
        intent.intent_id = INTENT_CHECK_RAIL;
        intent.confidence = 150;
        intent.seq_num = 2;
        intent.rail_mv = 5000;
        intent.ripple_mv = 100;
        intent.i2c_count = 0;
        intent.who_am_i = 0;
        
        // Compute valid HMAC then tamper
        exm_probe_intent_compute_hmac(g_hmac_key, 32, (const uint8_t*)&intent, intent.hmac_sha256);
        intent.hmac_sha256[0] ^= 0xFF;  // Tamper
        
        if (verify_probe_intent(&intent)) {
            printf("  FAIL: Tampered HMAC accepted\n");
            return false;
        }
        printf("  PASS: Tampered HMAC rejected\n");
    }
    
    // Test 3: Replayed seq_num rejected
    {
        ExmProbeIntent intent = {};
        intent.intent_id = INTENT_BUILD_FIX;
        intent.confidence = 180;
        intent.seq_num = 1;  // Replay seq=1 from test 1
        intent.rail_mv = 3300;
        intent.ripple_mv = 30;
        intent.i2c_count = 0;
        intent.who_am_i = 0;
        
        exm_probe_intent_compute_hmac(g_hmac_key, 32, (const uint8_t*)&intent, intent.hmac_sha256);
        
        if (verify_probe_intent(&intent)) {
            printf("  FAIL: Replayed seq_num accepted\n");
            return false;
        }
        printf("  PASS: Replayed seq_num rejected\n");
    }
    
    // Test 4: Sandbox compile gate passes
    {
        // Create a temporary test file in current directory
        const char* test_file = "exm_sandbox_test.c";
        FILE* fp = fopen(test_file, "w");
        if (fp) {
            fprintf(fp, "#include <stdio.h>\nint main() {\n    return 0;\n}\n");
            fclose(fp);
        }
        
        const char* valid_diff = 
            "--- a/exm_sandbox_test.c\n"
            "+++ b/exm_sandbox_test.c\n"
            "@@ -1,4 +1,5 @@\n"
            " #include <stdio.h>\n"
            " int main() {\n"
            "+    printf(\"Hello\\n\");\n"
            "     return 0;\n"
            " }\n";
        
        SandboxResult result = sandbox_apply_and_compile(valid_diff, strlen(valid_diff));
        if (!result.success) {
            printf("  FAIL: Valid diff compilation failed: %s\n", result.error);
            unlink(test_file);
            return false;
        }
        printf("  PASS: Sandbox compile gate passes\n");
        unlink(test_file);
    }
    
    printf("All mock tests PASSED\n");
    return true;
}

/* ─── SSE Parser (libcurl write callback) ─── */
static size_t sse_write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    SseParser* parser = static_cast<SseParser*>(userdata);
    size_t total = size * nmemb;
    parser->buffer.append(ptr, total);
    parser->full_response.append(ptr, total);
    
    // Process complete SSE events (data: {...}\n\n)
    size_t pos = 0;
    while (true) {
        size_t data_pos = parser->buffer.find("data: ", pos);
        if (data_pos == std::string::npos) break;
        
        size_t event_end = parser->buffer.find("\n\n", data_pos);
        if (event_end == std::string::npos) break; // Incomplete event
        
        std::string event = parser->buffer.substr(data_pos + 6, event_end - data_pos - 6);
        pos = event_end + 2;
        
        // Skip [DONE] marker
        if (event == "[DONE]") {
            parser->stop_seen = true;
            continue;
        }
        
        // Parse JSON for "content" and "stop"
        size_t content_pos = event.find("\"content\":\"");
        if (content_pos != std::string::npos) {
            content_pos += 11; // length of "\"content\":\""
            size_t content_end = event.find("\"", content_pos);
            if (content_end != std::string::npos) {
                std::string token = event.substr(content_pos, content_end - content_pos);
                
                // Unescape common JSON escapes
                size_t esc_pos;
                while ((esc_pos = token.find("\\n")) != std::string::npos) {
                    token.replace(esc_pos, 2, "\n");
                }
                while ((esc_pos = token.find("\\\"")) != std::string::npos) {
                    token.replace(esc_pos, 2, "\"");
                }
                while ((esc_pos = token.find("\\\\")) != std::string::npos) {
                    token.replace(esc_pos, 2, "\\");
                }
                
                if (!token.empty()) {
                    if (parser->first_token) {
                        parser->first_token = false;
                        auto t_now = std::chrono::steady_clock::now();
                        auto ttft_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_now - parser->t_start).count();
                        printf("[+%ldms] TTFT\n", static_cast<long>(ttft_ms));
                        fflush(stdout);
                    }
                    
                    // Print token immediately with fflush
                    printf("%s", token.c_str());
                    fflush(stdout);
                }
            }
        }
        
        // Check for stop: true
        if (event.find("\"stop\":true") != std::string::npos) {
            parser->stop_seen = true;
        }
    }
    
    // Keep unprocessed tail
    if (pos > 0) {
        parser->buffer.erase(0, pos);
    }
    
    return total;
}

/* ─── LLM Worker Thread Function ─── */
static void llm_worker_thread() {
    // Persistent CURL handle for keep-alive
    CURL* curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "[LLM] Failed to initialize curl\n");
        return;
    }
    
    // Keep-alive settings
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, HTTP_CONNECT_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, HTTP_TOTAL_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_URL, g_config.llm_url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_write_callback);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr); // Will set per-request
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: text/event-stream");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    
    while (g_worker_running) {
        LlmJob job;
        {
            std::unique_lock<std::mutex> lock(g_job_mutex);
            g_job_cv.wait(lock, [] { return !g_worker_running || g_pending_job.has_value(); });
            
            if (!g_worker_running) break;
            if (!g_pending_job.has_value()) continue;
            
            job = g_pending_job.value();
            g_pending_job.reset(); // Clear after taking
        }
        
        // Build prompt: static system prompt + dynamic user part (identical prefix for KV cache)
        // End with FAULT: so model completes the diagnosis directly
        char user_prompt[256];
        snprintf(user_prompt, sizeof(user_prompt),
                 "###user\nintent=CHECK_RAIL rail_mv=%u ripple_mv=%u /no_think ###\n###assistant\nFAULT:",
                 job.rail_mv, job.ripple_mv);
        
        std::string full_prompt = SYSTEM_PROMPT;
        full_prompt += user_prompt;
        
        // JSON request with KV-cache, streaming, and strict stop sequences
        std::string json = "{\"prompt\":\"" + full_prompt + 
            "\",\"cache_prompt\":true,\"stream\":true,\"n_predict\":64,\"temperature\":0.1,"
            "\"stop\":[\"###\",\"\\n\\n\",\"###system\",\"###user\",\"###assistant\",\"<|eot_id|>\"]";
        if (g_config.llm_model && strlen(g_config.llm_model) > 0) {
            json += ",\"model\":\"" + std::string(g_config.llm_model) + "\"";
        }
        json += "}";
        
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, json.size());
        
        // Initialize SSE parser
        SseParser parser;
        parser.t_start = job.t_rx_steady;
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &parser);
        
        // Perform request
        CURLcode res = curl_easy_perform(curl);
        
        if (res != CURLE_OK) {
            fprintf(stderr, "[LLM] curl_easy_perform() failed: %s\n", curl_easy_strerror(res));
        }
        
        // Print total time
        auto t_end = std::chrono::steady_clock::now();
        auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - job.t_rx_steady).count();
        printf("\n[+%ldms] Total\n", static_cast<long>(total_ms));
        fflush(stdout);
    }
    
    // Cleanup
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
}

/* ─── Main Loop ─── */
static void run_daemon() {
    printf("ExMachina Host Daemon (exmd) starting...\n");
    printf("  Serial: %s @ %d baud\n", g_config.serial_port, g_config.baud_rate);
    printf("  LLM: %s\n", g_config.llm_url);
    if (g_config.llm_model && strlen(g_config.llm_model) > 0) {
        printf("  Model: %s\n", g_config.llm_model);
    }
    if (g_config.enable_mic) {
        printf("  Mic: enabled (arecord 16kHz 16-bit mono)\n");
    }
    
    // Open serial
    if (g_config.mock_serial) {
        printf("  Mode: Mock serial (running tests)\n");
        if (!run_mock_tests()) {
            printf("Mock tests FAILED\n");
            exit(1);
        }
        printf("Mock tests PASSED\n");
        return;
    }
    
    g_serial_fd = open_serial(g_config.serial_port, g_config.baud_rate);
    if (g_serial_fd < 0) {
        perror("Failed to open serial port");
        exit(1);
    }
    printf("  Serial opened: fd=%d\n", g_serial_fd);
    printf("  Serial ready, entering epoll loop...\n");
    fflush(stdout);
    
    // Start LLM worker thread
    g_llm_worker = std::thread(llm_worker_thread);
    printf("  LLM worker thread started\n");
    fflush(stdout);
    
    // Epoll setup
    g_epoll_fd = epoll_create1(0);
    if (g_epoll_fd < 0) {
        perror("epoll_create1");
        exit(1);
    }
    
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = g_serial_fd;
    if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_serial_fd, &ev) < 0) {
        perror("epoll_ctl serial");
        exit(1);
    }
    
    // Timer for heartbeat (500ms)
    g_timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (g_timer_fd < 0) {
        perror("timerfd_create");
        exit(1);
    }
    
    struct itimerspec its = {};
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = 500 * 1000 * 1000;  // 500ms
    its.it_value = its.it_interval;
    timerfd_settime(g_timer_fd, 0, &its, nullptr);
    
    ev.events = EPOLLIN;
    ev.data.fd = g_timer_fd;
    if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_timer_fd, &ev) < 0) {
        perror("epoll_ctl timer");
        exit(1);
    }
    
    // Start arecord if mic enabled
    if (g_config.enable_mic) {
        // Create pipe for arecord stdout
        int pipefd[2];
        if (pipe(pipefd) < 0) {
            perror("pipe");
            exit(1);
        }
        
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            exit(1);
        }
        
        if (pid == 0) {
            // Child: run arecord
            close(pipefd[0]);  // Close read end
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[1]);
            
            // arecord -q -f S16_LE -r 16000 -c 1 -t raw -F 10000 -B 40000
            // -F 10000: 10ms period size (low latency)
            // -B 40000: 40ms buffer size
            execlp("arecord", "arecord", "-q", "-f", "S16_LE", "-r", "16000", "-c", "1", "-t", "raw", "-F", "10000", "-B", "40000", nullptr);
            perror("execlp arecord");
            _exit(1);
        }
        
        // Parent: close write end, keep read end non-blocking
        close(pipefd[1]);
        g_mic_fd = pipefd[0];
        g_arecord_pid = pid;
        
        int flags = fcntl(g_mic_fd, F_GETFL, 0);
        fcntl(g_mic_fd, F_SETFL, flags | O_NONBLOCK);
        
        struct epoll_event ev;
        ev.events = EPOLLIN;
        ev.data.fd = g_mic_fd;
        if (epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_mic_fd, &ev) < 0) {
            perror("epoll_ctl mic");
            exit(1);
        }
        
        printf("  arecord started: pid=%d, mic_fd=%d\n", pid, g_mic_fd);
    }
    
    printf("Daemon running (Ctrl+C to stop)...\n");
    fflush(stdout);
    
    uint8_t rx_payload[512];
    struct epoll_event events[8];
    
    // Audio buffering for mic (2x size to allow safe shifting)
    static uint8_t mic_buffer[2 * AUDIO_FRAME_BYTES];
    static size_t mic_buf_pos = 0;
    static uint32_t audio_seq = 0;
    
    while (g_running) {
        int n = epoll_wait(g_epoll_fd, events, 8, EPLL_WAIT_TIMEOUT_MS);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }
        
        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            
            if (fd == g_timer_fd) {
                // Send heartbeat
                uint64_t expirations;
                read(g_timer_fd, &expirations, sizeof(expirations));
                
                ExmHeartbeat hb;
                hb.uptime_ms = (uint32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                hb.status_flags = 0x01;
                
                send_packet(g_serial_fd, PKT_HEARTBEAT, 0, &hb, sizeof(hb));
            }
            else if (fd == g_serial_fd) {
                ExmHeader hdr;
                if (recv_packet(g_serial_fd, &hdr, rx_payload, sizeof(rx_payload))) {
                    if (hdr.type == PKT_PROBE_INTENT && hdr.payload_len == sizeof(ExmProbeIntent)) {
                        ExmProbeIntent* intent = (ExmProbeIntent*)rx_payload;
                        
                        printf("Received PROBE_INTENT: seq=%u, rail=%u mV, ripple=%u mV\n",
                               intent->seq_num, intent->rail_mv, intent->ripple_mv);
                        fflush(stdout);
                        
                        if (verify_probe_intent(intent)) {
                            printf("  HMAC verified, seq=%u\n", intent->seq_num);
                            fflush(stdout);
                            
                            // Capture receive timestamp for TTFT measurement
                            auto t_rx = std::chrono::steady_clock::now();
                            
                            // Enqueue job (latest-wins: overwrite any pending unstarted job)
                            {
                                std::lock_guard<std::mutex> lock(g_job_mutex);
                                g_pending_job = LlmJob{
                                    .seq = intent->seq_num,
                                    .intent_id = intent->intent_id,
                                    .rail_mv = intent->rail_mv,
                                    .ripple_mv = intent->ripple_mv,
                                    .t_rx_steady = t_rx
                                };
                            }
                            g_job_cv.notify_one();
                            
                            // Return immediately to epoll - worker handles LLM async
                        } else {
                            printf("  HMAC verification FAILED\n");
                            fflush(stdout);
                        }
                    }
                    else if (hdr.type == PKT_HEARTBEAT) {
                        // Probe heartbeat
                    }
                    else if (hdr.type == PKT_AUDIO_FRAME) {
                        // Audio frame from probe (KWS) - could log or process
                    }
                }
            }
            else if (fd == g_mic_fd) {
                // Read audio data from arecord
                ssize_t bytes_read = read(g_mic_fd, mic_buffer + mic_buf_pos, 2 * AUDIO_FRAME_BYTES - mic_buf_pos);
                if (bytes_read > 0) {
                    mic_buf_pos += bytes_read;
                    
                    // Send complete frames
                    while (mic_buf_pos >= AUDIO_FRAME_BYTES) {
                        send_audio_frame(g_serial_fd, audio_seq++, (int16_t*)mic_buffer, 160);
                        // Shift remaining data
                        size_t remaining = mic_buf_pos - AUDIO_FRAME_BYTES;
                        if (remaining > 0) {
                            // Use byte-by-byte copy to avoid compiler warning about pointer arithmetic
                            for (size_t i = 0; i < remaining; ++i) {
                                mic_buffer[i] = mic_buffer[AUDIO_FRAME_BYTES + i];
                            }
                        }
                        mic_buf_pos = remaining;
                    }
                } else if (bytes_read == 0) {
                    // EOF - arecord died
                    printf("arecord pipe closed (EOF)\n");
                    g_running = false;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read mic_fd");
                    g_running = false;
                }
            }
        }
    }
    
    // Cleanup
    if (g_mic_fd >= 0) {
        close(g_mic_fd);
        g_mic_fd = -1;
    }
    
    // Clean shutdown of arecord child
    if (g_arecord_pid > 0) {
        kill(g_arecord_pid, SIGTERM);
        waitpid(g_arecord_pid, nullptr, 0);
        g_arecord_pid = -1;
    }
    
    // Stop and join worker thread
    g_worker_running = false;
    g_job_cv.notify_all();
    if (g_llm_worker.joinable()) {
        g_llm_worker.join();
    }
    
    printf("Shutting down...\n");
}

int main(int argc, char** argv) {
    // Parse arguments
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            g_config.serial_port = argv[++i];
        }
        else if (strcmp(argv[i], "--llm-url") == 0 && i + 1 < argc) {
            g_config.llm_url = argv[++i];
        }
        else if (strcmp(argv[i], "--mock-serial") == 0) {
            g_config.mock_serial = true;
        }
        else if (strcmp(argv[i], "--mic") == 0) {
            g_config.enable_mic = true;
        }
        else if (strcmp(argv[i], "--llm-model") == 0 && i + 1 < argc) {
            g_config.llm_model = argv[++i];
        }
        else if (strcmp(argv[i], "--hmac-key") == 0 && i + 1 < argc) {
            const char* key = argv[++i];
            size_t len = strlen(key);
            if (len > 32) len = 32;
            std::memcpy(g_hmac_key, key, len);
            std::memset(g_hmac_key + len, 0, 32 - len);
            g_hmac_key_set = true;
        }
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: exmd [options]\n");
            printf("Options:\n");
            printf("  --port <path>       Serial port (default: /dev/ttyACM0)\n");
            printf("  --llm-url <url>     LLM endpoint (default: http://127.0.0.1:8080/completion)\n");
            printf("  --llm-model <name>  LLM model name (default: unsloth/Qwen3-4B-GGUF:Q4_K_M)\n");
            printf("  --mock-serial       Run mock tests instead of connecting to hardware\n");
            printf("  --mic               Enable virtual mic streaming (spawns arecord)\n");
            printf("  --hmac-key <key>    HMAC key (32 bytes hex or raw)\n");
            printf("  --help, -h          Show this help\n");
            return 0;
        }
    }
    
    // Load HMAC key from env if not provided
    if (!g_hmac_key_set) {
        const char* env_key = getenv("EXM_DEV_HMAC_KEY");
        if (env_key) {
            size_t len = strlen(env_key);
            if (len > 32) len = 32;
            std::memcpy(g_hmac_key, env_key, len);
            std::memset(g_hmac_key + len, 0, 32 - len);
            g_hmac_key_set = true;
        } else {
            // Default test key
            std::memset(g_hmac_key, 0x42, 32);
            g_hmac_key_set = true;
        }
    }
    
    // Initialize libcurl
    curl_global_init(CURL_GLOBAL_DEFAULT);
    
    // Use sigaction instead of signal() - SA_RESTART=0 so epoll_wait is interrupted
    struct sigaction sa = {};
    sa.sa_handler = signal_handler;
    sa.sa_flags = 0;  // NO SA_RESTART - we want EINTR to break epoll_wait
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    
    run_daemon();
    
    // Cleanup libcurl
    curl_global_cleanup();
    
    if (g_serial_fd >= 0) close_serial(g_serial_fd);
    if (g_epoll_fd >= 0) close(g_epoll_fd);
    if (g_timer_fd >= 0) close(g_timer_fd);
    
    return 0;
}