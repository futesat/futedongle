#include <chrono>
#include <signal.h>
#include <stdio.h>
#include <thread>
#include <unistd.h>

#include "common.h"
#include "bluetoothHandler.h"
#include "proxyHandler.h"
#include "uevent.h"
#include "usb.h"

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    Logger::instance()->info("AA Wireless Dongle\n");

    // Global init
    std::optional<std::thread> ueventThread =  UeventMonitor::instance().start();
    UsbManager::instance().init();
    BluetoothHandler::instance().init();

    ConnectionStrategy connectionStrategy = Config::instance()->getConnectionStrategy();
    if (connectionStrategy == ConnectionStrategy::DONGLE_MODE) {
        BluetoothHandler::instance().powerOn();
    }

    while (true) {
        const auto cycleStart = std::chrono::steady_clock::now();
        StatusLed::instance().setMode(LedMode::SearchingPhone);
        Logger::instance()->info("Connection Strategy: %d\n", connectionStrategy);

        // Per connection setup and processing
        if (connectionStrategy == ConnectionStrategy::USB_FIRST) {
            Logger::instance()->info("Waiting for the accessory to connect first\n");
            UsbManager::instance().enableDefaultAndWaitForAccessory();
        }

        AAWProxy proxy;
        std::optional<std::thread> proxyThread = proxy.startServer(Config::instance()->getWifiInfo().port);

        if (!proxyThread) {
            Logger::instance()->info("Failed to start proxy server, retrying in 2 seconds...\n");
            sleep(2);
            continue;
        }

        if (connectionStrategy != ConnectionStrategy::DONGLE_MODE) {
            BluetoothHandler::instance().powerOn();
        }

        std::optional<std::thread> btConnectionThread = BluetoothHandler::instance().connectWithRetry();

        proxyThread->join();

        if (btConnectionThread) {
            BluetoothHandler::instance().stopConnectWithRetry();
            btConnectionThread->join();
        }

        UsbManager::instance().disableGadget();

        if (connectionStrategy != ConnectionStrategy::DONGLE_MODE) {
            // Re-open TCP :5288 quickly (~300ms) after an active session drops so phone
            // reconnects never hit ECONNREFUSED; back off 1.5s only on instant errors.
            const auto cycleElapsed = std::chrono::steady_clock::now() - cycleStart;
            const auto pauseMs = (cycleElapsed >= std::chrono::seconds(2)) ? 300 : 1500;
            std::this_thread::sleep_for(std::chrono::milliseconds(pauseMs));
        }
    }

    ueventThread->join();

    return 0;
}
