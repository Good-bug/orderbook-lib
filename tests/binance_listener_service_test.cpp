#include "gateway/binance_listener_service.hpp"

#include <catch2/catch_test_macros.hpp>
#include <vector>

namespace {

using ob::observer::BinanceListenerService;
using ob::observer::DepthUpdateObserver;
using ob::observer::ListenerStatus;
using ob::observer::ListenerStatusEvent;

struct RecordingObserver final : DepthUpdateObserver {
    std::vector<ListenerStatus> statuses;
    std::vector<bool> errors;

    void onDepthUpdate(const ob::domain::DepthUpdate&) override {}

    void statusUpdate(const ListenerStatusEvent& event) override {
        statuses.push_back(event.status);
        errors.push_back(event.hasError());
    }
};

}  // namespace

TEST_CASE("stopping before run reports the stopped status") {
    BinanceListenerService service{"localhost", "443", "/ws/test"};
    RecordingObserver observer;
    service.subscribe(&observer);

    service.stop();
    service.run();

    REQUIRE_FALSE(service.isRunning());
    REQUIRE(observer.statuses.size() == 1);
    CHECK(observer.statuses.front() == ListenerStatus::Stopped);
    CHECK_FALSE(observer.errors.front());
}

TEST_CASE("unsubscribed and null observers receive no status updates") {
    BinanceListenerService service{"localhost", "443", "/ws/test"};
    RecordingObserver subscribed;
    RecordingObserver unsubscribed;
    service.subscribe(nullptr);
    service.subscribe(&subscribed);
    service.subscribe(&unsubscribed);
    service.unsubscribe(&unsubscribed);

    service.stop();
    service.run();

    REQUIRE(subscribed.statuses.size() == 1);
    CHECK(subscribed.statuses.front() == ListenerStatus::Stopped);
    CHECK(unsubscribed.statuses.empty());
}
