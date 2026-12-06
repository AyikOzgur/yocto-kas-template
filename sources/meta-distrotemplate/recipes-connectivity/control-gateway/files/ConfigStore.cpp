#include "ConfigStore.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <set>

#include <fcntl.h>
#include <unistd.h>

#include <yaml-cpp/yaml.h>

namespace fs = std::filesystem;

namespace control {

Param integer(std::string key, long long minimum, long long maximum, std::string unit, Apply apply,
              std::string description) {
    Param p;
    p.key = std::move(key);
    p.type = "integer";
    p.minimum = static_cast<double>(minimum);
    p.maximum = static_cast<double>(maximum);
    p.unit = std::move(unit);
    p.apply = apply;
    p.description = std::move(description);
    return p;
}

Param choice(std::string key, std::vector<std::string> choices, Apply apply, std::string description) {
    Param p;
    p.key = std::move(key);
    p.type = "string";
    p.choices = std::move(choices);
    p.apply = apply;
    p.description = std::move(description);
    return p;
}

Param text(std::string key, Apply apply, std::string description, std::function<std::string(const json &)> check) {
    Param p;
    p.key = std::move(key);
    p.type = "string";
    p.apply = apply;
    p.description = std::move(description);
    p.check = std::move(check);
    return p;
}

Param boolean(std::string key, Apply apply, std::string description) {
    Param p;
    p.key = std::move(key);
    p.type = "boolean";
    p.apply = apply;
    p.description = std::move(description);
    return p;
}

std::string validate(const Param &param, const json &value) {
    if (param.type == "integer") {
        if (!value.is_number_integer())
            return "must be an integer";
    } else if (param.type == "number") {
        if (!value.is_number())
            return "must be a number";
    } else if (param.type == "boolean") {
        if (!value.is_boolean())
            return "must be true or false";
    } else if (param.type == "string") {
        if (!value.is_string())
            return "must be a string";
    }
    if (value.is_number()) {
        const double v = value.get<double>();
        const auto text = [&](double limit) {
            return param.type == "integer" ? std::to_string(static_cast<long long>(limit)) : json(limit).dump();
        };
        if (param.minimum && v < *param.minimum)
            return "must be at least " + text(*param.minimum);
        if (param.maximum && v > *param.maximum)
            return "must be at most " + text(*param.maximum);
    }
    if (value.is_string() && !param.choices.empty() &&
        std::find(param.choices.begin(), param.choices.end(), value.get<std::string>()) == param.choices.end()) {
        std::string list;
        for (const auto &c : param.choices)
            list += (list.empty() ? "" : ", ") + c;
        return "must be one of " + list;
    }
    if (param.check)
        return param.check(value);
    return {};
}

namespace {

/// Every leaf of a YAML mapping under its dotted path.
void flatten(const YAML::Node &node, const std::string &prefix, std::vector<std::pair<std::string, YAML::Node>> &out) {
    for (const auto &kv : node) {
        const std::string key = prefix.empty() ? kv.first.as<std::string>() : prefix + "." + kv.first.as<std::string>();
        if (kv.second.IsMap())
            flatten(kv.second, key, out);
        else
            out.emplace_back(key, kv.second);
    }
}

json fromYaml(const Param &param, const YAML::Node &node) {
    if (node.IsNull() && param.type == "string")
        return "";
    if (!node.IsScalar())
        throw std::runtime_error("must be a single value");
    try {
        if (param.type == "integer")
            return node.as<long long>();
        if (param.type == "number")
            return node.as<double>();
        if (param.type == "boolean")
            return node.as<bool>();
        return node.as<std::string>();
    } catch (const YAML::Exception &) {
        throw std::runtime_error("'" + node.Scalar() + "' is not a valid " + param.type);
    }
}

void emit(YAML::Emitter &out, const json &value) {
    if (value.is_object()) {
        out << YAML::BeginMap;
        for (const auto &[key, child] : value.items()) {
            out << YAML::Key << key << YAML::Value;
            emit(out, child);
        }
        out << YAML::EndMap;
    } else if (value.is_boolean()) {
        out << value.get<bool>();
    } else if (value.is_number_integer()) {
        out << value.get<long long>();
    } else if (value.is_number()) {
        out << value.get<double>();
    } else if (value.is_string()) {
        out << YAML::DoubleQuoted << value.get<std::string>();
    } else {
        out << YAML::Null;
    }
}

/// .yml / .yaml files in dir by name.
std::vector<fs::path> yamlFiles(const fs::path &dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        const auto ext = entry.path().extension();
        if (entry.is_regular_file() && (ext == ".yml" || ext == ".yaml"))
            files.push_back(entry.path());
    }
    return files;
}

} // namespace

