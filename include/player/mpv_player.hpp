/**
 * VitaPlex - MPV Video Player
 * Hardware-accelerated video playback using libmpv with GXM rendering on Vita
 */

#pragma once

#include <string>
#include <vector>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "app/application.hpp"

#if defined(__vita__)
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gxm.h>
#elif defined(__ANDROID__)
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#else
#include <mpv/client.h>
#include <mpv/render.h>
#if defined(__SWITCH__) && defined(BOREALIS_USE_OPENGL)
// Switch OpenGL build (Mesa/nouveau + GLFW): use mpv's OpenGL render API so
// mpv renders straight into a GPU texture instead of a CPU framebuffer.
#include <mpv/render_gl.h>
#endif
#endif

namespace vitaplex {

// Player states
enum class MpvPlayerState {
    IDLE,
    LOADING,
    PLAYING,
    PAUSED,
    BUFFERING,
    ENDED,
    ERROR
};

// Playback info
struct MpvPlaybackInfo {
    double position = 0.0;
    double duration = 0.0;
    int volume = 100;
    bool muted = false;
    std::string mediaTitle;
    std::string videoCodec;
    int videoWidth = 0;
    int videoHeight = 0;
    // As shown (the pixel aspect applied): a 720x352 picture of 32:27
    // pixels is 853x352 on screen. 0 until known.
    int displayWidth = 0;
    int displayHeight = 0;
    double fps = 0.0;
    std::string audioCodec;
    int audioChannels = 0;
    int sampleRate = 0;
    // The rate handed to the audio output, after any resampling. On the Vita
    // it also says which port ao_vita opened: BGM below 48 kHz, MAIN at 48.
    int outSampleRate = 0;
    int subtitleTrack = 0;
    int audioTrack = 0;
    double cacheUsed = 0.0;
    bool seeking = false;
    bool buffering = false;
    double bufferingPercent = 0.0;
};

/**
 * MPV-based video player with GXM rendering support on Vita
 */
class MpvPlayer {
public:
    static MpvPlayer& getInstance();

    // Lifecycle
    bool init();
    void shutdown();
    bool isInitialized() const { return m_mpv != nullptr; }
    bool m_videoDisabled = false;   // setVideoEnabled(false) since the last load

    // Playback control
    //
    // expectedDurationMs is the track length according to the server, when the
    // caller knows it. It is not used for display — it is what tells an early
    // end-of-stream apart from a real one. mpv's own duration comes from the
    // stream it is reading, so when that stream is cut short the duration
    // shrinks to match the position and the two can no longer be compared
    // against each other. Pass 0 when unknown (live, local files); the check
    // then falls back to mpv's figure.
    //
    // startSec is where in the file to begin, for a file mpv can seek in: a
    // download or a direct-play original. A Plex transcode cannot be seeked
    // that way; it is restarted on the server at an offset instead, so pass 0
    // there.
    //
    // The file starts playing, or loaded and paused at startSec when
    // startPaused says so. Whatever pause state the previous file was left in
    // does not carry over.
    bool loadUrl(const std::string& url, const std::string& title = "",
                 int64_t expectedDurationMs = 0, double startSec = 0.0,
                 bool startPaused = false);
    bool loadFile(const std::string& path);
    void play();
    void pause();
    void togglePause();
    void stop();

    // Audio-only mode (disables video decoding for music playback)
    void setAudioOnly(bool audioOnly);
    bool isAudioOnly() const { return m_audioOnly; }

    // Seeking
    void seekTo(double seconds);
    void seekRelative(double seconds);
    void seekPercent(double percent);
    void seekChapter(int delta);

    // Volume
    void setVolume(int percent);
    int getVolume() const;
    void adjustVolume(int delta);
    void setMute(bool muted);
    bool isMuted() const;
    void toggleMute();

    // Playback speed (clamped to 0.25x - 4x)
    void setSpeed(double speed);
    double getSpeed() const;

    // Track info (from MPV's track-list)
    struct TrackInfo {
        int id = 0;              // MPV track ID
        std::string type;        // "video", "audio", "sub"
        std::string title;       // Track title (if any)
        std::string lang;        // Language code (e.g., "eng")
        std::string codec;       // Codec name (e.g., "h264", "aac")
        bool selected = false;   // Currently selected
        bool isDefault = false;
        bool albumArt = false;   // a cover picture in the file, not a video
        bool external = false;   // added from a file of its own, not in the stream
    };

