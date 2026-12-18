#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <string.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/poll.h>
#include <sys/wait.h>
#include <thread>
#include <optional>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "common.h"
#include "usb.h"
#include "bluetoothHandler.h"
#include "proxyHandler.h"

static int64_t proxyTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

void empty_signal_handler(int signal) {
    // Empty. We don't want to do anything but interrupt the thread.
}

ssize_t AAWProxy::readFully(int fd, unsigned char *buffer, size_t nbyte, const std::atomic<bool>* should_exit) {
    size_t remaining_bytes = nbyte;
    while (remaining_bytes > 0) {
        ssize_t len = read(fd, buffer, remaining_bytes);

        if (len < 0 && errno == EINTR && (!should_exit || !should_exit->load())) {
            continue;
        }
        if (len <= 0) {
            // Error, cannot read more.
            return len;
        }

        buffer += len;
        remaining_bytes -= len;
    }

    return nbyte;
}

ssize_t AAWProxy::writeFully(int fd, const unsigned char *buffer, size_t nbyte, const std::atomic<bool>* should_exit) {
    size_t remaining_bytes = nbyte;
    int usb_enodev_retries = 0;
    while (remaining_bytes > 0) {
        ssize_t len = write(fd, buffer, remaining_bytes);

        if (len < 0) {
            if (errno == EINTR && (!should_exit || !should_exit->load())) {
                continue;
            }
            // In f_accessory.c, acc_write() returns -ENODEV immediately if dev->online
            // momentarily drops to 0 during a USB host SET_CONFIGURATION transition.
            if (fd == m_usb_fd && (errno == ENODEV || errno == EAGAIN) &&
                (!should_exit || !should_exit->load()) && usb_enodev_retries < 15) {
                ++usb_enodev_retries;
                usleep(20000);
                continue;
            }
            return len;
        }
        if (len == 0) {
            return 0;
        }

        usb_enodev_retries = 0;
        buffer += len;
        remaining_bytes -= len;
    }

    return nbyte;
}

ssize_t AAWProxy::readMessage(int fd, unsigned char *buffer, size_t buffer_len, const std::atomic<bool>* should_exit) {
    size_t header_length = 4;
    if (ssize_t len = readFully(fd, buffer, header_length, should_exit); len <= 0) {
        return len;
    }

    size_t message_length = (buffer[2] << 8) + buffer[3];

    constexpr char FRAME_TYPE_FIRST = 1 << 0;
    constexpr char FRAME_TYPE_LAST = 1 << 1;
    constexpr char FRAME_TYPE_MASK = FRAME_TYPE_FIRST | FRAME_TYPE_LAST;
    if ((buffer[1] & FRAME_TYPE_MASK) == FRAME_TYPE_FIRST) { // This means the header is 8 bytes long, we need to read four more bytes.
        message_length += 4;
    }

    if ((header_length + message_length) > buffer_len) {
        // Not enough space in the buffer. This is unexpected.
        errno = EMSGSIZE;
        return -1;
    }

    if (ssize_t len = readFully(fd, buffer + header_length, message_length, should_exit); len <= 0) {
        return len;
    }

    return header_length + message_length;
}

