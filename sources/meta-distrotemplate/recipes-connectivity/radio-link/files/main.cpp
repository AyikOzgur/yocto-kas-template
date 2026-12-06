// radio-link: transmit power of the wfb-ng radio over D-Bus (drone.RadioLink1, drone.RadioLink1.xml).
//
// Sets the power with iw while wfb_tx runs. Checks the card once a second and sets the
// power again when it changed behind its back: wfb-video.sh sets WFB_TXPOWER every time it
// starts, and the card comes back with it after being unplugged.
//
// Usage: radio-link [--interface wfb0] [--txpower <mBm>]

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <sdbus-c++/sdbus-c++.h>

#include "radiolink1-adaptor.h"

namespace {

const sdbus::Error::Name ERROR_INVALID_ARGS{"org.freedesktop.DBus.Error.InvalidArgs"};

// RTL8812EU power index: 5 at 0 dBm, +4 per dBm, 127 (its maximum) at 31 dBm; it refuses more.
// The steps offered in dBm, power index 25 to 125 (the Choices in drone.RadioLink1.xml).
const std::string TX_POWER_CHOICES[] = {"pit", "5", "10", "15", "20", "25", "28", "30"};
// pit: index 0, the lowest the card has (already at -2 dBm). -20 dBm would wrap around to a high power.
const int PIT_MODE_MBM = -1000;

int toMbm(const std::string& tx_power) {
    return tx_power == "pit" ? PIT_MODE_MBM : std::stoi(tx_power) * 100;
}

/// Transmit power iw reports in mBm, nullopt without the card.
std::optional<int> readTxPower(const std::string& interface) {
    FILE* pipe = popen(("iw dev " + interface + " info 2>/dev/null").c_str(), "r");
    if (!pipe)
        return std::nullopt;
    std::optional<int> mbm;
    char line[256];
    double dbm = 0;
    while (fgets(line, sizeof(line), pipe))
        if (sscanf(line, " txpower %lf dBm", &dbm) == 1)
            mbm = static_cast<int>(std::lround(dbm * 100));
    pclose(pipe);
    return mbm;
}

bool setTxPower(const std::string& interface, int mbm) {
    return std::system(("iw dev " + interface + " set txpower fixed " + std::to_string(mbm)).c_str()) == 0;
}

} // namespace

/// @brief D-Bus front end of radio-link: implements drone.RadioLink1. Setters run on the
/// D-Bus connection's event loop thread, update() also runs once a second on the main thread.
class RadioLinkDbusControl : public sdbus::AdaptorInterfaces<drone::RadioLink1_adaptor> {

public:
    static constexpr const char* SERVICE_NAME = "drone.radio_link";
    static constexpr const char* OBJECT_PATH = "/drone/radio_link";

    RadioLinkDbusControl(sdbus::IConnection& connection, std::string interface, std::string tx_power)
        : AdaptorInterfaces(connection, sdbus::ObjectPath{OBJECT_PATH}), m_interface(std::move(interface)),
          m_tx_power(std::move(tx_power)) {
        registerAdaptor();
    }

    ~RadioLinkDbusControl() { unregisterAdaptor(); }

    /// @brief Sets the wanted power if it changed or the card's power changed since the last time.
    void update() {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int wanted_mbm = toMbm(m_tx_power);
        m_reading = readTxPower(m_interface);
        if (!m_reading) {
            m_applied_mbm.reset(); // set it again when the card is back
            return;
        }
        if (m_applied_mbm == wanted_mbm && m_reading == m_applied_reading)
            return;
        if (setTxPower(m_interface, wanted_mbm))
            std::cout << m_interface << " transmit power " << m_tx_power << " (" << wanted_mbm / 100 << " dBm)"
                      << std::endl;
        else
            std::cerr << "Can not set " << m_interface << " to " << wanted_mbm << " mBm" << std::endl;
        // The driver rounds (-10 dBm reads -9), so compare with what it reads after setting.
        m_reading = readTxPower(m_interface);
        m_applied_mbm = wanted_mbm;
        m_applied_reading = m_reading;
    }

private:
    std::mutex m_mutex;
    const std::string m_interface;
    std::string m_tx_power; ///< one of TX_POWER_CHOICES
    std::optional<int> m_reading;         ///< iw's last reading, mBm
    std::optional<int> m_applied_mbm;     ///< power set the last time
    std::optional<int> m_applied_reading; ///< iw's reading right after that

    std::string TxPower() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_tx_power;
    }

    void TxPower(const std::string& value) override {
        if (std::find(std::begin(TX_POWER_CHOICES), std::end(TX_POWER_CHOICES), value) == std::end(TX_POWER_CHOICES))
            throw sdbus::Error(ERROR_INVALID_ARGS, "TxPower must be pit, 5, 10, 15, 20, 25, 28 or 30");
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_tx_power == value)
                return;
            m_tx_power = value;
        }
        std::cout << "D-Bus TxPower " << value << std::endl;
        update();
        getObject().emitPropertiesChangedSignal(sdbus::InterfaceName{INTERFACE_NAME}, {sdbus::PropertyName{"TxPower"}});
    }

    std::string Interface() override { return m_interface; }

    double TxPowerNowDbm() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_reading ? *m_reading / 100.0 : NAN;
    }
};

int main(int argc, char** argv) {
    std::string interface = "wfb0";
    int tx_power_mbm = 1000;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string arg = argv[i];
        if (arg == "--interface")
            interface = argv[i + 1];
        else if (arg == "--txpower")
            tx_power_mbm = std::atoi(argv[i + 1]);
    }
    // Below 0 dBm the card is (nearly) at its lowest anyway, and far below it wraps around.
    const std::string tx_power = tx_power_mbm < 0 ? "pit" : std::to_string(std::min(tx_power_mbm / 100, 30));

    try {
        auto connection = sdbus::createSystemBusConnection(sdbus::ServiceName{RadioLinkDbusControl::SERVICE_NAME});
        RadioLinkDbusControl control(*connection, interface, tx_power);
        connection->enterEventLoopAsync();
        std::cout << "radio-link on " << interface << ", " << tx_power << " dBm" << std::endl;
        while (true) {
            control.update();
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    } catch (const sdbus::Error& e) {
        std::cerr << "D-Bus: " << e.getName() << " " << e.getMessage() << std::endl;
        return 1;
    }
}
