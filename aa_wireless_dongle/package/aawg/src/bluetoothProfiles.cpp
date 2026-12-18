#include <errno.h>
#include <stdio.h>
#include <thread>
#include <vector>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>

#include "common.h"
#include "bluetoothHandler.h"
#include "bluetoothProfiles.h"

#include <google/protobuf/message_lite.h>
#include "proto/WifiStartRequest.pb.h"
#include "proto/WifiInfoResponse.pb.h"

static constexpr const char* INTERFACE_BLUEZ_PROFILE = "org.bluez.Profile1";


#pragma region BluezProfile
BluezProfile::BluezProfile(DBus::Path path): DBus::Object(path) {
    this->create_method<void(void)>(INTERFACE_BLUEZ_PROFILE, "Release", sigc::mem_fun(*this, &BluezProfile::Release));
    this->create_method<void(DBus::Path, std::shared_ptr<DBus::FileDescriptor>, DBus::Properties)>(INTERFACE_BLUEZ_PROFILE ,"NewConnection", sigc::mem_fun(*this, &BluezProfile::NewConnection));
    this->create_method<void(DBus::Path)>(INTERFACE_BLUEZ_PROFILE, "RequestDisconnection", sigc::mem_fun(*this, &BluezProfile::RequestDisconnection));
}
#pragma endregion BluezProfile


#pragma region AAWirelessLauncher
class AAWirelessLauncher {
public:
    AAWirelessLauncher(int fd, uint64_t handoffToken)
        : m_fd(fd), m_handoffToken(handoffToken) {};

