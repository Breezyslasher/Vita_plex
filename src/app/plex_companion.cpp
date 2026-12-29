/**
 * VitaPlex - Plex Companion player (app/plex_companion.hpp)
 *
 * The protocol as Plex's own players speak it, and as plex-mpv-shim
 * (github.com/iwalton3/plex-mpv-shim) implements it for the Plex apps.
 */

#include "app/plex_companion.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#ifdef VITAPLEX_COMPANION

#include "activity/player_activity.hpp"
#include "app/application.hpp"
#include "app/plex_client.hpp"
#include "player/mpv_player.hpp"
#include "platform/platform.hpp"
#include "utils/http_client.hpp"
#include "utils/now_playing.hpp"

#include <borealis.hpp>

#ifdef __ANDROID__
#include <SDL2/SDL.h>
#include <jni.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using Socket = SOCKET;
static const Socket kNoSocket = INVALID_SOCKET;
static void closeSocket(Socket s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
// A list of every network interface: the desktops and Apple's systems (Android
// only has getifaddrs from API 24; the consoles not at all).
#if defined(__linux__) && !defined(__ANDROID__) || defined(__APPLE__)
#define COMPANION_IFADDRS 1
#include <ifaddrs.h>
#include <net/if.h>
#endif
using Socket = int;
static const Socket kNoSocket = -1;
static void closeSocket(Socket s) { close(s); }
#endif

namespace vitaplex {
namespace companion {

namespace {

in_addr ipOf(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    in_addr out{};
    out.s_addr = htonl(((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | d);
    return out;
}

constexpr int kHttpPort = 32500;           // Plex players' port
constexpr int kGdmPort = 32412;            // the apps' M-SEARCH for players
constexpr int kGdmHelloPort = 32413;       // HELLO / BYE, heard by servers
const in_addr kGdmGroup = ipOf(239, 0, 0, 250);

std::atomic<bool> g_running{false};
std::atomic<int> g_httpPort{0};
Socket g_httpSock = kNoSocket;
Socket g_gdmSock = kNoSocket;
std::thread g_httpThread, g_gdmThread, g_timelineThread;

// ---- who is asking for timelines ----

struct Subscriber {
    std::string host;          // empty for a poller (Plex Web): no POSTs
    int port = 0;
    std::string protocol = "http";
    int commandId = 0;
    std::string name;
    std::chrono::steady_clock::time_point seen;
    int failures = 0;
};

std::mutex g_subMutex;
std::map<std::string, Subscriber> g_subs;   // by X-Plex-Client-Identifier
std::condition_variable g_timelineCv;       // pollers wait on it
uint64_t g_timelineGen = 0;                 // bumped on each timeline
std::condition_variable g_wakeCv;           // the timeline thread waits on it
bool g_wakeNow = false;

// ---- small helpers ----

// Dotted IPv4, by hand: not every console's libc has inet_ntop / inet_pton.
std::string ipString(in_addr a) {
    const uint32_t v = ntohl(a.s_addr);
    return std::to_string(v >> 24) + "." + std::to_string((v >> 16) & 255) + "." +
           std::to_string((v >> 8) & 255) + "." + std::to_string(v & 255);
}

// True once s has something to read, within ms; false on time out. select()
// rather than SO_RCVTIMEO: the consoles' socket layers all have it.
bool readable(Socket s, int ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return select((int)s + 1, &set, nullptr, nullptr, &tv) > 0;
}

std::string xmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out += c;
        }
    }
    return out;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+') {
            out += ' ';
        } else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) &&
                   std::isxdigit((unsigned char)s[i + 2])) {
            out += (char)std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::map<std::string, std::string> parseQuery(const std::string& q) {
    std::map<std::string, std::string> out;
    std::stringstream ss(q);
    std::string part;
    while (std::getline(ss, part, '&')) {
        if (part.empty()) continue;
        const size_t eq = part.find('=');
        if (eq == std::string::npos) out[urlDecode(part)] = "";
        else out[urlDecode(part.substr(0, eq))] = urlDecode(part.substr(eq + 1));
    }
    return out;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

int toInt(const std::string& s, int fallback = 0) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    return end == s.c_str() ? fallback : (int)v;
}

// The name in the Plex apps' cast list: the computer's name on a desktop, the
// device elsewhere ("VitaPlex (PS Vita)").
std::string playerName() {
#if defined(_WIN32) || defined(COMPANION_IFADDRS) && !defined(__vita__)
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0]) {
        std::string h = host;
        if (h.size() > 6 && h.compare(h.size() - 6, 6, ".local") == 0) h.resize(h.size() - 6);
        return "VitaPlex (" + h + ")";
    }
#endif
    const char* dev = platform::getVideoConstraints().plexDevice;
    return std::string("VitaPlex (") + (dev && *dev ? dev : "player") + ")";
}

