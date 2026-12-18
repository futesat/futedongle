#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "bluetoothCommon.h"

class BluezAdapterProxy;
class AAWirelessProfile;
class HSPHSProfile;
class BLEAdvertisement;

class BluetoothHandler {
public:
    static BluetoothHandler& instance();

    void init();
    void powerOn();
    void powerOff();

    std::optional<std::thread> connectWithRetry();
    void stopConnectWithRetry();
    uint64_t notifyHandoffStarted();
    void clearHandoffInProgress(uint64_t token = 0);

    void setTcpListening(bool listening);
    void notifyTcpSessionAccepted(std::function<bool(int64_t staleThresholdMs)> staleAborter);
    void notifyTcpSessionEnded();
    uint64_t getAcceptedTcpSessionSeq();
    bool waitForTcpListenerReady(std::chrono::milliseconds timeout);
    bool waitForTcpSessionAcceptedSince(uint64_t prevSeq, std::chrono::milliseconds timeout);

private:
    BluetoothHandler() {};
    BluetoothHandler(BluetoothHandler const&);
    BluetoothHandler& operator=(BluetoothHandler const&);

    DBus::ManagedObjects getBluezObjects();

    void initAdapter();
    void setPower(bool on);
    void setPairable(bool pairable);
    void exportProfiles();
    bool isHandoffInProgress() const;
    bool connectDevice();

    void startAdvertising();
    void stopAdvertising();

    void retryConnectLoop(std::future<void> connectWithRetryFuture);

    std::mutex m_retryMutex;
    std::shared_ptr<std::promise<void>> connectWithRetryPromise;
    std::atomic<int64_t> m_lastHandoffTimestampMs{0};
    std::atomic<uint64_t> m_handoffSeq{0};
    std::mutex m_tcpStateMutex;
    std::condition_variable m_tcpStateCv;
    bool m_tcpListening{false};
    bool m_tcpSessionActive{false};
    uint64_t m_acceptedTcpSessionSeq{0};
    std::function<bool(int64_t)> m_staleProxyAborter;
    int64_t m_aclConnectedSinceMs{0};
    std::string m_aclConnectedPath;

    std::shared_ptr<DBus::Dispatcher> m_dispatcher;
    std::shared_ptr<DBus::Connection> m_connection;
    std::shared_ptr<BluezAdapterProxy> m_adapter;

    std::shared_ptr<AAWirelessProfile> m_aawProfile;
    std::shared_ptr<HSPHSProfile> m_hspProfile;

    std::shared_ptr<BLEAdvertisement> m_leAdvertisement;
    bool m_isAdvertising{false};
    bool m_profilesExported{false};

    std::string m_adapterAlias;
};