    void launch() {
        // Make fd blocking with a 5-second timeout
        int fd_flags = fcntl(m_fd, F_GETFL);
        if (fd_flags >= 0) {
            fcntl(m_fd, F_SETFL, fd_flags & ~O_NONBLOCK);
        }

        struct timeval tv = {
            .tv_sec = 5,
            .tv_usec = 0,
        };
        setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        WifiInfo wifiInfo = Config::instance()->getWifiInfo();

        // Ensure port 5288 is actively listening (and abort any zombie TCP session if the
        // phone dropped Wi-Fi and is now reconnecting over RFCOMM).
        if (!BluetoothHandler::instance().waitForTcpListenerReady(std::chrono::seconds(6))) {
            Logger::instance()->info("TCP listener busy with active session or not ready; skipping RFCOMM launch\n");
            BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
            return;
        }

        const uint64_t acceptedSeqBefore = BluetoothHandler::instance().getAcceptedTcpSessionSeq();

        auto sendWifiInfo = [&]() -> bool {
            Logger::instance()->info("Sending WifiInfoResponse (ssid: %s, bssid: %s)\n", wifiInfo.ssid.c_str(), wifiInfo.bssid.c_str());
            WifiInfoResponse wifiInfoResponse;
            wifiInfoResponse.set_ssid(wifiInfo.ssid);
            wifiInfoResponse.set_key(wifiInfo.key);
            wifiInfoResponse.set_bssid(wifiInfo.bssid);
            wifiInfoResponse.set_security_mode(wifiInfo.securityMode);
            wifiInfoResponse.set_access_point_type(wifiInfo.accessPointType);
            if (!SendMessage(MessageId::WifiInfoResponse, &wifiInfoResponse)) {
                return false;
            }
            m_handoffToken = BluetoothHandler::instance().notifyHandoffStarted();
            return true;
        };

        Logger::instance()->info("Sending WifiStartRequest (ip: %s, port: %d)\n", wifiInfo.ipAddress.c_str(), wifiInfo.port);
        WifiStartRequest wifiStartRequest;
        wifiStartRequest.set_ip_address(wifiInfo.ipAddress);
        wifiStartRequest.set_port(wifiInfo.port);

        if (!SendMessage(MessageId::WifiStartRequest, &wifiStartRequest)) {
            BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
            return;
        }

        MessageId messageId = ReadMessage(std::chrono::milliseconds(5000));

        if (messageId == MessageId::WifiInfoRequest) {
            if (!sendWifiInfo()) {
                BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                return;
            }
        } else if (messageId == MessageId::WifiStartResponse) {
            // When the phone is already associated with the AP (e.g. fast reconnect),
            // it often replies WifiStartResponse first and either connects TCP directly,
            // sends WifiConnectStatus, or follows up with WifiInfoRequest.
            m_handoffToken = BluetoothHandler::instance().notifyHandoffStarted();
            if (BluetoothHandler::instance().getAcceptedTcpSessionSeq() != acceptedSeqBefore) {
                Logger::instance()->info("Phone TCP session already accepted after WifiStartResponse\n");
                return;
            }
            messageId = ReadMessage(std::chrono::milliseconds(5000));
            if (messageId == MessageId::WifiInfoRequest) {
                if (!sendWifiInfo()) {
                    BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                    return;
                }
            } else if (messageId == MessageId::WifiConnectStatus) {
                if (!BluetoothHandler::instance().waitForTcpSessionAcceptedSince(acceptedSeqBefore, std::chrono::seconds(5))) {
                    BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                }
                return;
            } else if (messageId == MessageId::Invalid && !m_lastReadTimedOut) {
                if (!BluetoothHandler::instance().waitForTcpSessionAcceptedSince(acceptedSeqBefore, std::chrono::seconds(2))) {
                    BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                }
                return;
            }
            // If ReadMessage timed out after WifiStartResponse, fall through into the
            // wait loop so RFCOMM stays open while the phone finishes joining/connecting TCP.
        } else {
            Logger::instance()->info("Expected WifiInfoRequest or WifiStartResponse, got %s (%d). Abort.\n",
                                     MessageName(messageId).c_str(), messageId);
            BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
            return;
        }

        // Keep RFCOMM open until the phone accepts a new TCP session or reports WifiConnectStatus.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(18);
        while (std::chrono::steady_clock::now() < deadline) {
            if (BluetoothHandler::instance().getAcceptedTcpSessionSeq() != acceptedSeqBefore) {
                Logger::instance()->info("Phone TCP session accepted, closing RFCOMM launcher\n");
                return;
            }
            MessageId postInfoMsg = ReadMessage(std::chrono::milliseconds(1000));
            if (postInfoMsg == MessageId::WifiInfoRequest) {
                if (!sendWifiInfo()) {
                    BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                    return;
                }
                continue;
            }
            if (postInfoMsg == MessageId::WifiStartResponse) {
                m_handoffToken = BluetoothHandler::instance().notifyHandoffStarted();
                continue;
            }
            if (postInfoMsg == MessageId::WifiConnectStatus) {
                if (!BluetoothHandler::instance().waitForTcpSessionAcceptedSince(acceptedSeqBefore, std::chrono::seconds(5))) {
                    BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                }
                return;
            }
            if (postInfoMsg == MessageId::Invalid && !m_lastReadTimedOut) {
                if (!BluetoothHandler::instance().waitForTcpSessionAcceptedSince(acceptedSeqBefore, std::chrono::seconds(2))) {
                    BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
                }
                return;
            }
        }
        if (BluetoothHandler::instance().getAcceptedTcpSessionSeq() == acceptedSeqBefore) {
            Logger::instance()->info("Timed out waiting for phone Wi-Fi/TCP handoff\n");
            BluetoothHandler::instance().clearHandoffInProgress(m_handoffToken);
        }
    }

private:
    ssize_t ReadFully(void* buf, size_t nbyte) {
        unsigned char* ptr = static_cast<unsigned char*>(buf);
        size_t remaining = nbyte;
        while (remaining > 0) {
            ssize_t len = read(m_fd, ptr, remaining);
            if (len < 0 && errno == EINTR) {
                continue;
            }
            if (len <= 0) {
                return len;
            }
            ptr += len;
            remaining -= len;
        }
        return nbyte;
    }