// Plex's device classes: what the apps draw for it.
std::string deviceClass() {
#if defined(__PS4__)
    return "stb";
#elif defined(__APPLE__) && TARGET_OS_TV
    return "stb";
#elif defined(__ANDROID__) || defined(__APPLE__) && TARGET_OS_IPHONE || defined(__vita__) || defined(__SWITCH__)
    return "phone";
#else
    return "pc";
#endif
}

// The server VitaPlex is connected to, for the timeline's address fields.
struct ServerParts {
    std::string protocol = "http", address;
    int port = 32400;
};

ServerParts serverParts() {
    ServerParts p;
    std::string url = PlexClient::getInstance().getServerUrl();
    const size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
        p.protocol = url.substr(0, scheme);
        url = url.substr(scheme + 3);
    }
    const size_t slash = url.find('/');
    if (slash != std::string::npos) url = url.substr(0, slash);
    const size_t colon = url.rfind(':');
    if (colon != std::string::npos) {
        p.port = toInt(url.substr(colon + 1), p.protocol == "https" ? 443 : 80);
        url = url.substr(0, colon);
    } else {
        p.port = p.protocol == "https" ? 443 : 80;
    }
    p.address = url;
    return p;
}

// ---- the timeline ----

std::string timelineXml(int commandId) {
    nowplaying::Info info;
    const bool active = nowplaying::lastInfo(info) && !info.ratingKey.empty();
    MpvPlayer& player = MpvPlayer::getInstance();
    const bool loading = active && player.isLoading();
    const char* state = !active ? "stopped" : loading ? "buffering" : info.playing ? "playing" : "paused";
    const char* kind = info.music ? "music" : "video";

    std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<MediaContainer commandID=\"" +
                      std::to_string(commandId) + "\" location=\"" +
                      (!active ? "navigation" : info.music ? "fullScreenMusic" : "fullScreenVideo") +
                      "\">\n";
    for (const char* type : {"music", "video", "photo"}) {
        if (!active || std::strcmp(type, kind) != 0) {
            xml += std::string("<Timeline type=\"") + type + "\" state=\"stopped\" />\n";
            continue;
        }
        const ServerParts sp = serverParts();
        const int64_t duration = info.durationMs > 0 ? info.durationMs : 0;
        std::string controllable = "playPause,stop,volume,stepBack,stepForward";
        if (duration > 0) controllable += ",seekTo";
        if (info.hasNext) controllable += ",skipNext";
        if (info.hasPrev || info.music) controllable += ",skipPrevious";
        if (info.showShuffle) controllable += ",shuffle";
        if (info.showRepeat) controllable += ",repeat";
        xml += std::string("<Timeline type=\"") + type + "\" state=\"" + state + "\"" +
               " time=\"" + std::to_string(info.positionMs) + "\"" +
               (duration > 0 ? " duration=\"" + std::to_string(duration) + "\" seekRange=\"0-" +
                                   std::to_string(duration) + "\""
                             : std::string()) +
               " ratingKey=\"" + xmlEscape(info.ratingKey) + "\"" +
               " key=\"/library/metadata/" + xmlEscape(info.ratingKey) + "\"" +
               (info.playQueueId > 0
                    ? " containerKey=\"/playQueues/" + std::to_string(info.playQueueId) + "\"" +
                          " playQueueID=\"" + std::to_string(info.playQueueId) + "\"" +
                          (info.playQueueItemId > 0
                               ? " playQueueItemID=\"" + std::to_string(info.playQueueItemId) + "\""
                               : std::string())
                    : std::string()) +
               " machineIdentifier=\"" +
               xmlEscape(PlexClient::getInstance().getMachineIdentifier()) + "\"" +
               " protocol=\"" + xmlEscape(sp.protocol) + "\" address=\"" + xmlEscape(sp.address) +
               "\" port=\"" + std::to_string(sp.port) + "\"" +
               " volume=\"" + std::to_string(player.getVolume()) + "\"" +
               " shuffle=\"" + (info.shuffle ? "1" : "0") + "\"" +
               " repeat=\"" +
               (info.repeat == nowplaying::RepeatMode::One   ? "1"
                : info.repeat == nowplaying::RepeatMode::All ? "2"
                                                             : "0") +
               "\" mute=\"0\" controllable=\"" + controllable + "\" />\n";
    }
    xml += "</MediaContainer>\n";
    return xml;
}

