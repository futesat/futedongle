#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <chrono>
#include <fstream>

#include "common.h"
#include "bluetoothHandler.h"
#include "bluetoothProfiles.h"
#include "bluetoothAdvertisement.h"

static int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

static constexpr const char* BLUEZ_BUS_NAME = "org.bluez";
static constexpr const char* BLUEZ_ROOT_OBJECT_PATH = "/";
static constexpr const char* BLUEZ_OBJECT_PATH = "/org/bluez";

static constexpr const char* INTERFACE_BLUEZ_ADAPTER = "org.bluez.Adapter1";
static constexpr const char* INTERFACE_BLUEZ_LE_ADVERTISING_MANAGER = "org.bluez.LEAdvertisingManager1";

static constexpr const char* INTERFACE_BLUEZ_DEVICE = "org.bluez.Device1";
static constexpr const char* INTERFACE_BLUEZ_PROFILE_MANAGER = "org.bluez.ProfileManager1";

static constexpr const char* LE_ADVERTISEMENT_OBJECT_PATH = "/com/aawgd/bluetooth/advertisement";

static constexpr const char* AAWG_PROFILE_OBJECT_PATH = "/com/aawgd/bluetooth/aawg";
static constexpr const char* AAWG_PROFILE_UUID = "4de17a00-52cb-11e6-bdf4-0800200c9a66";

static constexpr const char* HSP_HS_PROFILE_OBJECT_PATH = "/com/aawgd/bluetooth/hsp";
static constexpr const char* HSP_AG_UUID = "00001112-0000-1000-8000-00805f9b34fb";
static constexpr const char* HSP_HS_UUID = "00001108-0000-1000-8000-00805f9b34fb";


class BluezAdapterProxy: private DBus::ObjectProxy {
    BluezAdapterProxy(std::shared_ptr<DBus::Connection> conn, DBus::Path path): DBus::ObjectProxy(conn, BLUEZ_BUS_NAME, path) {
        alias = this->create_property<std::string>(INTERFACE_BLUEZ_ADAPTER, "Alias");
        powered = this->create_property<bool>(INTERFACE_BLUEZ_ADAPTER, "Powered");
        discoverable = this->create_property<bool>(INTERFACE_BLUEZ_ADAPTER, "Discoverable");
        pairable = this->create_property<bool>(INTERFACE_BLUEZ_ADAPTER, "Pairable");

        registerAdvertisement = this->create_method<void(DBus::Path, DBus::Properties)>(INTERFACE_BLUEZ_LE_ADVERTISING_MANAGER, "RegisterAdvertisement");
        unregisterAdvertisement = this->create_method<void(DBus::Path)>(INTERFACE_BLUEZ_LE_ADVERTISING_MANAGER, "UnregisterAdvertisement");
    }

public:
    static std::shared_ptr<BluezAdapterProxy> create(std::shared_ptr<DBus::Connection> conn, DBus::Path path)
    {
      return std::shared_ptr<BluezAdapterProxy>(new BluezAdapterProxy(conn, path));
    }

    std::shared_ptr<DBus::PropertyProxy<std::string>> alias;
    std::shared_ptr<DBus::PropertyProxy<bool>> powered;
    std::shared_ptr<DBus::PropertyProxy<bool>> discoverable;
    std::shared_ptr<DBus::PropertyProxy<bool>> pairable;

    std::shared_ptr<DBus::MethodProxy<void(DBus::Path, DBus::Properties)>> registerAdvertisement;
    std::shared_ptr<DBus::MethodProxy<void(DBus::Path)>> unregisterAdvertisement;
};


BluetoothHandler& BluetoothHandler::instance() {
    static BluetoothHandler instance;
    return instance;
}

DBus::ManagedObjects BluetoothHandler::getBluezObjects() {
    std::shared_ptr<DBus::ObjectProxy> m_bluezRootObject = m_connection->create_object_proxy(BLUEZ_BUS_NAME, BLUEZ_ROOT_OBJECT_PATH);
    DBus::MethodProxy getManagedObjects = *(m_bluezRootObject->create_method<DBus::ManagedObjects(void)>("org.freedesktop.DBus.ObjectManager", "GetManagedObjects"));

    return getManagedObjects();
}

