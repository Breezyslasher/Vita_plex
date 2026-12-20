/**
 * VitaPlex platform layer — Android implementation.
 *
 * Selected by CMake when -DPLATFORM_ANDROID=ON. Bundles APK asset
 * extraction and supplies the cover image budget for handheld-class
 * Android devices.
 */

#include "platform/platform.hpp"
#include "utils/log_file_writer.hpp"
#include "platform/android_assets.hpp"

#include <borealis.hpp>
#include "utils/http_client.hpp"
#include "app/application.hpp"
#include "platform/paths.hpp"   // platformPath for the log file

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <thread>
#include <jni.h>
#include <SDL2/SDL.h>

// Forward declaration — defined in src/main.cpp. SDL2's Android backend
// dispatches into SDL_main() instead of main(), so we have to provide the
// SDL_main symbol here and forward it to the shared entry point.
extern "C" int VitaPlexMainEntry(int argc, char* argv[]);

extern "C" int SDL_main(int argc, char* argv[]) {
    return VitaPlexMainEntry(argc, argv);
}

namespace vitaplex {
namespace platform {

const ImageConstraints& getImageConstraints() {
    // Android LANDSCAPE (TV box, tablet landscape, phone rotated):
    // 5 cols × 160px (+14px spacing) fits inside borealis's 1280-wide
    // virtual viewport after the sidebar, and keeps GPU texture pressure
    // low on mobile GPUs. Previous 6-column 200px layout overflowed and
    // the last poster of each row was clipped.
    static const ImageConstraints landscape = {
        /* posterWidth        */ 160,
        /* posterHeight       */ 240,
        /* squareCoverSize    */ 160,
        /* landscapeWidth     */ 220,
        /* landscapeHeight    */ 125,
        /* gridColumns        */   5,
        /* gridCellSpacing    */  14,
        /* titleFontSize      */  15,
        /* subtitleFontSize   */  12,
        /* descriptionFontSize*/  11,
        /* homeTitleFontSize  */  28,
        /* homeSectionFontSize*/  20,
        /* homeRowHeight      */ 290,
        /* landscapeRowHeight */ 185,
        /* squareRowHeight    */ 215,

        /* listRowHeight            */  60,
        /* livetvChannelCardWidth   */ 160,
        /* livetvChannelRowHeight   */ 130,
        /* livetvGuideHeight        */ 430,

        /* maxCellTitleChars        */  20,
        /* maxListTitleChars        */  90,
        /* maxLiveTVProgramChars    */  22,
        /* maxLiveTVChannelChars    */  18,

        /* sidebarMinWidth          */ 240,
        /* sidebarMaxWidth          */ 400,

        /* dialogWidth              */ 520,

        /* imageCacheSize           */  60,

        /* libraryPageSize          */ 1000,
        /* playlistTrackPageSize    */ 150,
        /* musicCarouselLimit       */ 100,

        /* posterRequestWidth       */ 320,
        /* posterRequestHeight      */ 480,
        /* squareRequestSize        */ 320,
        /* landscapeRequestWidth    */ 440,
        /* landscapeRequestHeight   */ 250,
        /* detailPosterRequestWidth */ 500,
        /* detailPosterRequestHeight*/ 750,
        /* photoRequestWidth        */ 1920,
        /* photoRequestHeight       */ 1080,
    };

    // Android PORTRAIT (phone). This is the dominant Android case. The
    // viewport is something like 720×1280 in virtual coords — narrower
    // than landscape so the same poster width that was 12% of the
    // landscape screen would be 22% in portrait. Re-tune from scratch:
    //
    //   - 3 columns of slightly larger covers fills the width without
    //     a giant void on either side
    //   - sidebar shrinks aggressively so the grid has room
    //   - LiveTV guide gets taller (we have the vertical real estate)
    //   - homeRowHeight grows to match the taller posters
    //   - dialogs / lists narrow to fit phone-width comfortably
    //   - text-truncation chars drop because narrower rows fit fewer
    static const ImageConstraints portrait = {
        /* posterWidth        */ 170,
        /* posterHeight       */ 255,
        /* squareCoverSize    */ 170,
        /* landscapeWidth     */ 220,
        /* landscapeHeight    */ 125,
        /* gridColumns        */   3,  // 5 -> 3 for narrow phone width
        /* gridCellSpacing    */  10,  // tighter than landscape's 14
        /* titleFontSize      */  15,
        /* subtitleFontSize   */  12,
        /* descriptionFontSize*/  12,
        /* homeTitleFontSize  */  28,
        /* homeSectionFontSize*/  20,
        /* homeRowHeight      */ 315,
        /* landscapeRowHeight */ 185,
        /* squareRowHeight    */ 230,

        /* listRowHeight            */  64,  // taller for finger taps
        /* livetvChannelCardWidth   */ 150,
        /* livetvChannelRowHeight   */ 130,
        /* livetvGuideHeight        */ 720,  // ~2x landscape — fill the height

        /* maxCellTitleChars        */  16,
        /* maxListTitleChars        */  60,
        /* maxLiveTVProgramChars    */  16,
        /* maxLiveTVChannelChars    */  14,

        /* sidebarMinWidth          */ 180,  // tighten so grid has room
        /* sidebarMaxWidth          */ 240,

        /* dialogWidth              */ 420,

        /* imageCacheSize           */  60,

        /* libraryPageSize          */ 1000,
        /* playlistTrackPageSize    */ 150,
        /* musicCarouselLimit       */ 100,

        /* posterRequestWidth       */ 340,
        /* posterRequestHeight      */ 510,
        /* squareRequestSize        */ 340,
        /* landscapeRequestWidth    */ 440,
        /* landscapeRequestHeight   */ 250,
        /* detailPosterRequestWidth */ 540,
        /* detailPosterRequestHeight*/ 810,
        /* photoRequestWidth        */ 1080,  // phone in portrait
        /* photoRequestHeight       */ 1920,
    };

    return isPortrait() ? portrait : landscape;
}

const VideoConstraints& getVideoConstraints() {
    // Most Android devices (phones, tablets, TV boxes) decode 1080p H.264
    // High@L5.1 in hardware via MediaCodec. Bitrate default is kept
    // conservative for mobile networks.
    static const VideoConstraints v = {
        /* plexPlatform     */ "Android",
        /* plexDevice       */ "Android TV",
        /* maxVideoWidth    */ 1920,
        /* maxVideoHeight   */ 1080,
        /* maxVideoLevel    */ 51,
        /* defaultBitrate   */ 8000,
        /* defaultResolution*/ "1920x1080",
        /* defaultVideoQualityIndex */ 1,  // QUALITY_1080P
        /* supportsHevc     */ true,  // Android devices decode HEVC in hardware
    };
    return v;
}

bool supports4KDecode() {
    // Asked of MediaCodec rather than assumed: the same port runs on 4K TV
    // boxes and on phones whose decoder stops at 1080p. Probed once — walking
    // the codec list is not free, and the answer can't change while we run.
    static const bool ok = []() -> bool {
        JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
        if (!env) return false;
        jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
        if (!cls) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            return false;
        }
        jmethodID mid = env->GetStaticMethodID(cls, "supports4KDecode", "()Z");
        if (!mid) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->DeleteLocalRef(cls);
            return false;
        }
        jboolean res = env->CallStaticBooleanMethod(cls, mid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            res = JNI_FALSE;
        }
        env->DeleteLocalRef(cls);
        brls::Logger::info("Android 4K decode: {}", res == JNI_TRUE ? "yes" : "no");
        return res == JNI_TRUE;
    }();
    return ok;
}