ConfigStore::ConfigStore(std::vector<Param> schema, std::string base_path, std::string runtime_dir)
    : m_params(std::move(schema)), m_runtimeDir(std::move(runtime_dir)) {
    std::set<std::string> keys;
    for (const auto &p : m_params)
        if (!keys.insert(p.key).second)
            throw std::runtime_error("schema: duplicate key " + p.key);

    // The base: every key, nothing else, every value valid.
    YAML::Node root;
    try {
        root = YAML::LoadFile(base_path);
    } catch (const YAML::Exception &e) {
        throw std::runtime_error(base_path + ": " + e.what());
    }
    if (!root.IsMap())
        throw std::runtime_error(base_path + ": must be a mapping");
    std::vector<std::pair<std::string, YAML::Node>> leaves;
    flatten(root, "", leaves);
    for (const auto &[key, node] : leaves) {
        const Param *p = find(key);
        if (!p)
            throw std::runtime_error(base_path + ": unknown key " + key);
        try {
            json v = fromYaml(*p, node);
            if (const std::string error = validate(*p, v); !error.empty())
                throw std::runtime_error(error);
            m_base[key] = std::move(v);
        } catch (const std::exception &e) {
            throw std::runtime_error(base_path + ": " + key + ": " + e.what());
        }
    }
    for (const auto &p : m_params)
        if (!m_base.count(p.key))
            throw std::runtime_error(base_path + ": missing key " + p.key);

    // Drop-ins: /etc (strict) and the runtime directory (lenient, masks /etc by name).
    std::map<std::string, std::pair<fs::path, bool>> files;
    for (const auto &f : yamlFiles(fs::path(base_path).replace_extension(".d")))
        files[f.filename().string()] = {f, false};
    for (const auto &f : yamlFiles(m_runtimeDir))
        files[f.filename().string()] = {f, true};
    // The runtime file has its place in the order even before it exists.
    files.emplace(kRuntimeFile, std::make_pair(fs::path(m_runtimeDir) / kRuntimeFile, true));

    for (const auto &[name, entry] : files) {
        const auto &[path, lenient] = entry;
        Layer layer{name, path.string(), lenient, {}};
        const auto complain = [&](const std::string &what) {
            if (!lenient)
                throw std::runtime_error(layer.path + ": " + what);
            std::cerr << "[config] " << layer.path << ": " << what << ", ignored" << std::endl;
        };
        if (fs::exists(path)) {
            YAML::Node overlay;
            try {
                overlay = YAML::LoadFile(layer.path);
            } catch (const YAML::Exception &e) {
                complain(e.what());
            }
            if (overlay && !overlay.IsNull() && !overlay.IsMap())
                complain("must be a mapping");
            leaves.clear();
            if (overlay.IsMap())
                flatten(overlay, "", leaves);
            for (const auto &[key, node] : leaves) {
                const Param *p = find(key);
                if (!p) {
                    complain("unknown key " + key);
                    continue;
                }
                try {
                    json v = fromYaml(*p, node);
                    if (const std::string error = validate(*p, v); !error.empty())
                        throw std::runtime_error(error);
                    layer.values[key] = std::move(v);
                } catch (const std::exception &e) {
                    complain(key + ": " + e.what());
                }
            }
            if (!leaves.empty())
                std::cout << "[config] layered " << layer.path << std::endl;
        }
        if (lenient && name == kRuntimeFile)
            m_runtime = layer.values;
        m_layers.push_back(std::move(layer));
    }
    m_values = compute(m_runtime);
}

const Param *ConfigStore::find(const std::string &key) const {
    for (const auto &p : m_params)
        if (p.key == key)
            return &p;
    return nullptr;
}

std::map<std::string, json> ConfigStore::compute(const std::map<std::string, json> &runtime) const {
    std::map<std::string, json> values = m_base;
    for (const auto &layer : m_layers) {
        const bool is_runtime = layer.runtime_dir && layer.name == kRuntimeFile;
        for (const auto &[key, value] : is_runtime ? runtime : layer.values)
            values[key] = value;
    }
    return values;
}

json ConfigStore::values() const {
    std::lock_guard<std::mutex> lock(m_mu);
    json out = json::object();
    for (const auto &[key, value] : m_values)
        out[key] = value;
    return out;
}

json ConfigStore::value(const std::string &key) const {
    std::lock_guard<std::mutex> lock(m_mu);
    const auto it = m_values.find(key);
    if (it == m_values.end())
        throw std::out_of_range("config: no key " + key);
    return it->second;
}

std::vector<std::string> ConfigStore::overridden() const {
    std::lock_guard<std::mutex> lock(m_mu);
    std::vector<std::string> keys;
    for (const auto &[key, value] : m_runtime)
        keys.push_back(key);
    return keys;
}

