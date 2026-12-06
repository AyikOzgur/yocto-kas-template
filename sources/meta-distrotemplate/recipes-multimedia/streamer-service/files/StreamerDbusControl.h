#pragma once
#include <mutex>
#include <optional>
#include <string>

#include <sdbus-c++/sdbus-c++.h>

#include "streamer1-adaptor.h"

/// Encoder settings that change while streaming.
struct StreamerSettings {
    std::string codec; // h264 or h265
    uint32_t bitrate_kbps = 0;
    uint32_t min_bitrate_kbps = 0;
    uint32_t gop = 0;
};

/// Status over the last second.
struct StreamerStatus {
    double fps = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_kbps = 0;
    uint32_t srt_clients = 0;
};

/// @brief D-Bus front end of streamer-service: implements drone.Streamer1
/// (drone.Streamer1.xml). Handlers run on the D-Bus connection's event loop thread; the
/// streaming thread takes the new settings with takeSettings() and reports with setStatus().
class StreamerDbusControl : public sdbus::AdaptorInterfaces<drone::Streamer1_adaptor> {

public:
    static constexpr const char* SERVICE_NAME = "drone.streamer_service";
    static constexpr const char* OBJECT_PATH = "/drone/streamer_service";

    StreamerDbusControl(sdbus::IConnection& connection, const StreamerSettings& settings, uint32_t srt_port,
                        uint32_t srt_latency_ms, std::string udp_destination, std::string udp_format);
    ~StreamerDbusControl();

    /// @brief The settings if they changed over D-Bus since the last call.
    std::optional<StreamerSettings> takeSettings();

    void setStatus(const StreamerStatus& status);

private:
    std::mutex m_mutex;
    StreamerSettings m_settings;
    bool m_changed = false;
    StreamerStatus m_status;
    const uint32_t m_srt_port;
    const uint32_t m_srt_latency_ms;
    const std::string m_udp_destination;
    const std::string m_udp_format;

    /// Stores a changed setting for the streaming thread and tells the watchers.
    template <typename T> void set(T StreamerSettings::*field, const T& value, const char* property);

    std::string Codec() override;
    void Codec(const std::string& value) override;
    uint32_t BitrateKbps() override;
    void BitrateKbps(const uint32_t& value) override;
    uint32_t MinBitrateKbps() override;
    void MinBitrateKbps(const uint32_t& value) override;
    uint32_t Gop() override;
    void Gop(const uint32_t& value) override;
    uint32_t SrtPort() override;
    uint32_t SrtLatencyMs() override;
    std::string UdpDestination() override;
    std::string UdpFormat() override;
    double Fps() override;
    uint32_t Width() override;
    uint32_t Height() override;
    uint32_t TargetKbps() override;
    uint32_t SrtClients() override;
};