void AAWProxy::forward(ProxyDirection direction, std::atomic<bool>& should_exit) {
    constexpr size_t MAX_TCP_FRAME_BUFFER_LEN = 65544; // 65535 max 16-bit payload + up to 8-byte header
    constexpr size_t USB_BULK_BUFFER_LEN = 16384;
    std::vector<unsigned char> buffer(MAX_TCP_FRAME_BUFFER_LEN);

    bool read_message;
    int read_fd, write_fd;
    std::string read_name, write_name;
    switch (direction) {
        case ProxyDirection::TCP_to_USB:
            read_message = true;

            read_fd = m_tcp_fd;
            read_name = "TCP";

            write_fd = m_usb_fd;
            write_name = "USB";
            break;
        case ProxyDirection::USB_to_TCP:
            read_message = false;

            read_fd = m_usb_fd;
            read_name = "USB";

            write_fd = m_tcp_fd;
            write_name = "TCP";
            break;
    }

    while (!should_exit) {
        // Read
        ssize_t len = read_message
            ? readMessage(read_fd, buffer.data(), buffer.size(), &should_exit)
            : read(read_fd, buffer.data(), USB_BULK_BUFFER_LEN);

        if (len < 0 && errno == EINTR && !should_exit) {
            continue;
        }

        if (len <= 0) {
            // Start logging read/write details if there is an error.
            m_log_communication = true;
        }
        if (m_log_communication) {
            Logger::instance()->info("%d bytes read from %s\n", len, read_name.c_str());
        }

        if (len < 0) {
            Logger::instance()->info("Read from %s failed: %s\n", read_name.c_str(), strerror(errno));
            break;
        }
        else if (len == 0) {
            break;
        }
        else if (should_exit) {
            break;
        }

        if (direction == ProxyDirection::TCP_to_USB) {
            m_lastTcpRxMs.store(proxyTimeMs());
        }

        // Write
        ssize_t wlen = writeFully(write_fd, buffer.data(), len, &should_exit);

        if (wlen <= 0) {
            // Start logging read/write details if there is an error.
            m_log_communication = true;
        }
        if (m_log_communication) {
            Logger::instance()->info("%d bytes written to %s\n", wlen, write_name.c_str());
        }

        if (wlen < 0) {
            Logger::instance()->info("Write to %s failed: %s\n", write_name.c_str(), strerror(errno));
            break;
        }
        else if (should_exit) {
            break;
        }
    }

    stopForwarding(should_exit);

    {
        std::lock_guard<std::mutex> lock(m_exit_mutex);
        if (direction == ProxyDirection::USB_to_TCP) {
            m_usb_tcp_done = true;
        } else {
            m_tcp_usb_done = true;
        }
    }
    m_exit_cv.notify_all();
}

void AAWProxy::stopForwarding(std::atomic<bool>& should_exit) {
    Logger::instance()->info("Interrupting threads to stop forwarding\n");
    {
        std::lock_guard<std::mutex> lock(m_exit_mutex);
        should_exit = true;
    }

    if (m_tcp_fd >= 0) {
        shutdown(m_tcp_fd, SHUT_RDWR);
    }

    m_exit_cv.notify_all();
}

bool AAWProxy::abortIfStale(int64_t staleThresholdMs) {
    const int64_t lastRx = m_lastTcpRxMs.load();
    const int64_t idleMs = (lastRx > 0) ? (proxyTimeMs() - lastRx) : staleThresholdMs;
    if (idleMs < staleThresholdMs) {
        return false;
    }
    Logger::instance()->info("Aborting stale TCP session (%lld ms idle) for incoming Bluetooth reconnect\n",
                             static_cast<long long>(idleMs));
    stopForwarding(m_should_exit);
    return true;
}

constexpr uint16_t default_version_major = 1;
constexpr uint16_t default_version_minor = 7;

bool AAWProxy::openUsbAccessory() {
    Logger::instance()->info("Opening usb accessory\n");

    if ((m_usb_fd = open("/dev/usb_accessory", O_RDWR)) < 0) {
        Logger::instance()->info("error opening /dev/usb_accessory: %s\n", strerror(errno));
        return false;
    }

    return true;
}

bool AAWProxy::shouldDoEarlyVersionExchange() {
    return Config::instance()->getEarlyUsbVersionExchange();
}

bool AAWProxy::performUsbVersionExchange() {
    Logger::instance()->info("Attempting early version exchange with USB\n");

    // Receive version request
    constexpr size_t buffer_len = 16;
    unsigned char buffer[buffer_len];

    ssize_t len = read(m_usb_fd, buffer, buffer_len);
    Logger::instance()->info("%zd bytes read from USB\n", len);
    if (len < 0) {
        Logger::instance()->info("Read from USB failed: %s\n", strerror(errno));
        return false;
    }
    else if (len != 10) {
        Logger::instance()->info("Version exchange with USB failed: expected 10 bytes, got %zd\n", len);
        return false;
    }

    if (!(buffer[0] == 0 && buffer[1] == 3) // First two bytes of header are 0 and 3 (FRAME_TYPE_FIRST | FRAME_TYPE_LAST)
        || !(buffer[2] == 0 && buffer[3] == 6) // Length is 6
        || !(buffer[4] == 0 && buffer[5] == 1) // Control message id is 1 (VERSION_REQUEST)
    ) {
        Logger::instance()->info("Version exchange with USB failed: malformed message\n");
        return false;
    }

    usb_version_major = (buffer[6] << 8) + buffer[7];
    usb_version_minor = (buffer[8] << 8) + buffer[9];
    Logger::instance()->info("USB reported version: %d.%d\n", usb_version_major, usb_version_minor);

    // Send version response
    unsigned char version_response_buffer[12] = {
        0x00, 0x03, // Header - FRAME_TYPE_FIRST | FRAME_TYPE_LAST
        0x00, 0x08, // Payload length
        0x00, 0x02, // Control message id 2 (VERSION_RESPONSE)
        (unsigned char)((default_version_major & 0xff00) >> 8), (unsigned char)(default_version_major & 0xff),    // Major version
        (unsigned char)((default_version_minor & 0xff00) >> 8), (unsigned char)(default_version_minor & 0xff),    // Minor version
        0x00, 0x00  // Version response status (0 = Match, 0xFFFF = Mismatch)
    };
    ssize_t wlen = writeFully(m_usb_fd, version_response_buffer, sizeof(version_response_buffer));
    Logger::instance()->info("%zd bytes written to USB\n", wlen);
    if (wlen < 0) {
        Logger::instance()->info("Write to USB failed: %s\n", strerror(errno));
        return false;
    }

    Logger::instance()->info("Version exchange completed with USB\n");
    return true;
}

