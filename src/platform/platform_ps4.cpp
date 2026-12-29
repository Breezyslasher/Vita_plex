/**
 * VitaPlex platform layer — PlayStation 4 (PS4 / Orbis) implementation.
 *
 * Selected by CMake when -DPLATFORM_PS4=ON. Contains all the Orbis-specific
 * sysmodule loading, log file routing, and image-sizing constraints so the
 * rest of the codebase contains no #ifdef __PS4__ blocks.
 */

#include "platform/platform.hpp"
#include "utils/log_file_writer.hpp"

#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>   // sceKernelHasNeoMode
#include <sys/stat.h>

#include <borealis.hpp>
#include "utils/http_client.hpp"

#include <chrono>
#include <ctime>
#include <pthread.h>
#include <csignal>
#include <thread>

namespace {

FILE* g_logFile = nullptr;

bool initPs4SysModules() {
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET) < 0) {
        brls::Logger::error("Cannot load PS4 net module");
    }
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL) < 0) {
        brls::Logger::error("Cannot load PS4 SSL module");
    }
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP) < 0) {
        brls::Logger::error("Cannot load PS4 HTTP module");
    }
    // Give PS4 network stack time to become ready.
    std::this_thread::sleep_for(std::chrono::seconds(2));
    return true;
}

}  // namespace

