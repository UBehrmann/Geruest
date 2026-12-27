/**
 * @file server/IpConnectionLimiter.hpp
 * @brief Caps how many connections one client address may hold at the same time.
 */

#ifndef GERUEST_IPCONNECTIONLIMITER_HPP
#define GERUEST_IPCONNECTIONLIMITER_HPP

#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace geruest {

class IpConnectionLimiter {
   public:
    /** FirstRefusal marks the first one since the address was last idle, so it can be logged once. */
    enum class Result { Accepted, Refused, FirstRefusal };

    /** Set both before the server starts. A limit of zero means none. */
    std::size_t limit = 50;
    /** Loopback by default: behind a reverse proxy every visitor arrives from the proxy's address. */
    std::unordered_set<std::string> exempt{"127.0.0.1", "::1", "::ffff:127.0.0.1"};

    Result acquire(const std::string& ip) {
        if (limit == 0 || exempt.count(ip) > 0) {
            return Result::Accepted;
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        Client& client = clients_[ip];
        if (client.open < limit) {
            ++client.open;
            return Result::Accepted;
        }
        const bool first = !client.refused;
        client.refused = true;
        return first ? Result::FirstRefusal : Result::Refused;
    }

    /** Call once for every accepted connection when it ends. */
    void release(const std::string& ip) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = clients_.find(ip);
        if (it != clients_.end() && --it->second.open == 0) {
            clients_.erase(it);
        }
    }

   private:
    struct Client {
        std::size_t open = 0;
        bool        refused = false;
    };

    std::mutex                              mutex_;
    std::unordered_map<std::string, Client> clients_;
};

}  // namespace geruest

#endif  // GERUEST_IPCONNECTIONLIMITER_HPP