bool AAWProxy::performTcpVersionExchange() {
    Logger::instance()->info("Performing version exchange with TCP\n");

    // Send version request
    unsigned char version_request_buffer[10] = {
        0x00, 0x03, // Header - FRAME_TYPE_FIRST | FRAME_TYPE_LAST
        0x00, 0x06, // Payload length
        0x00, 0x01, // Control message id 1 (VERSION_REQUEST)
        (unsigned char)((usb_version_major & 0xff00) >> 8), (unsigned char)(usb_version_major & 0xff),    // Major version
        (unsigned char)((usb_version_minor & 0xff00) >> 8), (unsigned char)(usb_version_minor & 0xff),    // Minor version
    };
    ssize_t wlen = writeFully(m_tcp_fd, version_request_buffer, sizeof(version_request_buffer));
    Logger::instance()->info("%zd bytes written to TCP\n", wlen);
    if (wlen < 0) {
        Logger::instance()->info("Write to TCP failed: %s\n", strerror(errno));
        return false;
    }

    // Receive version response
    constexpr size_t expected_response_len = 12;
    unsigned char buffer[16];

    ssize_t len = readFully(m_tcp_fd, buffer, expected_response_len);
    Logger::instance()->info("%zd bytes read from TCP\n", len);
    if (len < 0) {
        Logger::instance()->info("Read from TCP failed: %s\n", strerror(errno));
        return false;
    }
    else if (len != (ssize_t)expected_response_len) {
        Logger::instance()->info("Version exchange with TCP failed: expected 12 bytes, got %zd\n", len);
        return false;
    }

    if (!(buffer[0] == 0 && buffer[1] == 3) // First two bytes of header are 0 and 3 (FRAME_TYPE_FIRST | FRAME_TYPE_LAST)
        || !(buffer[2] == 0 && buffer[3] == 8) // Length is 8
        || !(buffer[4] == 0 && buffer[5] == 2) // Control message id is 2 (VERSION_RESPONSE)
    ) {
        Logger::instance()->info("Version exchange with TCP failed: malformed message\n");
        return false;
    }

    uint16_t tcp_version_major = (buffer[6] << 8) + buffer[7];
    uint16_t tcp_version_minor = (buffer[8] << 8) + buffer[9];
    Logger::instance()->info("TCP reported version: %d.%d\n", tcp_version_major, tcp_version_minor);

    if (tcp_version_major != default_version_major || tcp_version_minor != default_version_minor) {
        Logger::instance()->info("Version from TCP does not match version earlier reported (%d.%d) to USB!\n", default_version_major, default_version_minor);
    }

    uint16_t tcp_version_response_status = (buffer[10] << 8) + buffer[11];
    switch (tcp_version_response_status) {
        case 0: // Match
            break;
        case 0xFF:  // Mismatch
            Logger::instance()->info("TCP reported version mismatch\n");
            break;
        default:
            Logger::instance()->info("TCP reported unknown version response status\n");
            break;
    }

    Logger::instance()->info("Version exchange completed with TCP\n");
    return true;
}

