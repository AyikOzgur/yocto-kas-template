#include "StreamerDbusControl.h"

#include <iostream>

namespace {

const sdbus::Error::Name ERROR_INVALID_ARGS{"org.freedesktop.DBus.Error.InvalidArgs"};

void checkRange(uint32_t value, uint32_t min, uint32_t max, const char* property) {
    if (value < min || value > max)
        throw sdbus::Error(ERROR_INVALID_ARGS, std::string(property) + " must be " + std::to_string(min) + " to " +
                                                   std::to_string(max));
}

} // namespace

StreamerDbusControl::StreamerDbusControl(sdbus::IConnection& connection, const StreamerSettings& settings,
                                         uint32_t srt_port, uint32_t srt_latency_ms, std::string udp_destination,
                                         std::string udp_format)
    : AdaptorInterfaces(connection, sdbus::ObjectPath{OBJECT_PATH}), m_settings(settings), m_srt_port(srt_port),
      m_srt_latency_ms(srt_latency_ms), m_udp_destination(std::move(udp_destination)),
      m_udp_format(std::move(udp_format)) {
    registerAdaptor();
}

StreamerDbusControl::~StreamerDbusControl() {
    unregisterAdaptor();
}

std::optional<StreamerSettings> StreamerDbusControl::takeSettings() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_changed)
        return std::nullopt;
    m_changed = false;
    return m_settings;
}

void StreamerDbusControl::setStatus(const StreamerStatus& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_status = status;
}

template <typename T>
void StreamerDbusControl::set(T StreamerSettings::*field, const T& value, const char* property) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_settings.*field == value)
            return;
        m_settings.*field = value;
        m_changed = true;
    }
    std::cout << "D-Bus " << property << " " << value << std::endl;
    getObject().emitPropertiesChangedSignal(sdbus::InterfaceName{INTERFACE_NAME}, {sdbus::PropertyName{property}});
}

std::string StreamerDbusControl::Codec() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings.codec;
}

void StreamerDbusControl::Codec(const std::string& value) {
    if (value != "h264" && value != "h265")
        throw sdbus::Error(ERROR_INVALID_ARGS, "Codec must be h264 or h265");
    set(&StreamerSettings::codec, value, "Codec");
}

uint32_t StreamerDbusControl::BitrateKbps() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings.bitrate_kbps;
}

void StreamerDbusControl::BitrateKbps(const uint32_t& value) {
    checkRange(value, 200, 20000, "BitrateKbps");
    set(&StreamerSettings::bitrate_kbps, value, "BitrateKbps");
}

uint32_t StreamerDbusControl::MinBitrateKbps() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings.min_bitrate_kbps;
}

void StreamerDbusControl::MinBitrateKbps(const uint32_t& value) {
    checkRange(value, 100, 20000, "MinBitrateKbps");
    set(&StreamerSettings::min_bitrate_kbps, value, "MinBitrateKbps");
}

uint32_t StreamerDbusControl::Gop() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings.gop;
}

void StreamerDbusControl::Gop(const uint32_t& value) {
    checkRange(value, 0, 600, "Gop");
    set(&StreamerSettings::gop, value, "Gop");
}

uint32_t StreamerDbusControl::SrtPort() {
    return m_srt_port;
}

uint32_t StreamerDbusControl::SrtLatencyMs() {
    return m_srt_latency_ms;
}

std::string StreamerDbusControl::UdpDestination() {
    return m_udp_destination;
}

std::string StreamerDbusControl::UdpFormat() {
    return m_udp_format;
}

double StreamerDbusControl::Fps() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status.fps;
}

uint32_t StreamerDbusControl::Width() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status.width;
}

uint32_t StreamerDbusControl::Height() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status.height;
}

uint32_t StreamerDbusControl::TargetKbps() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status.target_kbps;
}

uint32_t StreamerDbusControl::SrtClients() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status.srt_clients;
}