// One POST to a subscriber's /:/timeline. False when it did not take it.
bool postTimeline(const Subscriber& sub) {
    HttpClient client;
    HttpRequest req;
    req.method = "POST";
    req.url = sub.protocol + "://" + sub.host + ":" + std::to_string(sub.port) + "/:/timeline";
    req.body = timelineXml(sub.commandId);
    req.headers["Content-Type"] = "application/x-www-form-urlencoded";
    req.headers["X-Plex-Client-Identifier"] = PLEX_CLIENT_ID;
    req.headers["X-Plex-Device-Name"] = playerName();
    req.timeout = 3;
    req.connectTimeout = 2;
    const HttpResponse resp = client.request(req);
    return resp.statusCode >= 200 && resp.statusCode < 300;
}

void timelineLoop() {
    std::string lastState;
    while (g_running) {
        {
            std::unique_lock<std::mutex> lock(g_subMutex);
            g_wakeCv.wait_for(lock, std::chrono::seconds(1), [] { return g_wakeNow || !g_running; });
            g_wakeNow = false;
        }
        if (!g_running) break;

        nowplaying::Info info;
        const bool active = nowplaying::lastInfo(info) && !info.ratingKey.empty();
        const std::string state = active ? (info.playing ? "playing" : "paused") : "stopped";
        // Each second while something plays, and once when it stops.
        const bool send = active || state != lastState;
        lastState = state;
        if (!send) continue;

        std::vector<std::pair<std::string, Subscriber>> subs;
        {
            std::lock_guard<std::mutex> lock(g_subMutex);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = g_subs.begin(); it != g_subs.end();) {
                // Controllers subscribe again every ~30-60 s; one gone quiet
                // for 3 minutes, or failing ten POSTs in a row, has gone.
                if (now - it->second.seen > std::chrono::minutes(3) || it->second.failures >= 10) {
                    brls::Logger::info("Companion: {} ({}) dropped", it->second.name, it->first);
                    it = g_subs.erase(it);
                } else {
                    if (!it->second.host.empty()) subs.push_back(*it);
                    ++it;
                }
            }
            g_timelineGen++;
        }
        g_timelineCv.notify_all();   // long-polls answer now
        for (const auto& [id, sub] : subs) {
            const bool ok = postTimeline(sub);
            std::lock_guard<std::mutex> lock(g_subMutex);
            auto it = g_subs.find(id);
            if (it != g_subs.end()) it->second.failures = ok ? 0 : it->second.failures + 1;
        }
    }
}

void wakeTimeline() {
    {
        std::lock_guard<std::mutex> lock(g_subMutex);
        g_wakeNow = true;
    }
    g_wakeCv.notify_all();
}

// ---- commands ----

