/**
 * VitaPlex - Plex Client for PlayStation Vita
 * Borealis-based Application
 */

#pragma once

#include <mutex>
#include <string>
#include <functional>
#include <vector>

// Application version. Two flavours, both injected by the build system
// (CMakeLists.txt forwards them from -DAPP_VERSION / -DAPP_DISPLAY_VERSION):
//
//   VITA_PLEX_VERSION         numeric ("1.0.2" or "1.0.2.455") — embedded
//                             in Vita SFOs / PS4 pkgs / deb changelogs and
//                             sent as the X-Plex-Version header to Plex
//                             servers. Must look like a version number.
//
//   VITA_PLEX_DISPLAY_VERSION human-readable ("Beta 1.0.2") — shown in
//                             the Settings > Version cell. Can include
//                             labels and spaces.
//
// Fallbacks below apply only to ad-hoc builds that bypass CMake so the
// header still compiles standalone.
#ifndef VITA_PLEX_VERSION
#define VITA_PLEX_VERSION "2.0.0"
#endif
#ifndef VITA_PLEX_DISPLAY_VERSION
#define VITA_PLEX_DISPLAY_VERSION VITA_PLEX_VERSION
#endif
#define VITA_PLEX_VERSION_NUM 200

// Plex client identification
// X-Plex-Client-Identifier, "Unique per client" (openapi.json): made once
// per install and kept in the data folder (src/app/client_id.cpp). It was one
// fixed string for every device, so a server took all of them for one client.
namespace vitaplex { const std::string& plexClientId(); }
#define PLEX_CLIENT_ID (::vitaplex::plexClientId())
// The app's name where a user reads it: VitaStream in the Google Play build
// (VITAPLEX_STORE_BUILD, Android's "play" flavour), whose listing cannot use
// Plex's trademark, else VitaPlex. Also the product name the Plex server shows.
#ifdef VITAPLEX_STORE_BUILD
#define APP_DISPLAY_NAME "VitaStream"
#else
#define APP_DISPLAY_NAME "VitaPlex"
#endif
#define PLEX_CLIENT_NAME APP_DISPLAY_NAME
#define PLEX_CLIENT_VERSION VITA_PLEX_VERSION

// NOTE: per-platform Plex transcode identification and limits
// (previously PLEX_PLATFORM / PLEX_DEVICE / PLEX_MAX_VIDEO_* / PLEX_DEFAULT_*)
// now live in the platform abstraction layer — see
// include/platform/platform.hpp::VideoConstraints and the per-target
// implementations in src/platform/platform_<name>.cpp. Callers should read
// them via vitaplex::platform::getVideoConstraints() instead of using
// ifdef-guarded #defines.

namespace vitaplex {

struct ServerConnection;   // app/plex_client.hpp

// Theme options
enum class AppTheme {
    SYSTEM = 0,  // Follow system setting
    LIGHT = 1,
    DARK = 2
};

// Video quality options for transcoding
// Values are written to the config file, so new tiers are appended rather than
// inserted in ladder order — the pickers sort them for display instead.
enum class VideoQuality {
    ORIGINAL = 0,      // Direct play/stream
    QUALITY_1080P = 1, // 1080p 20Mbps
    QUALITY_720P = 2,  // 720p 4Mbps
    QUALITY_480P = 3,  // 480p 2Mbps (recommended for Vita)
    QUALITY_360P = 4,  // 360p 1Mbps
    QUALITY_240P = 5,  // 240p 500kbps
    QUALITY_4K = 6     // 2160p 40Mbps
};

// Subtitle size options
enum class SubtitleSize {
    SMALL = 0,
    MEDIUM = 1,
    LARGE = 2
};

// Default action when selecting a track in album view
enum class TrackDefaultAction {
    PLAY_NEXT = 0,           // Add after current track
    PLAY_NOW_REPLACE = 1,    // Replace current and play next
    ADD_TO_BOTTOM = 2,       // Add to end of queue
    PLAY_NOW_CLEAR = 3,      // Clear queue and play
    ASK_EACH_TIME = 4        // Show dialog each time
};

// Which lyrics a track's own streams should be preferred from, when it carries
// more than one. The distinction is the stream's `provider`:
//   com.plexapp.agents.localmedia  an .lrc or .txt sitting beside the file,
//                                  usually timed and usually the better copy
//   com.plexapp.agents.lyricfind   Plex's licensed provider, nothing on disk
enum class LyricsProvider {
    AUTO  = 0,   // whatever the track has; ask when it has several
    LOCAL = 1,   // prefer the file beside the track
    PLEX  = 2    // prefer Plex's provider
};

// Whether unsynced lyrics are wanted at all.
//
// A timed file (.lrc) highlights the line being sung; an untimed one (.txt) is
// a wall of text the sync view cannot follow. Which of those is worth opening
// is taste, so it is asked rather than assumed.
enum class LyricsTiming {
    BOTH       = 0,   // whatever the track has
    TIMED_ONLY = 1,   // hide unsynced: only lyrics that follow the music
    PLAIN_ONLY = 2    // hide timed: only the plain text
};

// Application settings structure
struct AppSettings {
    // UI Settings
    AppTheme theme = AppTheme::DARK;
    bool debugLogging = true;  // Enable debug logging

