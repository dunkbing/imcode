#pragma once

#include "thread.hpp"
#include <nlohmann/json.hpp>

// the core's wire form of a transcript item: what crosses the socket, and what a client
// builds an Item from. pure, no thread or agent needed
namespace CoreWire {
    nlohmann::json toJson(const Item& item);
    Item itemFromJson(const nlohmann::json& j);
} // namespace CoreWire
