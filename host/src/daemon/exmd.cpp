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

#include "../shared/exm_packet.h"
#include "daemon/hmac_sha256.h"
#include "daemon/sandbox.h"

/* ─── Configuration ─── */
struct ExmdConfig {
    const char* serial_port = "/dev/ttyACM0";
    int baud_rate = 921600;
    const char* llm_url = "http://127.0.0.1:8080/completion";
    bool mock_serial = false;
    bool enable_mic = false;
    const char* hmac_key = nullptr;
    size_t hmac_key_len = 0;
};

/* ─── Configuration Constants ─── */
static constexpr int EPLL_WAIT_TIMEOUT_MS = 100;    // epoll timeout (ms)
static constexpr int HTTP_CONNECT_TIMEOUT_MS = 5000; // connect timeout
static constexpr int HTTP_SEND_TIMEOUT_MS = 10000;  // send timeout
static constexpr int HTTP_RECV_TIMEOUT_MS = 30000;  // recv timeout (LLM can be slow)

/* ─── Global State ─── */
static ExmdConfig g_config;
static std::atomic<bool> g_running{true};
static int g_serial_fd = -1;
static int g_epoll_fd = -1;
static int g_timer_fd = -1;
static int g_mic_fd = -1;          /* arecord pipe fd */
static uint32_t g_last_valid_seq = 0;
static uint8_t g_hmac_key[32];
static bool g_hmac_key_set = false;

/* ─── RX Buffer for robust packet framing ─── */
static std::vector<uint8_t> g_rx_buffer;  // persistent RX buffer for serial
static const uint16_t EXM_MAGIC = 0x4558; // "XE" magic bytes

/* ─── Audio Streaming Constants ─── */
#define AUDIO_FRAME_BYTES 320      /* 160 samples * 2 bytes = 320 bytes (10ms @ 16kHz 16-bit mono) */

/* ─── Signal Handler ─── */
static void signal_handler(int /*sig*/) {
    g_running = false;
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

/* ─── HTTP Client with Timeouts ─── */
static bool send_to_llm(const char* prompt, std::string& response) {
    // Parse URL
    std::string url = g_config.llm_url;
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string path = "/completion";
    
    // Simple HTTP POST with timeouts
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return false;
    
    // Set non-blocking for connect timeout
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    
    // Connect with timeout
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        if (errno != EINPROGRESS) {
            close(sock);
            return false;
        }
        
        // Wait for connect to complete
        struct pollfd pfd = {sock, POLLOUT, 0};
        if (poll(&pfd, 1, HTTP_CONNECT_TIMEOUT_MS) <= 0) {
            close(sock);
            return false;
        }
        
        // Check connect result
        int error = 0;
        socklen_t len = sizeof(error);
        getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &len);
        if (error != 0) {
            close(sock);
            return false;
        }
    }
    
    // Restore blocking mode for send/recv
    fcntl(sock, F_SETFL, flags);
    
    // Set send/recv timeouts
    struct timeval send_timeout = {HTTP_SEND_TIMEOUT_MS / 1000, (HTTP_SEND_TIMEOUT_MS % 1000) * 1000};
    struct timeval recv_timeout = {HTTP_RECV_TIMEOUT_MS / 1000, (HTTP_RECV_TIMEOUT_MS % 1000) * 1000};
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));
    
    // JSON request with strict stop sequences and low token limit
    std::string json = "{\"prompt\":\"" + std::string(prompt) + "\",\"n_predict\":64,\"temperature\":0.1,\"stop\":[\"###\",\"\\n\\n\",\"###system\",\"###user\",\"###assistant\"],\"_grammar\":\"unified_diff\"}";
    char request[4096];
    snprintf(request, sizeof(request),
        "POST %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        path.c_str(), host.c_str(), port, json.size(), json.c_str());
    
    send(sock, request, strlen(request), 0);
    
    // Read response (with timeout)
    char buffer[8192];
    ssize_t n = recv(sock, buffer, sizeof(buffer) - 1, 0);
    close(sock);
    
    if (n <= 0) return false;
    buffer[n] = '\0';
    
    // Extract JSON body (skip headers)
    char* body = strstr(buffer, "\r\n\r\n");
    if (body) body += 4;
    else body = buffer;
    
    response = body;
    return true;
}

