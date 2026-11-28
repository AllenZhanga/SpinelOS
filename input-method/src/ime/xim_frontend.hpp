#pragma once

#include "dictionary.hpp"
#include "preferences.hpp"
#include <functional>
#include <memory>

namespace spinel::ime {

class XimFrontend {
public:
    XimFrontend(const Dictionary &dictionary, Preferences preferences, bool chinese, std::function<void()> changed);
    ~XimFrontend();
    bool start(std::string &error);
    bool active() const;
    bool chinese() const;
    void set_chinese(bool enabled);
    void set_preferences(Preferences preferences);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace spinel::ime