// playMedia: what to play, on the server VitaPlex is connected to.
void playMedia(const std::map<std::string, std::string>& q) {
    auto get = [&q](const char* k) {
        auto it = q.find(k);
        return it == q.end() ? std::string() : it->second;
    };
    std::string key = get("key");
    const std::string machine = get("machineIdentifier");
    const int offsetMs = toInt(get("offset"));
    const std::string containerKey = get("containerKey");
    const std::string type = get("type");
    if (!machine.empty() && machine != PlexClient::getInstance().getMachineIdentifier()) {
        brls::Logger::warning("Companion: playMedia for server {}, not the one VitaPlex is on ({})",
                              machine, PlexClient::getInstance().getMachineIdentifier());
        brls::sync([] {
            brls::Application::notify("Cast from another Plex server: switch VitaPlex to it first");
        });
        return;
    }
    const size_t slash = key.rfind('/');
    const std::string ratingKey = slash == std::string::npos ? key : key.substr(slash + 1);
    if (ratingKey.empty()) return;
    brls::Logger::info("Companion: playMedia {} ({}) at {} ms, queue {}", ratingKey,
                       type.empty() ? "video" : type, offsetMs, containerKey);

    // Music from a play queue: its tracks, from the one sent.
    std::vector<MediaItem> tracks;
    int startIndex = 0;
    if (type == "music" && containerKey.rfind("/playQueues/", 0) == 0) {
        const int pqId = toInt(containerKey.substr(12));
        PlexClient::PlayQueueContainer pq;
        if (pqId > 0 && PlexClient::getInstance().getPlayQueue(pqId, pq, 200)) {
            for (const auto& it : pq.items) {
                if (it.ratingKey == ratingKey) startIndex = (int)tracks.size();
                MediaItem m;
                m.ratingKey = it.ratingKey;
                m.title = it.title;
                m.grandparentTitle = it.grandparentTitle;
                m.parentTitle = it.parentTitle;
                m.thumb = !it.parentThumb.empty() ? it.parentThumb : it.thumb;
                m.duration = it.duration;
                m.type = it.type.empty() ? "track" : it.type;
                m.mediaType = it.mediaType == MediaType::UNKNOWN ? MediaType::MUSIC_TRACK : it.mediaType;
                tracks.push_back(std::move(m));
            }
        }
    }

    brls::sync([ratingKey, offsetMs, type, tracks, startIndex]() {
        auto open = [ratingKey, offsetMs, type, tracks, startIndex]() {
            if (!tracks.empty()) {
                brls::Application::pushActivity(
                    PlayerActivity::createWithQueue(tracks, startIndex, true));
            } else if (type == "music") {
                Application::getInstance().pushTrackPlayerActivity(ratingKey);
            } else {
                if (offsetMs > 0) PlayerActivity::resumeNextAt(ratingKey, offsetMs);
                Application::getInstance().pushPlayerActivity(ratingKey);
            }
        };
        // One player at a time: the one on screen goes first.
        if (PlayerActivity::isActive()) brls::Application::popActivity(brls::TransitionAnimation::NONE, open);
        else open();
    });
}

void stopPlayback() {
    brls::sync([] {
        // Music: stopped first, or leaving the player would only send it to
        // the background (the background-music setting), still playing.
        nowplaying::Info info;
        if (!nowplaying::lastInfo(info) || info.music)
            nowplaying::dispatchTransport(nowplaying::Transport::Stop);
        if (PlayerActivity::isActive()) brls::Application::popActivity(brls::TransitionAnimation::NONE);
    });
}

void transport(nowplaying::Transport t) {
    brls::sync([t] { nowplaying::dispatchTransport(t); });
}

void setParameters(const std::map<std::string, std::string>& q) {
    auto it = q.find("volume");
    if (it != q.end()) {
        const int v = std::max(0, std::min(100, toInt(it->second, 100)));
        brls::sync([v] { MpvPlayer::getInstance().setVolume(v); });
    }
    it = q.find("shuffle");
    if (it != q.end()) {
        const bool on = it->second == "1";
        brls::sync([on] { nowplaying::dispatchSetShuffle(on); });
    }
    it = q.find("repeat");
    if (it != q.end()) {
        const int r = toInt(it->second);   // Plex: 0 off, 1 one, 2 all
        const nowplaying::RepeatMode m = r == 1   ? nowplaying::RepeatMode::One
                                         : r == 2 ? nowplaying::RepeatMode::All
                                                  : nowplaying::RepeatMode::Off;
        brls::sync([m] { nowplaying::dispatchSetRepeat(m); });
    }
}

// ---- HTTP ----

struct Request {
    std::string method, path;
    std::map<std::string, std::string> query, headers;   // header names lowercased
    std::string peer;
};

void sendAll(Socket s, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
#ifdef _WIN32
        const int n = send(s, data.data() + sent, (int)(data.size() - sent), 0);
#elif defined(MSG_NOSIGNAL) && !defined(__PS4__)   // PS4: SIGPIPE ignored (platform_ps4)
        const ssize_t n = send(s, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
#else   // macOS: SO_NOSIGPIPE on the socket instead (serveConnection)
        const ssize_t n = send(s, data.data() + sent, data.size() - sent, 0);
#endif
        if (n <= 0) return;
        sent += (size_t)n;
    }
}

void respond(Socket s, const Request& req, const std::string& body, int code = 200) {
    std::string out = "HTTP/1.1 " + std::to_string(code) + (code == 200 ? " OK" : " Error") + "\r\n";
    out += "Content-Type: text/xml; charset=utf-8\r\n";
    out += "Access-Control-Allow-Origin: *\r\n";
    out += "Access-Control-Expose-Headers: X-Plex-Client-Identifier\r\n";
    out += "X-Plex-Client-Identifier: " + std::string(PLEX_CLIENT_ID) + "\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\n\r\n";
    if (req.method != "HEAD") out += body;
    sendAll(s, out);
}

