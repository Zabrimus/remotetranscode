#include <map>
#include <mutex>
#include <thread>
#include "livedash.h"
#include "logger.h"
#include "uri_parser.h"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.h"

namespace livedash {

// seconds behind the live edge, if the manifest has no delay
#define DEFAULT_DELAY 10

struct Entry {
    std::string url;
    std::string userAgent;
    std::string referer;
    std::string cookies;
};

static std::mutex mutex;
static std::map<std::string, Entry> entries;
static int lastId = 0;
static httplib::Server *server = nullptr;
static int port = -1;

static bool startsWith(const std::string& str, const std::string& prefix) {
    return str.rfind(prefix, 0) == 0;
}

// an ISO 8601 duration like PT32M18.005S in s, 0 if unknown
static double isoDuration(const std::string& text) {
    double seconds = 0;
    bool time = false;
    std::string number;
    for (char c : text) {
        if (c == 'T') {
            time = true;
        } else if (isdigit(c) || c == '.') {
            number += c;
        } else if (!number.empty()) {
            double v = std::atof(number.c_str());
            number.clear();
            switch (c) {
                case 'D': seconds += v * 86400; break;
                case 'H': seconds += v * 3600; break;
                case 'M': seconds += time ? v * 60 : 0; break;
                case 'S': seconds += v; break;
                default: break;
            }
        }
    }
    return seconds;
}

static std::string xmlEscape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out += c;
        }
    }
    return out;
}

// the position of an attribute in a tag, with the white space before
static std::string::size_type attributePos(const std::string& tag, const std::string& name) {
    for (auto pos = tag.find(name + "=\""); pos != std::string::npos; pos = tag.find(name + "=\"", pos + 1)) {
        if (pos > 0 && isspace(tag[pos - 1])) {
            return pos - 1;
        }
    }
    return std::string::npos;
}

// the value of an attribute in a tag, "" if missing
static std::string attribute(const std::string& tag, const std::string& name) {
    auto pos = attributePos(tag, name);
    if (pos == std::string::npos) {
        return "";
    }
    pos += name.size() + 3;
    return tag.substr(pos, tag.find('"', pos) - pos);
}

// the same request as the browser and ffmpeg would do
static bool fetch(const Entry& e, std::string& body, std::string& location) {
    auto uri = uri::parse_uri(e.url);
    httplib::Client cli(uri.scheme + "://" + uri.authority.host + (uri.authority.port > 0 ? ":" + std::to_string(uri.authority.port) : ""));

    std::string path = uri.path.empty() ? "/" : uri.path;
    if (!uri.query_string.empty()) {
        path += "?" + uri.query_string;
    }

    httplib::Headers headers;
    if (!e.userAgent.empty()) {
        headers.emplace("User-Agent", e.userAgent);
    }
    if (!e.referer.empty()) {
        headers.emplace("Referer", e.referer);
    }
    if (!e.cookies.empty()) {
        headers.emplace("Cookie", e.cookies);
    }

    cli.set_connection_timeout(5);
    cli.set_read_timeout(15);
    cli.set_write_timeout(15);
    cli.set_follow_location(true);
    auto res = cli.Get(path, headers);
    if (res == nullptr || res->status != 200) {
        ERROR("Live DASH: unable to load {}", e.url);
        return false;
    }

    body = res->body;
    location = res->location.empty() ? e.url : res->location;
    return true;
}

// The MPD tag at the start of the url, "" if it is no DASH manifest. The download
// stops after the tag, a video is not loaded.
static std::string mpdTag(const Entry& e) {
    auto uri = uri::parse_uri(e.url);
    httplib::Client cli(uri.scheme + "://" + uri.authority.host + (uri.authority.port > 0 ? ":" + std::to_string(uri.authority.port) : ""));

    std::string path = uri.path.empty() ? "/" : uri.path;
    if (!uri.query_string.empty()) {
        path += "?" + uri.query_string;
    }

    httplib::Headers headers;
    if (!e.userAgent.empty()) {
        headers.emplace("User-Agent", e.userAgent);
    }
    if (!e.referer.empty()) {
        headers.emplace("Referer", e.referer);
    }
    if (!e.cookies.empty()) {
        headers.emplace("Cookie", e.cookies);
    }

    cli.set_connection_timeout(5);
    cli.set_read_timeout(15);
    cli.set_write_timeout(15);
    cli.set_follow_location(true);

    std::string head;
    bool found = false;
    cli.Get(path, headers,
            [](const httplib::Response& res) {
                std::string type = res.get_header_value("Content-Type");
                return res.status == 200 && type.find("video/") == std::string::npos && type.find("audio/") == std::string::npos;
            },
            [&](const char *data, size_t length) {
                head.append(data, length);
                auto start = head.find("<MPD");
                found = start != std::string::npos && head.find('>', start) != std::string::npos;
                return !found && head.size() < 65536;
            });

    if (!found) {
        return "";
    }

    auto start = head.find("<MPD");
    return head.substr(start, head.find('>', start) - start);
}