    // Tracks
    void setSubtitleTrack(int track);
    void setAudioTrack(int track);
    void setVideoTrack(int track);
    // The picture off or on while a video plays on (vid=no / vid=auto): off
    // while nobody sees it (app/video_background.hpp), so that it is not
    // decoded. On again by itself as the next file is loaded.
    void setVideoEnabled(bool enabled);
    void cycleSubtitle();
    void cycleAudio();
    void toggleSubtitles();
    void setSubtitleDelay(double seconds);
    // Where subtitles sit, in percent of the picture's height (100 = the bottom).
    void setSubtitlePosition(int percent);
    // Re-reads the Subtitle Size setting. mpv lives for the session once the
    // first playback starts it, so a change has to reach it here.
    void applySubtitleSize();
    // Apply AppSettings::subtitleStyle to the playing subtitles.
    void applySubtitleStyle();
    void setAudioDelay(double seconds);
    void disableSubtitles();
    void loadSubtitleUrl(const std::string& url, bool select = false);   // Load external subtitle (e.g. lyrics) by URL; select shows it now
    void removeExternalSubtitles();                   // Remove all external subtitle tracks

    // Get available tracks by type
    std::vector<TrackInfo> getTrackList(const std::string& type = "") const;

    // State
    MpvPlayerState getState() const { return m_state; }
    bool isPlaying() const { return m_state == MpvPlayerState::PLAYING; }
    bool isPaused() const { return m_state == MpvPlayerState::PAUSED; }
    bool isIdle() const { return m_state == MpvPlayerState::IDLE; }
    bool isLoading() const { return m_state == MpvPlayerState::LOADING || m_state == MpvPlayerState::BUFFERING; }
    bool hasEnded() const { return m_state == MpvPlayerState::ENDED; }
    bool hasError() const { return m_state == MpvPlayerState::ERROR; }
    // HLS segments of the current file given up on. A transcode whose server
    // process died has none at all (each a 404), and mpv skips them one by
    // one, still "loading", for as long as the film's segment list lasts (70 s
    // in a log) before it reports the failure.
    int segmentsFailed() const { return m_segmentsFailed.load(); }
    // ffmpeg's "stream level seek" lines since the file started: each a new
    // HTTP request into a file played as it is. A badly interleaved file (each
    // track one block) makes several a second, for as long as it plays.
    int streamJumps() const { return m_streamJumps.load(); }

    // Info
    double getPosition() const;
    double getDuration() const;
    // Seconds of the stream the demuxer holds ahead of the play head
    // (demuxer-cache-duration); 0 when not known.
    double getCacheAhead() const;
    double getPercentPosition() const;
    // Whether mpv can seek within what is currently loaded. A Plex music
    // transcode is generated on the fly and served without a length or range
    // support, so mpv cannot move inside it at all — a seek command is accepted
    // and does nothing. Callers that can restart the stream at an offset should
    // check this first rather than assuming a seek took.
    bool isSeekable() const;
    const MpvPlaybackInfo& getPlaybackInfo() const { return m_playbackInfo; }
    std::string getErrorMessage() const { return m_errorMessage; }
    // Goes up by one each time the player enters ERROR. The state stays ERROR
    // until something new is loaded, so this is how a caller that polls tells
    // a new failure from the one it has already handled.
    uint32_t errorSerial() const { return m_errorSerial.load(); }
    // Whether the server refused to go on with the stream loaded last, as
    // ffmpeg reconnected to it after a drop (an HTTP 4xx): what mpv buffered
    // plays out, and the stream ends early. The server is there all the same.
    bool streamRefused() const { return m_streamRefused.load(); }

    // A copy of what the event pump last saw, for code on another thread.
    // Takes the pump lock and never calls into libmpv, so it is safe to call
    // while the UI thread is tearing the player down.
    struct Snapshot {
        MpvPlayerState state = MpvPlayerState::IDLE;
        bool initialized = false;
        bool audioOnly = false;
        double position = 0.0;
        int outSampleRate = 0;
    };
    Snapshot snapshot();
    // The same without waiting: false, *out untouched, while another thread
    // holds the pump lock (stuck in libmpv, say). For the Vita's watcher,
    // which must never wait on the player (background_audio_psv.cpp).
    bool trySnapshot(Snapshot* out);