void setPreferredRefreshRate(float contentFps) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env) return;
    jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    jmethodID mid = env->GetStaticMethodID(cls, "setPreferredRefreshRate", "(F)V");
    if (mid) {
        env->CallStaticVoidMethod(cls, mid, (jfloat)contentFps);
        if (env->ExceptionCheck()) env->ExceptionClear();
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
}

bool displaySupportsHdr() {
    // Probed once: the panel can't change under us, and this runs from mpv init.
    static const bool ok = []() -> bool {
        JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
        if (!env) return false;
        jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
        if (!cls) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            return false;
        }
        jmethodID mid = env->GetStaticMethodID(cls, "displaySupportsHdr", "()Z");
        if (!mid) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->DeleteLocalRef(cls);
            return false;
        }
        jboolean res = env->CallStaticBooleanMethod(cls, mid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            res = JNI_FALSE;
        }
        env->DeleteLocalRef(cls);
        brls::Logger::info("Android display HDR: {}", res == JNI_TRUE ? "yes" : "no");
        return res == JNI_TRUE;
    }();
    return ok;
}

int passthroughCodecs() {
    // Probed once. The answer can change if the user replugs into a different
    // AVR, but mpv only reads it at init, so re-probing would not be acted on.
    static const int mask = []() -> int {
        JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
        if (!env) return 0;
        jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
        if (!cls) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            return 0;
        }
        jmethodID mid = env->GetStaticMethodID(cls, "passthroughCodecs", "()I");
        if (!mid) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->DeleteLocalRef(cls);
            return 0;
        }
        jint res = env->CallStaticIntMethod(cls, mid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            res = 0;
        }
        env->DeleteLocalRef(cls);
        return (int)res;
    }();
    return mask;
}