void AAWProxy::handleClient(int server_sock) {
    bool earlyVersionExchange = shouldDoEarlyVersionExchange();
    if (earlyVersionExchange) {
        if (Config::instance()->getConnectionStrategy() != ConnectionStrategy::USB_FIRST) {
            if (!UsbManager::instance().enableDefaultAndWaitForAccessory(std::chrono::seconds(30))) {
                BluetoothHandler::instance().setTcpListening(false);
                close(server_sock);
                return;
            }
        }

        if (!openUsbAccessory()) {
            BluetoothHandler::instance().setTcpListening(false);
            close(server_sock);
            return;
        }

        if (!performUsbVersionExchange()) {
            close(m_usb_fd);
            m_usb_fd = -1;
            BluetoothHandler::instance().setTcpListening(false);
            close(server_sock);
            return;
        }
    }

    struct sockaddr client_address;
    socklen_t client_addresslen = sizeof(client_address);
    if ((m_tcp_fd = accept(server_sock, &client_address, &client_addresslen)) < 0) {
        BluetoothHandler::instance().setTcpListening(false);
        close(server_sock);
        if (m_usb_fd >= 0) {
            close(m_usb_fd);
            m_usb_fd = -1;
        }
        Logger::instance()->info("accept failed: %s\n", strerror(errno));
        return;
    }

    close(server_sock);
    m_should_exit.store(false);
    m_lastTcpRxMs.store(proxyTimeMs());
    BluetoothHandler::instance().notifyTcpSessionAccepted([this](int64_t thresholdMs) {
        return this->abortIfStale(thresholdMs);
    });

    struct SessionEndGuard {
        ~SessionEndGuard() {
            BluetoothHandler::instance().notifyTcpSessionEnded();
        }
    } sessionEndGuard;

    Logger::instance()->info("Tcp server accepted connection\n");

    // Disable Nagle's algorithm to eliminate touch and audio latency
    int flag = 1;
    if (setsockopt(m_tcp_fd, IPPROTO_TCP, TCP_NODELAY, (char *)&flag, sizeof(flag)) < 0) {
        Logger::instance()->info("setsockopt TCP_NODELAY failed: %s\n", strerror(errno));
    } else {
        Logger::instance()->info("TCP_NODELAY enabled on client socket\n");
    }

    // Set read/write timeouts on the TCP socket before version exchange and forwarding
    struct timeval tv = {
        .tv_sec = 10,
        .tv_usec = 0,
    };

    if (setsockopt(m_tcp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) ||
        setsockopt(m_tcp_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv))) {
        Logger::instance()->info("setsockopt timeout failed: %s\n", strerror(errno));
        if (m_usb_fd >= 0) {
            close(m_usb_fd);
            m_usb_fd = -1;
        }
        close(m_tcp_fd);
        m_tcp_fd = -1;
        return;
    }

    // Phone connected via TCP, we can stop retrying bluetooth connection
    BluetoothHandler::instance().stopConnectWithRetry();

    if (earlyVersionExchange) {
        if (!performTcpVersionExchange()) {
            close(m_usb_fd);
            m_usb_fd = -1;
            close(m_tcp_fd);
            m_tcp_fd = -1;
            return;
        }
        m_lastTcpRxMs.store(proxyTimeMs());
    } else {
        if (Config::instance()->getConnectionStrategy() != ConnectionStrategy::USB_FIRST) {
            if (!UsbManager::instance().enableDefaultAndWaitForAccessory(std::chrono::seconds(30))) {
                close(m_tcp_fd);
                m_tcp_fd = -1;
                return;
            }
        }

        if (!openUsbAccessory()) {
            close(m_tcp_fd);
            m_tcp_fd = -1;
            return;
        }
        m_lastTcpRxMs.store(proxyTimeMs());
    }

    if (m_should_exit.load()) {
        close(m_usb_fd);
        m_usb_fd = -1;
        close(m_tcp_fd);
        m_tcp_fd = -1;
        return;
    }

    // Enable TCP keepalive (~20s dead-peer detection) so dead Wi-Fi peers clear
    // cleanly without false disconnects on brief RF interference bursts.
    int keepAlive = 1;
    int keepIdle = 8;
    int keepIntvl = 3;
    int keepCnt = 4;
    setsockopt(m_tcp_fd, SOL_SOCKET, SO_KEEPALIVE, &keepAlive, sizeof(keepAlive));
    setsockopt(m_tcp_fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepIdle, sizeof(keepIdle));
    setsockopt(m_tcp_fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepIntvl, sizeof(keepIntvl));
    setsockopt(m_tcp_fd, IPPROTO_TCP, TCP_KEEPCNT, &keepCnt, sizeof(keepCnt));
