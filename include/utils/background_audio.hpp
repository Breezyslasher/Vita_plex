/**
 * VitaPlex - music after leaving the app (Vita)
 *
 * VitaPlex is packaged as a non-game application, the kind the system lets
 * run on once it is left with PS: music playing goes on through mpv, on the
 * system's background-music (BGM) port, as ElevenMPV-A's does. The system
 * closes such an app to start a game, though, so as it does, the queue goes
 * to SceShell, which no app or game closes: vita-shell-companion's plugin
 * (lib/vita-shell-companion) plays it on there through the shell's music
 * player, which plays on beside games, and fetches the songs that are not on
 * the memory card as they come up (handover.h). By the setting it
 * goes there as soon as the app is left. Opened again, VitaPlex takes the
 * music back where SceShell got to, once its player is ready to play it
 * (takeBackNow), and plays on from the songs' files SceShell had, where it
 * can (songFile).
 *
 * The same plugin puts the song, its cover and working buttons in the quick
 * menu's Music row while VitaPlex plays.
 *
 * Other platforms get the inline no-ops below, so no call site needs an #ifdef.
 * docs/DESIGN_NOTES.md has how this was found out, test by test.
 */

#pragma once

#include <string>

namespace vitaplex {
namespace bgaudio {

// Where a queue taken back from SceShell goes on (takeBackNow): whether it
// does, its song's place in the queue, where in the song, and whether the
// quick menu's play/pause had it paused, which it stays.
struct ShellPlace {
    bool play = false;
    int index = -1;
    long long atMs = 0;
    bool paused = false;
};

#if defined(__vita__)

// Whether music can go on after leaving the app here.
inline bool available() { return true; }

// What happens to music playing as the user leaves VitaPlex (the setting).
enum OutsideMusic {
    kOutsideStops = 0,        // it stops
    kOutsidePlaysOn = 1,      // VitaPlex plays on; SceShell takes over when the
                              // system closes it
    kOutsideHandsOver = 2,    // SceShell takes over at once, on PS
};

// Called once at startup, after settings are loaded, with the saved setting.
// Also takes the music back from SceShell, once the first frame is up.
void init(int outsideMusic);

// The setting. Anything but kOutsideStops holds the BGM port while music
// plays, and has mpv resample music to 44.1 kHz so its Vita output uses that
// port (keepPlaying).
void setOutsideMusic(int mode);
int outsideMusic();
bool keepPlaying();

// The setting for SceShell's music with the server out of reach: a song it
// cannot fetch for want of an answer is passed over for the next song on the
// memory card, and with none it is held paused, for the quick menu's play or
// for VitaPlex to take back (handover.h's offlineSkip). Off, such songs are
// passed over, and three in a row stop the queue. Goes with each hand-over.
void setOfflineSkip(bool on);

// As VitaPlex quits to be updated, on the UI thread: the shell companion plugin
// is asked to install the update unpacked to its SC_UPDATE_DIR once
// VitaPlex has gone, and to launch it again; then music playing goes to
// SceShell by the setting, as when the system closes VitaPlex, and plays on
// meanwhile. false when the plugin could not be asked, with nothing changed.
bool installUpdate();
// The same with the update's VPK as it was downloaded, which the plugin
// unpacks itself once VitaPlex has gone (its caps "update.vpk", 0.3.0 on):
// nothing is unpacked here. false when the plugin could not be asked, or is
// one that cannot (shellcomp::has), with nothing changed.
bool installUpdateVpk(const std::string& vpkPath);

// Ends the process.
[[noreturn]] void exitProcess(int code);

// From MpvPlayer, audio-only mode only.
void onAudioPlayback(bool playing);
void onPlayerShutdown();

// The quick menu's Music row, through the shell companion plugin
// (utils/shell_companion_psv.hpp): the song on it and its three buttons working
// while VitaPlex plays. SceShell takes the row itself as it plays the queue
// handed over. On or off, as saved.
void setQuickMenuControls(bool on);
// From the OS now-playing bridge (now_playing.cpp): what MusicController
// publishes, and that it was cleared. artUrl is now_playing.hpp's: the
// cover's thumbnail URL, a download's local copy, or "" for none.
void quickMenuNowPlaying(const std::string& title, const std::string& artist,
                         const std::string& album, const std::string& artUrl, bool playing);
void quickMenuNowPlayingCleared();

// A whole file of the song at ratingKey in the folder of songs handed to
// SceShell (handover.h's HANDOVER_SONGS): fetched there for SceShell, by
// VitaPlex or by SceShell itself, and kept as the music came back, or the
// song before. VitaPlex plays it in place of the server's stream. "" for none.
std::string songFile(const std::string& ratingKey);

// For the player of a queue taken back from SceShell, once it is ready to
// play, on the UI thread so that the track's load follows at once: SceShell,
// which has carried the queue on meanwhile, is told to stop, and says where
// it stopped. Up to a second and a half for its answer.
ShellPlace takeBackNow();

#else

// available() is the Vita's (its settings); the PS4's is ps4Available(), below.
inline bool available() { return false; }
#if defined(__PS4__) && defined(VITAPLEX_PS4_SHELL_COMPANION)
// PS4: loads Shell Companion's module into the shell (once a boot), and
// takes back a queue the PS4's Music was playing for VitaPlex, opening the
// player on it (utils/background_audio_ps4.cpp).
void init(int outsideMusic);
// The player of that queue, ready: the shell's player stops and says where.
ShellPlace takeBackNow();
#else
inline void init(int) {}
inline ShellPlace takeBackNow() { return ShellPlace(); }
#endif
inline void setOutsideMusic(int) {}
inline int outsideMusic() { return 0; }
inline bool keepPlaying() { return false; }
inline void setOfflineSkip(bool) {}
inline bool installUpdate() { return false; }
inline bool installUpdateVpk(const std::string&) { return false; }
inline void onAudioPlayback(bool) {}
inline void onPlayerShutdown() {}
inline void setQuickMenuControls(bool) {}
inline void quickMenuNowPlaying(const std::string&, const std::string&, const std::string&,
                                const std::string&, bool) {}
inline void quickMenuNowPlayingCleared() {}
inline std::string songFile(const std::string&) { return std::string(); }

#endif

// PS4: music after VitaPlex closes, through Shell Companion's module in
// SceShellUI (lib: third_party/shell_companion, fetched at build time; the
// guide is docs/ps4-shell-companion.md). A music queue playing as VitaPlex
// quits is handed to the shell's player and goes on in the quick menu's
// Music section; opening VitaPlex takes it back (init, takeBackNow).
#if defined(__PS4__) && defined(VITAPLEX_PS4_SHELL_COMPANION)
bool ps4Available();
// As VitaPlex quits (Application::shutdown), before its player stops.
void handOverOnExit();
// The settings: whether the queue is handed over, and how the Music section
// groups it (0 albums, 1 the playlist it was played from).
void setPs4ShellMusic(bool on);
void setPs4ShellGroup(int group);
// VitaPlex's own update, the downloaded package (a /data path): the shell
// installs it over VitaPlex once VitaPlex has gone, which it must at once
// (the shell waits 3 s), and starts VitaPlex again. false when the module is
// not running or could not be asked; then nothing was changed.
bool ps4InstallUpdate(const std::string& pkgPath);
#else
inline bool ps4Available() { return false; }
inline void handOverOnExit() {}
inline void setPs4ShellMusic(bool) {}
inline void setPs4ShellGroup(int) {}
inline bool ps4InstallUpdate(const std::string&) { return false; }
#endif

}  // namespace bgaudio
}  // namespace vitaplex
