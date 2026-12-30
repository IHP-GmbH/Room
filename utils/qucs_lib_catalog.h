#pragma once

#include <string>
#include <utility>
#include <vector>

namespace room {

struct QucsLibParam {
    std::string name;
    std::string defaultValue;
};

struct QucsLibPort {
    std::string name;
    int number = 0;
    int x = 0;
    int y = 0;
};

struct QucsLibComponent {
    std::string library;
    std::string idLine;
    std::vector<QucsLibParam> params;
    std::vector<QucsLibPort> ports;
};

/*! Find `component` in the Qucs user libraries (`~/.qucs/user_lib` and `PDK_ROOT`). */
bool lookupQucsLibComponent(const std::string &component, QucsLibComponent &out);

/*! Map an Xschem pin name onto the Qucs `.lib` port name (`S`→`bn`, `P`→`P1`, …). */
std::string qucsPortNameForXschemPin(const std::string &pinName);

} // namespace room
