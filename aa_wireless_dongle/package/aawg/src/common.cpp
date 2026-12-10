#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <syslog.h>
#include <unistd.h>

#include "common.h"
#include "proto/WifiInfoResponse.pb.h"

#pragma region Config
/*static*/ Config *Config::instance() {
  static Config s_instance;
  return &s_instance;
}

int32_t Config::getenv(std::string name, int32_t defaultValue) {
  char *envValue = std::getenv(name.c_str());
  try {
    return envValue != nullptr ? std::stoi(envValue) : defaultValue;
  } catch (...) {
    return defaultValue;
  }
}

std::string Config::getenv(std::string name, std::string defaultValue) {
  char *envValue = std::getenv(name.c_str());
  return envValue != nullptr ? envValue : defaultValue;
}

std::string Config::getMacAddress(std::string interface) {
  std::ifstream addressFile("/sys/class/net/" + interface + "/address");

  std::string macAddress;
  getline(addressFile, macAddress);

  return macAddress;
}

std::string Config::getUniqueSuffix() {
  std::string uniqueSuffix = getenv("AAWG_UNIQUE_NAME_SUFFIX", "");
  if (!uniqueSuffix.empty()) {
    return uniqueSuffix;
  }

  std::ifstream serialNumberFile("/sys/firmware/devicetree/base/serial-number");

  std::string serialNumber;
  getline(serialNumberFile, serialNumber);

  // Removing trailing null from serialNumber, pad at the beginning
  serialNumber = std::string("00000000") + serialNumber.c_str();

  return serialNumber.substr(serialNumber.size() - 6);
}

std::string Config::getBluetoothName() {
  std::string btName = getenv("AAWG_BLUETOOTH_NAME", "futedongle");
  if (btName.empty()) {
    btName = "futedongle";
  }

  std::string uniqueSuffix = getenv("AAWG_UNIQUE_NAME_SUFFIX", "");
  if (!uniqueSuffix.empty()) {
    btName += "-" + uniqueSuffix;
  }

  if (getConnectionStrategy() == ConnectionStrategy::DONGLE_MODE) {
    const std::string donglePrefix = "AndroidAuto-";
    if (btName.rfind(donglePrefix, 0) != 0) {
      btName = donglePrefix + btName;
    }
  }

  return btName;
}

WifiInfo Config::getWifiInfo() {
  std::string wifiPassword = getenv("AAWG_WIFI_PASSWORD", "");
  if (wifiPassword.empty()) {
    std::ifstream pwFile("/var/run/aawgd_wifi_password");
    if (pwFile.is_open()) {
      getline(pwFile, wifiPassword);
    }
  }
  if (wifiPassword.empty()) {
    wifiPassword = "ConnectAAWirelessDongle";
  }

  return {
      getenv("AAWG_WIFI_SSID", "futedongle"),
      wifiPassword,
      getenv("AAWG_WIFI_BSSID", getMacAddress("wlan0")),
      SecurityMode::WPA2_PERSONAL,
      AccessPointType::DYNAMIC,
      getenv("AAWG_PROXY_IP_ADDRESS", "10.0.0.1"),
      getenv("AAWG_PROXY_PORT", 5288),
  };
}

ConnectionStrategy Config::getConnectionStrategy() {
  if (!connectionStrategy.has_value()) {
    const int32_t connectionStrategyEnv = getenv("AAWG_CONNECTION_STRATEGY", 1);

    switch (connectionStrategyEnv) {
    case 0:
      connectionStrategy = ConnectionStrategy::DONGLE_MODE;
      break;
    case 1:
      connectionStrategy = ConnectionStrategy::PHONE_FIRST;
      break;
    case 2:
      connectionStrategy = ConnectionStrategy::USB_FIRST;
      break;
    default:
      connectionStrategy = ConnectionStrategy::PHONE_FIRST;
      break;
    }
  }

  return connectionStrategy.value();
}

bool Config::getEarlyUsbVersionExchange() {
  if (!earlyUsbVersionExchange.has_value()) {
    earlyUsbVersionExchange = getenv("AAWG_EARLY_USB_VERSION_EXCHANGE", 1) != 0;
  }

  return earlyUsbVersionExchange.value();
}
#pragma endregion Config

#pragma region Logger
/*static*/ Logger *Logger::instance() {
  static Logger s_instance;
  return &s_instance;
}

Logger::Logger() { openlog(nullptr, LOG_PERROR | LOG_PID, LOG_USER); }

Logger::~Logger() { closelog(); }

void Logger::info(const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsyslog(LOG_INFO, format, args);
  va_end(args);
}
#pragma endregion Logger

#pragma region StatusLed
StatusLed &StatusLed::instance() {
  static StatusLed s_instance;
  return s_instance;
}

StatusLed::StatusLed() {
  for (const char *dir : {"/sys/class/leds/ACT", "/sys/class/leds/led0"}) {
    std::string trigPath = std::string(dir) + "/trigger";
    std::string brightPath = std::string(dir) + "/brightness";
    if (access(brightPath.c_str(), W_OK) == 0) {
      m_brightnessPath = brightPath;
      std::ofstream trig(trigPath);
      if (trig.is_open()) {
        trig << "none\n";
      }
      std::ifstream maxFile(std::string(dir) + "/max_brightness");
      std::string maxVal;
      if (maxFile.is_open() && std::getline(maxFile, maxVal) &&
          !maxVal.empty() && maxVal != "0") {
        m_onValue = maxVal;
      }
      break;
    }
  }
  if (!m_brightnessPath.empty()) {
    m_worker = std::thread(&StatusLed::workerLoop, this);
  }
}

StatusLed::~StatusLed() {
  if (m_worker.joinable()) {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_stop = true;
    }
    m_cv.notify_all();
    m_worker.join();
  }
}

void StatusLed::setBrightness(bool on) {
  if (m_brightnessPath.empty()) {
    return;
  }
  std::ofstream out(m_brightnessPath);
  if (out.is_open()) {
    out << (on ? m_onValue : "0") << "\n";
  }
}

void StatusLed::setMode(LedMode mode) {
  if (m_brightnessPath.empty()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_mode == mode) {
      return;
    }
    m_mode = mode;
  }
  m_cv.notify_all();
}

void StatusLed::workerLoop() {
  std::unique_lock<std::mutex> lock(m_mutex);
  auto waitStep = [&](int ms, LedMode expected) {
    return m_cv.wait_for(lock, std::chrono::milliseconds(ms), [&]() {
      return m_stop || m_mode != expected;
    });
  };

  while (!m_stop) {
    LedMode cur = m_mode;
    if (cur == LedMode::StreamingActive) {
      lock.unlock();
      setBrightness(true);
      lock.lock();
      m_cv.wait(lock, [&]() {
        return m_stop || m_mode != LedMode::StreamingActive;
      });
    } else if (cur == LedMode::SearchingPhone) {
      // Double-blink pattern while waiting/searching for a paired phone
      const int durationsMs[4] = {120, 120, 120, 1140};
      const bool states[4] = {true, false, true, false};
      for (int i = 0; i < 4; ++i) {
        lock.unlock();
        setBrightness(states[i]);
        lock.lock();
        if (m_stop || m_mode != LedMode::SearchingPhone) {
          break;
        }
        if (waitStep(durationsMs[i], LedMode::SearchingPhone)) {
          break;
        }
      }
    } else {
      lock.unlock();
      setBrightness(false);
      lock.lock();
      m_cv.wait(lock, [&]() { return m_stop || m_mode != LedMode::Off; });
    }
  }
  lock.unlock();
  setBrightness(false);
}
#pragma endregion StatusLed