void BluetoothHandler::initAdapter() {
    DBus::ManagedObjects objects;
    try {
        objects = getBluezObjects();
    } catch (DBus::Error& e) {
        Logger::instance()->info("Failed to query BlueZ adapters: %s\n", e.what());
        return;
    }

    std::string adapter_path;
    for (auto const& [path, interfaces]: objects) {
        for (auto const& [interface, properties]: interfaces) {
            if (interface == INTERFACE_BLUEZ_ADAPTER) {
                adapter_path = path;
                Logger::instance()->info("Using bluetooth adapter at path: %s\n", path.c_str());
                break;
            }
        }
        if (!adapter_path.empty()) {
            break;
        }
    }

    if (adapter_path.empty()) {
        Logger::instance()->info("Did not find any bluetooth adapters\n");
    }
    else {
        m_adapter = BluezAdapterProxy::create(m_connection, adapter_path);
        // Ensure hci0 is powered (HCI_RUNNING=1) before setting alias or
        // registering profiles, since Linux 6.6.28 MGMT_OP_ADD_UUID uses
        // hci_cmd_sync_queue() and returns -ENETDOWN (0x03) if hci0 is down.
        setPower(true);
        try {
            m_adapter->alias->set_value(m_adapterAlias);
            Logger::instance()->info("Bluetooth adapter alias: %s\n", m_adapterAlias.c_str());
        } catch (DBus::Error& e) {
            Logger::instance()->info("Failed to set bluetooth adapter alias: %s\n", e.what());
        }
    }
}

void BluetoothHandler::setPower(bool on) {
    if (!m_adapter) {
        return;
    }

    try {
        m_adapter->powered->set_value(on);
        Logger::instance()->info("Bluetooth adapter was powered %s\n", on ? "on" : "off");
    } catch (DBus::Error& e) {
        Logger::instance()->info("Failed to set bluetooth power %s: %s\n", on ? "on" : "off", e.what());
    }
}

void BluetoothHandler::setPairable(bool pairable) {
    if (!m_adapter) {
        return;
    }

    try {
        m_adapter->discoverable->set_value(pairable);
        m_adapter->pairable->set_value(pairable);
        Logger::instance()->info("Bluetooth adapter is now %s\n",
                                 pairable ? "discoverable and pairable" : "non-discoverable and non-pairable");
    } catch (DBus::Error& e) {
        Logger::instance()->info("Failed to set bluetooth discoverable/pairable: %s\n", e.what());
    }
}

void BluetoothHandler::exportProfiles() {
    if (m_profilesExported) {
        return;
    }

    std::shared_ptr<DBus::ObjectProxy> bluezObject = m_connection->create_object_proxy(BLUEZ_BUS_NAME, BLUEZ_OBJECT_PATH);
    DBus::MethodProxy registerProfile = *(bluezObject->create_method<void(DBus::Path, std::string, DBus::Properties)>(INTERFACE_BLUEZ_PROFILE_MANAGER, "RegisterProfile"));

    auto registerProfileSafe = [&](const char* path, const char* uuid, const DBus::Properties& props, const char* label) -> bool {
        try {
            registerProfile(path, uuid, props);
            Logger::instance()->info("%s\n", label);
            return true;
        } catch (DBus::Error& e) {
            std::string errMsg = e.what() ? e.what() : "";
            if (errMsg.find("AlreadyExists") != std::string::npos) {
                return true;
            }
            Logger::instance()->info("Failed to register %s: %s\n", label, errMsg.c_str());
            return false;
        }
    };

    // Register AA Wireless Profile
    if (!m_aawProfile) {
        m_aawProfile = AAWirelessProfile::create(AAWG_PROFILE_OBJECT_PATH);
        if (m_connection->register_object(m_aawProfile, DBus::ThreadForCalling::DispatcherThread) != DBus::RegistrationStatus::Success) {
            Logger::instance()->info("Failed to register AA Wireless profile\n");
        }
    }

    bool aawOk = registerProfileSafe(AAWG_PROFILE_OBJECT_PATH, AAWG_PROFILE_UUID, {
        {"Name", DBus::Variant("AA Wireless")},
        {"Role", DBus::Variant("server")},
        {"Channel", DBus::Variant(uint16_t(8))},
        {"RequireAuthentication", DBus::Variant(false)},
        {"RequireAuthorization", DBus::Variant(false)},
        {"AutoConnect", DBus::Variant(true)},
    }, "Bluetooth AA Wireless profile active");

    bool hspOk = true;
    if (Config::instance()->getConnectionStrategy() != ConnectionStrategy::DONGLE_MODE) {
        // Register HSP Handset profile
        if (!m_hspProfile) {
            m_hspProfile = HSPHSProfile::create(HSP_HS_PROFILE_OBJECT_PATH);
            if (m_connection->register_object(m_hspProfile, DBus::ThreadForCalling::DispatcherThread) != DBus::RegistrationStatus::Success) {
                Logger::instance()->info("Failed to register HSP Handset profile\n");
            }
        }
        hspOk = registerProfileSafe(HSP_HS_PROFILE_OBJECT_PATH, HSP_HS_UUID, {
            {"Name", DBus::Variant("HSP HS")},
            {"RequireAuthorization", DBus::Variant(false)},
            {"AutoConnect", DBus::Variant(true)},
        }, "HSP Handset profile active");
    }

    m_profilesExported = (aawOk && hspOk);
}

