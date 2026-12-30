#include "sip_client.h"

#include <dict.hpp>

#include <re.h>
#include <baresip.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace safewatch {
namespace {

std::string sip_error(const std::string &operation, int error) {
    return operation + ": " + std::error_code(error, std::generic_category()).message();
}

#if defined(_WIN32)
constexpr const char *audio_module = "wasapi";
#elif defined(__APPLE__)
constexpr const char *audio_module = "coreaudio";
#else
constexpr const char *audio_module = "pulse";
#endif

} // namespace

struct SipClient::Engine {
    enum class State { Stopped, Connecting, Talking, Stopping, Failed };

    struct AccountConfig {
        std::string account;
        std::string destination;
    };

    struct Command {
        enum class Type { Start, Stop, Shutdown } type;
        AccountConfig config;
    };

    mutable std::mutex mutex;
    std::condition_variable initialized_cv;
    std::thread thread;
    State state = State::Stopped;
    std::string last_error;
    bool initialized = false;
    int initialization_error = 0;
    bool verify_server = false;
    bool ipv6 = false;

    struct mqueue *commands = nullptr;
    struct ua *agent = nullptr;
    struct call *current_call = nullptr;
    std::string current_call_id;
    std::string account;

    ~Engine() {
        shutdown();
    }

    void set_state(State value, const std::string &error = {}) {
        std::lock_guard<std::mutex> lock(mutex);
        state = value;
        last_error = error;
    }

    State get_state() const {
        std::lock_guard<std::mutex> lock(mutex);
        return state;
    }

    void ensure_started(bool verify = false, bool use_ipv6 = false) {
        if (!thread.joinable()) {
            verify_server = verify;
            ipv6 = use_ipv6;
            thread = std::thread(&Engine::run, this);
        }

        std::unique_lock<std::mutex> lock(mutex);
        initialized_cv.wait(lock, [this] { return initialized; });
        if (initialization_error)
            throw std::runtime_error(sip_error("SIP initialization", initialization_error));
    }

    void post(Command::Type type, AccountConfig config = {}) {
        auto *command = new Command{type, std::move(config)};
        const int error = mqueue_push(commands, 0, command);
        if (error) {
            delete command;
            throw std::runtime_error(sip_error("cannot queue SIP command", error));
        }
    }

    void start(const Dict &config) {
        const std::string server = config.text("server");
        const int port = config.contains("port") ? config.get("port").as_int() : 8089;
        const std::string extension = config.text("sip_extension");
        const std::string username = config.text("username");
        const std::string password = config.text("password");
        const std::string codecs = config.text("audio_codecs");
        const std::string encryption = config.text("media_encryption");
        if (server.empty() || extension.empty() || username.empty())
            throw std::runtime_error("incomplete SIP account configuration");

        AccountConfig account_config;
        account_config.account = "<sip:" + username + "@" + server + ":"
            + std::to_string(port) + ";transport=wss>;auth_pass=" + password
            + ";audio_codecs=" + codecs + ";mediaenc=" + encryption + ";medianat=ice";
        account_config.destination = "sip:" + extension + "@" + server + ":"
            + std::to_string(port);

        ensure_started(config.boolean("verify_server", false),
                       server.find(':') != std::string::npos);
        set_state(State::Connecting);
        try {
            post(Command::Type::Start, std::move(account_config));
        } catch (...) {
            set_state(State::Failed, "could not start SIP call");
            throw;
        }
    }

    void stop() {
        if (!thread.joinable()) return;
        try {
            ensure_started();
            if (get_state() == State::Stopped) return;
            set_state(State::Stopping);
            post(Command::Type::Stop);
        } catch (const std::exception &) {
            set_state(State::Stopped);
        }
    }

    void shutdown() {
        if (!thread.joinable()) return;
        {
            std::unique_lock<std::mutex> lock(mutex);
            initialized_cv.wait(lock, [this] { return initialized; });
        }
        if (!initialization_error) {
            try {
                post(Command::Type::Shutdown);
            } catch (const std::exception &) {
                re_cancel();
            }
        }
        thread.join();
    }

    static void command_handler(int, void *data, void *arg) {
        auto *command = static_cast<Command *>(data);
        auto *engine = static_cast<Engine *>(arg);
        switch (command->type) {
        case Command::Type::Start:
            engine->start_on_thread(command->config);
            break;
        case Command::Type::Stop:
            engine->stop_on_thread();
            break;
        case Command::Type::Shutdown:
            re_cancel();
            break;
        }
        delete command;
    }

    static void exit_handler(void *) {
        re_cancel();
    }