    // Layout Settings
    std::string hiddenLibraries;          // Comma-separated list of library keys to hide
    std::string sidebarOrder;             // Custom sidebar order. Movable ids between Home and Settings,
                                          // comma-separated. Built-ins: search,livetv,downloads,library,music;
                                          // per-library ids are "lib:<sectionKey>".
    std::string hiddenSidebarItems;       // Comma-separated built-in sidebar ids hidden via the editor
                                          // (search,livetv,downloads,library,music). Libraries use hiddenLibraries.
    std::string userLayouts;              // The three above for each Plex Home user but the current
                                          // one, by user uuid (Application::switchUserLayout); the
                                          // fields above are always the current user's.
    std::string librarySortPrefs;         // Per-section sort, encoded "key=param|label;key2=..."
    bool localServerMode = false;         // Connected directly to a server address with no Plex
                                          // account (server allows this client without auth).
                                          // isLoggedIn() is token-based, so without this flag a
                                          // token-less session would bounce back to the login
                                          // screen on the next launch.
    // In-app updates: check GitHub on startup, and the release the user
    // said "Later" to (startup checks stop offering it; manual re-offers).
    bool autoCheckUpdates = true;
    bool plexCompanion = true;            // Cast from the Plex apps (app/plex_companion.hpp)
    std::string skippedUpdateVersion;

    bool lastHadLiveTV = false;           // Server had a Live TV DVR last session. The sidebar is
                                          // built from this before the async /livetv/dvrs probe
                                          // lands (the probe no longer blocks app launch), then
                                          // corrected via rebuild if the server changed.

    // Content Display Settings
    bool showCollections = true;          // Show collections in library sections
    bool showPlaylists = true;            // Show playlists
    bool showGenres = true;               // Show genre categories
    bool hideTitlesInGrid = false;        // Hide titles under movie/show posters in grid
    bool skipSingleSeason = false;        // Skip season view for single-season shows

    // Playback Settings
    bool autoPlayNext = true;
    bool resumePlayback = true;
    bool showSubtitles = true;
    SubtitleSize subtitleSize = SubtitleSize::MEDIUM;
    // How text subtitles look (the player's subtitle panel): 0 the system's
    // caption style or mpv's own, 1 white on a dark box, 2 yellow, 3 white
    // with a heavy outline. MpvPlayer::applySubtitleStyle.
    int subtitleStyle = 0;
    int seekInterval = 10;  // seconds
    int controlsAutoHideSeconds = 5;  // Auto-hide player controls after inactivity (0 = never)
    bool autoSkipIntro = false;       // Automatically skip intro markers
    bool autoSkipCredits = false;     // Automatically skip credits markers
    // Which music player layout to build. Deliberately not hard-gated to
    // phones: forcing either one anywhere is how the big-art layout gets
    // tested on a Vita, and some people prefer it on a tablet or a desktop
    // window. 0 = Auto (phone gets Mobile, everything else Classic),
    // 1 = Classic (today's player everywhere), 2 = Mobile (big art everywhere).
    int playerLayout = 0;
    // ISO 639-1 / -2 code prefilled into the subtitle search dialog and
    // used as the default when the user opens "Search online for
    // subtitles…". Empty falls back to "en". User-editable from the
    // Settings tab.
    std::string defaultSubtitleLanguage = "en";

    // Transcode Settings — defaults are set by Application::init() from
    // platform::getVideoConstraints(). 0 means "use the platform default",
    // and downstream code treats videoQuality == ORIGINAL_UNSET the same.
    VideoQuality videoQuality = VideoQuality::QUALITY_1080P;
    int maxBitrate = 0;         // 0 = use platform default bitrate
    bool forceTranscode = false;
    // Bitstream Dolby/DTS to the receiver instead of decoding it to PCM.
    // Only ever acted on where the audio output says it accepts those
    // encodings, so this is inert on a phone speaker. Off by default: a sink
    // can advertise a codec its downstream AVR mishandles, and the failure
    // mode is silence rather than a downmix.
    bool audioPassthrough = false;