    ssize_t WriteFully(const void* buf, size_t nbyte) {
        const unsigned char* ptr = static_cast<const unsigned char*>(buf);
        size_t remaining = nbyte;
        while (remaining > 0) {
            ssize_t len = write(m_fd, ptr, remaining);
            if (len < 0 && errno == EINTR) {
                continue;
            }
            if (len <= 0) {
                return len;
            }
            ptr += len;
            remaining -= len;
        }
        return nbyte;
    }

    enum class MessageId {
        Invalid = -1,
        WifiStartRequest = 1,
        WifiInfoRequest = 2,
        WifiInfoResponse = 3,
        WifiVersionRequest = 4,
        WifiVersionResponse = 5,
        WifiConnectStatus = 6,
        WifiStartResponse = 7,
    };
    std::string MessageName(MessageId messageId) {
        switch (messageId) {
            case MessageId::WifiStartRequest:
                return "WifiStartRequest";
            case MessageId::WifiInfoRequest:
                return "WifiInfoRequest";
            case MessageId::WifiInfoResponse:
                return "WifiInfoResponse";
            case MessageId::WifiVersionRequest:
                return "WifiVersionRequest";
            case MessageId::WifiVersionResponse:
                return "WifiVersionResponse";
            case MessageId::WifiConnectStatus:
                return "WifiConnectStatus";
            case MessageId::WifiStartResponse:
                return "WifiStartResponse";
            default:
                return "UNKNOWN";
        }
    }

    bool SendMessage(MessageId messageId, google::protobuf::MessageLite* message) {
        uint16_t messageSize = (uint16_t)message->ByteSizeLong();
        uint16_t length = messageSize + 4;

        std::vector<unsigned char> buffer(length);

        uint16_t networkShort = 0;
        networkShort = htons(messageSize);
        memcpy(buffer.data(), &networkShort, sizeof(networkShort));

        networkShort = htons(static_cast<uint16_t>(messageId));
        memcpy(buffer.data() + 2, &networkShort, sizeof(networkShort));

        message->SerializeToArray(buffer.data() + 4, messageSize);

        ssize_t wrote = WriteFully(buffer.data(), length);
        if (wrote < 0) {
            Logger::instance()->info("Error sending %s, messageId: %d\n", MessageName(messageId).c_str(), messageId);
        }
        else {
            Logger::instance()->info("Sent %s, messageId: %d, wrote %d bytes\n", MessageName(messageId).c_str(), messageId, wrote);
        }

        return wrote == static_cast<ssize_t>(length);
    }

    MessageId ReadMessage(std::chrono::milliseconds headerTimeout) {
        uint16_t networkShort = 0;
        ssize_t readBytes;

        struct timeval hdrTv = {
            .tv_sec = static_cast<time_t>(headerTimeout.count() / 1000),
            .tv_usec = static_cast<suseconds_t>((headerTimeout.count() % 1000) * 1000),
        };
        setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &hdrTv, sizeof(hdrTv));

        m_lastReadTimedOut = false;
        readBytes = ReadFully(&networkShort, 2);
        if (readBytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            m_lastReadTimedOut = true;
            return MessageId::Invalid;
        }
        if (readBytes != 2) {
            Logger::instance()->info("Error reading length, read bytes: %d, errno: %s\n", readBytes, strerror(errno));
            return MessageId::Invalid;
        }
        uint16_t length = ntohs(networkShort);

