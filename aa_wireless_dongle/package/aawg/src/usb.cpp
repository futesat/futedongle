#include <atomic>
#include <dirent.h>
#include <fstream>
#include <string.h>
#include <future>
#include <thread>

#include "common.h"
#include "uevent.h"
#include "usb.h"

constexpr const char* defaultGadgetName = "default";
constexpr const char* accessoryGadgetName = "accessory";

/*static*/ std::string UsbManager::s_udcName;

UsbManager& UsbManager::instance() {
    static UsbManager instance;
    return instance;
}

void UsbManager::init() {
    // Init does not actually do anything but provides an intuitive place to cause the constructor call earlier than first use.
}

UsbManager::UsbManager() {
    Logger::instance()->info("Initializing USB Manager\n");

    disableGadget();

    DIR* dirSysClassUdc = opendir("/sys/class/udc/");
    if (dirSysClassUdc == NULL) {
        Logger::instance()->info("USB Manager: Error opening /sys/class/udc/: %s\n", strerror(errno));
        return;
    }
    
    struct dirent* dirEntry = NULL;
    while ((dirEntry = readdir(dirSysClassUdc)) != NULL) {
        if (dirEntry->d_name[0] == '.') {
            continue;
        }

        s_udcName = dirEntry->d_name;
    }

    closedir(dirSysClassUdc);

    if (s_udcName.empty()) {
        Logger::instance()->info("USB Manager: Did not find a valid UDC to use\n");
    } else {
        Logger::instance()->info("USB Manager: Found UDC %s\n", s_udcName.c_str());
    }
}

void UsbManager::writeGadgetFile(std::string gadgetName, std::string relativeFilePath, const char* content) {
    std::string gadgetFilePath = "/sys/kernel/config/usb_gadget/" + gadgetName + "/" + relativeFilePath;
    FILE* gadgetFile = fopen(gadgetFilePath.c_str(), "w");
    if (gadgetFile == NULL) {
        Logger::instance()->info("USB Manager: Error opening %s: %s\n", gadgetFilePath.c_str(), strerror(errno));
        return;
    }
    fputs(content, gadgetFile);
    fputc('\n', gadgetFile);
    fclose(gadgetFile);
}

void UsbManager::enableGadget(std::string gadgetName) {
    writeGadgetFile(gadgetName, "UDC", s_udcName.c_str());
}

void UsbManager::disableGadget(std::string gadgetName) {
    writeGadgetFile(gadgetName, "UDC", "");
}

void UsbManager::switchToAccessoryGadget() {
    disableGadget(defaultGadgetName);
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // 0.1 second, keep the gadget disabled for a short time to let the host recognize the change
    enableGadget(accessoryGadgetName);

    Logger::instance()->info("USB Manager: Switched to accessory gadget from default\n");
}

void UsbManager::disableGadget() {
    disableGadget(defaultGadgetName);
    disableGadget(accessoryGadgetName);
    m_lastDisableTime = std::chrono::steady_clock::now();

    Logger::instance()->info("USB Manager: Disabled all USB gadgets\n");
}

bool UsbManager::enableDefaultAndWaitForAccessory(std::chrono::milliseconds timeout) {
    std::shared_ptr<std::promise<void>> accessoryPromise = std::make_shared<std::promise<void>>();
    std::weak_ptr<std::promise<void>> accessoryPromiseWeak = accessoryPromise;
    std::shared_ptr<std::atomic<bool>> waitActive = std::make_shared<std::atomic<bool>>(true);

    UeventMonitor::instance().addHandler([accessoryPromiseWeak, waitActive](UeventEnv env) {
        std::shared_ptr<std::promise<void>> accessoryPromise = accessoryPromiseWeak.lock();

        // If the promise is no longer active or wait timed out, unregister handler.
        if (!accessoryPromise || !waitActive->load()) {
            return true;
        }

        if (auto it = env.find("DEVNAME"); it == env.end() || it->second != "usb_accessory") {
            return false;
        }

        if (auto it = env.find("ACCESSORY"); it == env.end() || it->second != "START") {
            return false;
        }

        if (!waitActive->exchange(false)) {
            return true;
        }

        // Got an accessory start event; wake caller thread to perform the gadget switch
        // outside UeventMonitor's handler mutex.
        Logger::instance()->info("USB Manager: Received accessory start request\n");
        accessoryPromise->set_value();

        return true;
    });

    if (!s_udcName.empty()) {
        std::ifstream stateFile("/sys/class/udc/" + s_udcName + "/state");
        std::string state;
        if (stateFile.is_open() && std::getline(stateFile, state) && state != "not attached") {
            disableGadget();
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        } else if (m_lastDisableTime.time_since_epoch().count() > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - m_lastDisableTime);
            if (elapsed < std::chrono::milliseconds(600)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(600) - elapsed);
            }
        }
    }

    enableGadget(defaultGadgetName);

    Logger::instance()->info("USB Manager: Enabled default gadget\n");

    bool switched = false;
    if (timeout == std::chrono::milliseconds(0)) {
        accessoryPromise->get_future().wait();
        switched = true;
    } else {
        std::future_status status = accessoryPromise->get_future().wait_for(timeout);

        if (status == std::future_status::ready) {
            switched = true;
        } else {
            waitActive->store(false);
            Logger::instance()->info("USB Manager: Timeout waiting for accessory start request\n");
            return false;
        }
    }

    if (switched) {
        switchToAccessoryGadget();
    }

    // Wait up to 3s on the caller thread (outside UeventMonitor's mutex) for the
    // USB host (head unit) to complete SET_CONFIGURATION so f_accessory has
    // dev->online == 1 before write(/dev/usb_accessory) runs.
    if (switched && !s_udcName.empty()) {
        const std::string statePath = "/sys/class/udc/" + s_udcName + "/state";
        for (int i = 0; i < 150; ++i) {
            std::ifstream stateFile(statePath);
            std::string state;
            if (stateFile.is_open() && std::getline(stateFile, state) && state == "configured") {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    return switched;
}