const CaptionStyle& getSystemCaptionStyle() {
    // Read once. Android delivers changes through a listener, but mpv takes
    // these at init, so a mid-playback change would not be acted on anyway.
    static const CaptionStyle style = []() -> CaptionStyle {
        CaptionStyle cs;
        JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
        if (!env) return cs;
        jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
        if (!cls) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            return cs;
        }
        jmethodID mid = env->GetStaticMethodID(cls, "captionStyle", "()[I");
        if (!mid) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->DeleteLocalRef(cls);
            return cs;
        }
        jintArray arr = (jintArray)env->CallStaticObjectMethod(cls, mid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            arr = nullptr;
        }
        if (arr && env->GetArrayLength(arr) >= 6) {
            jint v[6];
            env->GetIntArrayRegion(arr, 0, 6, v);
            cs.valid = true;
            cs.fontScale = v[0] > 0 ? (float)v[0] / 1000.0f : 1.0f;
            cs.foreground = (unsigned)v[1];
            cs.background = (unsigned)v[2];
            cs.edgeColor = (unsigned)v[3];
            cs.edgeType = (int)v[4];
            cs.hasForeground = (v[5] & 1) != 0;
            cs.hasBackground = (v[5] & 2) != 0;
            cs.hasEdgeColor = (v[5] & 4) != 0;
            brls::Logger::info("Android captions: scale {:.2f} edge {} flags {}",
                               cs.fontScale, cs.edgeType, (int)v[5]);
        }
        if (arr) env->DeleteLocalRef(arr);
        env->DeleteLocalRef(cls);
        return cs;
    }();
    return style;
}

namespace {
std::function<void()> g_deepLinkHandler;
}

// Android delivers links to the activity, which holds them until
// takePendingDeepLink() below asks. Nothing is offered from a command line.
void offerDeepLink(const std::string&) {}

