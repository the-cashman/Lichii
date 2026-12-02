// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/uuid.h"
#include "input_common/drivers/udp_client.h"
#include "input_common/helpers/udp_protocol.h"
#include "input_common/input_poller.h"

namespace {

using namespace std::chrono_literals;
namespace DSU = InputCommon::CemuhookUDP;
using boost::asio::ip::udp;

class HoldingDsuServer {
public:
    HoldingDsuServer()
        : socket(io, udp::endpoint{boost::asio::ip::address_v4::loopback(), 0}),
          port(socket.local_endpoint().port()) {
        socket.non_blocking(true);
        worker = std::jthread([this](std::stop_token stop) { Serve(stop); });
    }

    u16 Port() const {
        return port;
    }

    std::string Address() const {
        return fmt::format("127.0.0.1:{}", port);
    }

    void SetSending(bool enabled) {
        sending = enabled;
    }

private:
    void Serve(std::stop_token stop) {
        std::array<u8, DSU::MAX_PACKET_SIZE> buffer{};
        u32 counter = 0;
        while (!stop.stop_requested()) {
            udp::endpoint sender;
            boost::system::error_code error;
            const auto size = socket.receive_from(boost::asio::buffer(buffer), sender, 0, error);
            if (error) {
                std::this_thread::sleep_for(5ms);
                continue;
            }
            if (!sending) {
                counter = 0;
                continue;
            }
            if (size != sizeof(DSU::Message<DSU::Request::PadData>)) {
                continue;
            }
            DSU::Header header{};
            std::memcpy(&header, buffer.data(), sizeof(header));
            if (header.type != DSU::Type::PadData) {
                continue;
            }

            DSU::Response::PadData pad{};
            pad.info.state = DSU::Response::State::Connected;
            pad.info.is_pad_active = 1;
            pad.packet_counter = ++counter;
            pad.digital_button = 0x2300;
            pad.left_stick_x = 255;
            pad.left_stick_y = 127;
            pad.right_stick_x = 127;
            pad.right_stick_y = 0;
            pad.gyro.pitch = 90.0f;
            pad.accel.y = -1.0f;
            pad.touch[0] = {.is_active = 1, .id = 0, .x = 950, .y = 450};
            const auto message = DSU::CreateMessage(DSU::SERVER_MAGIC, pad, 0);
            socket.send_to(boost::asio::buffer(&message, sizeof(message)), sender, 0, error);
        }
    }

    boost::asio::io_context io;
    udp::socket socket;
    const u16 port;
    std::atomic_bool sending{false};
    std::jthread worker;
};

class Probe {
public:
    Probe(InputCommon::InputFactory& factory, const PadIdentifier& id, std::string_view control)
        : device(factory.Create(
              Common::ParamPackage{fmt::format("engine:cemuhookudp,guid:{},port:{},pad:{},{}",
                                               id.guid.RawString(), id.port, id.pad, control)})) {
        device->SetCallback({.on_change = [this](const Common::Input::CallbackStatus& status) {
            std::scoped_lock lock{mutex};
            last = status;
            ++updates;
        }});
    }

    Common::Input::CallbackStatus Last() {
        std::scoped_lock lock{mutex};
        return last;
    }

    std::size_t Updates() {
        std::scoped_lock lock{mutex};
        return updates;
    }

private:
    std::mutex mutex;
    Common::Input::CallbackStatus last{};
    std::size_t updates{};
    std::unique_ptr<Common::Input::InputDevice> device;
};

struct PadPollers {
    PadPollers(InputCommon::InputFactory& factory, u16 port, std::size_t pad)
        : id{.guid = Common::UUID{"00000000-0000-0000-0000-00007f000001"},
             .port = port,
             .pad = pad},
          circle{factory, id, "button:8192"}, left_trigger{factory, id, "button:256"},
          right_trigger{factory, id, "button:512"}, left_stick{factory, id, "axis_x:0,axis_y:1"},
          right_stick{factory, id, "axis_x:2,axis_y:3"}, motion{factory, id, "motion:0"},
          touch{factory, id, "axis_x:17,axis_y:18,button:65536"} {}

    bool Held() {
        return circle.Last().button_status.value && left_trigger.Last().button_status.value &&
               right_trigger.Last().button_status.value &&
               left_stick.Last().stick_status.x.raw_value > 0.5f &&
               right_stick.Last().stick_status.y.raw_value < -0.5f &&
               motion.Last().motion_status.gyro.x.raw_value > 0.2f &&
               touch.Last().touch_status.pressed.value;
    }

    bool Released() {
        const auto touch_status = touch.Last().touch_status;
        const auto motion_status = motion.Last().motion_status;
        return !circle.Last().button_status.value && !left_trigger.Last().button_status.value &&
               !right_trigger.Last().button_status.value &&
               left_stick.Last().stick_status.x.raw_value == 0.0f &&
               right_stick.Last().stick_status.y.raw_value == 0.0f &&
               motion_status.gyro.x.raw_value == 0.0f && motion_status.accel.z.raw_value == 0.0f &&
               !touch_status.pressed.value && touch_status.x.raw_value == 0.0f &&
               touch_status.y.raw_value == 0.0f;
    }