void BluetoothHandler::startAdvertising() {
    if (!m_adapter || m_isAdvertising) {
        return;
    }

    if (!m_leAdvertisement) {
        m_leAdvertisement = BLEAdvertisement::create(LE_ADVERTISEMENT_OBJECT_PATH);
        m_leAdvertisement->type->set_value("peripheral");
        m_leAdvertisement->serviceUUIDs->set_value(std::vector<std::string>{AAWG_PROFILE_UUID});
        m_leAdvertisement->localName->set_value(m_adapterAlias);

        if (m_connection->register_object(m_leAdvertisement, DBus::ThreadForCalling::DispatcherThread) != DBus::RegistrationStatus::Success) {
            Logger::instance()->info("Failed to register BLE Advertisement object\n");
            m_leAdvertisement.reset();
            return;
        }
    }

    try {
        (*m_adapter->registerAdvertisement)(LE_ADVERTISEMENT_OBJECT_PATH, {});
        m_isAdvertising = true;
        Logger::instance()->info("BLE Advertisement started\n");
    } catch (DBus::Error& e) {
        std::string errMsg = e.what() ? e.what() : "";
        if (errMsg.find("AlreadyExists") != std::string::npos) {
            m_isAdvertising = true;
        } else {
            Logger::instance()->info("Failed to start BLE Advertisement: %s\n", errMsg.c_str());
        }
    }
}

void BluetoothHandler::stopAdvertising() {
    if (!m_adapter || !m_isAdvertising) {
        return;
    }

    try {
        (*m_adapter->unregisterAdvertisement)(LE_ADVERTISEMENT_OBJECT_PATH);
        Logger::instance()->info("BLE Advertisement stopped\n");
    } catch (DBus::Error& e) {
        Logger::instance()->info("Failed to stop BLE Advertisement: %s\n", e.what());
    }
    m_isAdvertising = false;
}

uint64_t BluetoothHandler::notifyHandoffStarted() {
    m_lastHandoffTimestampMs.store(currentTimeMs());
    return m_handoffSeq.fetch_add(1) + 1;
}

void BluetoothHandler::clearHandoffInProgress(uint64_t token) {
    if (token == 0 || m_handoffSeq.load() == token) {
        m_lastHandoffTimestampMs.store(0);
    }
}

void BluetoothHandler::setTcpListening(bool listening) {
    {
        std::lock_guard<std::mutex> lock(m_tcpStateMutex);
        m_tcpListening = listening;
    }
    m_tcpStateCv.notify_all();
}

void BluetoothHandler::notifyTcpSessionAccepted(std::function<bool(int64_t staleThresholdMs)> staleAborter) {
    {
        std::lock_guard<std::mutex> lock(m_tcpStateMutex);
        m_tcpListening = false;
        m_tcpSessionActive = true;
        ++m_acceptedTcpSessionSeq;
        m_staleProxyAborter = std::move(staleAborter);
    }
    m_tcpStateCv.notify_all();
}

