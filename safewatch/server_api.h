#pragma once

#include "client_config.h"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>

namespace safewatch {

class ApiError : public std::runtime_error {
public:
    ApiError(long status, const std::string &message)
        : std::runtime_error(message), status_code(status) {}
    const long status_code;
};

class ServerApi {
public:
    explicit ServerApi(ClientConfig config);

    nlohmann::json login(const std::string &username, const std::string &password);
    nlohmann::json current_session();
    nlohmann::json logout();
    nlohmann::json take_break();
    nlohmann::json return_from_break();
    nlohmann::json sessions();
    nlohmann::json session_for_user(const std::string &username);
    nlohmann::json break_user(const std::string &username);
    nlohmann::json logout_user(const std::string &username);
    nlohmann::json active_admissions();

    nlohmann::json admission(const std::string &id);
    nlohmann::json patient(const std::string &id);
    nlohmann::json cameras();

    const std::string &token() const { return m_token; }
    const std::string &session_id() const { return m_session_id; }
    bool authenticated() const { return !m_token.empty(); }
    void clear_credentials() {
        m_token.clear();
        m_session_id.clear();
    }

private:
    nlohmann::json request(const std::string &method, const std::string &path,
                           const nlohmann::json *body, bool authenticate);
    static std::string escape_path(const std::string &value);

    ClientConfig m_config;
    std::string m_token;
    std::string m_session_id;
};

} // namespace safewatch