std::vector<std::string> ConfigStore::set(const json &values) {
    if (!values.is_object() || values.empty())
        throw RpcError(kInvalidParams, "values must be an object of key: value");
    std::lock_guard<std::mutex> lock(m_mu);
    std::map<std::string, json> runtime = m_runtime;
    for (const auto &[key, value] : values.items()) {
        const Param *p = find(key);
        if (!p)
            throw RpcError(kUnknownKey, "unknown key " + key, {{"key", key}});
        if (const std::string error = validate(*p, value); !error.empty())
            throw RpcError(kInvalidValue, key + ": " + error, {{"key", key}, {"reason", error}});
        runtime[key] = value;
    }
    // A value equal to what the image gives is not kept: "overridden" stays meaningful.
    for (const auto &[key, value] : values.items()) {
        std::map<std::string, json> without = runtime;
        without.erase(key);
        if (compute(without).at(key) == value)
            runtime.erase(key);
    }
    std::map<std::string, json> next = compute(runtime);
    for (const auto &[key, value] : values.items())
        if (next.at(key) != value)
            throw RpcError(kInvalidValue, key + ": fixed by a drop-in in /etc that comes after the runtime file",
                           {{"key", key}, {"reason", "fixed"}});
    persist(runtime);

    std::vector<std::string> changed;
    for (const auto &[key, value] : next)
        if (m_values.at(key) != value)
            changed.push_back(key);
    m_runtime = std::move(runtime);
    m_values = std::move(next);
    return changed;
}

std::vector<std::string> ConfigStore::reset(const std::vector<std::string> &keys) {
    std::lock_guard<std::mutex> lock(m_mu);
    for (const auto &key : keys)
        if (!find(key))
            throw RpcError(kUnknownKey, "unknown key " + key, {{"key", key}});
    std::map<std::string, json> runtime = m_runtime;
    if (keys.empty())
        runtime.clear();
    for (const auto &key : keys)
        runtime.erase(key);
    persist(runtime);
    std::map<std::string, json> next = compute(runtime);
    std::vector<std::string> changed;
    for (const auto &[key, value] : next)
        if (m_values.at(key) != value)
            changed.push_back(key);
    m_runtime = std::move(runtime);
    m_values = std::move(next);
    return changed;
}

void ConfigStore::persist(const std::map<std::string, json> &runtime) const {
    const fs::path path = fs::path(m_runtimeDir) / kRuntimeFile;
    std::error_code ec;
    if (runtime.empty()) {
        fs::remove(path, ec);
        return;
    }
    fs::create_directories(m_runtimeDir, ec);

    json tree = json::object();
    for (const auto &[key, value] : runtime) {
        json *node = &tree;
        size_t start = 0;
        for (size_t dot; (dot = key.find('.', start)) != std::string::npos; start = dot + 1)
            node = &(*node)[key.substr(start, dot - start)];
        (*node)[key.substr(start)] = value;
    }
    YAML::Emitter out;
    emit(out, tree);
    const std::string text = "# Changed at runtime (config.set). Takes precedence over the image's settings in\n"
                             "# /etc/drone; delete this file to go back to them.\n" +
                             std::string(out.c_str()) + "\n";

    // Write, sync, rename: a power cut leaves the old file or the new one, never half of it.
    const std::string tmp = path.string() + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool ok = fd >= 0 && ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && ::fsync(fd) == 0;
    if (fd >= 0)
        ok = ::close(fd) == 0 && ok;
    ok = ok && ::rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) {
        ::unlink(tmp.c_str());
        throw RpcError(kInternalError, "cannot write " + path.string());
    }
    const int dir = ::open(m_runtimeDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) {
        ::fsync(dir);
        ::close(dir);
    }
}

json ConfigStore::schema() const {
    json properties = json::object();
    json order = json::array();
    for (const auto &p : m_params) {
        json s = {{"type", p.type},
                  {"description", p.description},
                  {"x-apply", p.apply == Apply::Live ? "live" : "restart"}};
        if (p.minimum)
            s["minimum"] = p.type == "integer" ? json(static_cast<long long>(*p.minimum)) : json(*p.minimum);
        if (p.maximum)
            s["maximum"] = p.type == "integer" ? json(static_cast<long long>(*p.maximum)) : json(*p.maximum);
        if (!p.choices.empty())
            s["enum"] = p.choices;
        if (!p.unit.empty())
            s["x-unit"] = p.unit;
        properties[p.key] = std::move(s);
        order.push_back(p.key);
    }
    return {{"type", "object"}, {"properties", properties}, {"x-order", order}};
}

} // namespace control
