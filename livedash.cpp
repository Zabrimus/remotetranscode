#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include <tinyxml2.h>
#include "livedash.h"
#include "logger.h"
#include "m3u8handler.h"

namespace livedash {

// seconds behind the live edge, if the manifest has no delay
static const double DEFAULT_DELAY = 10;

// Seconds for one manifest including all redirects. ffmpeg waits 15 s for it, and
// the probe holds the lock of all streams.
static const int LOAD_TIMEOUT = 12;

struct Entry {
    std::string url;
    std::string userAgent;
    std::string referer;
    std::string cookies;
    int behind = 0;                         // additional seconds behind the live edge
};

struct Reply {
    std::string body;
    std::string location;                   // the url after all redirects
    std::vector<std::string> setCookies;    // of all replies, the segments may need them
};

static std::mutex mutex;
static std::map<std::string, Entry> entries;
static int lastId = 0;
static std::unique_ptr<httplib::Server> server;
static std::thread serverThread;
static int port = -1;

static bool startsWith(const std::string& str, const std::string& prefix) {
    return str.rfind(prefix, 0) == 0;
}

// an ISO 8601 duration like PT32M18.005S in s, 0 if missing or unknown
static double isoDuration(const char *text) {
    double seconds = 0;
    bool time = false;
    std::string number;
    for (const char *c = text; c != nullptr && *c != 0; ++c) {
        if (*c == 'T') {
            time = true;
        } else if ((*c >= '0' && *c <= '9') || *c == '.') {
            number += *c;
        } else if (!number.empty()) {
            double v = std::atof(number.c_str());
            number.clear();
            switch (*c) {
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

static std::string trim(const char *text) {
    std::string str = text != nullptr ? text : "";
    str.erase(0, str.find_first_not_of(" \t\r\n"));
    str.erase(str.find_last_not_of(" \t\r\n") + 1);
    return str;
}

// Position after the MPD start tag, npos if it is not (completely) there. start is
// the position of the tag.
static size_t findMpdTag(const std::string& text, size_t& start) {
    start = text.find("<MPD");
    auto end = start == std::string::npos ? start : text.find('>', start);
    return end == std::string::npos ? end : end + 1;
}

// The same request as the browser and ffmpeg would do. With tagOnly the download
// stops after the MPD tag, a video is not loaded.
//
// The redirects are followed here: httplib forgets the cookies of a redirect, returns
// a relative location as it is and changes the encoding of the path.
static bool load(const Entry& e, bool tagOnly, Reply& reply) {
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(LOAD_TIMEOUT);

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

    reply.location = e.url;
    for (int redirects = 0; redirects < 10; ++redirects) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
        if (left.count() <= 0 || (!startsWith(reply.location, "http://") && !startsWith(reply.location, "https://"))) {
            return false;
        }

        std::string url = reply.location.substr(0, reply.location.find('#'));
        auto pathStart = url.find_first_of("/?", url.find("://") + 3);
        std::string path = pathStart == std::string::npos ? "/" : url.substr(pathStart);
        if (path[0] != '/') {
            path.insert(0, "/");
        }

        httplib::Client cli(url.substr(0, pathStart));
        cli.set_connection_timeout(std::min<std::chrono::milliseconds>(left, std::chrono::seconds(5)));
        cli.set_max_timeout(left);
        cli.set_url_encode(false);      // the url is encoded already

        int status = 0;
        std::string next;
        bool complete = false;
        reply.body.clear();

        auto res = cli.Get(path, headers,
                [&](const httplib::Response& r) {
                    status = r.status;
                    next = r.get_header_value("Location");
                    for (size_t i = 0; i < r.get_header_value_count("Set-Cookie"); ++i) {
                        reply.setCookies.push_back(r.get_header_value("Set-Cookie", "", i));
                    }

                    std::string type = r.get_header_value("Content-Type");
                    return status == 200 && !startsWith(type, "video/") && !startsWith(type, "audio/");
                },
                [&](const char *data, size_t length) {
                    reply.body.append(data, length);
                    size_t start;
                    complete = tagOnly && findMpdTag(reply.body, start) != std::string::npos;
                    return !complete && (!tagOnly || reply.body.size() < 65536);
                });

        if (status >= 301 && status <= 308 && !next.empty()) {
            reply.location = resolveUrl(reply.location, next);
            continue;
        }

        return status == 200 && (complete || res != nullptr);
    }

    return false;
}

// Makes the BaseURLs of the element and its children absolute, because ffmpeg loads
// the manifest from localhost. Returns the longest duration of a segment in s.
static double resolveElement(tinyxml2::XMLElement *element, std::string base, double timescale) {
    std::string parent = base;
    for (auto e = element->FirstChildElement("BaseURL"); e != nullptr; e = e->NextSiblingElement("BaseURL")) {
        std::string url = trim(e->GetText());
        url = url.empty() ? parent : resolveUrl(parent, url);
        if (e == element->FirstChildElement("BaseURL")) {
            base = url;
        }
        e->SetText(url.c_str());
    }

    double duration = 0;
    auto segments = element->FirstChildElement("SegmentTemplate");
    if (segments != nullptr) {
        timescale = segments->DoubleAttribute("timescale", timescale);
        if (timescale > 0) {
            duration = segments->DoubleAttribute("duration") / timescale;
        }
    }

    for (auto name : { "Period", "AdaptationSet", "Representation" }) {
        for (auto e = element->FirstChildElement(name); e != nullptr; e = e->NextSiblingElement(name)) {
            duration = std::max(duration, resolveElement(e, base, timescale));
        }
    }

    return duration;
}

// the manifest for ffmpeg, "" if it is not usable
static std::string convert(const Reply& reply, int behind) {
    tinyxml2::XMLDocument doc;
    if (doc.Parse(reply.body.c_str(), reply.body.size()) != tinyxml2::XML_SUCCESS) {
        ERROR("Live DASH: unable to parse {}: {}", reply.location, doc.ErrorStr());
        return "";
    }

    auto mpd = doc.FirstChildElement("MPD");
    if (mpd == nullptr) {
        ERROR("Live DASH: {} is no manifest", reply.location);
        return "";
    }

    if (mpd->FirstChildElement("BaseURL") == nullptr) {
        mpd->InsertFirstChild(doc.NewElement("BaseURL"));
    }

    double segment = resolveElement(mpd, resolveUrl(reply.location, ""), 1);

    double depth = isoDuration(mpd->Attribute("timeShiftBufferDepth"));
    double delay = isoDuration(mpd->Attribute("suggestedPresentationDelay"));
    if (delay <= 0) {
        delay = depth > 0 ? std::min(DEFAULT_DELAY, depth / 2) : DEFAULT_DELAY;
    }

    // ffmpeg needs complete segments: the last one may just have been finished
    delay = std::ceil(std::max(delay, 2 * segment));

    // The segment numbers count from the start of the period, ffmpeg ignores it. ARD moves
    // it to play a live stream from an earlier time ("offset-1800").
    auto period = mpd->FirstChildElement("Period");
    if (segment > 0 && period != nullptr && period->NextSiblingElement("Period") == nullptr) {
        double start = isoDuration(period->Attribute("start"));
        delay += start;
        if (depth > 0) {
            depth += start;
            mpd->SetAttribute("timeShiftBufferDepth", ("PT" + std::to_string((long) std::ceil(depth)) + "S").c_str());
        }
    }
    delay += behind;
    mpd->SetAttribute("suggestedPresentationDelay", ("PT" + std::to_string((long) delay) + "S").c_str());

    // Missing means that all segments are available. ffmpeg takes it as 0 and goes
    // back to the start position with every segment.
    if (depth <= 0) {
        mpd->SetAttribute("timeShiftBufferDepth", "P1D");
    }

    DEBUG("Live DASH {}: ffmpeg starts {} s behind the live edge", reply.location, (long) delay);

    tinyxml2::XMLPrinter printer(nullptr, true);
    doc.Print(&printer);
    return printer.CStr();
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

    Reply reply;
    if (!load(e, false, reply)) {
        ERROR("Live DASH: unable to load {}", e.url);
        res.status = 502;
        return;
    }

    std::string mpd = convert(reply, e.behind);
    if (mpd.empty()) {
        res.status = 502;
        return;
    }

    for (const auto& c : reply.setCookies) {
        res.headers.emplace("Set-Cookie", c);
    }
    res.set_content(mpd, "application/dash+xml");
}

// the server runs until shutdown
static bool startServer() {
    if (server != nullptr) {
        return true;
    }

    auto s = std::make_unique<httplib::Server>();
    s->Get(R"(/live/(\d+)\.mpd)", serve);

    port = s->bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        ERROR("Live DASH: unable to start the http server");
        return false;
    }

    server = std::move(s);
    serverThread = std::thread([]() { server->listen_after_bind(); });
    server->wait_until_ready();
    INFO("Live DASH: http server on port {}", port);
    return true;
}

Type add(const std::string& url, const std::string& userAgent, const std::string& referer, const std::string& cookies, std::string& id) {
    id.clear();

    Entry e { url, userAgent, referer, cookies, 0 };
    Reply reply;
    size_t start;
    if (!load(e, true, reply)) {
        return Type::None;
    }

    auto end = findMpdTag(reply.body, start);
    if (end == std::string::npos) {
        return Type::None;
    }

    // the start tag as an element without content
    tinyxml2::XMLDocument doc;
    std::string tag = reply.body.substr(start, end - start - 1) + "/>";
    if (doc.Parse(tag.c_str()) != tinyxml2::XML_SUCCESS) {
        return Type::None;
    }

    if (!doc.RootElement()->Attribute("type", "dynamic")) {
        return Type::Static;
    }

    std::lock_guard<std::mutex> lock(mutex);
    if (startServer()) {
        id = std::to_string(++lastId);
        entries[id] = e;
        INFO("Live DASH {}: {}", id, url);
    }

    return Type::Live;
}

static bool isEncrypted(const tinyxml2::XMLElement *element) {
    for (auto e = element->FirstChildElement(); e != nullptr; e = e->NextSiblingElement()) {
        if (std::string(e->Name()) == "ContentProtection" || isEncrypted(e)) {
            return true;
        }
    }
    return false;
}

bool hasAudioSelection(const std::string& url, const std::string& userAgent, const std::string& referer, const std::string& cookies) {
    Reply reply;
    tinyxml2::XMLDocument doc;
    if (!load(Entry { url, userAgent, referer, cookies, 0 }, false, reply) || doc.Parse(reply.body.c_str()) != tinyxml2::XML_SUCCESS) {
        return false;
    }

    auto mpd = doc.FirstChildElement("MPD");
    auto period = mpd != nullptr ? mpd->FirstChildElement("Period") : nullptr;
    if (period == nullptr || isEncrypted(mpd)) {
        return false;
    }

    // the same track may exist with several bitrates or codecs
    std::set<std::string> tracks;
    for (auto set = period->FirstChildElement("AdaptationSet"); set != nullptr; set = set->NextSiblingElement("AdaptationSet")) {
        auto attribute = [set](const char *name) {
            auto value = set->Attribute(name);
            return std::string(value != nullptr ? value : "");
        };

        std::string type = attribute("mimeType");
        auto representation = set->FirstChildElement("Representation");
        if (type.empty() && representation != nullptr && representation->Attribute("mimeType") != nullptr) {
            type = representation->Attribute("mimeType");
        }

        if (attribute("contentType") != "audio" && !startsWith(type, "audio/")) {
            continue;
        }

        std::string track = attribute("lang");
        for (auto name : { "Role", "Accessibility" }) {
            auto e = set->FirstChildElement(name);
            track += std::string("|") + (e != nullptr && e->Attribute("value") != nullptr ? e->Attribute("value") : "");
        }
        tracks.insert(track);
    }

    return tracks.size() > 1;
}

void setBehind(const std::string& id, int seconds) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(id);
    if (it != entries.end()) {
        it->second.behind = seconds;
    }
}

void remove(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    entries.erase(id);
}

std::string url(const std::string& id) {
    return "http://127.0.0.1:" + std::to_string(port) + "/live/" + id + ".mpd";
}

void shutdown() {
    // not under the lock, a running request needs it
    if (server != nullptr) {
        server->stop();
        serverThread.join();
        server.reset();
    }
}

}
