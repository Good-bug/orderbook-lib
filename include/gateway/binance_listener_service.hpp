#pragma once

#include <atomic>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <cstdint>
#include <expected>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/erorrs.hpp"
#include "domain/types.hpp"

namespace beast = boost::beast;
namespace websocket = beast::websocket;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

namespace ob::observer {

/// Represents the current lifecycle or connection state of a listener.
enum class ListenerStatus : std::uint8_t {
    Connecting,
    Connected,
    Reconnecting,
    Running,
    Stopped,
    Error,
    Degraded
};

using Status = std::expected<void, WsError>;

/// Describes a listener status change and an optional associated error.
struct ListenerStatusEvent {
    explicit constexpr ListenerStatusEvent(ListenerStatus s,
                                           const WsError* e = nullptr) noexcept
        : status(s), error(e) {}

    ListenerStatus status;
    const WsError* error = nullptr;

    /// Returns true when an associated error is present.
    [[nodiscard]] bool hasError() const noexcept { return error != nullptr; }
};

/// Interface for consumers of market-depth updates and listener status changes.
struct DepthUpdateObserver {
    virtual ~DepthUpdateObserver() = default;

    virtual void onDepthUpdate(const domain::DepthUpdate& update) = 0;
    virtual void statusUpdate(const ListenerStatusEvent& event) = 0;
};

/// Establishes and manages a Binance WebSocket connection.
class BinanceListenerService {
   public:
    /// Constructs a listener for a host and subscription target.
    BinanceListenerService(
        std::string host, std::string port,
        std::unordered_map<std::string, unsigned int> target);

    /// Constructs a listener for a host and explicit target path.
    BinanceListenerService(std::string host, std::string port,
                           std::string target_path);

    /// Runs the I/O processing loop.
    void run();
    /// Stops the listener.
    void stop();

    /// Returns true while the WebSocket is open.
    [[nodiscard]] bool isRunning() const noexcept {
        return ws_open_.load(std::memory_order_acquire);
    }

    /// Registers an observer.
    void subscribe(DepthUpdateObserver* observer);
    /// Unregisters an observer.
    void unsubscribe(DepthUpdateObserver* observer);

   private:
    enum class SessionEnd : std::uint8_t { Stopped, Retry, Continue, Fatal };

    /// Initializes the listener.
    std::expected<void, WsError> init(const std::stop_token& st);

    Status configureTls();
    Status connectTcp(const std::stop_token& st);
    Status tlsHandshake(const std::stop_token& st);
    Status wsHandshake(const std::stop_token& st);
    Status fail(const WsError& e);

    void closeSocket();
    void cancelActive();

    /// Starts the receive loop.
    SessionEnd snifer(const std::stop_token& st);
    SessionEnd classify(const beast::error_code& ec, const std::stop_token& st);

    void notifyObservers(const domain::DepthUpdate& update);
    void notifyObservers(const ListenerStatusEvent& status);

    // TODO: maybe add events, when have error what is not required to update
    // status of listener
    void updateStatus(ListenerStatus update);
    void updateStatus(ListenerStatus update, const WsError& error);

    std::string build_target_path() const;

    std::vector<DepthUpdateObserver*> observers_;

    std::stop_source stop_;

    std::string const host_;
    std::string const port_;
    std::unordered_map<std::string, unsigned int> target_;
    std::string target_path_;

    std::atomic<ListenerStatus> status_{ListenerStatus::Stopped};
    std::atomic<bool> ws_open_{false};

    // Accessed exclusively on the run() / ioc_ thread.
    net::io_context ioc_;
    ssl::context ctx_{ssl::context::tls_client};
    tcp::resolver resolver_{ioc_};
    std::optional<websocket::stream<beast::ssl_stream<beast::tcp_stream>>> ws_;
};
};  // namespace ob::observer