    // For a hang report, without taking any lock: what holds the pump lock
    // (the drain, the event being handled, on which thread, for how long) and
    // what blocking libmpv call the UI thread is in, if any. Times from
    // brls::getCPUTimeUsec().
    std::string hangReport(int64_t nowUs) const;
    // Set around a blocking libmpv call made outside the pump (getPosition,
    // getDuration): on a hang, the report names it.
    struct CallNote {
        CallNote(const MpvPlayer* p, const char* what);
        ~CallNote();
        const MpvPlayer* player;
        bool set;
    };

    // OSD
    void showOSD(const std::string& text, double durationSec = 2.0);
    void toggleOSD();

    // Options and properties
    void setOption(const std::string& name, const std::string& value);
    std::string getProperty(const std::string& name) const;

    // Update (call in render loop)
    void update();
    void render();

    // Flush GPU pipeline to serialize GXM access between MPV and NanoVG
    static void flushGpu();

    // Check if render context is available (video mode vs audio-only)
    bool hasRenderContext() const { return m_mpvRenderCtx != nullptr; }

    // Get NanoVG image handle for drawing video (returns 0 if not available)
    int getVideoImage() const { return m_nvgImage; }

    // Get video dimensions
    int getVideoWidth() const { return m_videoWidth; }
    int getVideoHeight() const { return m_videoHeight; }

#ifdef __ANDROID__
    // Direct-surface playback (see docs/android-direct-surface-playback.md).
    // mpv renders straight to a dedicated Android SurfaceView via vo=gpu
    // instead of the FBO/NanoVG composite path. The JNI layer
    // (src/platform/android_mpv_surface.cpp) owns the jobject global ref
    // and passes its address here as the mpv "wid".
    //
    // wid is reinterpret_cast<intptr_t> of a JNI global ref to the Java
    // Surface. Passing 0 detaches. Stage 1 only wires these — nothing
    // calls them until the SurfaceView lands (Stage 2) and the VO path
    // flips (Stage 4).
    void attachAndroidSurface(int64_t wid);
    void detachAndroidSurface();
    // Forwarded from the SurfaceView's surfaceChanged callback.
    void setAndroidSurfaceSize(int width, int height);
#endif

private:
    MpvPlayer() = default;
    ~MpvPlayer();
    MpvPlayer(const MpvPlayer&) = delete;
    MpvPlayer& operator=(const MpvPlayer&) = delete;

    bool initRenderContext();
    void cleanupRenderContext();
    void eventMainLoop();

    // Drains mpv's event queue independently of any UI timer. See the comment
    // on startEventThread in mpv_player.cpp.
    void startEventThread();
    void stopEventThread();
    static void onMpvWakeup(void* ctx);
    void updatePlaybackInfo();
    void handleEvent(mpv_event* event);
    void handlePropertyChange(mpv_event_property* prop, uint64_t id);
    void setState(MpvPlayerState newState);
    // ENDED still has the file loaded (keep-open=yes), so it is seekable;
    // seeking out of it resumes. See the definitions in mpv_player.cpp.
    bool canSeekNow() const;
    void resumeIfEnded();

    mpv_handle* m_mpv = nullptr;
    mpv_render_context* m_mpvRenderCtx = nullptr;
    // Atomic because the event thread writes it while the UI thread reads it
    // through isPlaying()/hasEnded()/getState().
    std::atomic<MpvPlayerState> m_state{MpvPlayerState::IDLE};
    std::atomic<uint32_t> m_errorSerial{0};     // see errorSerial()
    MpvPlaybackInfo m_playbackInfo;
    std::atomic<int> m_segmentsFailed{0};
    std::atomic<int> m_streamJumps{0};
    std::string m_errorMessage;
    std::string m_currentUrl;
    // Server-reported length of the loaded track, milliseconds; 0 when unknown. See loadUrl().
    std::atomic<int64_t> m_expectedDurationMs{0};
    std::atomic<bool> m_streamRefused{false};    // see streamRefused()
    bool m_subtitlesVisible = true;
    std::atomic<bool> m_stopping{false};        // Shutdown in progress (accessed from mpv thread)
    // These three are set while handling events and read by callers on the UI
    // thread, so they crossed threads the moment the pump moved off it.
    std::atomic<bool> m_commandPending{false};  // Async command pending
    // Set when mpv reports the current file gone (END_FILE / IDLE). stop()
    // waits on this so the previous file's decoder is actually released
    // before the caller tears the event pump down — see stop().
    std::atomic<bool> m_fileUnloaded{true};
    // Set on MPV_EVENT_SHUTDOWN. The handle is dead once that arrives:
    // commands still queue and report success but never execute. loadUrl()
    // recreates the context instead of loading into the corpse.
    std::atomic<bool> m_coreShutdown{false};
    bool m_audioOnly = false;       // Audio-only mode (no video decoding)

