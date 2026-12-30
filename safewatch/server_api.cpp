#include "server_api.h"

#include <curl/curl.h>

#include <stdexcept>

namespace safewatch {
namespace {

size_t append_response(char *data, size_t size, size_t count, void *context) {
    auto *output = static_cast<std::string *>(context);
    output->append(data, size * count);
    return size * count;
}

std::string error_message(const nlohmann::json &body, long status) {
    if (body.is_object() && body.contains("error") && body["error"].is_string())
        return body["error"].get<std::string>();
    return "server returned HTTP " + std::to_string(status);
}

} // namespace

ServerApi::ServerApi(ClientConfig config) : m_config(std::move(config)) {
    static const bool initialized = []() {
        return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    }();
    if (!initialized)
        throw std::runtime_error("libcurl initialization failed");
}

std::string ServerApi::escape_path(const std::string &value) {
    CURL *curl = curl_easy_init();
    if (!curl)
        throw std::runtime_error("libcurl initialization failed");
    char *escaped = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
    if (!escaped) {
        curl_easy_cleanup(curl);
        throw std::runtime_error("URL escaping failed");
    }
    std::string result(escaped);
    curl_free(escaped);
    curl_easy_cleanup(curl);
    return result;
}

nlohmann::json ServerApi::request(const std::string &method, const std::string &path,
                                  const nlohmann::json *body, bool authenticate) {
    CURL *curl = curl_easy_init();
    if (!curl)
        throw std::runtime_error("libcurl initialization failed");

    std::string response_body;
    std::string request_body = body ? body->dump() : std::string();
    curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (authenticate) {
        if (m_token.empty()) {
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            throw std::runtime_error("not authenticated");
        }
        const std::string authorization = "Authorization: Bearer " + m_token;
        headers = curl_slist_append(headers, authorization.c_str());
    }

    const std::string url = m_config.server_url + path;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(m_config.request_timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(m_config.request_timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "SafeWatch-Desktop/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_response);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    if (body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request_body.size()));
    }

    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (result != CURLE_OK)
        throw std::runtime_error(curl_easy_strerror(result));

    nlohmann::json parsed = nlohmann::json::object();
    if (!response_body.empty()) {
        try {
            parsed = nlohmann::json::parse(response_body);
        } catch (const std::exception &) {
            throw std::runtime_error("server returned invalid JSON");
        }
    }
    if (status < 200 || status >= 300)
        throw ApiError(status, error_message(parsed, status));
    return parsed;
}

nlohmann::json ServerApi::login(const std::string &username, const std::string &password) {
    const nlohmann::json body = {{"username", username}, {"password", password}};
    nlohmann::json result = request("POST", "/api/v1/auth/login", &body, false);
    m_token = result.at("access_token").get<std::string>();
    m_session_id = result.at("sessionId").get<std::string>();
    return result;
}

nlohmann::json ServerApi::current_session() {
    return request("GET", "/api/v1/session", nullptr, true);
}

nlohmann::json ServerApi::logout() {
    nlohmann::json result = request("POST", "/api/v1/auth/logout", nullptr, true);
    m_token.clear();
    m_session_id.clear();
    return result;
}

nlohmann::json ServerApi::take_break() {
    return request("POST", "/api/v1/auth/break", nullptr, true);
}

nlohmann::json ServerApi::return_from_break() {
    return request("POST", "/api/v1/auth/return", nullptr, true);
}

nlohmann::json ServerApi::sessions() {
    return request("GET", "/api/v1/sessions", nullptr, true);
}

nlohmann::json ServerApi::session_for_user(const std::string &username) {
    return request("GET", "/api/v1/sessions/" + escape_path(username), nullptr, true);
}

nlohmann::json ServerApi::break_user(const std::string &username) {
    return request("POST", "/api/v1/sessions/" + escape_path(username) + "/break", nullptr, true);
}

nlohmann::json ServerApi::logout_user(const std::string &username) {
    return request("POST", "/api/v1/sessions/" + escape_path(username) + "/logout", nullptr, true);
}

nlohmann::json ServerApi::active_admissions() {
    return request("GET", "/api/v1/admissions?Active=true&limit=500", nullptr, true);
}

nlohmann::json ServerApi::admission(const std::string &id) {
    return request("GET", "/api/v1/admissions/" + escape_path(id), nullptr, true);
}

nlohmann::json ServerApi::patient(const std::string &id) {
    return request("GET", "/api/v1/patients/" + escape_path(id), nullptr, true);
}

nlohmann::json ServerApi::cameras() {
    return request("GET", "/api/v1/cameras?limit=500", nullptr, true);
}

} // namespace safewatch