std::string okXml() {
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<Response code=\"200\" status=\"OK\" />\n";
}

std::string resourcesXml() {
    const auto& vc = platform::getVideoConstraints();
    return std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<MediaContainer size=\"1\">\n") +
           "<Player title=\"" + xmlEscape(playerName()) + "\" protocol=\"plex\" protocolVersion=\"1\"" +
           " protocolCapabilities=\"timeline,playback,navigation,playqueues\"" +
           " machineIdentifier=\"" + xmlEscape(PLEX_CLIENT_ID) + "\" product=\"" +
           xmlEscape(PLEX_CLIENT_NAME) + "\" platform=\"" + xmlEscape(vc.plexPlatform) +
           "\" platformVersion=\"" + xmlEscape(PLEX_CLIENT_VERSION) + "\" deviceClass=\"" +
           deviceClass() + "\" />\n</MediaContainer>\n";
}

void handle(Socket s, const Request& req) {
    const std::string& p = req.path;
    auto header = [&req](const char* name) {
        auto it = req.headers.find(name);
        return it == req.headers.end() ? std::string() : it->second;
    };
    auto query = [&req](const char* name) {
        auto it = req.query.find(name);
        return it == req.query.end() ? std::string() : it->second;
    };
    const std::string clientId = header("x-plex-client-identifier");
    std::string deviceName = header("x-plex-device-name");
    if (deviceName.empty()) deviceName = query("X-Plex-Device-Name");

    // CORS preflight (Plex Web).
    if (req.method == "OPTIONS") {
        std::string out = "HTTP/1.1 200 OK\r\nAccess-Control-Allow-Origin: *\r\n"
                          "Access-Control-Allow-Methods: POST, GET, OPTIONS, DELETE, PUT, HEAD\r\n"
                          "Access-Control-Max-Age: 1209600\r\n";
        const std::string want = header("access-control-request-headers");
        if (!want.empty()) out += "Access-Control-Allow-Headers: " + want + "\r\n";
        out += "Content-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(s, out);
        return;
    }

    // Any request carrying a commandID moves its controller's on.
    if (!clientId.empty() && !query("commandID").empty()) {
        std::lock_guard<std::mutex> lock(g_subMutex);
        auto it = g_subs.find(clientId);
        if (it != g_subs.end()) {
            it->second.commandId = toInt(query("commandID"), it->second.commandId);
            it->second.seen = std::chrono::steady_clock::now();
        }
    }
    if (p.rfind("/player/", 0) == 0 && p.rfind("/player/timeline/", 0) != 0)
        brls::Logger::info("Companion: {} from {} ({})", p, deviceName.empty() ? req.peer : deviceName,
                           clientId);

    if (p == "/resources") {
        respond(s, req, resourcesXml());
    } else if (p == "/player/timeline/subscribe") {
        if (clientId.empty()) {
            respond(s, req, okXml(), 400);
            return;
        }
        Subscriber sub;
        sub.host = req.peer;
        sub.port = toInt(query("port"), 32400);
        sub.protocol = query("protocol").empty() ? "http" : query("protocol");
        sub.commandId = toInt(query("commandID"));
        sub.name = deviceName;
        sub.seen = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_subMutex);
            const bool isNew = g_subs.find(clientId) == g_subs.end();
            g_subs[clientId] = sub;
            if (isNew)
                brls::Logger::info("Companion: {} subscribed ({}:{})", deviceName, sub.host, sub.port);
        }
        respond(s, req, okXml());
        // Its first timeline at once, whatever is playing.
        std::thread([sub] { postTimeline(sub); }).detach();
    } else if (p == "/player/timeline/unsubscribe") {
        {
            std::lock_guard<std::mutex> lock(g_subMutex);
            g_subs.erase(clientId);
        }
        respond(s, req, okXml());
    } else if (p == "/player/timeline/poll") {
        // Plex Web: no server of its own to POST to, so it asks, and with
        // wait=1 the answer waits for the next timeline (30 s at most).
        const int commandId = toInt(query("commandID"));
        if (!clientId.empty()) {
            std::lock_guard<std::mutex> lock(g_subMutex);
            Subscriber& sub = g_subs[clientId];
            sub.commandId = commandId;
            sub.name = deviceName;
            sub.seen = std::chrono::steady_clock::now();
        }
        if (query("wait") == "1" || query("wait") == "true") {
            std::unique_lock<std::mutex> lock(g_subMutex);
            const uint64_t gen = g_timelineGen;
            g_timelineCv.wait_for(lock, std::chrono::seconds(30),
                                  [gen] { return g_timelineGen != gen || !g_running; });
        }
        respond(s, req, timelineXml(commandId));
    } else if (p == "/player/playback/playMedia" || p == "/player/application/playMedia") {
        respond(s, req, okXml());
        std::thread([q = req.query] { playMedia(q); wakeTimeline(); }).detach();
    } else if (p == "/player/playback/play") {
        transport(nowplaying::Transport::Play);
        respond(s, req, okXml());
        wakeTimeline();
    } else if (p == "/player/playback/pause") {
        transport(nowplaying::Transport::Pause);
        respond(s, req, okXml());
        wakeTimeline();
    } else if (p == "/player/playback/stop") {
        stopPlayback();
        respond(s, req, okXml());
        wakeTimeline();
    } else if (p == "/player/playback/skipNext") {
        transport(nowplaying::Transport::Next);
        respond(s, req, okXml());
    } else if (p == "/player/playback/skipPrevious") {
        transport(nowplaying::Transport::Previous);
        respond(s, req, okXml());
    } else if (p == "/player/playback/stepForward" || p == "/player/playback/bigStepForward") {
        transport(nowplaying::Transport::FastForward);
        respond(s, req, okXml());
    } else if (p == "/player/playback/stepBack" || p == "/player/playback/bigStepBack") {
        transport(nowplaying::Transport::Rewind);
        respond(s, req, okXml());
    } else if (p == "/player/playback/seekTo") {
        const int64_t ms = toInt(query("offset"));
        brls::sync([ms] { nowplaying::dispatchSeek(ms); });
        respond(s, req, okXml());
        wakeTimeline();
    } else if (p == "/player/playback/setParameters") {
        setParameters(req.query);
        respond(s, req, okXml());
        wakeTimeline();
    } else if (p.rfind("/player/", 0) == 0) {
        // setStreams, skipTo, refreshPlayQueue, navigation/*, mirror/*:
        // taken as done.
        respond(s, req, okXml());
    } else {
        respond(s, req, "<Response code=\"404\" status=\"Not Found\" />", 404);
    }
}

