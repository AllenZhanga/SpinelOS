#pragma once

#include "control.hpp"
#include <functional>
#include <memory>

namespace spinel::ime {

class ControlServer {
public:
    ControlServer(std::function<ControlState()> state, std::function<void(bool)> mode,
                  std::function<bool(const Preferences &, std::string &)> preferences, std::function<void()> disconnected,
                  std::function<void()> shutdown,
                  std::function<bool(const std::string &, std::string &)> voice_key = {},
                  std::function<bool(const std::string &, std::string &)> reload_dictionary = {},
                  std::function<bool(std::string &)> clear_personal = {});
    ~ControlServer();
    bool start(std::string &error, bool &temporary);
    void changed();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace spinel::ime