// The manifest with the delay. ffmpeg loads it from localhost, so the BaseURLs of
// the manifest must be absolute.
static std::string withDelay(std::string mpd, const std::string& location, double delay) {
    auto mpdStart = mpd.find("<MPD");
    auto mpdEnd = mpd.find('>', mpdStart);

    std::string tag = mpd.substr(mpdStart, mpdEnd - mpdStart);
    auto pos = attributePos(tag, "suggestedPresentationDelay");
    if (pos != std::string::npos) {
        tag.erase(pos, tag.find('"', tag.find('"', pos) + 1) + 1 - pos);
    }
    tag.insert(4, " suggestedPresentationDelay=\"PT" + std::to_string((int) delay) + "S\"");
    mpd.replace(mpdStart, mpdEnd - mpdStart, tag);
    mpdEnd = mpdStart + tag.size();

    auto uri = uri::parse_uri(location);
    std::string origin = uri.scheme + "://" + uri.authority.authority;
    std::string dir = location.substr(0, location.find('?'));
    dir = dir.substr(0, dir.find_last_of('/') + 1);

    // the BaseURLs of the MPD, the ones of the periods are relative to them
    auto period = mpd.find("<Period", mpdEnd);
    bool found = false;
    for (pos = mpd.find("<BaseURL", mpdEnd); pos < period; pos = mpd.find("<BaseURL", pos + 1)) {
        auto start = mpd.find('>', pos) + 1;
        auto end = mpd.find("</BaseURL>", start);
        if (end == std::string::npos || end > period) {
            break;
        }
        found = true;

        std::string base = mpd.substr(start, end - start);
        if (startsWith(base, "http://") || startsWith(base, "https://")) {
            continue;
        } else if (startsWith(base, "//")) {
            base = xmlEscape(uri.scheme) + ":" + base;
        } else if (startsWith(base, "/")) {
            base = xmlEscape(origin) + base;
        } else {
            base = xmlEscape(dir) + base;
        }

        mpd.replace(start, end - start, base);
        period = mpd.find("<Period", mpdEnd);
    }

    if (!found) {
        mpd.insert(mpdEnd + 1, "\n  <BaseURL>" + xmlEscape(dir) + "</BaseURL>");
    }

    return mpd;
}

static void serve(const httplib::Request& req, httplib::Response& res) {
    Entry e;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(req.matches[1]);
        if (it == entries.end()) {
            res.status = 404;
            return;
        }
        e = it->second;
    }

    double delay = req.has_param("delay") ? std::atof(req.get_param_value("delay").c_str()) : DEFAULT_DELAY;

    std::string mpd, location;
    if (!fetch(e, mpd, location) || mpd.find("<MPD") == std::string::npos) {
        res.status = 502;
        return;
    }

    res.set_content(withDelay(mpd, location, delay), "application/dash+xml");
}

// the server runs until the end of remotrans
static bool startServer() {
    if (server != nullptr) {
        return port > 0;
    }

    server = new httplib::Server();
    server->Get(R"(/live/(\d+)\.mpd)", serve);

    port = server->bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        ERROR("Live DASH: unable to start the http server");
        return false;
    }

    std::thread([]() { server->listen_after_bind(); }).detach();
    INFO("Live DASH: http server on port {}", port);
    return true;
}

std::string add(const std::string& url, const std::string& userAgent, const std::string& referer, const std::string& cookies, double& delay, bool& dash) {
    dash = false;
    if (!startsWith(url, "http://") && !startsWith(url, "https://")) {
        return "";
    }

    Entry e { url, userAgent, referer, cookies };
    std::string tag = mpdTag(e);
    if (tag.empty()) {
        return "";
    }

    dash = true;
    if (attribute(tag, "type") != "dynamic") {
        return "";
    }

    delay = isoDuration(attribute(tag, "suggestedPresentationDelay"));
    if (delay <= 0) {
        delay = DEFAULT_DELAY;
    }

    std::lock_guard<std::mutex> lock(mutex);
    if (!startServer()) {
        return "";
    }

    std::string id = std::to_string(++lastId);
    entries[id] = e;

    INFO("Live DASH {}: ffmpeg starts {} s behind the live edge", url, (int) delay);
    return id;
}

void remove(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    entries.erase(id);
}

std::string url(const std::string& id, double delay) {
    return "http://127.0.0.1:" + std::to_string(port) + "/live/" + id + ".mpd?delay=" + std::to_string((int) delay);
}

}