void BluetoothHandler::notifyTcpSessionEnded() {
    {
        std::lock_guard<std::mutex> lock(m_tcpStateMutex);
        m_tcpSessionActive = false;
        m_staleProxyAborter = nullptr;
    }
    m_tcpStateCv.notify_all();
}

uint64_t BluetoothHandler::getAcceptedTcpSessionSeq() {
    std::lock_guard<std::mutex> lock(m_tcpStateMutex);
    return m_acceptedTcpSessionSeq;
}

bool BluetoothHandler::waitForTcpListenerReady(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(m_tcpStateMutex);
    if (m_tcpListening) {
        return true;
    }
    if (m_tcpSessionActive) {
        // If an earlier TCP session stopped receiving traffic (>= 3s idle), the phone
        // dropped Wi-Fi and is now initiating a fresh RFCOMM reconnect: abort the zombie
        // TCP session immediately so main() re-opens port 5288 within ~300ms.
        if (!m_staleProxyAborter || !m_staleProxyAborter(3000)) {
            return false;
        }
    }
    return m_tcpStateCv.wait_for(lock, timeout, [this]() { return m_tcpListening; });
}

bool BluetoothHandler::waitForTcpSessionAcceptedSince(uint64_t prevSeq, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(m_tcpStateMutex);
    return m_tcpStateCv.wait_for(lock, timeout, [this, prevSeq]() {
        return m_acceptedTcpSessionSeq != prevSeq;
    });
}

bool BluetoothHandler::isHandoffInProgress() const {
    int64_t lastHandoff = m_lastHandoffTimestampMs.load();
    return (lastHandoff > 0 && (currentTimeMs() - lastHandoff) < 22000);
}

