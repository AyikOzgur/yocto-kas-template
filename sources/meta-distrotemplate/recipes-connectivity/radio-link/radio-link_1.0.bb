SUMMARY = "Radio link control, transmit power and pit mode of the wfb-ng card over D-Bus"
DESCRIPTION = "Implements drone.RadioLink1 (docs/control.md): sets the USB Wi-Fi card's (wfb0) \
transmit power with iw while wfb-ng runs, pit mode is the lowest power the card has."
LICENSE = "CLOSED"

SRC_URI = "file://main.cpp \
           file://radiolink1-adaptor.h \
           file://drone.RadioLink1.xml \
           file://drone.radio_link.conf \
           file://radio-link.service \
"

S = "${WORKDIR}"

# Start power in mBm, the same variable as wfb-ng's (set both from local.conf / kas).
WFB_TXPOWER ?= "1000"

# radiolink1-adaptor.h is generated from drone.RadioLink1.xml, after changing the XML:
#   sdbus-c++-xml2cpp drone.RadioLink1.xml --adaptor=radiolink1-adaptor.h
DEPENDS = "sdbus-c++"
RDEPENDS:${PN} = "iw"

inherit systemd

do_compile() {
    ${CXX} ${CXXFLAGS} ${LDFLAGS} -std=c++17 -O2 ${S}/main.cpp -o ${B}/radio-link -lsdbus-c++
}

do_install() {
    install -D -m 0755 ${B}/radio-link ${D}${bindir}/radio-link
    install -D -m 0644 ${S}/drone.RadioLink1.xml ${D}${datadir}/dbus-1/interfaces/drone.RadioLink1.xml
    install -D -m 0644 ${S}/drone.radio_link.conf ${D}${datadir}/dbus-1/system.d/drone.radio_link.conf

    install -d ${D}${systemd_unitdir}/system
    install -m 0644 ${S}/radio-link.service ${D}${systemd_unitdir}/system
    sed -i \
    -e 's|@@BINDIR@@|${bindir}|g' \
    -e 's|@@WFB_TXPOWER@@|${WFB_TXPOWER}|g' \
    ${D}${systemd_unitdir}/system/radio-link.service
}

SYSTEMD_SERVICE:${PN} = "radio-link.service"
SYSTEMD_AUTO_ENABLE = "enable"

FILES:${PN} += "${systemd_unitdir}/system/radio-link.service ${datadir}/dbus-1"
