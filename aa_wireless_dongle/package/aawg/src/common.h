#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

enum SecurityMode: int;
enum AccessPointType: int;

struct WifiInfo {
    std::string ssid;
    std::string key;
    std::string bssid;
    SecurityMode securityMode;
    AccessPointType accessPointType;
    std::string ipAddress;
    int32_t port;
};

enum class ConnectionStrategy {
    DONGLE_MODE = 0,
    PHONE_FIRST = 1,
    USB_FIRST = 2
};

class Config {
public:
    static Config* instance();

    WifiInfo getWifiInfo();
    ConnectionStrategy getConnectionStrategy();
    bool getEarlyUsbVersionExchange();

    std::string getUniqueSuffix();
    std::string getBluetoothName();
private:
    Config() = default;

    int32_t getenv(std::string name, int32_t defaultValue);
    std::string getenv(std::string name, std::string defaultValue);

    std::string getMacAddress(std::string interface);

    std::optional<ConnectionStrategy> connectionStrategy;
    std::optional<bool> earlyUsbVersionExchange;
};

class Logger {
public:
    static Logger* instance();

    void info(const char *format, ...);
private:
    Logger();
    ~Logger();
};

enum class LedMode {
    Off = 0,
    SearchingPhone = 1,
    StreamingActive = 2
};

class StatusLed {
public:
    static StatusLed& instance();
    void setMode(LedMode mode);

private:
    StatusLed();
    ~StatusLed();
    StatusLed(const StatusLed&) = delete;
    StatusLed& operator=(const StatusLed&) = delete;

    void workerLoop();
    void setBrightness(bool on);

    std::string m_brightnessPath;
    std::string m_onValue{"1"};
    std::mutex m_mutex;
    std::condition_variable m_cv;
    LedMode m_mode{LedMode::Off};
    bool m_stop{false};
    std::thread m_worker;
};