    static void event_handler(enum bevent_ev event, struct bevent *details, void *arg) {
        auto *engine = static_cast<Engine *>(arg);
        struct call *call = bevent_get_call(details);
        const char *text = bevent_get_text(details);
        const bool current = call && call == engine->current_call
            && engine->current_call_id == call_id(call);

        switch (event) {
        case BEVENT_CALL_MENC:
            if (current && text
                && std::string(text).find("audio,RTP") != std::string::npos) {
                engine->set_state(State::Talking);
            }
            break;
        case BEVENT_CALL_CLOSED:
            if (current) {
                engine->current_call = nullptr;
                engine->current_call_id.clear();
                engine->set_state(State::Stopped);
            }
            break;
        case BEVENT_AUDIO_ERROR:
            if (current)
                engine->set_state(State::Failed, text ? text : "SIP audio failed");
            break;
        case BEVENT_REGISTER_FAIL:
            if (engine->get_state() == State::Connecting)
                engine->set_state(State::Failed, text ? text : "SIP registration failed");
            break;
        default:
            break;
        }
    }

    void start_on_thread(const AccountConfig &config) {
        if (current_call) {
            ua_hangup(agent, current_call, 0, nullptr);
            current_call = nullptr;
            current_call_id.clear();
        }

        if (agent && account != config.account) {
            struct ua *previous = agent;
            agent = nullptr;
            account.clear();
            ua_destroy(previous);
        }

        if (!agent) {
            int error = ua_alloc(&agent, config.account.c_str());
            if (error) {
                set_state(State::Failed, sip_error("cannot create SIP account", error));
                return;
            }
            account = config.account;
            error = ua_register(agent);
            if (error) {
                set_state(State::Failed, sip_error("SIP registration failed", error));
                return;
            }
        }

        const int error = ua_connect(agent, &current_call, nullptr,
                                     config.destination.c_str(), VIDMODE_OFF);
        if (error) {
            current_call = nullptr;
            current_call_id.clear();
            set_state(State::Failed, sip_error("SIP call failed", error));
            return;
        }
        current_call_id = call_id(current_call);
    }

    void stop_on_thread() {
        if (current_call) {
            ua_hangup(agent, current_call, 0, nullptr);
            current_call = nullptr;
            current_call_id.clear();
        }
        if (get_state() == State::Stopping)
            set_state(State::Stopped);
    }

    void run() {
        int error = libre_init();
        bool async_ready = false;
        bool config_ready = false;
        bool baresip_ready = false;
        bool agents_ready = false;
        bool events_ready = false;

        if (!error)
            error = re_thread_async_init(2);
        async_ready = !error;
        if (!error) {
            const std::string config =
                "module\tice\n"
                "module\tdtls_srtp\n"
                "module\topus\n"
                "module\tg711\n"
                "module\t" + std::string(audio_module) + "\n"
                "audio_player\t" + audio_module + ",default\n"
                "audio_source\t" + audio_module + ",default\n"
                "audio_alert\t" + audio_module + ",default\n"
                "net_af\t" + (ipv6 ? "ipv6\n" : "ipv4\n") +
                "dns_getaddrinfo\tyes\n"
                "sip_verify_server\t" + (verify_server ? "yes\n" : "no\n");
            error = conf_configure_buf(reinterpret_cast<const uint8_t *>(config.data()),
                                       config.size());
        }
        config_ready = !error;
        if (!error)
            error = baresip_init(conf_config());
        baresip_ready = !error;
        if (!error)
            error = ua_init("SafeWatch-Desktop/1.0", true, true, true);
        agents_ready = !error;
        if (!error)
            error = conf_modules();
        if (!error)
            error = bevent_register(event_handler, this);
        events_ready = !error;
        if (!error)
            error = mqueue_alloc(&commands, command_handler, this);
        if (!error)
            uag_set_exit_handler(exit_handler, nullptr);

        {
            std::lock_guard<std::mutex> lock(mutex);
            initialization_error = error;
            initialized = true;
        }
        initialized_cv.notify_all();

        if (!error)
            error = re_main(nullptr);

        if (commands) {
            mem_deref(commands);
            commands = nullptr;
        }
        if (events_ready)
            bevent_unregister(event_handler);
        if (agents_ready) {
            current_call = nullptr;
            current_call_id.clear();
            agent = nullptr;
            ua_stop_all(true);
            ua_close();
        }
        module_app_unload();
        if (config_ready)
            conf_close();
        if (baresip_ready)
            baresip_close();
        mod_close();
        if (async_ready)
            re_thread_async_close();
        libre_close();
        set_state(State::Stopped);
    }
};

SipClient::SipClient() : m_engine(std::make_unique<Engine>()) {}
SipClient::~SipClient() = default;

void SipClient::start(const Dict &config) {
    m_engine->start(config);
}

void SipClient::stop() {
    m_engine->stop();
}

bool SipClient::active() const {
    const auto state = m_engine->get_state();
    return state == Engine::State::Connecting || state == Engine::State::Talking;
}

bool SipClient::ready() const {
    return m_engine->get_state() == Engine::State::Talking;
}

std::string SipClient::error() const {
    std::lock_guard<std::mutex> lock(m_engine->mutex);
    return m_engine->last_error;
}

} // namespace safewatch
