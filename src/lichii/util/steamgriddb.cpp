// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/util/steamgriddb.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <QByteArray>
#include <QFile>
#include <QSaveFile>
#include <QString>

#include "common/cityhash.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/httplib.h"
#include "common/logging.h"
#include "common/net/ca_store.h"
#include "common/scm_rev.h"

namespace SteamGridDb {
namespace {

using namespace std::chrono;

struct Host {
    std::string origin; // https://host
    std::string prefix; // /api/v2
};

const Host ApiHost{"https://www.steamgriddb.com", "/api/v2"};
const Host ProxyHost{"https://xsemu-sgdb-zortos.unkey.app", "/api/v2"};

constexpr int CacheVersion = 1;
// The proxy's TTLs, so a cached answer is never older than the proxy's own.
constexpr s64 SearchTtl = 7 * 24 * 3600;
constexpr s64 ArtTtl = 3 * 24 * 3600;
constexpr s64 NotFoundTtl = 24 * 3600;
constexpr int MaxRunning = 2;
// Keeps a large library's first lookups under the proxy's 120 requests a minute per address.
constexpr milliseconds MinInterval{600};
constexpr int MaxAttempts = 4;
constexpr seconds MaxHold{600};
constexpr milliseconds ConnectTimeout{5000};
constexpr milliseconds ReadTimeout{8000};
constexpr milliseconds RequestTimeout{20000};
constexpr milliseconds Poll{100};
constexpr std::size_t MaxBodySize = 4 * 1024 * 1024;

std::filesystem::path Dir() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "artwork" / "sgdb";
}

QString QPath(const std::filesystem::path& path) {
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

bool WriteFile(const std::filesystem::path& path, const std::string& contents) {
    if (!Common::FS::CreateDirs(path.parent_path())) {
        return false;
    }
    QSaveFile file(QPath(path));
    return file.open(QIODevice::WriteOnly) &&
           file.write(contents.data(), static_cast<qint64>(contents.size())) ==
               static_cast<qint64>(contents.size()) &&
           file.commit();
}

std::string ReadFile(const std::filesystem::path& path, qint64 max_size) {
    QFile file(QPath(path));
    if (!file.open(QIODevice::ReadOnly) || file.size() > max_size) {
        return {};
    }
    return file.readAll().toStdString();
}

// LICHII_SGDB_PROXY replaces the proxy, for example with a self-hosted copy: https://host/api/v2.
std::optional<Host> ProxyOverride() {
    static const std::optional<Host> host = []() -> std::optional<Host> {
        const char* value = std::getenv("LICHII_SGDB_PROXY");
        if (value == nullptr || *value == '\0') {
            return std::nullopt;
        }
        std::string url{value};
        while (url.ends_with('/')) {
            url.pop_back();
        }
        constexpr std::string_view scheme = "https://";
        const auto path = url.find('/', scheme.size());
        if (!url.starts_with(scheme) || path == scheme.size()) {
            LOG_WARNING(Frontend, "LICHII_SGDB_PROXY must be an https URL; using the default");
            return std::nullopt;
        }
        if (path == std::string::npos) {
            return Host{url, "/api/v2"};
        }
        return Host{url.substr(0, path), url.substr(path)};
    }();
    return host;
}

// Holds every request while the proxy asks for a pause, and starts at most one per MinInterval
// with at most MaxRunning at once.
class Gate {
public:
    Status Enter(steady_clock::time_point deadline, const std::atomic_bool& cancel) {
        std::unique_lock lock{mutex};
        while (true) {
            if (cancel) {
                return Status::Cancelled;
            }
            const auto now = steady_clock::now();
            if (now < hold_until) {
                if (hold_until > deadline) {
                    return Status::RateLimited;
                }
                cv.wait_until(lock, std::min(hold_until, now + Poll));
                continue;
            }
            if (now >= deadline) {
                return Status::Timeout;
            }
            if (running < MaxRunning && now >= next_start) {
                ++running;
                next_start = now + MinInterval;
                return Status::Ok;
            }
            cv.wait_until(lock, running < MaxRunning ? std::min(next_start, now + Poll) : now + Poll);
        }
    }

    void Leave() {
        {
            std::scoped_lock lock{mutex};
            --running;
        }
        cv.notify_all();
    }

    // A 429 says how long to wait; a 503 is SteamGridDB's own limit on the proxy's key, so each
    // one in a row waits twice as long unless the proxy names the time.
    void Hold(int status, std::optional<int> retry_after) {
        std::scoped_lock lock{mutex};
        seconds wait{60};
        if (status == 503) {
            ++unavailable;
            wait = seconds{30} * (1 << std::min(unavailable - 1, 4));
            if (unavailable == 3 || (unavailable > 3 && (unavailable & (unavailable - 1)) == 0)) {
                LOG_WARNING(Frontend,
                            "SteamGridDB proxy answered 503 {} times in a row: SteamGridDB is "
                            "limiting the proxy's key",
                            unavailable);
            }
        }
        if (retry_after) {
            wait = seconds{*retry_after};
        }
        wait = std::clamp(wait, seconds{1}, MaxHold);
        hold_until = std::max(hold_until, steady_clock::now() + wait);
        LOG_INFO(Frontend, "SteamGridDB answered {}: artwork lookups wait {} s", status,
                 wait.count());
    }

    void Answered() {
        std::scoped_lock lock{mutex};
        unavailable = 0;
    }

private:
    std::mutex mutex;
    std::condition_variable cv;
    int running = 0;
    int unavailable = 0;
    steady_clock::time_point hold_until{};
    steady_clock::time_point next_start{};
};

Gate gate;
std::atomic_bool proxy_unavailable{false};

struct Flight {
    bool done = false;
    Response response;
};

std::mutex flights_mutex;
std::condition_variable flights_cv;
std::unordered_map<std::string, std::shared_ptr<Flight>> flights;

std::filesystem::path CacheFile(const std::string& path) {
    return Dir() / "api" / fmt::format("{:016x}.json", Common::CityHash64(path.data(), path.size()));
}

s64 Now() {
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::optional<Response> CachedAnswer(const std::string& path) {
    const auto file = CacheFile(path);
    const std::string text = ReadFile(file, MaxBodySize * 2);
    if (text.empty()) {
        return std::nullopt;
    }
    const auto json = nlohmann::json::parse(text, nullptr, false);
    if (json.is_discarded() || !json.is_object() || json.value("v", 0) != CacheVersion ||
        json.value("path", std::string{}) != path || json.value("expires", s64{0}) <= Now()) {
        std::error_code ec;
        std::filesystem::remove(file, ec);
        return std::nullopt;
    }
    const int status = json.value("status", 0);
    if (status != 200 && status != 404) {
        return std::nullopt;
    }
    return Response{status == 200 ? Status::Ok : Status::NotFound, json.value("body", std::string{}),
                    {}};
}

void RememberAnswer(const std::string& path, int status, const std::string& body) {
    const s64 ttl =
        status == 404 ? NotFoundTtl : path.starts_with("/search/") ? SearchTtl : ArtTtl;
    const nlohmann::json json{{"v", CacheVersion},     {"path", path},     {"status", status},
                              {"expires", Now() + ttl}, {"body", body}};
    if (!WriteFile(CacheFile(path), json.dump())) {
        LOG_WARNING(Frontend, "Cannot save a SteamGridDB answer to the artwork cache");
    }
}

struct Reply {
    int status = 0; // 0: no reply
    std::string body;
    std::optional<int> retry_after;
    std::string error;
};

Reply Fetch(const Host& host, const std::string& path, const std::string& api_key,
            milliseconds budget, const std::atomic_bool& cancel) {
    Reply reply;
    try {
        httplib::Client client(host.origin);
        if (!client.is_valid()) {
            reply.error = "invalid endpoint";
            return reply;
        }
        client.set_connection_timeout(std::min(budget, ConnectTimeout));
        client.set_read_timeout(std::min(budget, ReadTimeout));
        client.set_write_timeout(std::min(budget, ConnectTimeout));
        client.set_max_timeout(budget);
        Common::Net::ConfigureCaStore(client);
        httplib::Headers headers{{"User-Agent", fmt::format("Lichii/{}", Common::g_build_version)},
                                 {"Accept", "application/json"}};
        if (!api_key.empty()) {
            headers.emplace("Authorization", "Bearer " + api_key);
        }
        auto res = client.Get(host.prefix + path, headers,
                              [&cancel](size_t, size_t) { return !cancel.load(); });
        if (!res) {
            reply.error = httplib::to_string(res.error());
            return reply;
        }
        reply.status = res->status;
        if (res->body.size() > MaxBodySize) {
            reply.status = 0;
            reply.error = "unexpected response size";
            return reply;
        }
        reply.body = std::move(res->body);
        if (res->has_header("Retry-After")) {
            const std::string value = res->get_header_value("Retry-After");
            if (!value.empty() && value.size() < 6 &&
                std::ranges::all_of(value, [](unsigned char c) { return std::isdigit(c) != 0; })) {
                reply.retry_after = std::stoi(value);
            }
        }
    } catch (const std::exception& e) {
        reply.error = e.what();
    }
    return reply;
}

Response Request(const std::string& path, const std::string& api_key,
                 steady_clock::time_point deadline, const std::atomic_bool& cancel) {
    const bool own_key = !api_key.empty();
    const auto override_host = ProxyOverride();
    const Host& host = own_key ? ApiHost : override_host ? *override_host : ProxyHost;
    for (int attempt = 0; attempt < MaxAttempts; ++attempt) {
        if (!own_key && proxy_unavailable) {
            return {cancel ? Status::Cancelled : Status::ProxyUnavailable, {}, {}};
        }
        if (const Status entered = gate.Enter(deadline, cancel); entered != Status::Ok) {
            return {entered, {}, entered == Status::RateLimited ? "rate limited" : ""};
        }
        if (!own_key && proxy_unavailable) {
            gate.Leave();
            return {cancel ? Status::Cancelled : Status::ProxyUnavailable, {}, {}};
        }
        const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
        const auto budget = std::min(remaining, RequestTimeout);
        if (budget.count() <= 0) {
            gate.Leave();
            return {cancel ? Status::Cancelled : Status::Timeout, {}, "timed out"};
        }
        Reply reply = Fetch(host, path, api_key, budget, cancel);
        const bool unreachable = (reply.status == 0 && steady_clock::now() < deadline) ||
                                 reply.status == 500 || reply.status == 502 || reply.status == 504;
        const bool disable_proxy = unreachable && !own_key && !cancel;
        if (disable_proxy && !proxy_unavailable.exchange(true)) {
            LOG_WARNING(Frontend, "SteamGridDB proxy failed ({}): disabled until restart",
                        reply.status == 0 ? reply.error : fmt::format("HTTP {}", reply.status));
        }
        gate.Leave();
        if (cancel) {
            return {Status::Cancelled, {}, {}};
        }
        if (disable_proxy) {
            return {Status::ProxyUnavailable, {}, {}};
        }
        if (reply.status == 429 || reply.status == 503) {
            gate.Hold(reply.status, reply.retry_after);
            continue;
        }
        if (reply.status == 200 || reply.status == 404) {
            gate.Answered();
            RememberAnswer(path, reply.status, reply.body);
            return {reply.status == 200 ? Status::Ok : Status::NotFound, std::move(reply.body), {}};
        }
        if (own_key && (reply.status == 401 || reply.status == 403)) {
            return {Status::BadApiKey, {}, fmt::format("HTTP {}", reply.status)};
        }
        return {steady_clock::now() >= deadline ? Status::Timeout : Status::NetworkError, {},
                reply.status == 0 ? reply.error : fmt::format("HTTP {}", reply.status)};
    }
    return {Status::RateLimited, {}, "rate limited"};
}

std::string EncodePathSegment(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

// Lower case ASCII letters and digits, with "&" read as "and": names that differ only in
// punctuation or spacing compare equal. Names without any (Japanese-only) come out empty.
std::string ComparableName(std::string_view name) {
    std::string out;
    for (const unsigned char c : name) {
        if (c == '&') {
            out += "and";
        } else if (c < 0x80 && std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

int TrailingYear(std::string_view title) {
    const auto open = title.rfind('(');
    if (open == std::string_view::npos || open == 0 || !title.ends_with(')') ||
        title.size() - open != 6) {
        return 0;
    }
    const auto inner = title.substr(open + 1, 4);
    if (!std::ranges::all_of(inner, [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return 0;
    }
    return std::stoi(std::string{inner});
}

std::filesystem::path ProgramFile(std::string_view kind, u64 program_id) {
    return Dir() / kind / fmt::format("{:016X}", program_id);
}

} // namespace

Response Get(const std::string& path, const std::string& api_key,
             std::chrono::steady_clock::time_point deadline, const std::atomic_bool& cancel) {
    // Requests with different keys never share an answer, since a rejected key is no answer for
    // another one.
    const std::string key = fmt::format("{}:{}{}", api_key.size(), api_key, path);
    std::shared_ptr<Flight> flight;
    while (true) {
        if (auto cached = CachedAnswer(path)) {
            return std::move(*cached);
        }
        std::unique_lock lock{flights_mutex};
        auto& slot = flights[key];
        if (!slot) {
            slot = std::make_shared<Flight>();
            flight = slot;
            break;
        }
        const auto shared = slot;
        // The request belongs to another caller, whose deadline may be later than this one.
        while (!shared->done) {
            if (cancel) {
                return {Status::Cancelled, {}, {}};
            }
            if (steady_clock::now() >= deadline) {
                return {Status::Timeout, {}, "timed out"};
            }
            flights_cv.wait_until(lock, std::min(deadline, steady_clock::now() + Poll));
        }
        // The other caller's cancellation or deadline is not this one's: ask again.
        const Status status = shared->response.status;
        if (status != Status::Cancelled && status != Status::Timeout &&
            status != Status::RateLimited) {
            return shared->response;
        }
    }
    Response response = Request(path, api_key, deadline, cancel);
    {
        std::scoped_lock lock{flights_mutex};
        flight->response = response;
        flight->done = true;
        flights.erase(key);
    }
    flights_cv.notify_all();
    return response;
}

std::string SearchTerm(std::string_view title) {
    std::string term{title};
    if (TrailingYear(term) != 0) {
        term.erase(term.rfind('('));
    }
    for (const std::string_view mark : {"\u2122", "\u00AE", "\u00A9"}) {
        for (auto pos = term.find(mark); pos != std::string::npos; pos = term.find(mark)) {
            term.erase(pos, mark.size());
        }
    }
    // The proxy keys its cache by the lower case term with single spaces; so does this one.
    std::string out;
    for (const unsigned char c : term) {
        if (std::isspace(c)) {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
        } else {
            out.push_back(c < 0x80 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c));
        }
    }
    while (out.ends_with(' ')) {
        out.pop_back();
    }
    return out;
}

std::string AutocompletePath(std::string_view term) {
    std::string value{term};
    std::ranges::replace(value, '/', ' ');
    std::ranges::replace(value, '\\', ' ');
    return "/search/autocomplete/" + EncodePathSegment(value);
}

std::vector<Match> ParseSearch(const std::string& body) {
    std::vector<Match> out;
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (json.is_discarded() || !json.is_object() || !json.contains("data") ||
        !json["data"].is_array()) {
        return out;
    }
    for (const auto& item : json["data"]) {
        if (!item.is_object() || !item.contains("id") || !item["id"].is_number_integer()) {
            continue;
        }
        Match match{.id = item["id"].get<int>()};
        if (match.id <= 0) {
            continue;
        }
        if (item.contains("name") && item["name"].is_string()) {
            match.name = item["name"].get<std::string>();
        }
        if (item.contains("release_date") && item["release_date"].is_number_integer()) {
            match.release = item["release_date"].get<s64>();
            const year_month_day date{floor<days>(sys_seconds{seconds{match.release}})};
            match.year = static_cast<int>(date.year());
        }
        if (item.contains("verified") && item["verified"].is_boolean()) {
            match.verified = item["verified"].get<bool>();
        }
        out.push_back(std::move(match));
    }
    return out;
}

int BestMatch(const std::vector<Match>& matches, std::string_view title, bool prefer_newest) {
    if (matches.empty()) {
        return -1;
    }
    const std::string searched = ComparableName(SearchTerm(title));
    int chosen = 0;
    int exact = -1;
    for (int i = 0; i < static_cast<int>(matches.size()); ++i) {
        if (searched.empty() || ComparableName(matches[i].name) != searched) {
            continue;
        }
        if (matches[i].verified) {
            exact = i;
            break;
        }
        if (exact < 0) {
            exact = i;
        }
    }
    if (exact >= 0) {
        chosen = exact;
    }
    const std::string best = ComparableName(matches[chosen].name);
    // The year only picks between releases of the game: an entry of that year with another name
    // is a different game.
    if (const int year = TrailingYear(title); year != 0) {
        int same_name = -1;
        int searched_name = -1;
        for (int i = 0; i < static_cast<int>(matches.size()); ++i) {
            const std::string name = ComparableName(matches[i].name);
            if (matches[i].year != year || name.empty()) {
                continue;
            }
            if (same_name < 0 && name == best) {
                same_name = i;
            }
            if (searched_name < 0 && name == searched) {
                searched_name = i;
            }
        }
        if (same_name >= 0 || searched_name >= 0) {
            return same_name >= 0 ? same_name : searched_name;
        }
    }
    if (prefer_newest && !best.empty()) {
        for (int i = 0; i < static_cast<int>(matches.size()); ++i) {
            if (ComparableName(matches[i].name) == best &&
                matches[i].release > matches[chosen].release) {
                chosen = i;
            }
        }
    }
    return chosen;
}

int ChosenGame(u64 program_id) {
    const std::string text = ReadFile(ProgramFile("chosen", program_id), 32);
    if (text.empty() || text.size() > 10 ||
        !std::ranges::all_of(text, [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return 0;
    }
    return static_cast<int>(std::min<long long>(std::stoll(text), INT32_MAX));
}

void SetChosenGame(u64 program_id, int game_id) {
    const auto file = ProgramFile("chosen", program_id);
    if (game_id <= 0) {
        std::error_code ec;
        std::filesystem::remove(file, ec);
    } else if (!WriteFile(file, std::to_string(game_id))) {
        LOG_WARNING(Frontend, "Cannot save the SteamGridDB game chosen for {:016X}", program_id);
    }
}

bool ArtworkDeclined(u64 program_id) {
    std::error_code ec;
    return std::filesystem::exists(ProgramFile("declined", program_id), ec);
}

void SetArtworkDeclined(u64 program_id, bool declined) {
    const auto file = ProgramFile("declined", program_id);
    if (!declined) {
        std::error_code ec;
        std::filesystem::remove(file, ec);
    } else if (!WriteFile(file, {})) {
        LOG_WARNING(Frontend, "Cannot save the artwork choice of {:016X}", program_id);
    }
}

} // namespace SteamGridDb