std::string takePendingDeepLink() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env) return {};
    jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return {};
    }
    std::string out;
    jmethodID mid = env->GetStaticMethodID(cls, "takePendingDeepLink", "()Ljava/lang/String;");
    if (mid) {
        jstring js = (jstring)env->CallStaticObjectMethod(cls, mid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (js) {
            const char* raw = env->GetStringUTFChars(js, nullptr);
            if (raw) {
                out = raw;
                env->ReleaseStringUTFChars(js, raw);
            }
        }
        if (js) env->DeleteLocalRef(js);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    return out;
}

void setDeepLinkHandler(std::function<void()> onLinkArrived) {
    g_deepLinkHandler = std::move(onLinkArrived);
}

// Not in the header: only the JNI trampoline at the bottom of this file calls it.
void invokeDeepLinkHandler() {
    if (g_deepLinkHandler) g_deepLinkHandler();
}

// Android's own view of the network and power state, written into this log by
// org.VitaPlex.app.NetworkMonitor. Started once the log file is open, so the
// first report of the network lands in the file.
static void startNetworkMonitor() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env) return;
    jclass cls = env->FindClass("org/VitaPlex/app/NetworkMonitor");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        brls::Logger::warning("Android: NetworkMonitor not found; network events will not be logged");
        return;
    }
    jmethodID mid = env->GetStaticMethodID(cls, "start", "()V");
    if (mid) {
        env->CallStaticVoidMethod(cls, mid);
        if (env->ExceptionCheck()) env->ExceptionClear();
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
}

bool init() {
    // Borealis on Android loads resources via fopen("resources/...") which
    // can't read APK assets directly, so extract them to internal storage
    // first. Must run BEFORE brls::Application::init().
    extractAndroidAssets();

    // After the assets, because it writes into the same directory those set up.
    openLogFile();
    startNetworkMonitor();

    if (!::vitaplex::HttpClient::globalInit()) {
        brls::Logger::error("Failed to initialize curl");
        return false;
    }
    return true;
}

void shutdown() {
    ::vitaplex::HttpClient::globalCleanup();
    closeLogFile();
}

namespace {
FILE* g_logFile = nullptr;
}

// Android already has logcat, and this does not replace it: borealis writes
// every line through __android_log_print from inside Logger::log, while the
// log event below fires separately. So both happen, and the file is purely
// additive.
//
// The file exists because logcat needs a PC. It lives in internal storage,
// which a file manager cannot reach either — the way to read it on the device
// is Settings > System > View Log, which is what makes this worth writing at
// all rather than a file nobody can open.
std::string getLogPath() {
    return platformPath("vitaplex.log");
}

// The log is under Context.getFilesDir(), which is app-private internal
// storage. That is a different directory from the Android/data/<pkg>/files
// folder a file manager shows, and getFilesDir() is not reachable from one at
// all — so without this the log can be read in Settings and never sent
// anywhere. Reported as exactly that: "I looked into folder and no log file".
bool canShareLogFile() { return true; }

void shareLogFile(const std::string& path) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env || path.empty()) return;

    // ApkProvider serves by bare filename out of filesDir/VitaPlex and refuses
    // anything with a separator in it, so hand it the name and not the path.
    const std::size_t slash = path.find_last_of('/');
    const std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (name.empty()) return;

    jclass cls = env->FindClass("org/VitaPlex/app/VitaPlexActivity");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    jmethodID mid = env->GetStaticMethodID(cls, "shareLog", "(Ljava/lang/String;)V");
    if (mid) {
        jstring jname = env->NewStringUTF(name.c_str());
        env->CallStaticVoidMethod(cls, mid, jname);
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (jname) env->DeleteLocalRef(jname);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
}

void openLogFile() {
    if (g_logFile) return;
    // Truncating per run kept this file bounded but destroyed the log of the
    // session being reported whenever the workaround was "reopen the app".
    // Keep the finished run; see rotateLogForNewRun.
    rotateLogForNewRun();
    g_logFile = std::fopen(getLogPath().c_str(), "w");   // truncate per run
    if (!g_logFile) {
        brls::Logger::warning("Could not open the log file at {}", getLogPath());
        return;
    }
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
            std::tm tm = *std::localtime(&tt);
            const uint64_t ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch())
                    .count() % 1000;
            // Redacted at the sink, not trusted to every caller: a log is
            // something people paste into a bug report, and an X-Plex-Token in
            // one is a credential for the whole server.
            ::vitaplex::logfile::write(
                fmt::format("{:02d}:{:02d}:{:02d}.{:03d} [{}] {}\n", tm.tm_hour, tm.tm_min,
                         tm.tm_sec, (int)ms, levelStr,
                         ::vitaplex::redactTokensInUrl(log)),
                level == brls::LogLevel::LOG_ERROR);
        });
    brls::Logger::info("Log file: {}", getLogPath());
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
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return false;

    auto size = file.tellg();
    if (size <= 0 || (std::size_t)size > maxBytes) return false;

    file.seekg(0, std::ios::beg);
    out.resize((std::size_t)size);
    file.read(reinterpret_cast<char*>(out.data()), size);
    return file.good() || file.eof();
}