bool BluetoothHandler::connectDevice() {
    if (isHandoffInProgress()) {
        m_aclConnectedSinceMs = 0;
        m_aclConnectedPath.clear();
        Logger::instance()->info("Bluetooth handoff in progress, waiting for Wi-Fi TCP connection\n");
        return true;
    }

    std::string obdMac;
    if (const char* envObd = getenv("AAWG_OBD_BLE_MAC"); envObd && envObd[0] != '\0') {
        obdMac = envObd;
    } else {
        std::ifstream f("/var/run/obd_ble_mac");
        if (!f.is_open()) {
            f.open("/persist/obd_ble_mac");
        }
        if (f.is_open()) {
            std::getline(f, obdMac);
        }
    }
    for (char& c : obdMac) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }

    DBus::ManagedObjects objects;
    try {
        objects = getBluezObjects();
    } catch (DBus::Error& e) {
        Logger::instance()->info("Failed to query BlueZ devices: %s\n", e.what());
        return false;
    }

    std::vector<std::string> connected_paths;
    std::vector<std::string> disconnected_paths;
    for (auto const& [path, interfaces]: objects) {
        for (auto const& [interface, properties]: interfaces) {
            if (interface == INTERFACE_BLUEZ_DEVICE) {
                bool isPaired = true;
                if (auto it = properties.find("Paired"); it != properties.end()) {
                    try { isPaired = it->second.to_bool(); } catch (...) {}
                }
                if (!isPaired) {
                    Logger::instance()->info("Skipping unpaired bluetooth device at path: %s\n", path.c_str());
                    continue;
                }

                // Skip OBD-II BLE / Vgate iCar Pro 2S adapter so aawgd only pages phones
                std::string devAddr, devName;
                if (auto it = properties.find("Address"); it != properties.end()) {
                    try { devAddr = it->second.to_string(); } catch (...) {}
                }
                if (auto it = properties.find("Name"); it != properties.end()) {
                    try { devName = it->second.to_string(); } catch (...) {}
                }
                if (devName.empty()) {
                    if (auto it = properties.find("Alias"); it != properties.end()) {
                        try { devName = it->second.to_string(); } catch (...) {}
                    }
                }
                for (char& c : devAddr) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                for (char& c : devName) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

                if ((!obdMac.empty() && !devAddr.empty() && obdMac.find(devAddr) != std::string::npos) ||
                    devName.find("vlink") != std::string::npos ||
                    devName.find("v-link") != std::string::npos ||
                    devName.find("vgate") != std::string::npos ||
                    devName.find("icar") != std::string::npos ||
                    devName.find("obd") != std::string::npos) {
                    continue;
                }

                bool devIsConnected = false;
                if (auto it = properties.find("Connected"); it != properties.end()) {
                    try { devIsConnected = it->second.to_bool(); } catch (...) {}
                }
                if (devIsConnected) {
                    connected_paths.push_back(path);
                } else {
                    disconnected_paths.push_back(path);
                }
            }
        }
    }

    std::vector<std::string> device_paths = connected_paths;
    device_paths.insert(device_paths.end(), disconnected_paths.begin(), disconnected_paths.end());

    if (!device_paths.size()) {
        m_aclConnectedSinceMs = 0;
        m_aclConnectedPath.clear();
        Logger::instance()->info("Did not find any paired bluetooth device\n");
        return false;
    }

    const bool isDongleMode = (Config::instance()->getConnectionStrategy() == ConnectionStrategy::DONGLE_MODE);
    bool anyConnected = false;

    Logger::instance()->info("Found %d paired bluetooth devices\n", device_paths.size());

    constexpr int DBUS_CONNECT_TIMEOUT_MS = 7500;
    constexpr int DBUS_DISCONNECT_TIMEOUT_MS = 5000;
    constexpr int64_t ACL_HANDOFF_GRACE_MS = 15000;

    for (const std::string &device_path: device_paths) {
        if (isHandoffInProgress()) {
            m_aclConnectedSinceMs = 0;
            m_aclConnectedPath.clear();
            return true;
        }

        std::shared_ptr<DBus::ObjectProxy> bluezDevice = m_connection->create_object_proxy(BLUEZ_BUS_NAME, device_path);
        auto connectDeviceAllMethod = bluezDevice->create_method<void()>(INTERFACE_BLUEZ_DEVICE, "Connect");
        auto connectProfileMethod = bluezDevice->create_method<void(std::string)>(INTERFACE_BLUEZ_DEVICE, "ConnectProfile");
        auto disconnectMethod = bluezDevice->create_method<void()>(INTERFACE_BLUEZ_DEVICE, "Disconnect");

        std::shared_ptr<DBus::PropertyProxy<bool>> deviceConnected = bluezDevice->create_property<bool>(INTERFACE_BLUEZ_DEVICE, "Connected");
        std::shared_ptr<DBus::PropertyProxy<bool>> deviceTrusted = bluezDevice->create_property<bool>(INTERFACE_BLUEZ_DEVICE, "Trusted");

        auto callConnectProfile = [&](const std::string& uuid) {
            std::shared_ptr<DBus::CallMessage> msg = connectProfileMethod->create_call_message();
            *msg << uuid;
            connectProfileMethod->call(msg, DBUS_CONNECT_TIMEOUT_MS);
        };
        auto callConnectAll = [&]() {
            std::shared_ptr<DBus::CallMessage> msg = connectDeviceAllMethod->create_call_message();
            connectDeviceAllMethod->call(msg, DBUS_CONNECT_TIMEOUT_MS);
        };
        auto callDisconnect = [&]() {
            std::shared_ptr<DBus::CallMessage> msg = disconnectMethod->create_call_message();
            disconnectMethod->call(msg, DBUS_DISCONNECT_TIMEOUT_MS);
        };
        auto checkIsConnected = [&]() -> bool {
            try {
                return (deviceConnected && deviceConnected->value());
            } catch (...) {
                return false;
            }
        };

        try {
            if (deviceTrusted && !deviceTrusted->value()) {
                deviceTrusted->set_value(true);
                Logger::instance()->info("Marked bluetooth device as trusted: %s\n", device_path.c_str());
                sync();
            }

            if (checkIsConnected()) {
                if (m_aclConnectedPath != device_path || m_aclConnectedSinceMs == 0) {
                    m_aclConnectedPath = device_path;
                    m_aclConnectedSinceMs = currentTimeMs();
                    Logger::instance()->info(
                        "Bluetooth ACL already connected at %s, waiting for AA Wireless RFCOMM\n",
                        device_path.c_str());
                    anyConnected = true;
                    if (!isDongleMode) {
                        return true;
                    }
                    continue;
                }

                const int64_t elapsedMs = currentTimeMs() - m_aclConnectedSinceMs;
                if (elapsedMs < ACL_HANDOFF_GRACE_MS) {
                    Logger::instance()->info(
                        "Bluetooth ACL active at %s (%lld ms), waiting for AA Wireless RFCOMM\n",
                        device_path.c_str(), static_cast<long long>(elapsedMs));
                    anyConnected = true;
                    if (!isDongleMode) {
                        return true;
                    }
                    continue;
                }

                Logger::instance()->info(
                    "Bluetooth device at %s connected for %lld ms without handoff, disconnecting cleanly\n",
                    device_path.c_str(), static_cast<long long>(elapsedMs));
                m_aclConnectedSinceMs = 0;
                m_aclConnectedPath.clear();
                try {
                    callDisconnect();
                } catch (DBus::Error&) {}
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }

            if (m_aclConnectedPath == device_path) {
                m_aclConnectedSinceMs = 0;
                m_aclConnectedPath.clear();
            }

            Logger::instance()->info("Trying to connect bluetooth device at path: %s\n", device_path.c_str());

            auto isUnreachableError = [](const std::string& msg) {
                return msg.find("page-timeout") != std::string::npos ||
                       msg.find("Host is down") != std::string::npos ||
                       msg.find("Did not receive a response") != std::string::npos ||
                       msg.find("NoReply") != std::string::npos ||
                       msg.find("TimedOut") != std::string::npos;
            };

            auto waitForAclHandoff = [&](const char* reason) -> bool {
                if (!checkIsConnected()) {
                    return false;
                }
                m_aclConnectedPath = device_path;
                m_aclConnectedSinceMs = currentTimeMs();
                Logger::instance()->info(
                    "Bluetooth ACL connected at %s (%s; waiting for AA Wireless RFCOMM)\n",
                    device_path.c_str(), reason);
                return true;
            };

            if (isDongleMode) {
                callConnectProfile("");
            } else {
                bool profileConnected = false;
                try {
                    callConnectProfile(HSP_AG_UUID);
                    profileConnected = true;
                } catch (DBus::Error& hspErr) {
                    if (isHandoffInProgress()) {
                        return true;
                    }

                    std::string errMsg = hspErr.what() ? hspErr.what() : "";
                    if (isUnreachableError(errMsg)) {
                        if (waitForAclHandoff("HSP timeout")) {
                            return true;
                        }
                        throw;
                    }

                    Logger::instance()->info(
                        "ConnectProfile(HSP_AG) failed (%s), trying AA Wireless / Device1.Connect()\n",
                        errMsg.c_str());
                    try {
                        callConnectProfile(AAWG_PROFILE_UUID);
                        profileConnected = true;
                    } catch (DBus::Error& aawErr) {
                        if (isHandoffInProgress()) {
                            return true;
                        }
                        std::string aawMsg = aawErr.what() ? aawErr.what() : "";
                        if (!isUnreachableError(aawMsg)) {
                            try {
                                callConnectAll();
                                profileConnected = true;
                            } catch (DBus::Error&) {
                                if (isHandoffInProgress()) {
                                    return true;
                                }
                            }
                        }
                    }

                    if (!profileConnected) {
                        if (waitForAclHandoff("profile refused")) {
                            return true;
                        }
                        throw;
                    }
                }
            }

            m_aclConnectedPath = device_path;
            m_aclConnectedSinceMs = currentTimeMs();
            Logger::instance()->info("Bluetooth connected to the device\n");
            anyConnected = true;
            if (!isDongleMode) {
                return true;
            }
        } catch (DBus::Error& e) {
            if (!isDongleMode) {
                Logger::instance()->info("Failed to connect device at path %s: %s\n", device_path.c_str(), e.what());
            }
        }
    }

    if (!isDongleMode) {
        Logger::instance()->info("Failed to connect to any known bluetooth device\n");
    }
    return anyConnected;
}

