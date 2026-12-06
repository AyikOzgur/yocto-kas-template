# Service control

Every service on the drone defines its own control as a D-Bus interface on the system bus. `control-gateway` makes these interfaces reachable from the ground station over the radio. It knows no service and holds no service settings. MAVLink stays for the flight controller only.

```
 ground station                         drone
 wfb-probe                              control-gateway ── system D-Bus ─┬─ drone.camera_service   (drone.Camera1)
   UDP 5621 ─▶ radio port 0xB0 ───────▶   UDP 5621                       ├─ drone.streamer_service (drone.Streamer1)
   UDP 5620 ◀─ radio port 0x30 ◀───────   UDP 5620                       ├─ drone.radio_link       (drone.RadioLink1)
                                                                         └─ drone.<name>           (its own interface)
                                        busctl (on the drone) ─▶ the services directly
```

## A service's interface

| What | Convention | Example |
|---|---|---|
| Bus name | `drone.<unit name, - as _>` | `drone.streamer_service` |
| Object path | `/drone/<same>` | `/drone/streamer_service` |
| Interface | `drone.<Thing><version>` | `drone.Streamer1` |
| Settings | writable properties | `BitrateKbps` |
| Status | read-only properties | `Fps` |

The service owns the interface XML. It installs it to `/usr/share/dbus-1/interfaces/<interface>.xml` and a bus policy to `/usr/share/dbus-1/system.d/<bus name>.conf`.

UI hints are annotations on the properties in the installed XML. D-Bus ignores them; the gateway reads them for the ground station:

| Annotation | Value | Example |
|---|---|---|
| `drone.Description` | text | `Capture size` |
| `drone.Range` | `min..max` | `200..20000` |
| `drone.Unit` | text | `kbps` |
| `drone.Choices` | comma separated | `h264,h265` |
| `drone.Apply` | `live` (default) or `restart` | `restart` |

The service checks every value itself and answers a bad one with `org.freedesktop.DBus.Error.InvalidArgs`. A setter emits `PropertiesChanged`. Status properties that change all the time are marked `EmitsChangedSignal=false`; the gateway reads them once a second.