void launchThread(std::function<void()> task, std::size_t /*stackSize*/) {
    // Android's bionic std::thread default stack (~1 MB) is enough for
    // our background work; stackSize hint is ignored here.
    std::thread([t = std::move(task)]() { t(); }).detach();
}

std::size_t maxConcurrentNetworkRequests() {
    return 16;
}

bool needsHardExit() {
    return false;
}

[[noreturn]] void hardExit(int code) {
    std::exit(code);
}

}  // namespace platform
}  // namespace vitaplex

#ifdef __ANDROID__
// Java -> native: a link arrived while the app was already running, so there is
// a UI to open it with right now. onCreate's link takes the polled path instead.
extern "C" JNIEXPORT void JNICALL
Java_org_VitaPlex_app_VitaPlexActivity_nativeDeepLink(JNIEnv*, jclass) {
    brls::sync([]() {
        vitaplex::platform::invokeDeepLinkHandler();
    });
}

// Java -> native: the default network changed (NetworkMonitor.onAvailable).
// The server address chosen at start may not answer on the new one: an
// Android log started on mobile data through a VPN, where the home address
// answered; when the VPN went, every request went on to the home address and
// timed out for half an hour (Android Auto's library empty, its searches and
// voice searches failing). A moment for the new network to settle, then the
// address asked again (Application::recheckServerAddress).
// Whether Android lets VitaPlex use the network now (NetworkMonitor's
// onBlockedStatusChanged). A check made while blocked reaches nothing: an
// Android log had access flip blocked/allowed/blocked within milliseconds in
// the background, and each check a second later tried every address of the
// server for nothing.
static std::atomic<bool> s_networkAllowed{true};

static void recheckServerSoon(int seconds, const char* why) {
    std::thread([seconds, why]() {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        if (!s_networkAllowed.load()) {
            brls::Logger::debug("Server: {}, but network access is blocked; not checked", why);
            return;
        }
        ::vitaplex::Application::getInstance().recheckServerAddress(why);
    }).detach();
}

extern "C" JNIEXPORT void JNICALL
Java_org_VitaPlex_app_NetworkMonitor_nativeNetworkChanged(JNIEnv*, jclass) {
    recheckServerSoon(2, "the network changed");
}

// Java -> native: Android gave VitaPlex its network back. A check made right
// after a change while it was blocked could reach nothing (an Android log: a
// VPN came up with the app cut off, every address "could not resolve"), so
// the address is asked again now. Cheap when it answers: one /identity.
extern "C" JNIEXPORT void JNICALL
Java_org_VitaPlex_app_NetworkMonitor_nativeNetworkAccess(JNIEnv*, jclass, jboolean allowed) {
    s_networkAllowed.store(allowed == JNI_TRUE);
    if (allowed == JNI_TRUE) recheckServerSoon(1, "network access came back");
}

// Java -> native: one line from NetworkMonitor. Logged straight from the
// calling thread rather than through brls::sync: the logger is thread-safe, and
// the main loop is not guaranteed to be turning at the moment the network goes,
// which is exactly when the time on the line matters.
extern "C" JNIEXPORT void JNICALL
Java_org_VitaPlex_app_NetworkMonitor_nativeLog(JNIEnv* env, jclass, jstring line) {
    if (!env || !line) return;
    const char* raw = env->GetStringUTFChars(line, nullptr);
    if (!raw) return;
    brls::Logger::info("Android: {}", raw);
    env->ReleaseStringUTFChars(line, raw);
}
#endif