    void CheckReleased(const DSU::UDPClient& client) {
        CHECK_FALSE(client.GetButton(id, 8192));
        CHECK_FALSE(client.GetButton(id, 256));
        CHECK_FALSE(client.GetButton(id, 512));
        CHECK(client.GetAxis(id, 0) == 0.0f);
        CHECK(client.GetAxis(id, 3) == 0.0f);
        CHECK_FALSE(client.GetButton(id, 65536));
        CHECK(client.GetAxis(id, 17) == 0.0f);
        CHECK(client.GetMotion(id, 0).gyro_x == 0.0f);
        CHECK(client.GetMotion(id, 0).delta_timestamp == 0);
        CHECK(Released());
    }

    PadIdentifier id;
    Probe circle;
    Probe left_trigger;
    Probe right_trigger;
    Probe left_stick;
    Probe right_stick;
    Probe motion;
    Probe touch;
};

// EmulatedConsole::SetTouchParams reads UDP touch without a guid, port or pad, so they are 0.
// UDPClient mirrors the touch of the first server's pad 0 there.
constexpr std::string_view console_touch_params = "axis_x:17,axis_y:18,button:65536";
constexpr int console_touch_button = 65536;

bool ConsoleTouched(Probe& console_touch) {
    return console_touch.Last().touch_status.pressed.value;
}

bool WaitFor(auto predicate, std::chrono::steady_clock::duration timeout) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= end) {
            return false;
        }
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

} // namespace

TEST_CASE("DSU silence releases only the silent pad and accepts input again", "[udp_release]") {
    HoldingDsuServer first_server;
    HoldingDsuServer second_server;
    const auto previous_servers = Settings::values.udp_input_servers.GetValue();
    SCOPE_EXIT {
        Settings::values.udp_input_servers.SetValue(previous_servers);
    };
    Settings::values.udp_input_servers.SetValue(
        fmt::format("{},{}", first_server.Address(), second_server.Address()));

    const auto client = std::make_shared<DSU::UDPClient>("cemuhookudp");
    InputCommon::InputFactory factory{client};
    PadPollers first{factory, first_server.Port(), 0};
    PadPollers second{factory, second_server.Port(), 4};
    Probe console_touch{factory, PadIdentifier{}, console_touch_params};
    SCOPE_EXIT {
        Settings::values.udp_input_servers.SetValue("");
        client->ReloadSockets();
    };
    first_server.SetSending(true);
    second_server.SetSending(true);
    REQUIRE(WaitFor([&] { return first.Held() && second.Held() && ConsoleTouched(console_touch); },
                    8s));
    const auto first_updates = first.circle.Updates();
    const auto second_updates = second.motion.Updates();

    first_server.SetSending(false);
    REQUIRE(WaitFor([&] { return first.Released() && !ConsoleTouched(console_touch); }, 7s));
    first.CheckReleased(*client);
    CHECK_FALSE(client->GetButton(PadIdentifier{}, console_touch_button));
    CHECK(first.circle.Updates() == first_updates + 1);
    CHECK(second.Held());
    CHECK(second.circle.Updates() == 1);
    CHECK(second.motion.Updates() > second_updates);

    first_server.SetSending(true);
    REQUIRE(WaitFor([&] { return first.Held() && ConsoleTouched(console_touch); }, 5s));
    CHECK(second.Held());
    CHECK(first.motion.Last().motion_status.delta_timestamp < 1'000'000);
}

TEST_CASE("DSU reload releases inputs before any new sample arrives", "[udp_release]") {
    HoldingDsuServer server;
    const auto previous_servers = Settings::values.udp_input_servers.GetValue();
    SCOPE_EXIT {
        Settings::values.udp_input_servers.SetValue(previous_servers);
    };
    Settings::values.udp_input_servers.SetValue(server.Address());

    const auto client = std::make_shared<DSU::UDPClient>("cemuhookudp");
    InputCommon::InputFactory factory{client};
    PadPollers pad{factory, server.Port(), 0};
    Probe console_touch{factory, PadIdentifier{}, console_touch_params};
    server.SetSending(true);
    REQUIRE(WaitFor([&] { return pad.Held() && ConsoleTouched(console_touch); }, 8s));
    const auto updates = pad.circle.Updates();
    server.SetSending(false);

    SECTION("Remove the server") {
        Settings::values.udp_input_servers.SetValue("");
    }
    SECTION("Keep the server configured") {}
    client->ReloadSockets();

    pad.CheckReleased(*client);
    CHECK(pad.circle.Updates() == updates + 1);
    CHECK_FALSE(ConsoleTouched(console_touch));
    CHECK_FALSE(client->GetButton(PadIdentifier{}, console_touch_button));
}