    // Network Settings
    int connectionTimeout = 180; // seconds (3 minutes for slow connections)
    bool directPlay = false;     // Try direct play first

    // SyncLounge (watch party) — remembered so the user doesn't retype them
    // each session. Server defaults to the public instance.
    std::string syncLoungeServer = "https://server.synclounge.tv";
    std::string syncLoungeRoom;

    // Windows Settings
    // Whether the app may write a Start Menu shortcut for itself. Windows will
    // not show a toast from an unpackaged app unless one exists carrying a
    // matching AppUserModelID, so this is what decides between a real
    // notification and a flashing taskbar button when a download finishes.
    // On by default; a portable install turns it off and leaves nothing behind.
    // Ignored (and not shown) anywhere but Windows.
    bool windowsStartMenuShortcut = true;

    // Download Settings
    bool deleteAfterWatch = false;     // Auto-delete after fully watched
    // Download quality. ORIGINAL keeps the source as-is on HEVC-capable
    // platforms (no transcode, full quality); a specific resolution forces a
    // server-side transcode to that size — smaller files, faster Vita encodes,
    // and plays everywhere. Maps to videoResolution + videoBitrate on
    // /downloadQueue/add (and gates the direct-vs-transcode download path).
    VideoQuality downloadQuality = VideoQuality::ORIGINAL;
    // Keep the source's surround audio instead of downmixing to 2.0 stereo
    // (drops the audioChannelCount=2 limit on transcoded downloads).
    bool downloadKeepOriginalAudio = false;
    // Embed subtitles into transcoded downloads (otherwise they're stripped
    // with subtitles=none). Direct (untranscoded) downloads always carry
    // whatever subs the source file already embeds.
    bool downloadIncludeSubtitles = false;

    // Music Settings
    TrackDefaultAction trackDefaultAction = TrackDefaultAction::ASK_EACH_TIME;  // Default action for tracks
    LyricsProvider lyricsProvider = LyricsProvider::AUTO;   // which lyrics stream to favour
    LyricsTiming   lyricsTiming   = LyricsTiming::BOTH;     // synced, unsynced, or both
    // Light each word as it is sung, where the source carries word timing
    // (Enhanced LRC, or a Plex document with stamped Spans). Off falls back to
    // lighting the whole line, which is all a plain .lrc can do anyway. It is
    // a setting because a word-timed line costs one view per word, and a long
    // song on a handheld is where that shows.
    bool lyricsWordByWord = true;
    bool backgroundMusic = true;       // Allow leaving player without stopping music
    bool backgroundVideo = false;      // Back from a video leaves its sound playing (app/video_background.hpp)
    // Vita only: what music playing does as the user leaves the app
    // (bgaudio::OutsideMusic). 0 stops it; 1 plays on in the app through the
    // system's background-music port, handed to SceShell, through the
    // package's quick menu plugin, when the system closes the app for a game;
    // 2 hands it to SceShell at once. See utils/background_audio.hpp.
    int vitaOutsideMusic = 1;
    // Vita only: downloads under way as VitaPlex closes, as starting a game
    // closes it, go on from inside SceShell through the package's quick menu
    // plugin, with their notification, until VitaPlex opens again
    // (DownloadsManager::handOverToShell). Off: they wait for VitaPlex.
    bool vitaDownloadsAfterLeaving = true;
    // Vita only: as SceShell plays the queue on, a song it cannot fetch, the
    // server not answering, is passed over for the next song on the memory
    // card, and with none it waits paused for the quick menu's play or for
    // VitaPlex (bgaudio::setOfflineSkip). Off: such songs are passed over,
    // and three in a row stop the music.
    bool vitaOfflineSkip = true;
    // Vita only: the song and its buttons in the quick menu's Music row,
    // through VitaPlex's quick menu plugin (bgaudio::setQuickMenuControls).
    bool vitaQuickMenuControls = true;
    // PS4 only: a music queue playing as VitaPlex closes goes on in the
    // PS4's own Music (quick menu) through Shell Companion's module, and is
    // taken back as VitaPlex opens (utils/background_audio_ps4.cpp).
    bool ps4ShellMusic = true;
    // PS4 only: how the Music section groups that queue's songs into tiles:
    // 0 by album, 1 by the playlist it was played from (an album's or
    // another queue's songs keep their albums).
    int ps4ShellGroup = 0;
    // Turn shuffle on whenever a new music queue starts. Mainly for remote
    // controllers: the framework MediaSession this app uses has no
    // onSetShuffleMode callback, so clients like Android Auto head units and
    // Pebble media browsers cannot toggle shuffle themselves — this lets the
    // preference be set once here instead.
    bool musicShuffleDefault = false;

