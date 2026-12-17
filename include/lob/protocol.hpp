#pragma once
#include <cstdio>
#include <optional>
#include <sstream>
#include <string>

#include "lob/engine.hpp"

namespace lob::proto {

// Line-based text protocol, easy to drive with `nc` or telnet:
//
//   LIMIT  <B|S> <id> <price> <qty> [GTC|IOC|FOK]
//   MARKET <B|S> <id> <qty>
//   CANCEL <id>
//   REPLACE <id> <price> <qty>
//
// Replies:
//   ACK <id> filled=<n> resting=<n>
//   FILL <id> <B|S> <qty>@<price>
//   CANCELLED <id>
//   REJECT <id> <reason>
//
// Client order ids are 32-bit and private to each connection; the server
// namespaces them as (connection << 32 | id) so two clients can both use
// id 1 without clashing. A binary protocol would be faster to parse, but a
// text protocol makes the demo and the tests readable.

inline OrderId global_id(std::uint32_t client, std::uint32_t local) {
    return (OrderId(client) << 32) | local;
}
inline std::uint32_t local_id(OrderId g) { return std::uint32_t(g & 0xffffffffu); }

inline std::optional<Command> parse(const std::string& line, std::uint32_t client) {
    std::istringstream in(line);
    std::string verb;
    if (!(in >> verb)) return std::nullopt;
    Command c;
    c.client = client;
    auto side = [&](Side& s) {
        std::string t;
        if (!(in >> t) || (t != "B" && t != "S")) return false;
        s = t == "B" ? Side::Buy : Side::Sell;
        return true;
    };
    std::uint32_t id = 0;
    long long price = 0;
    unsigned long qty = 0;
    if (verb == "LIMIT") {
        if (!side(c.side) || !(in >> id >> price >> qty)) return std::nullopt;
        c.type = CmdType::Limit;
        std::string tif;
        if (in >> tif) {
            if (tif == "IOC") c.tif = Tif::IOC;
            else if (tif == "FOK") c.tif = Tif::FOK;
            else if (tif != "GTC") return std::nullopt;
        }
    } else if (verb == "MARKET") {
        if (!side(c.side) || !(in >> id >> qty)) return std::nullopt;
        c.type = CmdType::Market;
    } else if (verb == "CANCEL") {
        if (!(in >> id)) return std::nullopt;
        c.type = CmdType::Cancel;
    } else if (verb == "REPLACE") {
        if (!(in >> id >> price >> qty)) return std::nullopt;
        c.type = CmdType::Replace;
    } else {
        return std::nullopt;
    }
    c.id = global_id(client, id);
    c.price = price;
    c.qty = Qty(qty);
    return c;
}

inline std::string format(const Event& e) {
    char buf[128];
    const unsigned id = local_id(e.id);
    switch (e.type) {
        case EventType::Ack:
            std::snprintf(buf, sizeof buf, "ACK %u filled=%u resting=%u\n", id, e.filled, e.qty);
            break;
        case EventType::Trade:
            std::snprintf(buf, sizeof buf, "FILL %u %c %u@%lld\n", id, e.side == Side::Buy ? 'B' : 'S', e.qty,
                          (long long)e.price);
            break;
        case EventType::Cancelled:
            std::snprintf(buf, sizeof buf, "CANCELLED %u\n", id);
            break;
        case EventType::Reject:
            std::snprintf(buf, sizeof buf, "REJECT %u %s\n", id, to_string(e.reason));
            break;
    }
    return buf;
}

}  // namespace lob::proto