void BluetoothHandler::retryConnectLoop(std::future<void> connectWithRetryFuture) {
    bool should_exit = false;
    m_aclConnectedSinceMs = 0;
    m_aclConnectedPath.clear();
    int32_t failedAttempts = 0;

    while (!should_exit) {
        if (!m_adapter || !m_profilesExported) {
            powerOn();
        }
        const bool connected = m_adapter ? connectDevice() : false;

        // While ACL/handoff is active, poll state every 3s with zero RF paging.
        // When disconnected, retry quickly (2s) on the first 3 attempts so the
        // phone connects rapidly right after entering the car.
        int32_t retryIntervalSec = 3;
        if (!connected) {
            retryIntervalSec = (failedAttempts < 3) ? 2 : 5;
            ++failedAttempts;
        } else {
            failedAttempts = 0;
        }

        if (connectWithRetryFuture.wait_for(std::chrono::seconds(retryIntervalSec)) == std::future_status::ready) {
            should_exit = true;
            std::lock_guard<std::mutex> lock(m_retryMutex);
            connectWithRetryPromise = nullptr;
        }
    }

    if (Config::instance()->getConnectionStrategy() != ConnectionStrategy::DONGLE_MODE) {
        BluetoothHandler::instance().powerOff();
    }
}

void BluetoothHandler::init() {
    // DBus::set_logging_function( DBus::log_std_err );
    // DBus::set_log_level( SL_TRACE );

    m_dispatcher = DBus::StandaloneDispatcher::create();
    m_connection = m_dispatcher->create_connection( DBus::BusType::SYSTEM );

    m_adapterAlias = Config::instance()->getBluetoothName();

    initAdapter();
    exportProfiles();
}