        // Once the 2-byte frame length header arrives, allow a full 3s to read the
        // rest of the RFCOMM frame so a short poll timeout never splits a frame.
        struct timeval bodyTv = {
            .tv_sec = 3,
            .tv_usec = 0,
        };
        setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &bodyTv, sizeof(bodyTv));

        readBytes = ReadFully(&networkShort, 2);
        if (readBytes != 2) {
            // Could not read 2 bytes. Do something.
            Logger::instance()->info("Error reading message id, read bytes: %d, errno: %s\n", readBytes, strerror(errno));
            return MessageId::Invalid;
        }
        MessageId messageId = static_cast<MessageId>(ntohs(networkShort));

        Logger::instance()->info("Read %s. length: %d, messageId: %d\n", MessageName(messageId).c_str(), length, messageId);
        
        if (length > 0) {
            std::vector<unsigned char> buffer(length);
            readBytes = ReadFully(buffer.data(), length);
            if (readBytes != (ssize_t)length) {
                Logger::instance()->info("Error reading payload, read bytes: %d, expected: %d, errno: %s\n", readBytes, length, strerror(errno));
                return MessageId::Invalid;
            }
        }

        return messageId;
    }

    int m_fd;
    uint64_t m_handoffToken;
    bool m_lastReadTimedOut{false};
};
#pragma endregion AAWirelessLauncher

#pragma region AAWirelessProfile
void AAWirelessProfile::Release() {
    Logger::instance()->info("AA Wireless Release\n");
}

void AAWirelessProfile::NewConnection(DBus::Path path, std::shared_ptr<DBus::FileDescriptor> fd, DBus::Properties fdProperties) {
    if (!fd || fd->descriptor() < 0) {
        Logger::instance()->info("AA Wireless NewConnection received invalid fd\n");
        return;
    }
    Logger::instance()->info("AA Wireless NewConnection\n");
    Logger::instance()->info("Path: %s, fd: %d\n", path.c_str(), fd->descriptor());

    const uint64_t handoffToken = BluetoothHandler::instance().notifyHandoffStarted();
    // Run RFCOMM handshake off the D-Bus DispatcherThread so D-Bus replies,
    // HSP notifications, and stopConnectWithRetry() never block for up to 10s.
    std::thread([fd, handoffToken]() {
        AAWirelessLauncher(fd->descriptor(), handoffToken).launch();
        Logger::instance()->info("Bluetooth launch sequence completed\n");
    }).detach();
}

void AAWirelessProfile::RequestDisconnection(DBus::Path path) {
    Logger::instance()->info("AA Wireless RequestDisconnection\n");
    Logger::instance()->info("Path: %s\n", path.c_str());
}

AAWirelessProfile::AAWirelessProfile(DBus::Path path): BluezProfile(path) {};

/* static */ std::shared_ptr<AAWirelessProfile> AAWirelessProfile::create(DBus::Path path) {
    return std::shared_ptr<AAWirelessProfile>(new AAWirelessProfile(path));
}
#pragma endregion AAWirelessProfile

#pragma region HSPHSProfile
void HSPHSProfile::closeConnection() {
    std::lock_guard<std::mutex> lock(m_fdMutex);
    m_activeFd.reset();
}

void HSPHSProfile::Release() {
    Logger::instance()->info("HSP HS Release\n");
    closeConnection();
}

void HSPHSProfile::NewConnection(DBus::Path path, std::shared_ptr<DBus::FileDescriptor> fd, DBus::Properties fdProperties) {
    if (!fd || fd->descriptor() < 0) {
        Logger::instance()->info("HSP HS NewConnection received invalid fd\n");
        return;
    }
    Logger::instance()->info("HSP HS NewConnection\n");
    Logger::instance()->info("Path: %s, fd: %d\n", path.c_str(), fd->descriptor());
    std::lock_guard<std::mutex> lock(m_fdMutex);
    m_activeFd = std::move(fd);
}

void HSPHSProfile::RequestDisconnection(DBus::Path path) {
    Logger::instance()->info("HSP HS RequestDisconnection\n");
    Logger::instance()->info("Path: %s\n", path.c_str());
    closeConnection();
}

HSPHSProfile::HSPHSProfile(DBus::Path path): BluezProfile(path) {};

/* static */ std::shared_ptr<HSPHSProfile> HSPHSProfile::create(DBus::Path path) {
    return std::shared_ptr<HSPHSProfile>(new HSPHSProfile(path));
}
#pragma endregion HSPHSProfile
