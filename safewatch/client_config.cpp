#include "client_config.h"

#include <dict.hpp>

#include <cctype>
#include <fstream>
#include <stdexcept>

namespace safewatch {
namespace {

std::string trim(const std::string &value) {
    size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first])))
        ++first;
    size_t last = value.size();
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1])))
        --last;
    return value.substr(first, last - first);
}

std::string dirname(const std::string &path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

bool absolute_path(const std::string &path) {
    return !path.empty() && (path[0] == '/' || path[0] == '\\' ||
        (path.size() > 1 && path[1] == ':'));
}

std::string string_value(const std::string &value, int line) {
    try {
        Dict parsed = Dict::parse(value);
        if (!parsed.is_string())
            throw std::runtime_error("not a string");
        return parsed.as_string();
    } catch (const std::exception &) {
        throw std::runtime_error("invalid TOML string on line " + std::to_string(line));
    }
}

int int_value(const std::string &value, int line) {
    try {
        size_t used = 0;
        int result = std::stoi(value, &used);
        if (used != value.size())
            throw std::runtime_error("trailing characters");
        return result;
    } catch (const std::exception &) {
        throw std::runtime_error("invalid TOML integer on line " + std::to_string(line));
    }
}

} // namespace

ClientConfig ClientConfig::load(const std::string &path) {
    ClientConfig config;
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("cannot open SafeWatch config: " + path);

    std::string section;
    std::string line;
    int line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        std::string value = trim(line);
        if (value.empty() || value[0] == '#')
            continue;
        if (value.front() == '[' && value.back() == ']') {
            section = trim(value.substr(1, value.size() - 2));
            continue;
        }
        const size_t equals = value.find('=');
        if (equals == std::string::npos)
            throw std::runtime_error("invalid TOML on line " + std::to_string(line_number));
        const std::string key = trim(value.substr(0, equals));
        const std::string setting = trim(value.substr(equals + 1));
        if (section == "server" && key == "url")
            config.server_url = string_value(setting, line_number);
        else if (section == "server" && key == "timeout_seconds")
            config.request_timeout_seconds = int_value(setting, line_number);
        else if (section == "client" && key == "refresh_seconds")
            config.refresh_seconds = int_value(setting, line_number);
        else if (section == "client" && key == "rtsp_list_path")
            config.rtsp_list_path = string_value(setting, line_number);
    }
    if (config.server_url.empty())
        throw std::runtime_error("server.url cannot be empty");
    while (config.server_url.back() == '/')
        config.server_url.pop_back();
    if (config.request_timeout_seconds < 1 || config.refresh_seconds < 1)
        throw std::runtime_error("TOML timeouts must be positive");

    if (!config.rtsp_list_path.empty() && !absolute_path(config.rtsp_list_path)) {
        const std::string directory = dirname(path);
        if (!directory.empty())
            config.rtsp_list_path = directory + "/" + config.rtsp_list_path;
    }
    return config;
}

} // namespace safewatch
