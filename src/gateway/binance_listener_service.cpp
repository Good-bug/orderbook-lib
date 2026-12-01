#include "gateway/binance_listener_service.hpp"

#include <openssl/ssl.h>

#include <algorithm>
#include <boost/beast/http.hpp>
#include <format>
#include <glaze/glaze.hpp>
#include <utility>

#include "common/backoff.hpp"
#include "common/erorrs.hpp"
#include "protocol/binance_convert.hpp"
#include "protocol/binance_dto.hpp"

namespace http = beast::http;

namespace ob::observer {

[[nodiscard]] inline Status check(const beast::error_code& ec,
                                  ListenerCode code, std::string_view stage) {
    if (ec) {
        return std::unexpected(makeError(code, stage, ec));
    }
    return {};
}

template <typename Initiate>
beast::error_code runAsync(net::io_context& ioc, const std::stop_token& st,
                           Initiate&& initiate) {
    if (st.stop_requested()) {
        return net::error::operation_aborted;
    }
    beast::error_code op_ec;
    ioc.restart();
    std::forward<Initiate>(initiate)(
        [&op_ec](const beast::error_code& ec, auto&&...) { op_ec = ec; });
    ioc.run();
    return op_ec;
}

BinanceListenerService::BinanceListenerService(
    std::string host, std::string port,
    std::unordered_map<std::string, unsigned int> target)
    : host_(std::move(host)),
      port_(std::move(port)),
      target_(std::move(target)) {
    target_path_ = build_target_path();
}

BinanceListenerService::BinanceListenerService(std::string host,
                                               std::string port,
                                               std::string target_path)
    : host_(std::move(host)),
      port_(std::move(port)),
      target_path_(std::move(target_path)) {}

std::string BinanceListenerService::build_target_path() const {
    if (target_.empty()) {
        return "/ws/btcusdt@depth@100ms";
    }
    if (target_.size() == 1) {
        const auto& [symbol, depth] = *target_.begin();
        return std::format("/ws/{}@depth@{}ms", symbol, depth);
    }
    std::string path = "/stream?streams=";
    bool first = true;
    for (const auto& [symbol, depth] : target_) {
        if (!first) {
            path += '/';
        }
        path += std::format("{}@depth@{}ms", symbol, depth);
        first = false;
    }
    return path;
}

std::expected<void, WsError> BinanceListenerService::init(
    const std::stop_token& st) {
    updateStatus(ListenerStatus::Connecting);

    try {
        auto result = configureTls()
                          .and_then([this, &st] { return connectTcp(st); })
                          .and_then([this, &st] { return tlsHandshake(st); })
                          .and_then([this, &st] { return wsHandshake(st); });

        if (!result) {
            return fail(result.error());
        }

        updateStatus(ListenerStatus::Connected);
        return {};
    } catch (const std::exception& e) {
        return fail(WsError{ListenerCode::InternalError, e.what()});
    }
}

Status BinanceListenerService::configureTls() {
    beast::error_code ec;
    ctx_.set_options(ssl::context::default_workarounds |
                         ssl::context::no_sslv2 | ssl::context::no_sslv3 |
                         ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1,
                     ec);
    if (ec) {
        return check(ec, ListenerCode::TlsFailed, "tls options");
    }

    ctx_.set_default_verify_paths(ec);
    if (ec) {
        return check(ec, ListenerCode::TlsFailed, "verify paths");
    }

    ctx_.set_verify_mode(ssl::verify_peer, ec);
    return check(ec, ListenerCode::TlsFailed, "verify mode");
}

Status BinanceListenerService::connectTcp(const std::stop_token& st) {
    ws_.reset();
    ws_open_.store(false, std::memory_order_release);

    tcp::resolver::results_type endpoints;
    const beast::error_code resolve_ec =
        runAsync(ioc_, st, [this, &endpoints](auto done) {
            resolver_.async_resolve(
                host_, port_,
                [&endpoints, done = std::move(done)](
                    const beast::error_code& ec,
                    tcp::resolver::results_type res) mutable {
                    endpoints = std::move(res);
                    done(ec);
                });
        });
    if (auto s = check(resolve_ec, ListenerCode::ResolveFailed, "resolve");
        !s) {
        return s;
    }

    if (st.stop_requested()) {
        return std::unexpected(WsError{ListenerCode::NormalClosure, "stopped"});
    }

    ws_.emplace(ioc_, ctx_);  // a new stream for every attempt
    auto& tcp_layer = beast::get_lowest_layer(*ws_);
    const beast::error_code connect_ec =
        runAsync(ioc_, st, [&tcp_layer, &endpoints](auto done) {
            tcp_layer.async_connect(endpoints, std::move(done));
        });
    if (auto s = check(connect_ec, ListenerCode::ConnectFailed, "tcp connect");
        !s) {
        return s;
    }

    beast::error_code ignored;  // non-critical
    tcp_layer.socket().set_option(tcp::no_delay(true), ignored);
    return {};
}

Status BinanceListenerService::tlsHandshake(const std::stop_token& st) {
    auto& tls = ws_->next_layer();

    if (!SSL_set_tlsext_host_name(tls.native_handle(), host_.c_str())) {
        const beast::error_code sni_ec{static_cast<int>(::ERR_get_error()),
                                       net::error::get_ssl_category()};
        return check(sni_ec, ListenerCode::TlsFailed, "sni");
    }
    tls.set_verify_callback(ssl::host_name_verification(host_));

    const beast::error_code ec = runAsync(ioc_, st, [&tls](auto done) {
        tls.async_handshake(ssl::stream_base::client, std::move(done));
    });
    return check(ec, ListenerCode::TlsFailed, "tls handshake");
}

Status BinanceListenerService::wsHandshake(const std::stop_token& st) {
    ws_->set_option(
        websocket::stream_base::decorator([](websocket::request_type& req) {
            req.set(http::field::user_agent, "orderbook-listener/1.0");
        }));

    const std::string path = target_path_;
    const std::string host_header =
        (port_ == "443") ? host_ : host_ + ":" + port_;

    websocket::response_type res;
    const beast::error_code ec =
        runAsync(ioc_, st, [this, &res, &host_header, &path](auto done) {
            ws_->async_handshake(res, host_header, path, std::move(done));
        });

    if (ec == websocket::error::upgrade_declined) {
        return std::unexpected(formatError(ListenerCode::HandshakeRejected,
                                           "ws upgrade: HTTP {}",
                                           res.result_int()));
    }
    if (auto s = check(ec, ListenerCode::HandshakeRejected, "ws handshake");
        !s) {
        return s;
    }
    if (st.stop_requested()) {
        return std::unexpected(WsError{ListenerCode::NormalClosure, "stopped"});
    }
    ws_open_.store(ws_->is_open(), std::memory_order_release);
    return {};
}

Status BinanceListenerService::fail(const WsError& e) {
    closeSocket();
    ws_.reset();

    if (stop_.stop_requested()) {
        return std::unexpected(e);
    }

    ListenerStatus code{};
    if (isRetryable(e.errCode)) {
        code = ListenerStatus::Reconnecting;
    } else {
        code = ListenerStatus::Error;
    }

    updateStatus(code, e);
    return std::unexpected(e);
}

BinanceListenerService::SessionEnd BinanceListenerService::snifer(
    const std::stop_token& st) {
    if (!ws_) {
        // WebSocket is not initialized. Call init() first
        ws_open_.store(false, std::memory_order_release);
        return SessionEnd::Fatal;
    }

    constexpr glz::opts opts{.error_on_unknown_keys = false};
    beast::flat_buffer buf;
    auto update = ob::dto::DepthUpdateDto{};

    updateStatus(ListenerStatus::Running);
    for (;;) {
        const beast::error_code ec = runAsync(
            ioc_, st,
            [this, &buf](auto done) { ws_->async_read(buf, std::move(done)); });
        if (ec || st.stop_requested()) {
            const auto end = classify(ec, st);
            closeSocket();
            ws_.reset();
            return end;
        }

        const auto& cdata = buf.data();  // mutable_buffer
        const std::string_view msg(static_cast<const char*>(cdata.data()),
                                   cdata.size());
        buf.consume(buf.size());

        if (const auto parse_ec = glz::read<opts>(update, msg)) {
            // TODO: check for cex error
            const auto& error = formatError(ListenerCode::InvalidJsonFrame,
                                            "JSON parse error: {}",
                                            glz::format_error(parse_ec, msg));

            // TODO: status is not updating after
            updateStatus(ListenerStatus::Degraded, error);
            continue;
        }

        auto update_response = ob::convert::to_domain(update);
        if (!update_response) {
            const auto& err =
                formatError(ListenerCode::ConvertFailed, "depth update: {}",
                            domain::toText(update_response.error()));
            updateStatus(ListenerStatus::Degraded, err);
            continue;
        }

        if (status_.load() == ListenerStatus::Degraded) {
            updateStatus(ListenerStatus::Running);
        }
        notifyObservers(*update_response);
    }
}

BinanceListenerService::SessionEnd BinanceListenerService::classify(
    const beast::error_code& ec, const std::stop_token& st) {
    if (st.stop_requested()) {
        updateStatus(ListenerStatus::Stopped);
        return SessionEnd::Stopped;
    }

    if (ec == websocket::error::closed) {
        const auto& cr = ws_->reason();  // close_reason: code + text
        const auto& code =
            cr.code == 0 ? ListenerCode::TransportError
                         : static_cast<ListenerCode>(
                               cr.code);  // both based on rfc6455 error codes
        const WsError err{code, cr.reason.c_str()};

        if (!isRetryable(code)) {
            updateStatus(ListenerStatus::Error, err);
            return SessionEnd::Fatal;
        }
        updateStatus(ListenerStatus::Reconnecting, err);
        return SessionEnd::Retry;
    }

    // any other error: network, reset, EOF, or timeout
    const WsError err = makeError(ListenerCode::TransportError, "read", ec);
    updateStatus(ListenerStatus::Reconnecting, err);
    return SessionEnd::Retry;
}

void BinanceListenerService::run() {
    const auto& st = stop_.get_token();
    common::Backoff backoff;
    while (!st.stop_requested()) {
        if (auto r = init(st); !r) {
            if (st.stop_requested()) {
                break;
            }
            if (!isRetryable(r.error().errCode)) {
                return;
            }
        } else {
            backoff.reset();
            switch (snifer(st)) {
                case SessionEnd::Stopped:
                case SessionEnd::Fatal:
                    return;  // Failed already published
                default:
                    break;
            }
        }

        if (!common::sleepInterruptible(st, backoff.next())) {
            break;
        }
    }
    updateStatus(ListenerStatus::Stopped);
}

void BinanceListenerService::stop() {
    stop_.request_stop();
    net::post(ioc_, [this] { cancelActive(); });
}

void BinanceListenerService::cancelActive() {
    resolver_.cancel();
    closeSocket();
}

void BinanceListenerService::closeSocket() {
    ws_open_.store(false, std::memory_order_release);
    if (ws_) {
        beast::error_code ec;
        auto& tcp_layer = beast::get_lowest_layer(*ws_);
        if (tcp_layer.socket().is_open()) {
            tcp_layer.socket().shutdown(tcp::socket::shutdown_both, ec);
        }
        tcp_layer.close();
    }
}

void BinanceListenerService::subscribe(DepthUpdateObserver* observer) {
    if (observer) {
        observers_.push_back(observer);
    }
}

void BinanceListenerService::unsubscribe(DepthUpdateObserver* observer) {
    auto it = std::ranges::remove(observers_, observer).begin();
    observers_.erase(it, observers_.end());
}

void BinanceListenerService::notifyObservers(
    const domain::DepthUpdate& update) {
    for (auto* observer : observers_) {
        if (observer) {
            observer->onDepthUpdate(update);
        }
    }
}

void BinanceListenerService::notifyObservers(
    const ListenerStatusEvent& newStatus) {
    for (auto* observer : observers_) {
        if (observer) {
            observer->statusUpdate(newStatus);
        }
    }
}

void BinanceListenerService::updateStatus(ListenerStatus update) {
    status_ = update;
    notifyObservers(ListenerStatusEvent{status_});
}

void BinanceListenerService::updateStatus(ListenerStatus update,
                                          const WsError& error) {
    status_ = update;
    notifyObservers(ListenerStatusEvent{status_, &error});
}
}  // namespace ob::observer