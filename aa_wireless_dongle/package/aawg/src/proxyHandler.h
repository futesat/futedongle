#pragma once

#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

class AAWProxy {
public:
    std::optional<std::thread> startServer(int32_t port);

private:
    enum class ProxyDirection {
        TCP_to_USB,
        USB_to_TCP
    };

    void handleClient(int server_fd);
    void forward(ProxyDirection direction, std::atomic<bool>& should_exit);
    void stopForwarding(std::atomic<bool>& should_exit);
    bool abortIfStale(int64_t staleThresholdMs);

    ssize_t readFully(int fd, unsigned char *buf, size_t nbyte, const std::atomic<bool>* should_exit = nullptr);
    ssize_t writeFully(int fd, const unsigned char *buf, size_t nbyte, const std::atomic<bool>* should_exit = nullptr);
    ssize_t readMessage(int fd, unsigned char *buf, size_t nbyte, const std::atomic<bool>* should_exit = nullptr);

    bool openUsbAccessory();
    bool shouldDoEarlyVersionExchange();
    bool performUsbVersionExchange();
    bool performTcpVersionExchange();

    int m_usb_fd = -1;
    int m_tcp_fd = -1;

    uint16_t usb_version_major = 0;
    uint16_t usb_version_minor = 0;

    std::optional<std::thread> m_usb_tcp_thread = std::nullopt;
    std::optional<std::thread> m_tcp_usb_thread = std::nullopt;

    std::atomic<bool> m_should_exit{false};
    std::atomic<int64_t> m_lastTcpRxMs{0};
    std::atomic<bool> m_log_communication = false;
    std::mutex m_exit_mutex;
    std::condition_variable m_exit_cv;
    bool m_usb_tcp_done = false;
    bool m_tcp_usb_done = false;
};
