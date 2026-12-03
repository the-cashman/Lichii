// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "common/common_types.h"

/// The CLI's scripted keyboard input for unattended test runs (EDEN_NX2_KEY_SCRIPT and
/// EDEN_NX2_KEY_PIPE): parsing and timing only, so it can be tested without a window.
namespace KeyScript {

/// One key: a press (code > 0) or a release (code < 0) of keyboard key |code|.
/// The whole token must be the number; 0, INT_MIN and anything else are rejected.
[[nodiscard]] inline std::optional<int> ParseKeyCode(std::string_view token) {
    // Line endings on both sides: a pipe entry starts with the previous line's "\r\n".
    while (!token.empty() && (token.front() == ' ' || token.front() == '\t' ||
                              token.front() == '\r' || token.front() == '\n')) {
        token.remove_prefix(1);
    }
    while (!token.empty() && (token.back() == ' ' || token.back() == '\t' ||
                              token.back() == '\r' || token.back() == '\n')) {
        token.remove_suffix(1);
    }
    long long value = 0;
    const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
    if (token.empty() || error != std::errc{} || end != token.data() + token.size() ||
        value == 0 || value > INT_MAX || value < -static_cast<long long>(INT_MAX)) {
        return std::nullopt;
    }
    return static_cast<int>(value);
}

struct Event {
    double seconds{}; ///< Timed events: seconds after start-up, or after GO for go events
    u64 frame{};      ///< Frame events: after that many presents (0: a timed event)
    int code{};
};

/// The parsed EDEN_NX2_KEY_SCRIPT. Each list keeps the script's order and is played on its own
/// clock: a go event waiting for GO never holds back a start-up event, nor the other way round.
struct Script {
    std::vector<Event> startup; ///< "<seconds>:code" and "f<frame>:code"
    std::vector<Event> go;      ///< "g<seconds>:code": seconds after the GO file appeared
    std::size_t malformed{};    ///< Items skipped because they did not parse
};

[[nodiscard]] inline std::optional<double> ParseSeconds(std::string_view text) {
    // strtod over a copy: floating-point std::from_chars is missing from some standard libraries.
    if (text.empty() || text.find_first_not_of("0123456789.") != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string copy{text};
    char* end = nullptr;
    const double value = std::strtod(copy.c_str(), &end);
    if (end != copy.c_str() + copy.size() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] inline std::optional<u64> ParseFrame(std::string_view text) {
    u64 value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size() || value == 0) {
        return std::nullopt;
    }
    return value;
}

/// "when:code,when:code,...", when = "<seconds>", "f<frame>" or "g<seconds>".
[[nodiscard]] inline Script Parse(std::string_view list) {
    Script script;
    std::size_t start = 0;
    while (start < list.size()) {
        const std::size_t comma = list.find(',', start);
        const std::size_t end = comma == std::string_view::npos ? list.size() : comma;
        std::string_view item = list.substr(start, end - start);
        start = end + 1;
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t' ||
                                 item.front() == '\r' || item.front() == '\n')) {
            item.remove_prefix(1);
        }
        if (item.empty()) {
            continue;
        }
        const std::size_t colon = item.find(':');
        const std::optional<int> code = colon == std::string_view::npos
                                            ? std::nullopt
                                            : ParseKeyCode(item.substr(colon + 1));
        if (!code) {
            ++script.malformed;
            continue;
        }
        const std::string_view when = item.substr(0, colon);
        if (!when.empty() && when.front() == 'f') {
            if (const auto frame = ParseFrame(when.substr(1))) {
                script.startup.push_back({0.0, *frame, *code});
                continue;
            }
        } else if (!when.empty() && when.front() == 'g') {
            if (const auto seconds = ParseSeconds(when.substr(1))) {
                script.go.push_back({*seconds, 0, *code});
                continue;
            }
        } else if (const auto seconds = ParseSeconds(when)) {
            script.startup.push_back({*seconds, 0, *code});
            continue;
        }
        ++script.malformed;
    }
    return script;
}

/// Plays a Script: each list on its own cursor.
class Player {
public:
    /// Calls `dispatch(code)` for every event due now. `go_elapsed`: seconds since GO appeared,
    /// none while it has not.
    template <typename Dispatch>
    void Run(const Script& script, double elapsed, u64 frame, std::optional<double> go_elapsed,
             Dispatch&& dispatch) {
        while (next_startup < script.startup.size()) {
            const Event& event = script.startup[next_startup];
            if (event.frame != 0 ? event.frame > frame : event.seconds > elapsed) {
                break;
            }
            dispatch(event.code);
            ++next_startup;
        }
        while (go_elapsed && next_go < script.go.size() &&
               script.go[next_go].seconds <= *go_elapsed) {
            dispatch(script.go[next_go].code);
            ++next_go;
        }
    }

    [[nodiscard]] bool Done(const Script& script) const {
        return next_startup >= script.startup.size() && next_go >= script.go.size();
    }

private:
    std::size_t next_startup{};
    std::size_t next_go{};
};

/// EDEN_NX2_KEY_PIPE's text: "code," presses and "-code," releases, fed in whatever pieces the
/// file was read in. A key split across reads waits for its comma; a malformed one is skipped
/// without losing the next.
class PipeDecoder {
public:
    template <typename Dispatch>
    void Feed(std::string_view text, Dispatch&& dispatch) {
        rest.append(text);
        std::size_t start = 0;
        for (std::size_t comma; (comma = rest.find(',', start)) != std::string::npos;
             start = comma + 1) {
            const std::string_view item = std::string_view{rest}.substr(start, comma - start);
            if (item.find_first_not_of(" \t\r\n") == std::string_view::npos) {
                continue;
            }
            if (const auto code = ParseKeyCode(item)) {
                dispatch(*code);
            } else {
                ++malformed;
            }
        }
        rest.erase(0, start);
    }

    [[nodiscard]] std::size_t Malformed() const {
        return malformed;
    }

private:
    std::string rest;
    std::size_t malformed{};
};

} // namespace KeyScript
