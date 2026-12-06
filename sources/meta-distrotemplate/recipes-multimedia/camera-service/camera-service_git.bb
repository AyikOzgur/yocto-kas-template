DESCRIPTION = "V4L2 capture service, shares dma-buf frames over unix socket"
LICENSE = "CLOSED"

SRC_URI = "git://git@github.com/AyikOzgur/camera-service.git;protocol=ssh;branch=feat/dbus-control-interface \
           file://camera-service.service \
           file://camera-setup.sh \
           file://camera-setup.service \
           file://90-rkisp-camera.rules \
           file://cameras/csi-imx219.env \
           file://cameras/csi-imx462.env \
           file://cameras/usb-grabber.env \
"

# Follow the branch while testing, pin to a commit for releases.
SRCREV = "e84e628d3ceb9b3e29958cd5e8ab56ee62e0d598"
PV = "1.0+git"

S = "${WORKDIR}/git"

# Default camera, one of the presets in files/cameras/ (installed to /etc/camera/).
# Can be overridden from local.conf / kas, or at runtime (see the unit file).
CAMERA ?= "usb-grabber"

# D-Bus control interface (drone.Camera1).
DEPENDS += "sdbus-c++"

inherit cmake systemd

SYSTEMD_SERVICE:${PN} = "camera-service.service camera-setup.service"
SYSTEMD_AUTO_ENABLE = "enable"

do_install:append () {
    install -d ${D}${systemd_unitdir}/system
    for unit in camera-service.service camera-setup.service; do
        install -m 0644 ${WORKDIR}/$unit ${D}${systemd_unitdir}/system
        sed -i -e 's|@@BINDIR@@|${bindir}|g' ${D}${systemd_unitdir}/system/$unit
    done

    install -d ${D}${sysconfdir}/camera
    install -m 0644 ${WORKDIR}/cameras/*.env ${D}${sysconfdir}/camera/
    if [ ! -e ${D}${sysconfdir}/camera/${CAMERA}.env ]; then
        bbfatal "CAMERA = \"${CAMERA}\" has no preset in files/cameras/"
    fi
    ln -sf ${CAMERA}.env ${D}${sysconfdir}/camera/default.env

    install -m 0755 ${WORKDIR}/camera-setup.sh ${D}${bindir}
    install -D -m 0644 ${WORKDIR}/90-rkisp-camera.rules ${D}${sysconfdir}/udev/rules.d/90-rkisp-camera.rules
}

FILES:${PN} += "${systemd_unitdir}/system/camera-service.service ${systemd_unitdir}/system/camera-setup.service"
# Interface XML (the gateway reads its hints) and the system bus policy.
FILES:${PN} += "${datadir}/dbus-1"