void BluetoothHandler::powerOn() {
    if (!m_adapter) {
        initAdapter();
    }
    if (!m_profilesExported) {
        exportProfiles();
    }
    if (!m_adapter) {
        return;
    }

    bool wasPowered = true;
    try {
        wasPowered = (m_adapter->powered && m_adapter->powered->value());
    } catch (DBus::Error&) {
        wasPowered = false;
    }

    if (!wasPowered) {
        m_lastHandoffTimestampMs.store(0);
    }

    setPower(true);
    if (!wasPowered) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    setPairable(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Always advertise AA Wireless BLE service while searching so phones that
    // refuse HSP (e.g. already on car HFP) can still wake up and open RFCOMM.
    startAdvertising();
}

std::optional<std::thread> BluetoothHandler::connectWithRetry() {
    std::future<void> connectWithRetryFuture;
    {
        std::lock_guard<std::mutex> lock(m_retryMutex);
        connectWithRetryPromise = std::make_shared<std::promise<void>>();
        connectWithRetryFuture = connectWithRetryPromise->get_future();
    }
    return std::thread(&BluetoothHandler::retryConnectLoop, this, std::move(connectWithRetryFuture));
}

void BluetoothHandler::stopConnectWithRetry() {
    m_lastHandoffTimestampMs.store(0);
    std::lock_guard<std::mutex> lock(m_retryMutex);
    if (connectWithRetryPromise) {
        connectWithRetryPromise->set_value();
        connectWithRetryPromise = nullptr;
    }
}

void BluetoothHandler::powerOff() {
    if (m_hspProfile) {
        m_hspProfile->closeConnection();
    }

    if (!m_adapter) {
        return;
    }

    stopAdvertising();

    // Keep hci0 powered ON for gte_telemetryd BLE GATT polling while disabling
    // Discoverable/Pairable so the phone stays on the car's native HFP audio.
    // If telemetry is disabled (AAWG_ENABLE_OBD_TELEMETRY=0), garage opening already
    // finished during the boot hold before aawgd launched and gte_telemetryd has exited,
    // so power down hci0 completely to leave the phone's Bluetooth on factory HFP handsfree.
    const char* obdEnv = getenv("AAWG_ENABLE_OBD_TELEMETRY");
    const char* mfswEnv = getenv("AAWG_OBD_MFSW_OK_GARAGE");
    const char* garageEnv = getenv("AAWG_ENABLE_GARAGE_OPEN");
    const bool keepHciPoweredForBle =
        (obdEnv && std::string(obdEnv) == "1") ||
        ((!garageEnv || std::string(garageEnv) == "1") && (!mfswEnv || std::string(mfswEnv) == "1"));

    if (keepHciPoweredForBle) {
        setPairable(false);
    } else {
        setPower(false);
    }
}