namespace vitaplex {
namespace platform {

const ImageConstraints& getImageConstraints() {
    // PS4 runs at 1080p on a TV but borealis's virtual coordinate system
    // is only 1280 wide, so 7 columns × 220px overflowed and posters got
    // clipped horizontally. 5 columns × 170px (+ 16 spacing) ≈ 914 keeps
    // the row inside the 1280-wide content area after the 230px sidebar.
    static const ImageConstraints c = {
        /* posterWidth        */ 170,
        /* posterHeight       */ 255,
        /* squareCoverSize    */ 170,
        /* landscapeWidth     */ 240,
        /* landscapeHeight    */ 135,
        /* gridColumns        */   5,
        /* gridCellSpacing    */  16,
        /* titleFontSize      */  16,
        /* subtitleFontSize   */  13,
        /* descriptionFontSize*/  11,
        /* homeTitleFontSize  */  30,
        /* homeSectionFontSize*/  22,
        /* homeRowHeight      */ 310,
        /* landscapeRowHeight */ 195,
        /* squareRowHeight    */ 225,

        /* listRowHeight            */  64,
        /* livetvChannelCardWidth   */ 180,
        /* livetvChannelRowHeight   */ 140,
        /* livetvGuideHeight        */ 480,

        /* maxCellTitleChars        */  24,
        /* maxListTitleChars        */ 110,
        /* maxLiveTVProgramChars    */  26,
        /* maxLiveTVChannelChars    */  22,

        /* sidebarMinWidth          */ 260,
        /* sidebarMaxWidth          */ 450,

        /* dialogWidth              */ 560,

        /* imageCacheSize           */ 120,

        /* libraryPageSize          */ 500,
        /* playlistTrackPageSize    */ 200,
        /* musicCarouselLimit       */ 150,

        /* posterRequestWidth       */ 340,
        /* posterRequestHeight      */ 510,
        /* squareRequestSize        */ 340,
        /* landscapeRequestWidth    */ 480,
        /* landscapeRequestHeight   */ 270,
        /* detailPosterRequestWidth */ 600,
        /* detailPosterRequestHeight*/ 900,
        /* photoRequestWidth        */ 1920,
        /* photoRequestHeight       */ 1080,
    };
    return c;
}

const VideoConstraints& getVideoConstraints() {
    // PS4 has a hardware H.264 decoder up to level 5.1 and enough
    // bandwidth to request full-quality transcodes from Plex.
    static const VideoConstraints v = {
        /* plexPlatform     */ "PlayStation 4",
        /* plexDevice       */ "PS4",
        /* maxVideoWidth    */ 1920,
        /* maxVideoHeight   */ 1080,
        /* maxVideoLevel    */ 51,
        /* defaultBitrate   */ 10000,
        /* defaultResolution*/ "1920x1080",
        /* defaultVideoQualityIndex */ 1,  // QUALITY_1080P
        /* supportsHevc     */ true,  // PS4 has a hardware HEVC decoder
    };
    return v;
}

bool supports4KDecode() {
    // Neo (PS4 Pro) only. The base console outputs 1080p at most, so a 4K
    // transcode there is bandwidth spent on pixels it will only scale away.
    // sceKernelHasNeoMode reports the hardware; sceKernelIsNeoMode would report
    // whether this process opted into Neo mode, which is a different question.
    static const bool neo = sceKernelHasNeoMode() != 0;
    return neo;
}

// The display mode is the OS/console's business on this port; VitaPlex neither
// switches refresh rates nor sees HDR capabilities here, so both stay no-ops.
void setPreferredRefreshRate(float) {}
bool displaySupportsHdr() { return false; }
// No way to ask what the audio sink accepts, so everything is decoded to PCM exactly as before.
int passthroughCodecs() { return 0; }
// No platform caption preferences here, so subtitles keep the app's styling.
const CaptionStyle& getSystemCaptionStyle() {
    static const CaptionStyle none;
    return none;
}
// No deep-link plumbing on this port; nothing ever hands us a URL.
void offerDeepLink(const std::string&) {}
std::string takePendingDeepLink() { return {}; }
void setDeepLinkHandler(std::function<void()>) {}

bool init() {
    initPs4SysModules();

    // A socket whose other end has gone (mpv hanging up on the HTTPS proxy
    // as a streamed song is skipped, a server dropping a connection) raises
    // SIGPIPE on the next write, and its default action ends the process:
    // the PS4's CE-34878-0. Every writer here checks for the error instead.
    signal(SIGPIPE, SIG_IGN);
    // A system call the kernel does not have raises SIGSYS, which also ends
    // the process. Shell Companion's client calls GoldHEN's (500) to step out
    // of the sandbox; without GoldHEN that is such a call, and VitaPlex is to
    // go on without the plugin, the call failing, rather than end.
    signal(SIGSYS, SIG_IGN);

    if (!::vitaplex::HttpClient::globalInit()) {
        brls::Logger::error("Failed to initialize curl");
        return false;
    }

    mkdir("/data/VitaPlex", 0777);
    openLogFile();
    return true;
}

void shutdown() {
    closeLogFile();
    ::vitaplex::HttpClient::globalCleanup();
}

std::string getLogPath() {
    return "/data/VitaPlex/vitaplex.log";
}

void openLogFile() {
    if (g_logFile) return;
    // Keep the finished run; truncating on launch destroyed the log of
    // the session being reported. See rotateLogForNewRun.
    rotateLogForNewRun();
    g_logFile = std::fopen(getLogPath().c_str(), "w");
    if (!g_logFile) return;
    // Written by a thread of its own (utils/log_file_writer.hpp): a line
    // written by the thread logging it cost that thread a write to storage.
    // Error lines are still written and flushed before the logger returns.
    ::vitaplex::logfile::start(g_logFile);

    brls::Logger::getLogEvent()->subscribe(
        [](brls::Logger::TimePoint time, brls::LogLevel level, std::string log) {
            if (!g_logFile) return;

            const char* levelStr = "UNKNOWN";
            switch (level) {
                case brls::LogLevel::LOG_ERROR:   levelStr = "ERROR";   break;
                case brls::LogLevel::LOG_WARNING: levelStr = "WARNING"; break;
                case brls::LogLevel::LOG_INFO:    levelStr = "INFO";    break;
                case brls::LogLevel::LOG_DEBUG:   levelStr = "DEBUG";   break;
                case brls::LogLevel::LOG_VERBOSE: levelStr = "VERBOSE"; break;
            }

            std::time_t tt = std::chrono::system_clock::to_time_t(time);
            std::tm time_tm = *std::localtime(&tt);
            uint64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              time.time_since_epoch())
                              .count() %
                          1000;

            // Redacted at the sink, as on desktop and Android: one call site
            // that forgets to redact would otherwise put an X-Plex-Token in
            // a log that gets pasted into a bug report.
            ::vitaplex::logfile::write(
                fmt::format("{:02d}:{:02d}:{:02d}.{:03d} [{}] {}\n",
                    time_tm.tm_hour, time_tm.tm_min, time_tm.tm_sec,
                    (int)ms, levelStr, ::vitaplex::redactTokensInUrl(log)),
                level == brls::LogLevel::LOG_ERROR);
        });
    brls::Logger::info("Log file initialized");
}

void closeLogFile() {
    if (g_logFile) {
        ::vitaplex::logfile::stop();
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
}

bool readLocalFile(const std::string& path,
                   std::vector<uint8_t>& out,
                   std::size_t maxBytes) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    std::fseek(fp, 0, SEEK_END);
    long size = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (size <= 0 || (std::size_t)size > maxBytes) {
        std::fclose(fp);
        return false;
    }

    out.resize((std::size_t)size);
    std::size_t read = std::fread(out.data(), 1, (std::size_t)size, fp);
    std::fclose(fp);
    return read == (std::size_t)size;
}

std::size_t maxConcurrentNetworkRequests() {
    // sceHttp has a per-app pool; 8 is comfortable.
    return 8;
}

void launchThread(std::function<void()> task, std::size_t stackSize) {
    // PS4 musl pthread — set explicit stack size for the same reason
    // Switch needs it: the default newlib-on-Orbis stack is small enough
    // that HLS / curl operations can overflow.
    auto* taskCopy = new std::function<void()>(std::move(task));
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stackSize);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    int rc = pthread_create(&tid, &attr, [](void* arg) -> void* {
        auto* fn = static_cast<std::function<void()>*>(arg);
        (*fn)();
        delete fn;
        return nullptr;
    }, taskCopy);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        brls::Logger::error(
            "launchThread: pthread_create failed ({}), running inline",
            rc);
        (*taskCopy)();
        delete taskCopy;
    }
}

bool needsHardExit() {
    return false;
}

[[noreturn]] void hardExit(int code) {
    std::exit(code);
}

}  // namespace platform
}  // namespace vitaplex
