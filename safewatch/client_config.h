#pragma once

#include <string>

namespace safewatch {

struct ClientConfig {
    std::string server_url = "http://127.0.0.1:8080";
    std::string rtsp_list_path;
    int request_timeout_seconds = 8;
    int refresh_seconds = 10;

    static ClientConfig load(const std::string &path);
};

} // namespace safewatch