void serveConnection(Socket s, std::string peer) {
#if defined(SO_NOSIGPIPE) && !defined(_WIN32)
    const int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    std::string data;
    char buf[4096];
    while (data.find("\r\n\r\n") == std::string::npos && data.size() < 32 * 1024) {
        if (!readable(s, 5000)) break;   // a client that went quiet
        const int n = (int)recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        data.append(buf, (size_t)n);
    }
    const size_t headEnd = data.find("\r\n\r\n");
    if (headEnd == std::string::npos) {
        closeSocket(s);
        return;
    }
    Request req;
    req.peer = peer;
    std::stringstream head(data.substr(0, headEnd));
    std::string line, target, version;
    std::getline(head, line);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::stringstream first(line);
    first >> req.method >> target >> version;
    const size_t qm = target.find('?');
    req.path = target.substr(0, qm);
    if (qm != std::string::npos) req.query = parseQuery(target.substr(qm + 1));
    while (std::getline(head, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string value = line.substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        req.headers[lower(line.substr(0, colon))] = value;
    }
    handle(s, req);
    closeSocket(s);
}

void httpLoop() {
    while (g_running) {
        if (!readable(g_httpSock, 1000)) continue;   // a second at a time, to see stop()
        sockaddr_in from{};
#ifdef _WIN32
        int len = sizeof(from);
#else
        socklen_t len = sizeof(from);
#endif
        const Socket c = accept(g_httpSock, (sockaddr*)&from, &len);
        if (c == kNoSocket) {
            if (!g_running) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        // A poll may wait 30 s: each connection on a thread of its own.
        std::thread(serveConnection, c, ipString(from.sin_addr)).detach();
    }
}

// ---- GDM ----

std::string gdmData() {
    const auto& vc = platform::getVideoConstraints();
    std::string d;
    d += "Name: " + playerName() + "\r\n";
    d += "Port: " + std::to_string(g_httpPort.load()) + "\r\n";
    d += "Content-Type: plex/media-player\r\n";
    d += "Product: " + std::string(PLEX_CLIENT_NAME) + "\r\n";
    d += "Protocol: plex\r\n";
    d += "Protocol-Version: 1\r\n";
    d += "Protocol-Capabilities: timeline,playback,navigation,playqueues\r\n";
    d += "Version: " + std::string(PLEX_CLIENT_VERSION) + "\r\n";
    d += "Resource-Identifier: " + std::string(PLEX_CLIENT_ID) + "\r\n";
    d += "Device-Class: " + deviceClass() + "\r\n";
    d += "Platform: " + std::string(vc.plexPlatform ? vc.plexPlatform : "") + "\r\n";
    return d;
}

void gdmSend(const std::string& message, in_addr host, int port) {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    to.sin_addr = host;
    sendto(g_gdmSock, message.data(), (int)message.size(), 0, (sockaddr*)&to, sizeof(to));
}

// This machine's IPv4 addresses, loopback left out: the discovery group is
// joined, and HELLO sent, on each, not only on the default route's (a PC with
// Docker, a VPN or both Wi-Fi and Ethernet).
std::vector<in_addr> localAddresses() {
    std::vector<in_addr> out;
#ifdef _WIN32
    char host[256] = {0};
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    if (gethostname(host, sizeof(host) - 1) == 0 && getaddrinfo(host, nullptr, &hints, &res) == 0) {
        for (addrinfo* a = res; a; a = a->ai_next) {
            const in_addr ip = ((sockaddr_in*)a->ai_addr)->sin_addr;
            if ((ntohl(ip.s_addr) >> 24) != 127) out.push_back(ip);
        }
        freeaddrinfo(res);
    }
#elif defined(COMPANION_IFADDRS)
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
            if ((i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
            out.push_back(((sockaddr_in*)i->ifa_addr)->sin_addr);
        }
        freeifaddrs(list);
    }
#endif
    if (out.empty()) {
        // No interface list (Android, the consoles): the address the default
        // route leaves from, the local end of a UDP "connection" (nothing sent).
        const Socket u = socket(AF_INET, SOCK_DGRAM, 0);
        if (u != kNoSocket) {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(53);
            to.sin_addr = ipOf(8, 8, 8, 8);
            sockaddr_in local{};
#ifdef _WIN32
            int len = sizeof(local);
#else
            socklen_t len = sizeof(local);
#endif
            if (connect(u, (sockaddr*)&to, sizeof(to)) == 0 &&
                getsockname(u, (sockaddr*)&local, &len) == 0 && local.sin_addr.s_addr != 0)
                out.push_back(local.sin_addr);
            closeSocket(u);
        }
    }
    return out;
}

void gdmHello(const std::string& kind = "HELLO") {
    const std::string message = kind + " * HTTP/1.0\r\n" + gdmData();
    const auto addrs = localAddresses();
    if (addrs.empty()) {
        gdmSend(message, kGdmGroup, kGdmHelloPort);
        return;
    }
    for (const in_addr& ip : addrs) {
#ifdef IP_MULTICAST_IF
        setsockopt(g_gdmSock, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&ip, sizeof(ip));
#endif
        gdmSend(message, kGdmGroup, kGdmHelloPort);
    }
}

void gdmLoop() {
    gdmHello();
    auto lastHello = std::chrono::steady_clock::now();
    char buf[2048];
    while (g_running) {
        sockaddr_in from{};
#ifdef _WIN32
        int len = sizeof(from);
#else
        socklen_t len = sizeof(from);
#endif
        const int n = readable(g_gdmSock, 1000)
                          ? (int)recvfrom(g_gdmSock, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &len)
                          : 0;
        if (n > 0) {
            buf[n] = 0;
            if (std::strstr(buf, "M-SEARCH * HTTP/1.")) {
                const std::string reply = "HTTP/1.0 200 OK\r\n" + gdmData();
                sendto(g_gdmSock, reply.data(), (int)reply.size(), 0, (sockaddr*)&from, len);
                brls::Logger::debug("Companion: GDM search from {}, answered", ipString(from.sin_addr));
            }
        }
        // Again every 5 minutes: a server started since hears of us too.
        if (std::chrono::steady_clock::now() - lastHello > std::chrono::minutes(5)) {
            gdmHello();
            lastHello = std::chrono::steady_clock::now();
        }
    }
}

// Android drops multicast on Wi-Fi unless an app holds a multicast lock
// (NetworkMonitor.setMulticast); nothing to do elsewhere.
void platformMulticast(bool on) {
#ifdef __ANDROID__
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env) return;
    jclass cls = env->FindClass("org/VitaPlex/app/NetworkMonitor");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    jmethodID mid = env->GetStaticMethodID(cls, "setMulticast", "(Z)V");
    if (mid) env->CallStaticVoidMethod(cls, mid, (jboolean)on);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
#else
    (void)on;
#endif
}

bool openSockets() {
#ifdef _WIN32
    static bool wsa = [] {
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    if (!wsa) return false;
    const char yes = 1;
#else
    const int yes = 1;
#endif
    // HTTP: 32500, else the next few.
    g_httpSock = socket(AF_INET, SOCK_STREAM, 0);
    if (g_httpSock == kNoSocket) return false;
    setsockopt(g_httpSock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    int port = 0;
    for (int p = kHttpPort; p < kHttpPort + 10 && !port; p++) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons((uint16_t)p);
        if (bind(g_httpSock, (sockaddr*)&addr, sizeof(addr)) == 0) port = p;
    }
    if (!port || listen(g_httpSock, 16) != 0) {
        brls::Logger::error("Companion: no port for the player's HTTP server (32500-32509)");
        closeSocket(g_httpSock);
        g_httpSock = kNoSocket;
        return false;
    }
    g_httpPort = port;

    // GDM: 32412, the group joined, a timeout so the loop can end.
    g_gdmSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_gdmSock != kNoSocket) {
        setsockopt(g_gdmSock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_REUSEPORT
        setsockopt(g_gdmSock, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(kGdmPort);
        if (bind(g_gdmSock, (sockaddr*)&addr, sizeof(addr)) != 0) {
            brls::Logger::warning("Companion: GDM port {} taken; the apps may not find VitaPlex "
                                  "(another Plex player on this computer?)", kGdmPort);
        }
#ifdef IP_ADD_MEMBERSHIP
        ip_mreq mreq{};
        mreq.imr_multiaddr = kGdmGroup;
        int joined = 0;
        for (const in_addr& ip : localAddresses()) {
            mreq.imr_interface = ip;
            if (setsockopt(g_gdmSock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq)) == 0)
                joined++;
        }
        if (!joined) {
            mreq.imr_interface.s_addr = htonl(INADDR_ANY);
            if (setsockopt(g_gdmSock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq)) != 0)
                brls::Logger::warning("Companion: could not join the discovery group; the Plex apps "
                                      "may not find VitaPlex");
        }
#else
        brls::Logger::warning("Companion: no multicast here; the Plex apps may not find VitaPlex");
#endif
#ifdef IP_MULTICAST_TTL
        const unsigned char ttl = 4;
        setsockopt(g_gdmSock, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof(ttl));
#endif
    }
    return true;
}

}  // namespace

