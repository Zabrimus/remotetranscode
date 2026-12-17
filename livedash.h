#pragma once

#include <string>

// Live DASH manifests for ffmpeg, served by a small http server on localhost.
//
// Without suggestedPresentationDelay ffmpeg starts with the segment which is still
// being written. It gets 404, skips to the next one and runs ahead of the live edge
// until it gives up (e.g. the live streams of ZDF). ffmpeg loads the manifest from
// here instead: on every request (also the updates) it is loaded from the server and
// gets the delay of the url. ffmpeg keeps its http options for the segments.
namespace livedash {

// Loads the start of the url and registers it, if it is a live manifest. Returns
// the id or "" if it is not live. delay is the one of the manifest or a default.
// dash tells if the url is a DASH manifest at all, live or not.
std::string add(const std::string& url, const std::string& userAgent, const std::string& referer, const std::string& cookies, double& delay, bool& dash);

void remove(const std::string& id);

// the url for ffmpeg: it starts the given seconds behind the live edge
std::string url(const std::string& id, double delay);

}
