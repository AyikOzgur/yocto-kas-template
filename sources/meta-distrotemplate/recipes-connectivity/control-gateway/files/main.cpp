// control-gateway: the drone's services, reachable from the ground station.
//
// Every service is on the system D-Bus as drone.<name>, with its object at /drone/<name>, and
// describes its control with its own interface (drone.Camera1, ...). This gateway finds them,
// reads their interfaces and bridges them to the radio: requests come from the ground over UDP
// (wfb_rx of radio port 0xB0, wfb-control-up.service), replies and notifications go back over
// UDP to wfb_tx (radio port 0x30, wfb-control-down.service). It knows no service: a service's
// settings are the writable properties of its drone.* interfaces, its status the read-only
// ones. The drone.* annotations in the service's installed interface XML
// (/usr/share/dbus-1/interfaces/<interface>.xml) add description, range, unit, choices and
// when a value applies, for the ground station's UI. See docs/control.md.
//
// On the radio, a request names its service in the method: "camera_service/config.set". The id
// is the ground station's and comes back unchanged; a retry with the same id is answered
// from a cache, so a reply lost on the air never makes a call run twice. Once a second a
// "state" notification carries every service's revision and status, the ground station
// fetches the configuration again when a revision changes.
//
// A message longer than radio.max_datagram goes in fragments: 0x01, sequence (2 bytes, big
// endian), index, count, then that part of the JSON text. A datagram starting with '{' is a
// whole message.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <expat.h>
#include <sdbus-c++/sdbus-c++.h>

#include "ConfigStore.h"

using control::Apply;
using control::json;
using Clock = std::chrono::steady_clock;