    // Live TV / DVR Settings
    // Library section the user wants new DVR recordings to land in. When
    // empty, scheduleRecording falls back to whatever the server-side
    // /media/subscriptions/template recommended. The title is cached
    // alongside the ID so the settings cell can render it without an
    // extra /library/sections fetch every time the tab opens.
    // Split by recording type: a movie cannot land in a TV library, so
    // one default could never serve both. Empty = server's recommendation.
    std::string defaultDvrShowSectionId;
    std::string defaultDvrShowSectionTitle;
    std::string defaultDvrMovieSectionId;
    std::string defaultDvrMovieSectionTitle;
    // Recording knobs forwarded as /media/subscriptions?prefs[...] on the
    // POST. Defaults mirror what scheduleRecording used to hardcode.
    int  dvrStartOffsetMinutes = 2;    // Pad recording start by this many minutes
    int  dvrEndOffsetMinutes   = 2;    // Pad recording end by this many minutes
    bool dvrRecordPartials     = true; // Keep recordings that didn't fully complete
    int  dvrMinVideoQuality    = 0;    // 0 = any; higher demands better source quality
    // Series (All Episodes) default: record new airings only vs new + repeats.
    // Posted as prefs[onlyNewAirings] (the Setting the DVR template advertises;
    // 0 = New and Repeat Airings, 1 = New Airings Only). false = include repeats.
    bool dvrNewAiringsOnly     = false;
    // EPG window the Live TV tab fetches and renders. Stays a multiple of
    // 6 so the time-header slots line up; LiveTVTab clamps it on read.
    int  liveTvGuideHours      = 12;

    // Plex Home users. When true, restoring a saved session goes straight
    // into the last-used user (current behaviour). When false, the boot
    // flow shows the user picker first so the user can switch accounts
    // without logging out.
    bool autoLoginAsLastUser = true;

    // HTTP response cache. Lifetime in minutes for the global on-disk
    // cache used by PlexClient (library sections, Live TV channels,
    // Home hubs). 0 disables caching entirely; non-zero values let
    // get() reuse a cached body up to that many minutes old.
    int cacheLifetimeMinutes = 60;

    // When true, PlayerActivity overlays a small mpv-stats panel at
    // the top-left of the video so the user can see codec, hwdec,
    // FPS, frame drops, and cache state in real time. Driven from the
    // Playback Tuning dialog; off by default.
    bool showMpvStats = false;
};

/**
 * Application singleton - manages app lifecycle and global state
 */
class Application {
public:
    static Application& getInstance();

    // Initialize and run the application
    bool init();
    void run();
    void shutdown();

    // Navigation
    void pushLoginActivity();
    void pushMainActivity();
    void pushPlayerActivity(const std::string& mediaKey, bool isLocalFile = false);
    // A music track on its own (PlayerActivity::createForTrack).
    void pushTrackPlayerActivity(const std::string& mediaKey, bool isLocalFile = false);
    void pushLiveTVPlayerActivity(const std::string& streamUrl, const std::string& channelTitle,
                                  const std::string& liveSessionUuid = "");

    // Authentication state
    bool isLoggedIn() const { return !m_authToken.empty(); }
    const std::string& getAuthToken() const { return m_authToken; }
    void setAuthToken(const std::string& token) { m_authToken = token; }
    const std::string& getServerUrl() const { return m_serverUrl; }
    void setServerUrl(const std::string& url) { m_serverUrl = url; }
    // Every address of the server, home network ones marked, for the next
    // start to choose from (pickStartupServerUrl). Saved with the settings.
    void setServerAddresses(const std::vector<ServerConnection>& connections);
    // The address to connect to at start: a home network one that answers
    // within a few seconds, else the saved one, else a remote one that
    // answers. The saved one alone when no addresses are known.
    std::string pickStartupServerUrl();
    // The client connected to the saved server, once, whoever asks first:
    // the start-up restore, or the Android media browser's cold start (which
    // can run at the same time). A second caller waits for the first and
    // uses what it connected to. The address: pickStartupServerUrl's.
    bool connectSavedServer();
    // After the network changed (Android's default network: Wi-Fi, mobile,
    // a VPN coming or going): the address in use asked again, and if it no
    // longer answers, one picked again as at start (home, then away) and
    // connected to. Skipped while another connect runs. Blocking: call it
    // off the UI thread.
    void recheckServerAddress(const std::string& why);

