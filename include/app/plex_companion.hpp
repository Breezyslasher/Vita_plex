/**
 * VitaPlex - Plex Companion player: casting from the Plex apps
 *
 * VitaPlex shows up as a player in the Plex apps' cast list (the phone app,
 * Plex Web) and plays what they send it, with their controls (play/pause,
 * seek, next/previous, volume, stop) driving it and its timeline (what plays,
 * where) kept up to date on them.
 *
 *  - GDM (UDP): a HELLO to 239.0.0.250:32413 on start and every few minutes,
 *    which the Plex servers on the network hear and list the player for the
 *    apps; answers to the apps' own M-SEARCH on 32412; a BYE on stop.
 *  - HTTP on port 32500: /resources, /player/playback/..., /player/timeline/...
 *    (subscribe, unsubscribe, poll), the rest of /player/... answered as done.
 *  - Timelines: while something plays, once a second to each subscriber
 *    (POST to its /:/timeline) and to long-polls; from what VitaPlex last
 *    handed the OS media session (nowplaying::lastInfo).
 *
 * Every platform (VITAPLEX_COMPANION, set by CMakeLists.txt). Android holds a
 * Wi-Fi multicast lock while it runs. iOS / tvOS hear the discovery messages
 * only with Apple's multicast entitlement, which sideloaded builds lack: there
 * the apps may not list it.
 */

#pragma once

namespace vitaplex {
namespace companion {

#ifdef VITAPLEX_COMPANION
// Start the player (both servers and the timeline thread); a no-op if it
// runs. The setting (AppSettings::plexCompanion) is checked by the caller.
void start();
// Stop it, with a BYE so the apps drop it at once.
void stop();
bool running();
#else
inline void start() {}
inline void stop() {}
inline bool running() { return false; }
#endif

}  // namespace companion
}  // namespace vitaplex
