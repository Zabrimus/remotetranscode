#pragma once

#include <string>
#include <thread>
#include <atomic>
#include "process.hpp"
#include "BrowserClient.h"
#include "VdrClient.h"
#include "transcodeconfig.h"
#include "json.hpp"
#include "download.h"
#include "m3u8handler.h"
#include "mse.h"

using json = nlohmann::json;

extern std::map<std::string, std::string> transparentVideos;

// timeouts and reconnects of ffmpeg for http(s) input
void addNetworkOptions(std::vector<std::string>& callStr, const std::string& url);

class StreamHandler {
private:
    std::string ffmpeg;

    std::atomic<TinyProcessLib::Process*> streamHandler;
    std::thread exitWatcher;          // waits for the end of the stream process
    std::atomic<bool> stopping;       // the process is stopped on purpose
    std::atomic<bool> processExited;  // the watcher has seen the end of the process

    bool enableKodi;
    std::string kodiPath;
    bool isMpdStream;
    bool isDash = false;             // the url is a DASH manifest
    int capabilities;

public:
    StreamHandler(std::string browserIp, int browserPort, std::string vdrIp, int vdrPort, TranscodeConfig& tc, std::string movie_path, const std::string& transparent_movie);
    ~StreamHandler();

    void setKodi(bool enable, std::string path);

    std::shared_ptr<std::string> probeVideo(std::string url, std::string position, std::string cookies, std::string referer, std::string userAgent, std::string postfix);
    bool streamVideo(std::string url, std::string position, std::string cookies, std::string referer, std::string userAgent);
    bool pauseVideo();
    bool resumeVideo(std::string position);
    void stopVideo();
    void terminateStream();
    bool seekTo(std::string pos);

    bool hasStreamError() { return streamError; };
    bool stopHandler() { return stopRequest; };

    std::string getAudioInfo();

    // Media Source Extensions
    std::shared_ptr<std::string> mseStart(const std::string& postfix, const std::string& duration, const std::vector<std::string>& tracks);
    bool mseAppend(int track, const std::string& data);
    bool mseReset();
    bool mseEndOfStream();

    std::string getVideoName() { return transparentVideoFile; };

    DownloadSource getDownloadSource();

private:
    std::string browserIp;
    int browserPort;

    std::atomic<bool> streamError;
    std::atomic<bool> stopRequest;

    std::string cookies;
    std::string referer;
    std::string userAgent;
    std::string postfix;
    std::string transparentVideoFile;

    // non-m3u streams
    json bstreams;
    bool ffmpegCopy;
    std::string duration;

    // m3u streams
    m3u_stream m3u;

    // MSE streams
    std::unique_ptr<MseRemuxer> mse;

    std::string currentUrl;

    // live DASH: ffmpeg gets the manifest from livedash
    std::string liveDashUrl;
    std::string liveDashId;
    double liveDashDelay = 0;

    BrowserClient* browserClient;
    VdrClient* vdrClient;

    TranscodeConfig transcodeConfig;
    std::string movie_path;
    std::string transparent_movie;


private:
    std::shared_ptr<std::string> probeFfmpeg(const std::string& url);
    std::string inputUrl(const std::string& url);
    std::shared_ptr<std::string> probeDash2ts(const std::string& url);
    bool createVideoWithLength(std::string seconds, const std::string& name);

    std::vector<std::string> prepareStreamCmd(std::string url, std::string position, std::string cookies, std::string referer, std::string userAgent);
    std::vector<std::string> prepareStreamM3uCmd(std::string url, std::string position, std::string cookies, std::string referer, std::string userAgent);
    std::vector<std::string> prepareStreamDash2tsCmd(std::string url, std::string position, std::string cookies, std::string referer, std::string userAgent);
};