    // The event pump. mpv wakes onMpvWakeup from its own thread; this thread
    // does the draining, because the wakeup callback may not re-enter mpv.
    std::thread m_eventThread;
    std::mutex m_eventMutex;
    std::condition_variable m_eventCv;
    std::atomic<bool> m_eventThreadRun{false};
    bool m_eventPending = false;    // guarded by m_eventMutex
    // eventMainLoop() is now reachable from the event thread and from the UI
    // thread (update(), and stop()'s bounded wait). mpv_wait_event on one
    // handle is not safe concurrently, so the drain is serialised. Recursive
    // because an event handler runs callbacks, and one of those reaching
    // update() again must not deadlock the thread that is already draining.
    std::recursive_mutex m_pumpMutex;
    // Who holds m_pumpMutex, for hangReport (outermost holder only).
    mutable std::atomic<const char*> m_pumpWhat{nullptr};
    mutable std::atomic<int> m_pumpEvent{-1};
    mutable std::atomic<bool> m_pumpOnUi{false};
    mutable std::atomic<int64_t> m_pumpSinceUs{0};
    mutable std::atomic<const char*> m_callWhat{nullptr};
    mutable std::atomic<int64_t> m_callSinceUs{0};
    friend struct PumpNote;

    // Static callback for render updates (called from MPV thread)
    static void onRenderUpdate(void* ctx);

#ifdef __vita__
    // GXM render resources
    void* m_gxmFramebuffer = nullptr;   // GXM framebuffer structure
    mpv_gxm_fbo m_mpvFbo = {};          // MPV GXM FBO parameters
    int m_flipY = 1;                    // Flip Y for correct orientation (matching switchfin)
    mpv_render_param m_mpvParams[3] = {};  // Render params: FLIP_Y + GXM_FBO + INVALID
#endif

#ifdef __ANDROID__
    // OpenGL render resources (Android TV: zero-copy GPU rendering).
    // mpv renders into m_glFbo, which has a NanoVG-managed GL texture as its
    // color attachment. NanoVG draws from that texture the next frame — no
    // CPU copy in the pipeline. Orientation is handled by NVG_IMAGE_FLIPY on
    // the NanoVG image; mpv renders natively (no MPV_RENDER_PARAM_FLIP_Y).
    unsigned int m_glFbo = 0;
    mpv_opengl_fbo m_mpvOpenGLFbo = {};
    mpv_render_param m_mpvParams[2] = {};
#endif

#if defined(__SWITCH__) && defined(BOREALIS_USE_OPENGL)
    // Switch OpenGL (Mesa/nouveau + GLFW) zero-copy GPU render path, mirroring
    // the Android one above. mpv renders into m_glFbo, whose color attachment
    // is a NanoVG-managed GL texture, so there's no per-frame CPU upload — the
    // big difference from the software path and the main cure for choppy Switch
    // video. switchfin uses deko3d for the same effect, but VitaPlex's borealis
    // has no deko3d/NanoVG interop helper, whereas the OpenGL build exposes
    // nvglImageHandleGL3 and fits the existing offscreen-composite model.
    //
    // If the prebuilt switch-libmpv was built without GL render support,
    // initRenderContext() falls back to the software path (m_videoBuffer, still
    // compiled in below) and leaves m_useGlRender false. onRenderUpdate() and
    // cleanupRenderContext() branch on m_useGlRender to pick the active path.
    unsigned int m_glFbo = 0;
    mpv_opengl_fbo m_mpvOpenGLFbo = {};
    bool m_useGlRender = false;
#endif

    int m_nvgImage = 0;
    // Initial FBO dimensions are set from platform::getVideoConstraints() in
    // setupNonVitaRender(); start at 0 so we don't depend on compile-time macros.
    int m_videoWidth = 0;
    int m_videoHeight = 0;
    std::atomic<bool> m_renderReady{false};
    std::mutex m_renderMutex;
#if !defined(__vita__) && !defined(__ANDROID__)
    std::vector<unsigned char> m_videoBuffer;
#endif
};

} // namespace vitaplex
