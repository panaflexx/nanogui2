#pragma once

#include "client_config.h"

#include <dict.hpp>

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

    Dict login(const std::string &username, const std::string &password);
    Dict current_session();
    Dict logout();
    Dict take_break();
    Dict return_from_break();
    Dict sessions();
    Dict session_for_user(const std::string &username);
    Dict break_user(const std::string &username);
    Dict logout_user(const std::string &username);
    Dict active_admissions();
    Dict speaker_config(int id);
    Dict update_patient(const std::string &id, const Dict &changes);
    Dict update_admission(const std::string &id, const Dict &changes);
    Dict update_camera(const std::string &id, const Dict &changes);

    Dict admission(const std::string &id);
    Dict patient(const std::string &id);
    Dict cameras();

    const std::string &token() const { return m_token; }
    const std::string &session_id() const { return m_session_id; }
    bool authenticated() const { return !m_token.empty(); }
    void clear_credentials() {
        m_token.clear();
        m_session_id.clear();
    }

private:
    Dict request(const std::string &method, const std::string &path,
                 const Dict *body, bool authenticate);
    static std::string escape_path(const std::string &value);

    ClientConfig m_config;
    std::string m_token;
    std::string m_session_id;
};

} // namespace safewatch
