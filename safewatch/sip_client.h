#pragma once

#include <memory>
#include <string>

class Dict;

namespace safewatch {

class SipClient {
public:
    SipClient();
    ~SipClient();

    void start(const ::Dict &config);
    void stop();
    bool active() const;
    bool ready() const;
    std::string error() const;

private:
    struct Engine;
    std::unique_ptr<Engine> m_engine;
};

} // namespace safewatch
