SUMMARY = "Control gateway, the drone's services' D-Bus control for the ground station"
DESCRIPTION = "Finds the drone.* services on the system bus and bridges their own interfaces \
(settings: writable properties, status: read-only ones) to the radio (wfb-ng ports 0x30 / 0xB0)."
LICENSE = "CLOSED"

SRC_URI = "file://main.cpp \
           file://gateway.yml \
           file://control-gateway.service \
           file://ConfigStore.h \
           file://ConfigStore.cpp \
"

S = "${WORKDIR}"

DEPENDS = "yaml-cpp nlohmann-json sdbus-c++ expat"

inherit systemd

do_compile() {
    ${CXX} ${CXXFLAGS} ${LDFLAGS} -std=c++17 -O2 \
        ${S}/main.cpp ${S}/ConfigStore.cpp \
        -o ${B}/control-gateway -lyaml-cpp -lsdbus-c++ -lexpat
}

do_install() {
    install -D -m 0755 ${B}/control-gateway ${D}${bindir}/control-gateway
    install -D -m 0644 ${S}/gateway.yml ${D}${sysconfdir}/drone/gateway.yml
    install -d ${D}${sysconfdir}/drone/gateway.d

    install -d ${D}${systemd_unitdir}/system
    install -m 0644 ${S}/control-gateway.service ${D}${systemd_unitdir}/system
    sed -i -e 's|@@BINDIR@@|${bindir}|g' ${D}${systemd_unitdir}/system/control-gateway.service
}

SYSTEMD_SERVICE:${PN} = "control-gateway.service"
SYSTEMD_AUTO_ENABLE = "enable"

FILES:${PN} += "${systemd_unitdir}/system/control-gateway.service"
CONFFILES:${PN} = "${sysconfdir}/drone/gateway.yml"
