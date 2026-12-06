// Streamer service.
//
// Encodes overlay-service frames (YUYV or UYVY dma-bufs, imported without copies) to H.264 or
// H.265 on the Rockchip VEPU (MPP, vendor kernel) and serves them as MPEG-TS over SRT
// in listener mode. Receivers connect to the board, no destination to configure:
//   ffplay -fflags nobuffer -flags low_delay -framedrop "srt://<board-ip>:9000?latency=50000"
//   vlc --network-caching=50 --srt-latency=50 srt://<board-ip>:9000
// With --udp the same video also goes to wfb_tx (wfb-ng, WiFi broadcast) on this board,
// one way over the USB Wi-Fi card, as RTP (default, what PixelPilot on Android plays) or
// MPEG-TS (--udp-format ts); on the ground: tools/wfb-ground.sh plays both.
// The encoder only runs while somebody can receive (an SRT client or --udp), its bitrate
// follows the SRT link between --min-bitrate and --bitrate (BitrateController). Frame size
// and pixel format come from the frame headers, the frame rate from their arrival times.
//
// Control: D-Bus interface drone.Streamer1 (drone.Streamer1.xml) on the system bus, name
// drone.streamer_service. Codec, bitrate and GOP change while streaming.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <unistd.h>

#include "BitrateController.h"
#include "FrameHeader.h"
#include "MppEncoder.h"
#include "RtpPacketizer.h"
#include "SocketClient.h"
#include "SrtServer.h"
#include "StreamerDbusControl.h"
#include "TsMuxer.h"
#include "UdpSender.h"

static const char *INPUT_SOCKET_PATH = "/run/renderer-service.sock";
static const int TIMEOUT_MS = 1000;
static const int DEFAULT_PORT = 9000;
// Time SRT has for retransmissions, adds directly to glass-to-glass latency.
// Roughly 4x the round trip time is enough, raise it on lossy links.
static const int DEFAULT_LATENCY_MS = 50;
static const int DEFAULT_BITRATE_KBPS = 2000;
static const int DEFAULT_MIN_BITRATE_KBPS = 500;
// Frames to measure the input frame rate over.
static const size_t FPS_WINDOW = 30;

using Clock = std::chrono::steady_clock;

static double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

static void usage(const char *name) {
    std::cout << "Usage: " << name << " [--port " << DEFAULT_PORT << "] [--latency " << DEFAULT_LATENCY_MS
              << " ms] [--codec h264|h265]\n"
              << "       [--bitrate " << DEFAULT_BITRATE_KBPS << " kbps] [--min-bitrate " << DEFAULT_MIN_BITRATE_KBPS
              << " kbps] [--gop <frames>, default one second]\n"
              << "       [--udp <ip>:<port>, also send the video there, e.g. 127.0.0.1:5600 for wfb_tx]\n"
              << "       [--udp-format rtp|ts, default rtp]\n"
              << "The bitrate adapts to the link between --min-bitrate and --bitrate, equal values keep it fixed."
              << std::endl;
}

