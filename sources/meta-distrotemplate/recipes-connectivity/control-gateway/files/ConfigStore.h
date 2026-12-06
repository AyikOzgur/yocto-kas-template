#pragma once
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace control {

using json = nlohmann::json;

/// JSON-RPC error codes (docs/control.md).
enum ErrorCode : int {
    kParseError = -32700,
    kInvalidRequest = -32600,
    kMethodNotFound = -32601,
    kInvalidParams = -32602,
    kInternalError = -32603,
    kUnknownKey = -32001,
    kInvalidValue = -32002,
    kUnavailable = -32003, // the component (behind the gateway) did not answer, or is not there
};

/// An error a method returns to its caller as a JSON-RPC error.
struct RpcError : std::runtime_error {
    RpcError(int code, const std::string &message, json data = nullptr)
        : std::runtime_error(message), code(code), data(std::move(data)) {}
    int code;
    json data;
};

/// When a new value takes effect.
enum class Apply {
    Live,    ///< right away, the component picks it up while running
    Restart, ///< at the next start of the component (component.restart)
};

/// One setting of a component: its key in the YAML config (dotted path, e.g.
/// "encoder.bitrate_kbps"), its type and what values it takes. Types, ranges
/// and apply modes live in code; the values, defaults included, live in the
/// config files only.
struct Param {
    std::string key;
    std::string type; ///< "integer", "number", "boolean" or "string"
    std::string description;
    Apply apply{Apply::Live};
    std::optional<double> minimum;
    std::optional<double> maximum;
    std::vector<std::string> choices; ///< allowed strings, empty: any
    std::string unit;
    /// Extra check of a value of the right type: an error text, empty if fine.
    std::function<std::string(const json &)> check;
};

Param integer(std::string key, long long minimum, long long maximum, std::string unit, Apply apply,
              std::string description);
Param choice(std::string key, std::vector<std::string> choices, Apply apply, std::string description);
Param text(std::string key, Apply apply, std::string description,
           std::function<std::string(const json &)> check = {});
Param boolean(std::string key, Apply apply, std::string description);

/// A component's settings, layered like systemd drop-ins:
///
///   <base>               e.g. /etc/drone/gateway.yml, every key with its default
///   <base without .yml>.d/*.yml          e.g. /etc/drone/gateway.d/10-board.yml
///   <runtime dir>/*.yml                  e.g. /var/lib/drone/gateway.d/90-runtime.yml
///
/// Drop-ins of both directories apply in file name order; a file in the runtime
/// directory masks an /etc one of the same name. Maps merge, values replace.
/// The base and its /etc drop-ins are strict (an unknown key or a bad value is
/// an error: the image is wrong). Files in the runtime directory are lenient
/// (bad entries are logged and skipped), so a broken file in /var never keeps a
/// component from starting.
///
/// set() and reset() write the runtime file (90-runtime.yml) with every key
/// changed at runtime. Thread-safe.
class ConfigStore {
public:
    static constexpr const char *kRuntimeFile = "90-runtime.yml";

    /// Loads all layers. Throws std::runtime_error with the file and key at fault.
    ConfigStore(std::vector<Param> schema, std::string base_path, std::string runtime_dir);

    const std::vector<Param> &params() const { return m_params; }
    const Param *find(const std::string &key) const;

    /// Current value of every key, {"encoder.codec": "h265", ...}.
    json values() const;
    json value(const std::string &key) const;
    template <typename T> T get(const std::string &key) const { return value(key).get<T>(); }

    /// Keys whose value comes from the runtime file.
    std::vector<std::string> overridden() const;

    /// Validates every value first, then stores and persists all of them, or none.
    /// Throws RpcError (kUnknownKey / kInvalidValue / kInternalError).
    /// @return keys whose value changed.
    std::vector<std::string> set(const json &values);

    /// Drops keys (all when empty) from the runtime file: back to the image's value.
    /// @return keys whose value changed.
    std::vector<std::string> reset(const std::vector<std::string> &keys);

    /// The schema: {"type":"object","properties":{key: {...}}}, a JSON Schema subset
    /// plus "x-apply" (live / restart) and "x-unit".
    json schema() const;

private:
    struct Layer {
        std::string name; // file name, sets the order
        std::string path;
        bool runtime_dir{false};
        std::map<std::string, json> values;
    };

    std::vector<Param> m_params;
    std::string m_runtimeDir;
    mutable std::mutex m_mu;
    std::map<std::string, json> m_base;
    std::vector<Layer> m_layers;        // drop-ins in order, the runtime file among them
    std::map<std::string, json> m_runtime; // contents of the runtime file
    std::map<std::string, json> m_values;  // effective

    std::map<std::string, json> compute(const std::map<std::string, json> &runtime) const;
    void persist(const std::map<std::string, json> &runtime) const;
};

/// value checked against param: an error text, empty if fine.
std::string validate(const Param &param, const json &value);

} // namespace control
