/**
 * @file server/SocketDeadline.hpp
 * @brief Closes a socket when a read or write is not finished in time.
 */

#ifndef GERUEST_SOCKETDEADLINE_HPP
#define GERUEST_SOCKETDEADLINE_HPP

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>

#include <chrono>
#include <cstdint>
#include <memory>

namespace geruest {

/** Only use it on the socket's strand. */
class SocketDeadline {
   public:
    explicit SocketDeadline(boost::asio::ip::tcp::socket& socket) : state_(std::make_shared<State>(socket)) {}
    ~SocketDeadline() { disarm(); }

    SocketDeadline(const SocketDeadline&) = delete;
    SocketDeadline& operator=(const SocketDeadline&) = delete;

    /** Replaces any earlier deadline. A timeout of zero means none. */
    void arm(std::chrono::seconds timeout) {
        disarm();
        state_->expired = false;
        if (timeout <= std::chrono::seconds::zero()) {
            return;
        }
        state_->timer.expires_after(timeout);
        state_->timer.async_wait(
            [state = state_, generation = state_->generation](const boost::system::error_code& ec) {
                // A handler already queued when the deadline was disarmed must not close anything.
                if (!ec && generation == state->generation) {
                    state->expired = true;
                    boost::system::error_code ignored;
                    state->socket.close(ignored);
                }
            });
    }

    void disarm() {
        ++state_->generation;
        state_->timer.cancel();
    }

    [[nodiscard]] bool expired() const { return state_->expired; }

   private:
    struct State {
        explicit State(boost::asio::ip::tcp::socket& s) : socket(s), timer(s.get_executor()) {}
        boost::asio::ip::tcp::socket& socket;
        boost::asio::steady_timer     timer;
        std::uint64_t                 generation = 0;
        bool                          expired = false;
    };

    std::shared_ptr<State> state_;
};

}  // namespace geruest

#endif  // GERUEST_SOCKETDEADLINE_HPP