    // Plex Home user state. The master token is the account-level token
    // returned by /users/signin or /pins/{id}; it's what fetchHomeUsers
    // and switchHomeUser need. m_authToken is the *effective* token,
    // either the master one (no user switched) or the per-user token
    // from switchHomeUser. When the user hasn't switched away from the
    // owner, master == authToken and the home-user fields stay empty.
    const std::string& getMasterAuthToken() const { return m_masterAuthToken; }
    void setMasterAuthToken(const std::string& token) { m_masterAuthToken = token; }
    const std::string& getCurrentHomeUserUuid() const { return m_currentHomeUserUuid; }
    void setCurrentHomeUserUuid(const std::string& uuid) { m_currentHomeUserUuid = uuid; }
    const std::string& getCurrentHomeUserTitle() const { return m_currentHomeUserTitle; }
    void setCurrentHomeUserTitle(const std::string& t) { m_currentHomeUserTitle = t; }

    // Settings persistence
    bool loadSettings();
    bool saveSettings();

    // Plex Home user picker. Fetches the Home users list using the
    // master token and presents a Dropdown of names. On pick, prompts
    // for a PIN if the user is protected, switches via /home/users/{uuid}/
    // switch, saves the new per-user token to settings, then invokes the
    // onComplete callback. If the account has no Plex Home, only the
    // owner, or the master token is missing, onComplete is invoked
    // immediately with no UI shown — caller proceeds normally.
    void showHomeUserPicker(std::function<void()> onComplete);
    // A Plex Home user switch: the sidebar order and hidden libraries and
    // sidebar items in use are kept for fromUuid, and toUuid's (or the
    // default, the first time) put in their place.
    void switchUserLayout(const std::string& fromUuid, const std::string& toUuid);

    // User info
    const std::string& getUsername() const { return m_username; }
    void setUsername(const std::string& name) { m_username = name; }

    // Offline mode
    bool isOfflineMode() const { return m_offlineMode; }
    void setOfflineMode(bool offline) { m_offlineMode = offline; }

    // Application settings access
    AppSettings& getSettings() { return m_settings; }
    const AppSettings& getSettings() const { return m_settings; }

    // Apply theme
    void applyTheme();

    // Apply log level based on settings
    void applyLogLevel();

    // Get quality string for display
    static std::string getQualityString(VideoQuality quality);
    static std::string getThemeString(AppTheme theme);
    static std::string getSubtitleSizeString(SubtitleSize size);
    // The Subtitle Size setting as a factor on the default size (Medium is 1),
    // times the platform's own caption size where it has one. mpv takes it as
    // sub-scale; the server, for subtitles it burns in, as a percentage.
    static float subtitleScale(SubtitleSize size);

    // Quality tiers in ladder order (best first) for the settings pickers, filtered to what this platform can decode.
    static std::vector<VideoQuality> qualityLadder();
    // Device-level, not port-level — see platform::supports4KDecode().
    static bool supports4K();
    // Decode ceiling to advertise to Plex. The platform's, except when the user
    // has asked for 4K — the server clamps to whatever we claim, so leaving the
    // 1080p bound in place would make the tier do nothing.
    static void videoLimitFor(VideoQuality quality, int& outWidth, int& outHeight);
    // Frame size to ask Plex to transcode to. ORIGINAL, and any tier this
    // device cannot decode, fall back to the platform default.
    static const char* resolutionFor(VideoQuality quality);

private:
    Application() = default;
    ~Application() = default;
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    bool m_initialized = false;
    bool m_offlineMode = false;
    std::string m_authToken;
    std::string m_masterAuthToken;
    std::string m_currentHomeUserUuid;
    std::string m_currentHomeUserTitle;
    std::string m_serverUrl;
    std::mutex m_connectMutex;          // connectSavedServer()
    bool m_savedServerConnected = false;
    // "L:<uri> R:<uri> X:<uri> ...": local, remote, relay (setServerAddresses).
    std::string m_serverAddresses;
    std::string m_username;
    AppSettings m_settings;
};

} // namespace vitaplex