#ifdef TCP_USER_TIMEOUT
    // Bound unacknowledged TCP retransmissions to 20s so a vanished peer releases
    // port 5288 without hair-trigger disconnects during momentary Wi-Fi pauses.
    unsigned int userTimeoutMs = 20000;
    setsockopt(m_tcp_fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &userTimeoutMs, sizeof(userTimeoutMs));
#endif

    // Setup signal handler
    struct sigaction sa;
    sa.sa_handler = empty_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL)) {
        Logger::instance()->info("Adding signal handler failed: %s\n", strerror(errno));
    }

    // Relax receive and send timeouts once handshake completes so brief pauses don't abort AA
    struct timeval fwdRcvTv = {
        .tv_sec = 60,
        .tv_usec = 0,
    };
    struct timeval fwdSndTv = {
        .tv_sec = 25,
        .tv_usec = 0,
    };
    setsockopt(m_tcp_fd, SOL_SOCKET, SO_RCVTIMEO, &fwdRcvTv, sizeof(fwdRcvTv));
    setsockopt(m_tcp_fd, SOL_SOCKET, SO_SNDTIMEO, &fwdSndTv, sizeof(fwdSndTv));

    Logger::instance()->info("Forwarding data between TCP and USB\n");
    StatusLed::instance().setMode(LedMode::StreamingActive);
    {
        std::lock_guard<std::mutex> lock(m_exit_mutex);
        m_usb_tcp_done = false;
        m_tcp_usb_done = false;
    }
    m_usb_tcp_thread = std::thread(&AAWProxy::forward, this, ProxyDirection::USB_to_TCP, std::ref(m_should_exit));
    m_tcp_usb_thread = std::thread(&AAWProxy::forward, this, ProxyDirection::TCP_to_USB, std::ref(m_should_exit));

    {
        std::unique_lock<std::mutex> lock(m_exit_mutex);
        // Sleep with 0% CPU until either forwarding thread requests exit
        m_exit_cv.wait(lock, [&]() {
            return m_should_exit.load() || (m_usb_tcp_done && m_tcp_usb_done);
        });

        // Once exit is requested, pulse SIGUSR1 every 25ms under m_exit_mutex
        // to wake any thread still blocked in read(/dev/usb_accessory).
        while (!m_usb_tcp_done || !m_tcp_usb_done) {
            if (m_usb_tcp_thread && !m_usb_tcp_done) {
                pthread_kill(m_usb_tcp_thread->native_handle(), SIGUSR1);
            }
            if (m_tcp_usb_thread && !m_tcp_usb_done) {
                pthread_kill(m_tcp_usb_thread->native_handle(), SIGUSR1);
            }
            m_exit_cv.wait_for(lock, std::chrono::milliseconds(25), [&]() {
                return m_usb_tcp_done && m_tcp_usb_done;
            });
        }
    }

    m_usb_tcp_thread->join();
    m_usb_tcp_thread = std::nullopt;

    m_tcp_usb_thread->join();
    m_tcp_usb_thread = std::nullopt;

    signal(SIGUSR1, SIG_DFL);

    close(m_usb_fd);
    m_usb_fd = -1;

    close(m_tcp_fd);
    m_tcp_fd = -1;

    usb_version_major = 0;
    usb_version_minor = 0;

    StatusLed::instance().setMode(LedMode::SearchingPhone);
    Logger::instance()->info("Forwarding stopped\n");
}

std::optional<std::thread> AAWProxy::startServer(int32_t port) {
    Logger::instance()->info("Starting tcp server\n");
    int server_sock;
    if ((server_sock = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        Logger::instance()->info("creating socket failed: %s\n", strerror(errno));
        return std::nullopt;
    }

    int opt = 1;
    if (setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &opt, sizeof(opt))) {
        Logger::instance()->info("setsockopt failed: %s\n", strerror(errno));
        close(server_sock);
        return std::nullopt;
    }

    struct sockaddr_in address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(port);

    if (bind(server_sock, (struct sockaddr*)&address, sizeof(address)) < 0) {
        Logger::instance()->info("bind failed: %s\n", strerror(errno));
        close(server_sock);
        return std::nullopt;
    }

    if (listen(server_sock, 3) < 0) {
        Logger::instance()->info("listen failed: %s\n", strerror(errno));
        close(server_sock);
        return std::nullopt;
    }

    Logger::instance()->info("Tcp server listening on %d\n", port);
    BluetoothHandler::instance().setTcpListening(true);

    return std::thread(&AAWProxy::handleClient, this, server_sock);
}