namespace {

/// Bus names of the services, and the interfaces the gateway uses.
const std::string SERVICE_PREFIX = "drone.";
const std::string INTERFACE_PREFIX = "drone.";
const char *PROPERTIES = "org.freedesktop.DBus.Properties";

std::optional<sockaddr_in> parseAddress(const std::string &text) {
    const size_t colon = text.rfind(':');
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (colon == std::string::npos || inet_pton(AF_INET, text.substr(0, colon).c_str(), &addr.sin_addr) != 1)
        return std::nullopt;
    const int port = std::atoi(text.c_str() + colon + 1);
    if (port <= 0 || port > 65535)
        return std::nullopt;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    return addr;
}

std::string checkAddress(const json &value) {
    return parseAddress(value.get<std::string>()) ? "" : "must be <ip>:<port>";
}

std::vector<control::Param> schema() {
    return {
        control::text("radio.listen", Apply::Restart,
                      "Requests from the ground arrive here (wfb_rx of radio port 0xB0)", checkAddress),
        control::text("radio.send", Apply::Restart,
                      "Replies and state go here (wfb_tx of radio port 0x30)", checkAddress),
        control::integer("radio.max_datagram", 256, 3900, "bytes", Apply::Live,
                         "Longer messages go to the radio in fragments"),
        control::integer("state_period_ms", 200, 10000, "ms", Apply::Live,
                         "How often the state of all services goes to the ground"),
        control::integer("request_timeout_ms", 100, 30000, "ms", Apply::Live,
                         "A service that does not answer in this time fails the request"),
    };
}

std::string dump(const json &message) {
    return message.dump(-1, ' ', false, json::error_handler_t::replace);
}

json errorReply(const json &id, int code, const std::string &message, const json &data = nullptr) {
    json error = {{"code", code}, {"message", message}};
    if (!data.is_null())
        error["data"] = data;
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", error}};
}

long long msSince(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

bool startsWith(const std::string &text, const std::string &prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

/// Joins fragmented radio messages.
class Reassembler {
public:
    /// @return the whole message once complete.
    std::optional<std::string> add(const uint8_t *data, size_t size) {
        if (size > 0 && data[0] == '{')
            return std::string(reinterpret_cast<const char *>(data), size);
        if (size < 5 || data[0] != 0x01 || data[4] == 0 || data[3] >= data[4])
            return std::nullopt;
        const uint16_t seq = static_cast<uint16_t>(data[1] << 8 | data[2]);
        Partial &p = m_partial[seq];
        if (p.parts.size() != data[4]) {
            p.parts.assign(data[4], {});
            p.have.assign(data[4], false);
            p.started = Clock::now();
        }
        p.parts[data[3]].assign(reinterpret_cast<const char *>(data + 5), size - 5);
        p.have[data[3]] = true;
        if (std::find(p.have.begin(), p.have.end(), false) != p.have.end()) {
            expire();
            return std::nullopt;
        }
        std::string whole;
        for (const auto &part : p.parts)
            whole += part;
        m_partial.erase(seq);
        return whole;
    }

private:
    struct Partial {
        std::vector<std::string> parts;
        std::vector<bool> have;
        Clock::time_point started;
    };
    std::map<uint16_t, Partial> m_partial;

    void expire() {
        for (auto it = m_partial.begin(); it != m_partial.end();)
            it = msSince(it->second.started) > 5000 ? m_partial.erase(it) : std::next(it);
    }
};

/// A property of a service's drone.* interface.
struct Property {
    std::string name;
    std::string interface;
    std::string signature;
    bool writable{false};
    std::map<std::string, std::string> annotations;
};

/// The properties of the drone.* interfaces in an introspection XML, in document order.
std::vector<Property> parseInterfaces(const std::string &xml) {
    struct State {
        std::vector<Property> properties;
        std::string interface; // the drone.* interface being read, empty outside one
        bool in_property{false};
    } state;

    XML_Parser parser = XML_ParserCreate(nullptr);
    XML_SetUserData(parser, &state);
    XML_SetElementHandler(
        parser,
        [](void *data, const XML_Char *element, const XML_Char **attrs) {
            auto &s = *static_cast<State *>(data);
            std::map<std::string, std::string> a;
            for (int i = 0; attrs[i]; i += 2)
                a[attrs[i]] = attrs[i + 1];
            const std::string name = element;
            if (name == "interface") {
                s.interface = startsWith(a["name"], INTERFACE_PREFIX) ? a["name"] : "";
            } else if (name == "property" && !s.interface.empty()) {
                s.properties.push_back({a["name"], s.interface, a["type"], a["access"] != "read", {}});
                s.in_property = true;
            } else if (name == "annotation" && s.in_property) {
                s.properties.back().annotations[a["name"]] = a["value"];
            }
        },
        [](void *data, const XML_Char *element) {
            auto &s = *static_cast<State *>(data);
            const std::string name = element;
            if (name == "interface")
                s.interface.clear();
            else if (name == "property")
                s.in_property = false;
        });
    const bool ok = XML_Parse(parser, xml.data(), static_cast<int>(xml.size()), XML_TRUE) == XML_STATUS_OK;
    XML_ParserFree(parser);
    return ok ? state.properties : std::vector<Property>{};
}

/// JSON Schema type of a D-Bus signature, empty for types the ground station can not edit.
std::string jsonType(const std::string &signature) {
    if (signature.size() != 1)
        return "";
    switch (signature[0]) {
    case 'y': case 'n': case 'q': case 'i': case 'u': case 'x': case 't':
        return "integer";
    case 'd':
        return "number";
    case 'b':
        return "boolean";
    case 's':
        return "string";
    }
    return "";
}

json toJson(const sdbus::Variant &v) {
    const std::string type = v.peekValueType();
    if (type == "y") return v.get<uint8_t>();
    if (type == "n") return v.get<int16_t>();
    if (type == "q") return v.get<uint16_t>();
    if (type == "i") return v.get<int32_t>();
    if (type == "u") return v.get<uint32_t>();
    if (type == "x") return v.get<int64_t>();
    if (type == "t") return v.get<uint64_t>();
    if (type == "d") return v.get<double>();
    if (type == "b") return v.get<bool>();
    if (type == "s") return v.get<std::string>();
    return "<" + type + ">"; // not shown as a value
}

template <typename T> std::optional<sdbus::Variant> integerVariant(const json &value) {
    long long i = 0;
    if (value.is_number_unsigned()) {
        const auto u = value.get<unsigned long long>();
        if (u > static_cast<unsigned long long>(std::numeric_limits<T>::max()))
            return std::nullopt;
        return sdbus::Variant(static_cast<T>(u));
    }
    if (value.is_number_integer())
        i = value.get<long long>();
    else if (value.is_number_float() && std::floor(value.get<double>()) == value.get<double>())
        i = static_cast<long long>(value.get<double>());
    else
        return std::nullopt;
    if (i < static_cast<long long>(std::numeric_limits<T>::min()) ||
        (i > 0 && static_cast<unsigned long long>(i) > static_cast<unsigned long long>(std::numeric_limits<T>::max())))
        return std::nullopt;
    return sdbus::Variant(static_cast<T>(i));
}

/// The value as the property's D-Bus type, nullopt if it does not fit.
std::optional<sdbus::Variant> toVariant(const json &value, const std::string &signature) {
    switch (signature.empty() ? '\0' : signature[0]) {
    case 'y': return integerVariant<uint8_t>(value);
    case 'n': return integerVariant<int16_t>(value);
    case 'q': return integerVariant<uint16_t>(value);
    case 'i': return integerVariant<int32_t>(value);
    case 'u': return integerVariant<uint32_t>(value);
    case 'x': return integerVariant<int64_t>(value);
    case 't': return integerVariant<uint64_t>(value);
    case 'd':
        return value.is_number() ? std::optional<sdbus::Variant>(sdbus::Variant(value.get<double>())) : std::nullopt;
    case 'b':
        return value.is_boolean() ? std::optional<sdbus::Variant>(sdbus::Variant(value.get<bool>())) : std::nullopt;
    case 's':
        return value.is_string() ? std::optional<sdbus::Variant>(sdbus::Variant(value.get<std::string>())) : std::nullopt;
    }
    return std::nullopt;
}

/// "200..20000" -> {200, 20000}.
std::optional<std::pair<double, double>> parseRange(const std::string &text) {
    const size_t dots = text.find("..");
    if (dots == std::string::npos)
        return std::nullopt;
    try {
        return std::make_pair(std::stod(text.substr(0, dots)), std::stod(text.substr(dots + 2)));
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::string readFile(const std::string &path) {
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

/// A service on the bus: drone.<name>, its object at /drone/<name>.
struct Service {
    std::string name;
    std::string owner;  ///< its unique bus name, empty while it is not running
    uint32_t boot{0};   ///< from the unique name: changes when the service starts again
    long long rev{0};   ///< counts the property changes the gateway saw
    std::unique_ptr<sdbus::IProxy> proxy;
    bool introspected{false};
    std::vector<Property> properties;
    json values = json::object(); ///< last known value of every property

    const Property *property(const std::string &key) const {
        for (const auto &p : properties)
            if (p.name == key)
                return &p;
        return nullptr;
    }
};

/// A request from the ground being worked on.
struct Pending {
    json ground_id;
    std::string cache_key;
    std::string service;
    Clock::time_point deadline;
};

class Gateway {
public:
    Gateway(control::ConfigStore &config, sdbus::IConnection &bus, std::string interfaces_dir)
        : m_config(config), m_bus(bus), m_interfacesDir(std::move(interfaces_dir)) {}

    bool open() {
        const auto listen = parseAddress(m_config.get<std::string>("radio.listen"));
        const auto send = parseAddress(m_config.get<std::string>("radio.send"));
        m_udp = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (m_udp < 0 || ::bind(m_udp, reinterpret_cast<const sockaddr *>(&*listen), sizeof(*listen)) < 0) {
            std::cerr << "cannot listen on " << m_config.get<std::string>("radio.listen") << ": "
                      << std::strerror(errno) << std::endl;
            return false;
        }
        m_send = *send;
        std::cout << "Radio: requests on udp://" << m_config.get<std::string>("radio.listen") << ", replies to udp://"
                  << m_config.get<std::string>("radio.send") << std::endl;
        return true;
    }

    /// Finds the drone.* services on the bus and follows them coming and going.
    void watchBus() {
        m_busProxy = sdbus::createProxy(m_bus, sdbus::ServiceName{"org.freedesktop.DBus"},
                                        sdbus::ObjectPath{"/org/freedesktop/DBus"});
        m_busProxy->uponSignal("NameOwnerChanged")
            .onInterface("org.freedesktop.DBus")
            .call([this](const std::string &name, const std::string & /*old_owner*/, const std::string &new_owner) {
                if (startsWith(name, SERVICE_PREFIX))
                    serviceOwner(name.substr(SERVICE_PREFIX.size()), new_owner);
            });
        m_systemd = sdbus::createProxy(m_bus, sdbus::ServiceName{"org.freedesktop.systemd1"},
                                       sdbus::ObjectPath{"/org/freedesktop/systemd1"});

        std::vector<std::string> names;
        m_busProxy->callMethod("ListNames").onInterface("org.freedesktop.DBus").storeResultsTo(names);
        for (const auto &name : names) {
            if (!startsWith(name, SERVICE_PREFIX))
                continue;
            try {
                std::string owner;
                m_busProxy->callMethod("GetNameOwner").onInterface("org.freedesktop.DBus").withArguments(name)
                    .storeResultsTo(owner);
                serviceOwner(name.substr(SERVICE_PREFIX.size()), owner);
            } catch (const sdbus::Error &) {
                // Gone between ListNames and GetNameOwner.
            }
        }
    }

    void run() {
        auto last_state = Clock::now();
        for (;;) {
            const auto bus = m_bus.getEventLoopPollData();
            pollfd fds[3] = {{m_udp, POLLIN, 0}, {bus.fd, bus.events, 0}, {bus.eventFd, POLLIN, 0}};
            const int period = m_config.get<int>("state_period_ms");
            int timeout = static_cast<int>(std::max(0LL, period - msSince(last_state)));
            const int bus_timeout = bus.getPollTimeout();
            if (bus_timeout >= 0)
                timeout = std::min(timeout, bus_timeout);
            ::poll(fds, 3, timeout);

            if (fds[0].revents & POLLIN)
                readRadio();
            while (m_bus.processPendingEvent()) {
            }
            expirePending();

            if (msSince(last_state) >= period) {
                refresh();
                sendState();
                last_state = Clock::now();
            }
        }
    }

private:
    control::ConfigStore &m_config;
    sdbus::IConnection &m_bus;
    std::string m_interfacesDir;
    std::unique_ptr<sdbus::IProxy> m_busProxy;
    std::unique_ptr<sdbus::IProxy> m_systemd;
    std::map<std::string, std::unique_ptr<sdbus::IProxy>> m_units; // systemd unit objects, by path
    int m_udp{-1};
    sockaddr_in m_send{};
    Reassembler m_reassembler;
    uint16_t m_fragmentSeq{0};
    std::map<std::string, Service> m_services;
    std::map<std::string, Pending> m_inFlight;                                   // ground id -> request
    std::map<std::string, std::pair<Clock::time_point, std::string>> m_replies; // ground id -> reply

    std::chrono::milliseconds timeout() const {
        return std::chrono::milliseconds(m_config.get<int>("request_timeout_ms"));
    }

    /// The service, if it is still the same process.
    Service *find(const std::string &name, const std::string &owner) {
        const auto it = m_services.find(name);
        return it != m_services.end() && !owner.empty() && it->second.owner == owner ? &it->second : nullptr;
    }

    void serviceOwner(const std::string &name, const std::string &owner) {
        Service &s = m_services[name];
        s.name = name;
        if (!s.owner.empty())
            std::cout << "Gone: " << name << std::endl;
        s.owner = owner;
        s.proxy.reset();
        s.introspected = false;
        s.properties.clear();
        s.values = json::object();
        if (owner.empty())
            return;

        s.boot = static_cast<uint32_t>(std::hash<std::string>{}(owner) & 0x7fffffff);
        s.rev++;
        s.proxy = sdbus::createProxy(m_bus, sdbus::ServiceName{SERVICE_PREFIX + name},
                                     sdbus::ObjectPath{"/drone/" + name});
        s.proxy->uponSignal("PropertiesChanged")
            .onInterface(PROPERTIES)
            .call([this, name](const std::string &interface, const std::map<std::string, sdbus::Variant> &changed,
                               const std::vector<std::string> & /*invalidated*/) {
                onPropertiesChanged(name, interface, changed);
            });
        std::cout << "Found " << name << " (" << owner << ")" << std::endl;
        introspect(name);
    }

    /// Reads the service's interfaces from the service, and the UI hints from its installed XML.
    void introspect(const std::string &name) {
        Service &s = m_services[name];
        s.proxy->callMethodAsync("Introspect")
            .onInterface("org.freedesktop.DBus.Introspectable")
            .withTimeout(timeout())
            .uponReplyInvoke([this, name, owner = s.owner](std::optional<sdbus::Error> error, std::string xml) {
                Service *s = find(name, owner);
                if (!s)
                    return;
                if (error) {
                    std::cerr << name << ": " << error->getMessage() << std::endl;
                    return; // refresh() tries again
                }
                s->properties = parseInterfaces(xml);
                std::set<std::string> interfaces;
                for (const auto &p : s->properties)
                    interfaces.insert(p.interface);
                // The service reports its properties sorted by name; the installed XML has
                // them in the author's order, and the hints.
                std::map<std::string, size_t> position;
                for (const auto &interface : interfaces) {
                    const std::string path = m_interfacesDir + "/" + interface + ".xml";
                    for (const auto &installed : parseInterfaces(readFile(path))) {
                        position.emplace(installed.interface + "." + installed.name, position.size());
                        for (auto &p : s->properties)
                            if (p.interface == installed.interface && p.name == installed.name)
                                p.annotations = installed.annotations;
                    }
                }
                std::stable_sort(s->properties.begin(), s->properties.end(), [&](const Property &a, const Property &b) {
                    const auto pa = position.find(a.interface + "." + a.name);
                    const auto pb = position.find(b.interface + "." + b.name);
                    return (pa != position.end() ? pa->second : position.size()) <
                           (pb != position.end() ? pb->second : position.size());
                });
                s->introspected = true;
                fetchValues(name, nullptr);
            });
    }

    /// Reads every property of the service's drone.* interfaces into its values, then calls
    /// done with an error text, empty when all went well.
    void fetchValues(const std::string &name, std::function<void(const std::string &)> done) {
        Service &s = m_services[name];
        std::set<std::string> interfaces;
        for (const auto &p : s.properties)
            interfaces.insert(p.interface);
        if (interfaces.empty()) {
            if (done)
                done("");
            return;
        }
        auto remaining = std::make_shared<size_t>(interfaces.size());
        auto failure = std::make_shared<std::string>();
        for (const auto &interface : interfaces) {
            s.proxy->callMethodAsync("GetAll")
                .onInterface(PROPERTIES)
                .withTimeout(timeout())
                .withArguments(interface)
                .uponReplyInvoke([this, name, owner = s.owner, remaining, failure,
                                  done](std::optional<sdbus::Error> error, std::map<std::string, sdbus::Variant> values) {
                    Service *s = find(name, owner);
                    if (error && failure->empty())
                        *failure = error->getMessage();
                    else if (!s && failure->empty())
                        *failure = name + " went away";
                    if (s && !error)
                        for (const auto &[key, value] : values)
                            s->values[key] = toJson(value);
                    if (--*remaining == 0 && done)
                        done(*failure);
                });
        }
    }

    void onPropertiesChanged(const std::string &name, const std::string &interface,
                             const std::map<std::string, sdbus::Variant> &changed) {
        const auto it = m_services.find(name);
        if (it == m_services.end() || it->second.owner.empty() || !startsWith(interface, INTERFACE_PREFIX))
            return;
        Service &s = it->second;
        json values = json::object();
        for (const auto &[key, value] : changed)
            s.values[key] = values[key] = toJson(value);
        s.rev++;
        // Straight to the ground, the state only follows within a period.
        sendRadio(dump({{"jsonrpc", "2.0"},
                        {"method", name + "/config.changed"},
                        {"params", {{"rev", s.rev}, {"boot", s.boot}, {"values", values}}}}));
    }

    /// Once a period: status values that change without a signal, and services whose
    /// introspection failed.
    void refresh() {
        for (auto &[name, s] : m_services) {
            if (s.owner.empty())
                continue;
            if (!s.introspected)
                introspect(name);
            else
                fetchValues(name, nullptr);
        }
    }

    /// config.schema: the writable properties, with the hints of the installed XML.
    json settingsSchema(const Service &s) const {
        json properties = json::object();
        json order = json::array();
        for (const auto &p : s.properties) {
            const std::string type = jsonType(p.signature);
            if (!p.writable || type.empty())
                continue;
            json item = {{"type", type}, {"x-apply", "live"}};
            for (const auto &[annotation, value] : p.annotations) {
                if (annotation == "drone.Description") {
                    item["description"] = value;
                } else if (annotation == "drone.Unit") {
                    item["x-unit"] = value;
                } else if (annotation == "drone.Apply") {
                    item["x-apply"] = value;
                } else if (annotation == "drone.Range") {
                    if (const auto range = parseRange(value)) {
                        item["minimum"] = type == "integer" ? json(static_cast<long long>(range->first)) : json(range->first);
                        item["maximum"] = type == "integer" ? json(static_cast<long long>(range->second)) : json(range->second);
                    }
                } else if (annotation == "drone.Choices") {
                    json choices = json::array();
                    std::stringstream list(value);
                    for (std::string choice; std::getline(list, choice, ',');)
                        choices.push_back(choice);
                    item["enum"] = choices;
                }
            }
            properties[p.name] = item;
            order.push_back(p.name);
        }
        return {{"type", "object"}, {"properties", properties}, {"x-order", order}};
    }

    /// config.get: the values of the writable properties.
    json settingsValues(const Service &s) const {
        json values = json::object();
        for (const auto &p : s.properties)
            if (p.writable && !jsonType(p.signature).empty() && s.values.contains(p.name))
                values[p.name] = s.values[p.name];
        return {{"rev", s.rev},
                {"boot", s.boot},
                {"values", values},
                {"overridden", json::array()},
                {"pending_restart", json::array()}};
    }

    /// The read-only properties.
    json status(const Service &s) const {
        json status = json::object();
        for (const auto &p : s.properties)
            if (!p.writable && s.values.contains(p.name))
                status[p.name] = s.values[p.name];
        return status;
    }

    /// config.set: one property Set per key, in the order given. Stops at the first error.
    struct SetJob {
        Pending pending;
        std::string owner;
        std::vector<std::pair<const Property *, sdbus::Variant>> items;
        size_t next{0};
        json changed = json::array();
        json restart = json::array();
    };

    void setValues(const Pending &pending, Service &s, const json &values) {
        auto job = std::make_shared<SetJob>();
        job->pending = pending;
        job->owner = s.owner;
        if (!values.is_object()) {
            answerError(pending, control::kInvalidParams, "values must be an object");
            return;
        }
        for (const auto &[key, value] : values.items()) {
            const Property *p = s.property(key);
            if (!p || !p->writable) {
                answerError(pending, control::kUnknownKey, "no setting " + key, {{"key", key}});
                return;
            }
            auto variant = toVariant(value, p->signature);
            if (!variant) {
                answerError(pending, control::kInvalidValue, key + ": wrong type",
                            {{"key", key}, {"reason", "must be " + jsonType(p->signature)}});
                return;
            }
            job->items.emplace_back(p, std::move(*variant));
        }
        setNext(job);
    }

    void setNext(const std::shared_ptr<SetJob> &job) {
        Service *s = find(job->pending.service, job->owner);
        if (!s)
            return; // expirePending() answers
        if (job->next == job->items.size()) {
            answer(job->pending, {{"rev", s->rev},
                                  {"changed", job->changed},
                                  {"restart_required", job->restart},
                                  {"pending_restart", json::array()}});
            return;
        }
        const auto &[property, value] = job->items[job->next];
        s->proxy->callMethodAsync("Set")
            .onInterface(PROPERTIES)
            .withTimeout(timeout())
            .withArguments(property->interface, property->name, value)
            .uponReplyInvoke([this, job](std::optional<sdbus::Error> error) {
                const Property *property = job->items[job->next].first;
                if (error) {
                    answerError(job->pending, control::kInvalidValue, property->name + ": " + error->getMessage(),
                                {{"key", property->name}, {"reason", error->getMessage()}});
                    return;
                }
                job->changed.push_back(property->name);
                const auto apply = property->annotations.find("drone.Apply");
                if (apply != property->annotations.end() && apply->second == "restart")
                    job->restart.push_back(property->name);
                job->next++;
                setNext(job);
            });
    }

    /// component.restart: systemd restarts the unit the service runs in.
    void restartService(const Pending &pending) {
        m_busProxy->callMethodAsync("GetConnectionUnixProcessID")
            .onInterface("org.freedesktop.DBus")
            .withTimeout(timeout())
            .withArguments(SERVICE_PREFIX + pending.service)
            .uponReplyInvoke([this, pending](std::optional<sdbus::Error> error, uint32_t pid) {
                if (error) {
                    answerError(pending, control::kUnavailable, error->getMessage());
                    return;
                }
                m_systemd->callMethodAsync("GetUnitByPID")
                    .onInterface("org.freedesktop.systemd1.Manager")
                    .withTimeout(timeout())
                    .withArguments(pid)
                    .uponReplyInvoke([this, pending](std::optional<sdbus::Error> error, sdbus::ObjectPath unit) {
                        if (error) {
                            answerError(pending, control::kUnavailable, "not run by systemd: " + error->getMessage());
                            return;
                        }
                        auto &proxy = m_units[unit];
                        if (!proxy)
                            proxy = sdbus::createProxy(m_bus, sdbus::ServiceName{"org.freedesktop.systemd1"}, unit);
                        proxy->callMethodAsync("Restart")
                            .onInterface("org.freedesktop.systemd1.Unit")
                            .withTimeout(timeout())
                            .withArguments(std::string("replace"))
                            .uponReplyInvoke([this, pending](std::optional<sdbus::Error> error, sdbus::ObjectPath) {
                                if (error)
                                    answerError(pending, control::kUnavailable, error->getMessage());
                                else
                                    answer(pending, json::object());
                            });
                    });
            });
    }

    void answer(const Pending &p, const json &result) {
        if (!p.ground_id.is_null() && m_inFlight.count(p.cache_key))
            replyToGround(p, {{"jsonrpc", "2.0"}, {"id", p.ground_id}, {"result", result}});
    }

    void answerError(const Pending &p, int code, const std::string &message, const json &data = nullptr) {
        if (!p.ground_id.is_null() && m_inFlight.count(p.cache_key))
            replyToGround(p, errorReply(p.ground_id, code, message, data));
    }

    void expirePending() {
        for (auto it = m_inFlight.begin(); it != m_inFlight.end();) {
            if (Clock::now() > it->second.deadline) {
                const Pending p = it->second;
                ++it;
                answerError(p, control::kUnavailable, p.service + " did not answer");
            } else {
                ++it;
            }
        }
        for (auto it = m_replies.begin(); it != m_replies.end();)
            it = msSince(it->second.first) > 30000 ? m_replies.erase(it) : std::next(it);
    }

    void replyToGround(const Pending &p, const json &reply) {
        const std::string text = dump(reply);
        sendRadio(text);
        m_inFlight.erase(p.cache_key);
        m_replies[p.cache_key] = {Clock::now(), text};
    }

    void readRadio() {
        uint8_t buffer[65536];
        for (;;) {
            const ssize_t n = ::recv(m_udp, buffer, sizeof(buffer), 0);
            if (n < 0)
                return;
            if (auto text = m_reassembler.add(buffer, static_cast<size_t>(n)))
                onGround(*text);
        }
    }

    void onGround(const std::string &text) {
        const json request = json::parse(text, nullptr, false);
        if (!request.is_object() || !request.contains("method") || !request["method"].is_string())
            return; // nothing to answer to
        const bool has_id = request.contains("id") && !request["id"].is_null();
        if (!has_id)
            return; // every call has a result, a notification would lose it
        const json id = request["id"];
        const std::string key = id.dump();
        const std::string method = request["method"];
        Pending pending{id, key, "", Clock::now() + timeout()};

        if (const auto cached = m_replies.find(key); cached != m_replies.end()) {
            sendRadio(cached->second.second); // the reply got lost on the way down
            return;
        }
        if (m_inFlight.count(key))
            return; // a retry of what is still running
        m_inFlight[key] = pending;

        if (method == "gateway/list") {
            json services = json::array();
            for (const auto &[name, s] : m_services)
                services.push_back({{"name", name}, {"up", !s.owner.empty()}, {"rev", s.rev}, {"boot", s.boot}});
            answer(pending, {{"components", services}});
            return;
        }
        const size_t slash = method.find('/');
        if (slash == std::string::npos || slash == 0) {
            answerError(pending, control::kMethodNotFound, "method must be <service>/<method>");
            return;
        }
        pending.service = m_inFlight[key].service = method.substr(0, slash);
        const std::string call = method.substr(slash + 1);
        const auto it = m_services.find(pending.service);
        if (it == m_services.end() || it->second.owner.empty() || !it->second.introspected) {
            answerError(pending, control::kUnavailable, "no service " + pending.service);
            return;
        }
        Service &s = it->second;
        const json params = request.value("params", json::object());

        if (call == "config.schema") {
            answer(pending, settingsSchema(s));
        } else if (call == "config.get") {
            fetchValues(s.name, [this, pending, owner = s.owner](const std::string &error) {
                Service *s = find(pending.service, owner);
                if (!error.empty() || !s)
                    answerError(pending, control::kUnavailable, error.empty() ? "went away" : error);
                else
                    answer(pending, settingsValues(*s));
            });
        } else if (call == "config.set") {
            setValues(pending, s, params.value("values", json::object()));
        } else if (call == "component.restart") {
            restartService(pending);
        } else {
            answerError(pending, control::kMethodNotFound, call + " is not supported");
        }
    }

    void sendState() {
        json services = json::object();
        for (const auto &[name, s] : m_services) {
            const bool up = !s.owner.empty();
            services[name] = {{"up", up},
                              {"rev", up ? json(s.rev) : json(nullptr)},
                              {"boot", up ? json(s.boot) : json(nullptr)},
                              {"status", status(s)}};
        }
        sendRadio(dump({{"jsonrpc", "2.0"}, {"method", "state"}, {"params", {{"components", services}}}}));
    }

    void sendRadio(const std::string &text) {
        const size_t max = static_cast<size_t>(m_config.get<int>("radio.max_datagram"));
        const auto sendDatagram = [&](const void *data, size_t size) {
            ::sendto(m_udp, data, size, 0, reinterpret_cast<const sockaddr *>(&m_send), sizeof(m_send));
        };
        if (text.size() <= max) {
            sendDatagram(text.data(), text.size());
            return;
        }
        const size_t chunk = max - 5;
        const size_t count = (text.size() + chunk - 1) / chunk;
        if (count > 255) {
            std::cerr << "message of " << text.size() << " bytes too long for the radio" << std::endl;
            return;
        }
        const uint16_t seq = m_fragmentSeq++;
        std::vector<uint8_t> datagram;
        for (size_t i = 0; i < count; i++) {
            const size_t start = i * chunk;
            const size_t size = std::min(chunk, text.size() - start);
            datagram = {0x01, static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq), static_cast<uint8_t>(i),
                        static_cast<uint8_t>(count)};
            datagram.insert(datagram.end(), text.begin() + start, text.begin() + start + size);
            sendDatagram(datagram.data(), datagram.size());
        }
    }
};

} // namespace

int main(int argc, char **argv) {
    std::string config_path = "/etc/drone/gateway.yml";
    std::string runtime_dir = "/var/lib/drone/gateway.d";
    std::string interfaces_dir = "/usr/share/dbus-1/interfaces";
    bool session_bus = false;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--runtime-dir" && i + 1 < argc) {
            runtime_dir = argv[++i];
        } else if (arg == "--interfaces-dir" && i + 1 < argc) {
            interfaces_dir = argv[++i];
        } else if (arg == "--session-bus") {
            session_bus = true;
        } else {
            std::cout << "Usage: " << argv[0]
                      << " [--config <base .yml>] [--runtime-dir <dir>] [--interfaces-dir <dir>] [--session-bus]"
                      << std::endl;
            return 1;
        }
    }
    try {
        control::ConfigStore config(schema(), config_path, runtime_dir);
        auto bus = session_bus ? sdbus::createSessionBusConnection() : sdbus::createSystemBusConnection();
        Gateway gateway(config, *bus, interfaces_dir);
        if (!gateway.open())
            return 1;
        gateway.watchBus();
        gateway.run();
    } catch (const std::exception &e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
    return 0;
}