void start() {
    if (g_running) return;
    platformMulticast(true);
    if (!openSockets()) {
        platformMulticast(false);
        return;
    }
    g_running = true;
    g_httpThread = std::thread(httpLoop);
    if (g_gdmSock != kNoSocket) g_gdmThread = std::thread(gdmLoop);
    g_timelineThread = std::thread(timelineLoop);
    brls::Logger::info("Companion: casting from the Plex apps on, as \"{}\" on port {}", playerName(),
                       g_httpPort.load());
}

void stop() {
    if (!g_running) return;
    if (g_gdmSock != kNoSocket)
        gdmHello("BYE");
    g_running = false;
    wakeTimeline();
    g_timelineCv.notify_all();
    // The loops look at g_running at least once a second (select); the
    // sockets are closed once they have ended.
    if (g_httpThread.joinable()) g_httpThread.join();
    if (g_gdmThread.joinable()) g_gdmThread.join();
    if (g_timelineThread.joinable()) g_timelineThread.join();
    closeSocket(g_httpSock);
    g_httpSock = kNoSocket;
    if (g_gdmSock != kNoSocket) {
        closeSocket(g_gdmSock);
        g_gdmSock = kNoSocket;
    }
    platformMulticast(false);
    {
        std::lock_guard<std::mutex> lock(g_subMutex);
        g_subs.clear();
    }
    brls::Logger::info("Companion: casting off");
}

bool running() { return g_running; }

}  // namespace companion
}  // namespace vitaplex

#endif  // VITAPLEX_COMPANION