int main(int argc, char **argv) {
    std::string codec = "h264", udp_dest, udp_format = "rtp";
    int port = DEFAULT_PORT;
    int latency = DEFAULT_LATENCY_MS;
    int bitrate = DEFAULT_BITRATE_KBPS;
    int min_bitrate = DEFAULT_MIN_BITRATE_KBPS;
    int gop = 0;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--port" && i + 1 < argc) {
            port = std::atoi(argv[++i]);
        } else if (arg == "--latency" && i + 1 < argc) {
            latency = std::atoi(argv[++i]);
        } else if (arg == "--codec" && i + 1 < argc) {
            codec = argv[++i];
        } else if (arg == "--bitrate" && i + 1 < argc) {
            bitrate = std::atoi(argv[++i]);
        } else if (arg == "--min-bitrate" && i + 1 < argc) {
            min_bitrate = std::atoi(argv[++i]);
        } else if (arg == "--gop" && i + 1 < argc) {
            gop = std::atoi(argv[++i]);
        } else if (arg == "--udp" && i + 1 < argc) {
            udp_dest = argv[++i];
        } else if (arg == "--udp-format" && i + 1 < argc) {
            udp_format = argv[++i];
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    const bool udp_rtp = udp_format == "rtp";
    if ((codec != "h264" && codec != "h265") || (!udp_rtp && udp_format != "ts") || port <= 0 || port > 65535 ||
        latency < 0 || bitrate <= 0 || min_bitrate <= 0 || gop < 0) {
        usage(argv[0]);
        return 1;
    }

    // One IDR per second by default (gop 0), new receivers get one right away anyway.
    MppEncoder encoder(codec == "h265", bitrate, gop);
    TsMuxer muxer(encoder.hevc());
    RtpPacketizer rtp(encoder.hevc());
    SrtServer server;
    BitrateController bitrate_control(min_bitrate, bitrate, latency);
    if (!server.listen(port, latency))
        return 1;
    std::cout << "Serving " << codec << " MPEG-TS on srt://0.0.0.0:" << port << " (latency " << latency << " ms)"
              << std::endl;

    // An empty --udp (e.g. from the unit file) disables it.
    UdpSender udp;
    if (!udp_dest.empty()) {
        if (!udp.open(udp_dest))
            return 1;
        std::cout << "Sending " << codec << (udp_rtp ? " RTP" : " MPEG-TS") << " to udp://" << udp_dest
                  << std::endl;
    }

    SocketClient input;
    if (!input.init(INPUT_SOCKET_PATH)) {
        std::cout << INPUT_SOCKET_PATH << " can not connect." << std::endl;
        return 1;
    }

    // D-Bus control, streaming goes on without it.
    StreamerSettings settings{codec, uint32_t(bitrate), uint32_t(min_bitrate), uint32_t(gop)};
    std::unique_ptr<sdbus::IConnection> bus;
    std::unique_ptr<StreamerDbusControl> control;
    try {
        bus = sdbus::createSystemBusConnection(sdbus::ServiceName{StreamerDbusControl::SERVICE_NAME});
        control = std::make_unique<StreamerDbusControl>(*bus, settings, port, latency, udp_dest, udp_format);
        bus->enterEventLoopAsync();
        std::cout << "D-Bus control: " << StreamerDbusControl::SERVICE_NAME << " on the system bus" << std::endl;
    } catch (const sdbus::Error &e) {
        std::cout << "No D-Bus control: " << e.getMessage() << std::endl;
        control.reset();
    }

    // Live settings, applied between two frames on this thread.
    const auto applyChanges = [&] {
        const auto changed = control ? control->takeSettings() : std::nullopt;
        if (!changed)
            return;
        if (changed->codec != codec) {
            codec = changed->codec;
            const bool hevc = codec == "h265";
            encoder.setCodec(hevc); // reopens with the next frame, starting with an IDR
            muxer = TsMuxer(hevc);
            rtp = RtpPacketizer(hevc);
            std::cout << "codec " << codec << std::endl;
        }
        if ((int)changed->gop != gop) {
            gop = changed->gop;
            encoder.setGop(gop);
        }
        if ((int)changed->bitrate_kbps != bitrate || (int)changed->min_bitrate_kbps != min_bitrate) {
            bitrate = changed->bitrate_kbps;
            min_bitrate = changed->min_bitrate_kbps;
            encoder.setBitrate(bitrate_control.setRange(min_bitrate, bitrate));
            std::cout << "bitrate " << min_bitrate << " - " << bitrate << " kbps" << std::endl;
        }
    };

    int frames = 0, encode_errors = 0, send_errors = 0;
    double encode_ms = 0, max_ms = 0;
    size_t bytes = 0;
    auto window = Clock::now();
    // Arrival times of the last frames: the input frame rate, set by the camera.
    std::deque<Clock::time_point> arrivals;

    // Once a second: adapt the bitrate, log, and publish the status.
    const auto report = [&] {
        const double elapsed = ms_since(window);
        if (elapsed < 1000.0)
            return;
        const LinkStats link = server.stats();
        const int target = bitrate_control.update(link);
        if (target != encoder.bitrate())
            encoder.setBitrate(target);

        const double fps = frames * 1000.0 / elapsed;
        const double mbps = bytes * 8 / elapsed / 1000.0;
        std::cout << fps << " fps | encode " << (frames ? encode_ms / frames : 0) << " ms (max " << max_ms << ") | "
                  << (frames ? bytes / frames / 1024 : 0) << " KB/frame | " << mbps << " Mbit/s | clients "
                  << server.clients() << " | link lost " << link.lost << " retrans " << link.retransmitted << "/"
                  << link.sent << " dropped " << link.dropped << " buffer " << link.send_buffer_ms << " ms rtt "
                  << link.rtt_ms << " ms -> " << target << " kbps | errors encode " << encode_errors << " send "
                  << send_errors << std::endl;
        if (control)
            control->setStatus({std::round(fps * 10) / 10, uint32_t(encoder.width()), uint32_t(encoder.height()),
                                uint32_t(target), uint32_t(server.clients())});
        frames = encode_errors = send_errors = 0;
        bytes = 0;
        encode_ms = max_ms = 0;
        window = Clock::now();
    };

    while (true) {
        applyChanges();
        report();

        FrameHeader hdr{};
        int fd = -1;
        if (!input.recvFrame(hdr, fd, TIMEOUT_MS)) {
            std::cout << "No frame in " << TIMEOUT_MS << " ms" << std::endl;
            arrivals.clear();
            continue;
        }
        arrivals.push_back(Clock::now());
        if (arrivals.size() > FPS_WINDOW)
            arrivals.pop_front();

        // Start new receivers at a keyframe instead of waiting for the next GOP.
        if (server.acceptClients() > 0)
            encoder.requestKeyframe();

        // Nobody watching, leave the encoder idle.
        if (server.clients() == 0 && udp_dest.empty()) {
            ::close(fd);
            encoder.close();
            continue;
        }

        // Frame size, format and rate come from the frames; (re)open when they change.
        if (arrivals.size() < FPS_WINDOW) {
            ::close(fd);
            continue;
        }
        const double span_s = std::chrono::duration<double>(arrivals.back() - arrivals.front()).count();
        const int fps = std::max(1, (int)std::lround((arrivals.size() - 1) / span_s));
        if (!encoder.isOpen() || encoder.width() != (int)hdr.width || encoder.height() != (int)hdr.height ||
            encoder.fourcc() != hdr.fourcc || std::abs(encoder.fps() - fps) > encoder.fps() / 5) {
            if (!encoder.open(hdr.width, hdr.height, hdr.fourcc, fps)) {
                ::close(fd);
                std::this_thread::sleep_for(std::chrono::seconds(1));
                arrivals.clear(); // the pause is not the frame rate
                continue;
            }
        }

        auto t0 = Clock::now();
        const auto &encoded = encoder.encode(fd, hdr.length);
        ::close(fd);
        const double ms = ms_since(t0);
        if (encoded.empty()) {
            encode_errors++;
            continue;
        }
        frames++;
        bytes += encoded.size();
        encode_ms += ms;
        max_ms = std::max(max_ms, ms);

        // 90 kHz clock for PTS / PCR and the RTP timestamp.
        const auto now_us =
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        const uint64_t pts = now_us * 9 / 100;
        // MPEG-TS only when somebody takes it: SRT clients, or --udp-format ts.
        if (server.clients() > 0 || (!udp_dest.empty() && !udp_rtp)) {
            const auto &ts = muxer.mux(encoded.data(), encoded.size(), pts);
            if (server.clients() > 0 && !server.send(ts.data(), ts.size()))
                send_errors++;
            if (!udp_dest.empty() && !udp_rtp && !udp.sendTs(ts.data(), ts.size()))
                send_errors++;
        }
        if (!udp_dest.empty() && udp_rtp) {
            bool ok = true;
            rtp.packetize(encoded.data(), encoded.size(), static_cast<uint32_t>(pts),
                          [&](const uint8_t *packet, size_t size) { ok &= udp.sendDatagram(packet, size); });
            if (!ok)
                send_errors++;
        }
    }
}