Interfaces so far:
- **`drone.Camera1`** (camera-service, in its own repository): `Resolution` (choices), `Fps`. Status: `Device`, `Width`, `Height`, `PixelFormat`. `SetFormat(width, height, fps)` sets them all at once.
- **`drone.Streamer1`** (`recipes-multimedia/streamer-service/files/drone.Streamer1.xml`): `Codec`, `BitrateKbps`, `MinBitrateKbps`, `Gop`, all applied while streaming. Status: `Fps`, `Width`, `Height`, `TargetKbps`, `SrtClients`, plus the start settings `SrtPort`, `SrtLatencyMs`, `UdpDestination`, `UdpFormat`.
- **`drone.RadioLink1`** (radio-link, `recipes-connectivity/radio-link/files/drone.RadioLink1.xml`): `TxPower` (`pit`, the card's lowest power, -10 dBm, or 5, 10, 15, 20, 25, 28, 30 dBm), set with `iw` while wfb-ng runs. Status: `Interface`, `TxPowerNowDbm` (what the card reports). radio-link checks the card once a second and sets the power again when wfb-video.service restarts or the card comes back.

Values set over D-Bus are not kept over a restart. A service's start values come from its unit file, as before.

Try it on the drone:

```
busctl introspect drone.streamer_service /drone/streamer_service
busctl get-property drone.streamer_service /drone/streamer_service drone.Streamer1 Fps
busctl set-property drone.streamer_service /drone/streamer_service drone.Streamer1 BitrateKbps u 3000
busctl set-property drone.camera_service /drone/camera_service drone.Camera1 Resolution s 960x540
busctl monitor drone.streamer_service
```

## Over the radio

The gateway speaks JSON-RPC 2.0 with the ground station. A request's method is `<service>/<call>`, where the service is the bus name without `drone.`, for example `streamer_service/config.set`.

| Call | Params | Result |
|---|---|---|
| `gateway/list` | | `components`: `name`, `up`, `rev`, `boot` of every service |
| `<service>/config.schema` | | JSON Schema subset of the writable properties: `properties.<name>` with `type`, `minimum`, `maximum`, `enum`, `description`, `x-unit`, `x-apply`; `x-order` gives the XML's order |
| `<service>/config.get` | | `rev`, `boot`, `values` |
| `<service>/config.set` | `values: {name: value}` | one property `Set` per value, in order; stops at the first error |
| `<service>/component.restart` | | `{}`; systemd restarts the service's unit |

- **Ids:** the request id is the ground station's and comes back unchanged. Use ids unique per client, e.g. `"a3f0:17"`.
- **Retries:** a retry with the same id gets the cached reply, so a lost reply never runs a call twice. Retry about every 0.7 s.
- **Errors:**

  | Code | Meaning |
  |---|---|
  | -32700 / -32600 / -32601 / -32602 / -32603 | the JSON-RPC standard errors |
  | -32001 | unknown property |
  | -32002 | invalid value (the service's D-Bus error message says why) |
  | -32003 | service unavailable |

What the gateway sends without being asked:
- **`state`, once a second:** `components.<service>` with `up`, `rev`, `boot` and `status` (the read-only properties). `rev` counts the property changes since the service started; `boot` changes when it restarts. Fetch `config.get` again when `rev` or `boot` changes, and `config.schema` when `boot` changes.
- **`<service>/config.changed`:** as soon as a property changes.

A datagram that starts with `{` is a whole message. A longer message comes in parts of at most `radio.max_datagram` bytes (default 1200). Each part is `0x01`, a 16-bit big-endian sequence number, the part index, the part count, then that part of the text.

Radio ports, same keys and FEC 1/2 as MAVLink:

| Port | Direction | Drone unit | Drone UDP |
|---|---|---|---|
| 0x30 (48) | drone to ground | `wfb-control-down.service` (`wfb_tx`) | gateway sends to 5620 |
| 0xB0 (176) | ground to drone | `wfb-control-up.service` (`wfb_rx`) | gateway listens on 5621 |

Ground stations:
- **wfb-probe on the phone:** builds its settings tabs from `config.schema`, with no service-specific code.
- **`tools/wfb-ground.sh`:** runs the ground end on the laptop's adapter; requests go to UDP 5621, replies arrive on 5620.

## The gateway's own settings

`/etc/drone/gateway.yml` holds every key with its default: radio addresses, `state_period_ms`, `request_timeout_ms`. Override it with drop-ins in `/etc/drone/gateway.d/*.yml` (image) or `/var/lib/drone/gateway.d/*.yml` (persistent partition). They apply in file name order, maps merge and values replace.

## Making a service controllable

1. **Interface:** write `drone.<Thing>1.xml` with the settings as writable properties, the status as read-only ones, and the `drone.*` annotations.
2. **Adaptor:** generate it with `sdbus-c++-xml2cpp <xml> --adaptor=<thing>1-adaptor.h` and commit it. Regenerate after every XML change.
3. **Class:** derive `<Thing>DbusControl` from `sdbus::AdaptorInterfaces<drone::<Thing>1_adaptor>`. Its setters check the value, apply it (or hand it to the service's thread) and emit `PropertiesChanged`.
4. **main():** after the service is up, call `sdbus::createSystemBusConnection(ServiceName{"drone.<name>"})`, construct the class and call `enterEventLoopAsync()`. If the bus fails, log it and go on without control.
5. **Recipe:** `DEPENDS += "sdbus-c++"`, link `-lsdbus-c++`, install the XML to `${datadir}/dbus-1/interfaces` and the policy (copy `drone.streamer_service.conf`) to `${datadir}/dbus-1/system.d`, and add `${datadir}/dbus-1` to `FILES`. Add `dbus.service` to the unit's `After=`.

The gateway finds the new service by its bus name, and the phone shows it as a new tab. Nothing else changes.
