#pragma once

#include <string>

// Live DASH manifests for ffmpeg, served by a small http server on localhost.
//
// Without suggestedPresentationDelay ffmpeg starts with the segment which is still
// being written. It gets 404, skips to the next one and runs ahead of the live edge
// until it gives up (e.g. the live streams of ZDF). ffmpeg loads the manifest from
// here instead: on every request (also the updates) it is loaded from the server and
// gets a delay which ffmpeg can work with. ffmpeg keeps its http options for the
// segments.
namespace livedash {

enum class Type {
    None,       // no DASH manifest or unable to load it
    Static,     // a video with a fixed length
    Live
};

// Loads the start of the url to find out its type. A live manifest is registered
// and gets an id. The id stays empty, if ffmpeg has to use the original url.
Type add(const std::string& url, const std::string& userAgent, const std::string& referer, const std::string& cookies, std::string& id);

// Is this a manifest with several audio tracks (language, audio description) which
// ffmpeg can play, i.e. which isn't encrypted?
bool hasAudioSelection(const std::string& url, const std::string& userAgent, const std::string& referer, const std::string& cookies);

// ffmpeg starts this number of seconds further behind the live edge
void setBehind(const std::string& id, int seconds);

void remove(const std::string& id);

// the url for ffmpeg
std::string url(const std::string& id);

// stops the http server
void shutdown();

}