/* ─── Main Loop ─── */
static void run_daemon() {
    printf("ExMachina Host Daemon (exmd) starting...\n");
    printf("  Serial: %s @ %d baud\n", g_config.serial_port, g_config.baud_rate);
    printf("  LLM: %s\n", g_config.llm_url);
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
            
            // arecord -q -f S16_LE -r 16000 -c 1 -t raw
            execlp("arecord", "arecord", "-q", "-f", "S16_LE", "-r", "16000", "-c", "1", "-t", "raw", nullptr);
            perror("execlp arecord");
            _exit(1);
        }
        
        // Parent: close write end, keep read end non-blocking
        close(pipefd[1]);
        g_mic_fd = pipefd[0];
        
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
    
    // Audio buffering for mic
    static uint8_t mic_buffer[AUDIO_FRAME_BYTES];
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
                        
                        printf("Received PROBE_INTENT: seq=%u, intent=%u, conf=%u\n",
                               intent->seq_num, intent->intent_id, intent->confidence);
                        fflush(stdout);
                        
                        if (verify_probe_intent(intent)) {
                            printf("  HMAC verified, seq=%u\n", intent->seq_num);
                            fflush(stdout);
                            
                            // Build prompt for LLM with telemetry + RAG context
                            // End with FAULT: so model completes the diagnosis directly
                            std::string prompt = "###system\\nYou are ExMachina, an embedded hardware fault-diagnosis instrument. Given rail voltage and ripple in mV, output 3 terse lines: FAULT, LIKELY CAUSE, NEXT STEP. ###\\n###user\\nintent=CHECK_RAIL rail_mv=" + std::to_string(intent->rail_mv) + " ripple_mv=" + std::to_string(intent->ripple_mv) + " /no_think ###\\n###assistant\\nFAULT:";
                            
                            // TODO: Fuse with RAG context from M3+M4
                            
                            // Timestamp before LLM call
                            auto t_llm_start = std::chrono::steady_clock::now();
                            auto t0 = std::chrono::duration_cast<std::chrono::milliseconds>(
                                t_llm_start.time_since_epoch()).count();
                            printf("  [+0ms] Calling LLM...\n");
                            fflush(stdout);
                            
                            // Send to LLM
                            std::string response;
                            if (send_to_llm(prompt.c_str(), response)) {
                                auto t_llm_end = std::chrono::steady_clock::now();
                                auto t1 = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    t_llm_end.time_since_epoch()).count();
                                printf("  [+%lldms] LLM returned\n", t1 - t0);
                                fflush(stdout);
                                
                                printf("  Telemetry: rail=%u mV, ripple=%u mV\n", intent->rail_mv, intent->ripple_mv);
                                fflush(stdout);
                                auto cp = response.find("\"content\":\"");
                                auto ce = response.find("\",\"", cp + 11);
                                std::string txt = (cp != std::string::npos && ce != std::string::npos ? 
                                    response.substr(cp + 11, ce - cp - 11) : response);
                                // Clean up: remove stop sequence artifacts
                                auto tk = txt.find("###");
                                if (tk != std::string::npos) txt = txt.substr(0, tk);
                                // Remove any stray "###" or "assistant" artifacts
                                while ((tk = txt.find("###")) != std::string::npos) txt.erase(tk, 3);
                                while ((tk = txt.find("assistant")) != std::string::npos) txt.erase(tk, 9);
                                // Ensure it starts with FAULT:
                                if (txt.find("FAULT:") != 0) {
                                    txt = "FAULT: " + txt;
                                }
                                // Replace \n with actual newlines
                                for (size_t i = 0; (i = txt.find("\\n", i)) != std::string::npos; i += 1) txt.replace(i, 2, "\n");
                                printf("  [DIAGNOSIS]\n%s\n", txt.c_str());
                                fflush(stdout);
                                // TODO: Parse response, apply via sandbox if unified diff
                            }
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
                ssize_t bytes_read = read(g_mic_fd, mic_buffer + mic_buf_pos, AUDIO_FRAME_BYTES - mic_buf_pos);
                if (bytes_read > 0) {
                    mic_buf_pos += bytes_read;
                    
                    // Send complete frames
                    while (mic_buf_pos >= AUDIO_FRAME_BYTES) {
                        send_audio_frame(g_serial_fd, audio_seq++, (int16_t*)mic_buffer, 160);
                        // Shift remaining data
                        size_t remaining = mic_buf_pos - AUDIO_FRAME_BYTES;
                        if (remaining > 0) {
                            std::memmove(mic_buffer, mic_buffer + AUDIO_FRAME_BYTES, remaining);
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
    
    // Use sigaction instead of signal() - SA_RESTART=0 so epoll_wait is interrupted
    struct sigaction sa = {};
    sa.sa_handler = signal_handler;
    sa.sa_flags = 0;  // NO SA_RESTART - we want EINTR to break epoll_wait
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    
    run_daemon();
    
    if (g_serial_fd >= 0) close_serial(g_serial_fd);
    if (g_epoll_fd >= 0) close(g_epoll_fd);
    if (g_timer_fd >= 0) close(g_timer_fd);
    
    return 0;
}