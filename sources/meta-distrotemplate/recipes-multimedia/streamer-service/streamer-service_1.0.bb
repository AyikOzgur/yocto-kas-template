DESCRIPTION = "Streamer, hardware encodes overlay-service frames (H.264/H.265 with MPP) and serves them over SRT and to wfb-ng"
LICENSE = "CLOSED"

# Socket code shared with inference-service and overlay-service.
FILESEXTRAPATHS:prepend := "${THISDIR}/../pipeline-common:"

SRC_URI = "file://main.cpp \
           file://MppEncoder.h \
           file://MppEncoder.cpp \
           file://TsMuxer.h \
           file://TsMuxer.cpp \
           file://SrtServer.h \
           file://SrtServer.cpp \
           file://BitrateController.h \
           file://UdpSender.h \
           file://UdpSender.cpp \
           file://RtpPacketizer.h \
           file://RtpPacketizer.cpp \
           file://streamer-service.service \
           file://StreamerDbusControl.h \
           file://StreamerDbusControl.cpp \
           file://streamer1-adaptor.h \
           file://drone.Streamer1.xml \
           file://drone.streamer_service.conf \
           file://FrameHeader.h \
           file://SocketClient.h \
           file://SocketClient.cpp \
"

S = "${WORKDIR}"

# Defaults, can be overridden from local.conf / kas, or at runtime with
# /var/streamer-service.env (see the unit file).
STREAMER_PORT ?= "9000"
# h265 or h264. H.265: better picture at the same bitrate, the RK3566 encodes both in hardware.
STREAMER_CODEC ?= "h265"
# Max bitrate in kbps, lowered at runtime when the link struggles.
STREAMER_BITRATE ?= "2000"
# SRT latency in ms, the receiver's own setting counts too (the larger one is used).
STREAMER_LATENCY ?= "50"
# Also send the stream here, wfb_tx (wfb-video.service) listens on 127.0.0.1:5600. Empty: SRT only.
STREAMER_UDP ?= "127.0.0.1:5600"
# Format sent there: rtp (PixelPilot on Android, and tools/wfb-ground.sh) or ts (MPEG-TS).
STREAMER_UDP_FORMAT ?= "rtp"

# D-Bus control (drone.Streamer1). streamer1-adaptor.h is generated from drone.Streamer1.xml,
# after changing the XML:
#   sdbus-c++-xml2cpp drone.Streamer1.xml --adaptor=streamer1-adaptor.h
DEPENDS = "rockchip-mpp srt sdbus-c++"

# MPP needs the vendor kernel (/dev/mpp_service).
COMPATIBLE_MACHINE = "radxa-zero-3w"
PACKAGE_ARCH = "${MACHINE_ARCH}"

inherit systemd

do_compile() {
    ${CXX} ${CXXFLAGS} ${LDFLAGS} -std=c++17 -O2 \
        ${S}/main.cpp ${S}/MppEncoder.cpp ${S}/TsMuxer.cpp ${S}/SrtServer.cpp ${S}/UdpSender.cpp ${S}/RtpPacketizer.cpp \
        ${S}/SocketClient.cpp ${S}/StreamerDbusControl.cpp \
        -o ${B}/streamer-service -lpthread -lrockchip_mpp -lsrt -lsdbus-c++
}

do_install() {
    install -D -m 0755 ${B}/streamer-service ${D}${bindir}/streamer-service
    install -D -m 0644 ${S}/drone.Streamer1.xml ${D}${datadir}/dbus-1/interfaces/drone.Streamer1.xml
    install -D -m 0644 ${S}/drone.streamer_service.conf ${D}${datadir}/dbus-1/system.d/drone.streamer_service.conf

    install -d ${D}${systemd_unitdir}/system
    install -m 0644 ${S}/streamer-service.service ${D}${systemd_unitdir}/system
    sed -i \
    -e 's|@@BINDIR@@|${bindir}|g' \
    -e 's|@@STREAMER_PORT@@|${STREAMER_PORT}|g' \
    -e 's|@@STREAMER_CODEC@@|${STREAMER_CODEC}|g' \
    -e 's|@@STREAMER_BITRATE@@|${STREAMER_BITRATE}|g' \
    -e 's|@@STREAMER_LATENCY@@|${STREAMER_LATENCY}|g' \
    -e 's|@@STREAMER_UDP@@|${STREAMER_UDP}|g' \
    -e 's|@@STREAMER_UDP_FORMAT@@|${STREAMER_UDP_FORMAT}|g' \
    ${D}${systemd_unitdir}/system/streamer-service.service
}

SYSTEMD_SERVICE:${PN} = "streamer-service.service"
SYSTEMD_AUTO_ENABLE = "enable"

FILES:${PN} += "${systemd_unitdir}/system/streamer-service.service ${datadir}/dbus-1"
