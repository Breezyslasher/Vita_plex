/**
 * VitaPlex - Android media browsing bridge (Android Auto / Assistant / Wear)
 *
 * Native half of org.VitaPlex.app.LibraryBrowserService. Java receives
 * onLoadChildren, detaches the Result and calls nativeLoadChildren() with a
 * token; we resolve the node against PlexClient on a worker thread and hand the
 * rows back through LibraryBrowserService.deliverChildren(), which re-posts to
 * the Android main looper and completes the Result.
 *
 * JNI symbol names mangle to Java_org_VitaPlex_app_LibraryBrowserService_*, so
 * the Java package/class must stay org.VitaPlex.app.LibraryBrowserService.
 *
 * Scope is the music library: media browsing surfaces are audio-first, and the
 * app already owns a music queue + MediaSession that a browser client can drive.
 */

#ifdef __ANDROID__

#include <algorithm>
#include <atomic>
#include <cstring>
#include <random>
#include <set>

#include <SDL2/SDL.h>
#include <jni.h>

#include <borealis.hpp>
#include <string>
#include <vector>

#include "app/plex_client.hpp"
#include "app/application.hpp"
#include "app/music_queue.hpp"
#include "app/music_controller.hpp"
#include "activity/player_activity.hpp"
#include "platform/paths.hpp"
#include "utils/async.hpp"

#include <cctype>
#include <mutex>

using namespace vitaplex;

namespace {

// Cached at nativeInit() time from the service's onCreate, which runs on a Java
// thread with the app classloader. Worker threads cannot FindClass app classes
// (an attached native thread gets the system classloader), and going through
// brls::sync would tie browsing to the borealis main loop — which is exactly
// what is missing when a browser binds the service cold. Caching the class and
// method up front lets any thread deliver results with no loop and no lookup.
JavaVM*   g_vm            = nullptr;
jclass    g_serviceClass  = nullptr;   // global ref
jmethodID g_deliverMethod = nullptr;

// android.media.browse.MediaBrowser.MediaItem flags. Keep in sync with Java.
constexpr int FLAG_BROWSABLE = 1 << 0;
constexpr int FLAG_PLAYABLE  = 1 << 1;

// Browse-tree node ids. A node is "<prefix>/<key>"; the root and the playlist
// index are bare words. Ids are opaque to the browser client and only ever
// interpreted here.
constexpr const char* kRootId      = "__root__";
constexpr const char* kPlaylistsId = "playlists";

// Cover art size requested for browser rows. Auto/Assistant render small
// thumbnails, so this keeps the fetch cheap on the server side.
constexpr int kArtSize = 320;

struct BrowseRow {
    std::string id;
    std::string title;
    std::string subtitle;
    std::string iconUri;
    int flags = FLAG_BROWSABLE;
};

// A library the user hid (Settings, Manage Hidden Libraries): left out of the
// browser and its searches, as it is out of the sidebar and Home.
bool isHiddenLibrary(const std::string& sectionKey) {
    if (sectionKey.empty()) return false;
    const std::string& csv = Application::getInstance().getSettings().hiddenLibraries;
    size_t at = 0;
    while (at <= csv.size()) {
        size_t end = csv.find(',', at);
        if (end == std::string::npos) end = csv.size();
        if (csv.compare(at, end - at, sectionKey) == 0 && end - at == sectionKey.size()) return true;
        at = end + 1;
    }
    return false;
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

// "artist/1234" -> "1234"
std::string suffixAfter(const std::string& s, const std::string& prefix) {
    return s.size() > prefix.size() ? s.substr(prefix.size()) : std::string();
}

std::string artUri(PlexClient& client, const std::string& thumb) {
    if (thumb.empty()) return {};
    return client.getThumbnailUrl(thumb, kArtSize, kArtSize);
}

// Make the Plex client usable in a process that never started the UI.
//
// A cold service bind has no borealis Application and no restored session, so
// the client has no server or token and every lookup would fail. The saved
// config already holds both; load it and connect once, guarded so concurrent
// browse requests don't race. Returns false when there is nothing saved (not
// signed in yet), which the caller turns into a visible row rather than an
// unexplained empty list.
bool ensureClientReady() {
    static std::mutex mtx;
    std::lock_guard<std::mutex> lock(mtx);

    PlexClient& client = PlexClient::getInstance();
    if (!client.getServerUrl().empty()) return true;  // app already connected

    auto& app = vitaplex::Application::getInstance();
    if (app.getServerUrl().empty()) app.loadSettings();
    if (app.getServerUrl().empty()) {
        brls::Logger::warning("MediaBrowser: no saved server, cannot browse cold");
        return false;
    }

    // Through the app's own connect: if its start-up restore is running it
    // waits for it and uses that connection, else it picks a reachable
    // address (home first, then away) as the restore does. Connecting to the
    // saved address itself raced the restore and, away from home, pointed
    // the client at the home address after the restore had connected.
    const bool ok = app.connectSavedServer();
    brls::Logger::info("MediaBrowser: cold client bootstrap {}", ok ? "ok" : "failed");
    return ok;
}

// Push rows back to Java. Uses the refs cached by nativeInit, so this works
// from any worker thread and without the borealis loop running.
void deliverRows(int token, const std::vector<BrowseRow>& rows) {
    if (!g_vm || !g_serviceClass || !g_deliverMethod) {
        brls::Logger::warning("MediaBrowser: JNI not initialised, dropping {} row(s)",
                              rows.size());
        return;
    }

    JNIEnv* env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
            brls::Logger::warning("MediaBrowser: AttachCurrentThread failed");
            return;
        }
        attached = true;
    }

    jclass    cls = g_serviceClass;
    jmethodID mid = g_deliverMethod;

    const jsize n = (jsize)rows.size();
    jclass strCls = env->FindClass("java/lang/String");
    jobjectArray ids   = env->NewObjectArray(n, strCls, nullptr);
    jobjectArray tits  = env->NewObjectArray(n, strCls, nullptr);
    jobjectArray subs  = env->NewObjectArray(n, strCls, nullptr);
    jobjectArray icons = env->NewObjectArray(n, strCls, nullptr);
    jintArray    flags = env->NewIntArray(n);

    std::vector<jint> flagBuf;
    flagBuf.reserve(rows.size());

    for (jsize i = 0; i < n; i++) {
        const BrowseRow& r = rows[(size_t)i];
        jstring jid   = env->NewStringUTF(r.id.c_str());
        jstring jtit  = env->NewStringUTF(r.title.c_str());
        jstring jsub  = env->NewStringUTF(r.subtitle.c_str());
        jstring jicon = env->NewStringUTF(r.iconUri.c_str());
        env->SetObjectArrayElement(ids,   i, jid);
        env->SetObjectArrayElement(tits,  i, jtit);
        env->SetObjectArrayElement(subs,  i, jsub);
        env->SetObjectArrayElement(icons, i, jicon);
        env->DeleteLocalRef(jid);
        env->DeleteLocalRef(jtit);
        env->DeleteLocalRef(jsub);
        env->DeleteLocalRef(jicon);
        flagBuf.push_back(r.flags);
    }
    if (n > 0) env->SetIntArrayRegion(flags, 0, n, flagBuf.data());

    env->CallStaticVoidMethod(cls, mid, (jint)token, ids, tits, subs, icons, flags);
    if (env->ExceptionCheck()) env->ExceptionClear();

    env->DeleteLocalRef(ids);
    env->DeleteLocalRef(tits);
    env->DeleteLocalRef(subs);
    env->DeleteLocalRef(icons);
    env->DeleteLocalRef(flags);
    env->DeleteLocalRef(strCls);

    // Only threads we attached here get detached; the borealis/SDL threads are
    // owned by SDL and must keep their attachment.
    if (attached) g_vm->DetachCurrentThread();
}

// ---------------------------------------------------------------------------
// Node resolution. Runs on a worker thread; no UI or GL work here.
// ---------------------------------------------------------------------------

std::vector<BrowseRow> loadRoot(PlexClient& client) {
    std::vector<BrowseRow> rows;

    std::vector<LibrarySection> sections;
    if (client.fetchLibrarySections(sections)) {
        for (const auto& s : sections) {
            if (s.type != "artist") continue;  // music libraries only
            if (isHiddenLibrary(s.key)) continue;
            BrowseRow r;
            r.id      = "lib/" + s.key;
            r.title   = s.title;
            r.iconUri = artUri(client, s.thumb);
            r.flags   = FLAG_BROWSABLE;
            rows.push_back(std::move(r));
        }
    }

    std::vector<Playlist> playlists;
    if (client.fetchMusicPlaylists(playlists) && !playlists.empty()) {
        BrowseRow r;
        r.id    = kPlaylistsId;
        r.title = "Playlists";
        r.flags = FLAG_BROWSABLE;
        rows.push_back(std::move(r));
    }

    return rows;
}

std::vector<BrowseRow> loadArtists(PlexClient& client, const std::string& sectionKey) {
    std::vector<BrowseRow> rows;
    std::vector<MediaItem> items;
    // Plex metadata type 8 = artist.
    if (!client.fetchLibraryContent(sectionKey, items, 8)) return rows;

    for (const auto& it : items) {
        BrowseRow r;
        r.id      = "artist/" + it.ratingKey;
        r.title   = it.title;
        r.iconUri = artUri(client, it.thumb);
        r.flags   = FLAG_BROWSABLE;
        rows.push_back(std::move(r));
    }
    return rows;
}

// Artists -> albums and albums -> tracks are both /children.
std::vector<BrowseRow> loadChildrenOf(PlexClient& client, const std::string& ratingKey,
                                      bool childrenArePlayable) {
    std::vector<BrowseRow> rows;
    std::vector<MediaItem> items;
    if (!client.fetchChildren(ratingKey, items)) return rows;

    for (const auto& it : items) {
        BrowseRow r;
        r.title    = it.title;
        r.iconUri  = artUri(client, !it.thumb.empty() ? it.thumb : it.parentThumb);
        if (childrenArePlayable || it.mediaType == MediaType::MUSIC_TRACK) {
            r.id       = "track/" + it.ratingKey;
            r.subtitle = !it.grandparentTitle.empty() ? it.grandparentTitle : it.parentTitle;
            r.flags    = FLAG_PLAYABLE;
        } else {
            r.id       = "album/" + it.ratingKey;
            r.subtitle = it.year > 0 ? std::to_string(it.year) : std::string();
            // Browsable AND playable: tapping opens the track list, while a
            // client's play action (or "play <album>" by voice) plays the whole
            // album. Browsable-only would make the album unplayable as a unit.
            r.flags    = FLAG_BROWSABLE | FLAG_PLAYABLE;
        }
        rows.push_back(std::move(r));
    }
    return rows;
}

// An artist: its albums (/children), then its singles, EPs, compilations and
// the rest, which /children leaves out (PlexClient::artistReleaseCategories),
// each with its kind beside its year. One list, not a folder a kind: a car's
// screen is better with fewer levels to go through.
std::vector<BrowseRow> loadArtist(PlexClient& client, const std::string& artistKey) {
    std::vector<BrowseRow> rows = loadChildrenOf(client, artistKey, false);

    MediaItem artist;
    if (!client.fetchMediaDetails(artistKey, artist) || artist.librarySectionKey.empty())
        return rows;

    std::set<std::string> seen;
    for (const auto& r : rows) seen.insert(r.id);
    std::vector<BrowseRow> typed;
    for (const auto& cat : PlexClient::artistReleaseCategories()) {
        for (const char* filter : cat.filters) {
            std::vector<MediaItem> items;
            if (!client.fetchArtistAlbumsByFilter(artist.librarySectionKey, artistKey, filter,
                                                  items))
                continue;
            for (const auto& it : items) {
                const std::string id = "album/" + it.ratingKey;
                if (!seen.insert(id).second) continue;
                BrowseRow r;
                r.id       = id;
                r.title    = it.title;
                r.subtitle = it.year > 0 ? std::string(cat.label) + " \xC2\xB7 " +
                                               std::to_string(it.year)
                                         : std::string(cat.label);
                r.iconUri  = artUri(client, it.thumb);
                r.flags    = FLAG_BROWSABLE | FLAG_PLAYABLE;
                typed.push_back(std::move(r));
            }
        }
    }
    // /children can hold the typed releases too: shown once, with their kind.
    std::set<std::string> typedIds;
    for (const auto& r : typed) typedIds.insert(r.id);
    std::vector<BrowseRow> out;
    for (auto& r : rows)
        if (!typedIds.count(r.id)) out.push_back(std::move(r));
    for (auto& r : typed) out.push_back(std::move(r));
    return out;
}

std::vector<BrowseRow> loadPlaylists(PlexClient& client) {
    std::vector<BrowseRow> rows;
    std::vector<Playlist> playlists;
    if (!client.fetchMusicPlaylists(playlists)) return rows;

    for (const auto& p : playlists) {
        BrowseRow r;
        r.id       = "playlist/" + p.ratingKey;
        r.title    = p.title;
        r.subtitle = p.leafCount > 0 ? std::to_string(p.leafCount) + " tracks" : std::string();
        r.iconUri  = artUri(client, !p.thumb.empty() ? p.thumb : p.composite);
        // Open it to pick a track, or play the whole playlist straight from the list — same reasoning as albums above.
        r.flags    = FLAG_BROWSABLE | FLAG_PLAYABLE;
        rows.push_back(std::move(r));
    }
    return rows;
}

std::vector<BrowseRow> loadPlaylistItems(PlexClient& client, const std::string& playlistId) {
    std::vector<BrowseRow> rows;
    std::vector<PlaylistItem> items;
    if (!client.fetchPlaylistItems(playlistId, items)) return rows;

    for (const auto& pi : items) {
        const MediaItem& t = pi.media;
        BrowseRow r;
        // Carry the playlist through the id. A browser hands back exactly the id
        // it was given, and a bare track/<key> would be indistinguishable from
        // the same track picked in an album — playback would then continue with
        // the album instead of the rest of the playlist.
        r.id       = "ptrack/" + playlistId + "/" + t.ratingKey;
        r.title    = t.title;
        r.subtitle = !t.grandparentTitle.empty() ? t.grandparentTitle : t.parentTitle;
        r.iconUri  = artUri(client, !t.thumb.empty() ? t.thumb : t.parentThumb);
        r.flags    = FLAG_PLAYABLE;
        rows.push_back(std::move(r));
    }
    return rows;
}

std::vector<BrowseRow> resolveNode(const std::string& parentId) {
    PlexClient& client = PlexClient::getInstance();

    if (parentId == kRootId)      return loadRoot(client);
    if (parentId == kPlaylistsId) return loadPlaylists(client);

    if (startsWith(parentId, "lib/"))
        return loadArtists(client, suffixAfter(parentId, "lib/"));
    if (startsWith(parentId, "artist/"))
        return loadArtist(client, suffixAfter(parentId, "artist/"));
    if (startsWith(parentId, "album/"))
        return loadChildrenOf(client, suffixAfter(parentId, "album/"), true);
    if (startsWith(parentId, "playlist/"))
        return loadPlaylistItems(client, suffixAfter(parentId, "playlist/"));

    return {};
}

// Resolve a browse-tree media id to tracks and start them, honouring the user's
// default track action. Runs on a worker thread (it does network I/O), hopping
// to the UI loop only to touch the queue. Shared by the media-id and the
// voice-search entry points below.
// Requests to play from outside the app (Android Auto, the Assistant): each
// takes the next number, and only the newest is carried out. With the app
// closed, every tap and spoken request waits for it to start, and all of them
// then started at once, each in a player of its own, fighting over the one
// player underneath: five in 1.3 s, and no music (log 67c6ed49).
std::atomic<uint64_t> g_playRequest{0};

bool superseded(uint64_t request, const std::string& what) {
    if (request == g_playRequest.load()) return false;
    brls::Logger::info("MediaBrowser: {} passed over: a newer request came", what);
    return true;
}

std::string lowerCase(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// A title or spoken phrase reduced to what speech can carry, for comparing
// the two: lowercase, apostrophes gone (' ` and the curly ones Plex titles
// often use, so "Don't" and "dont" are the same), "&" read as "and", other
// punctuation as a space ("AC/DC" is "ac dc"), spaces collapsed. Letters
// outside ASCII (Beyoncé) are kept as they are.
std::string matchKey(const std::string& text) {
    std::string out;
    bool space = true;  // drops leading spaces and runs of them
    auto put = [&](const std::string& piece) {
        for (char c : piece) {
            if (c == ' ') {
                if (!space) out += ' ';
                space = true;
            } else {
                out += c;
                space = false;
            }
        }
    };
    for (size_t i = 0; i < text.size(); i++) {
        const unsigned char c = (unsigned char)text[i];
        // U+2018 / U+2019, the curly apostrophes: E2 80 98 / E2 80 99.
        if (c == 0xE2 && i + 2 < text.size() && (unsigned char)text[i + 1] == 0x80 &&
            ((unsigned char)text[i + 2] == 0x98 || (unsigned char)text[i + 2] == 0x99)) {
            i += 2;
            continue;
        }
        if (c == '\'' || c == '`') continue;
        if (c == '&') { put(" and "); continue; }
        if (c >= 0x80 || std::isalnum(c)) { put(std::string(1, (char)std::tolower(c))); continue; }
        put(" ");
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Prefix on a media id from a voice request that asked for shuffle.
const char* const kShufflePrefix = "shuffle:";

// All of an artist's tracks, across their albums and other releases.
std::vector<MediaItem> fetchArtistTracks(PlexClient& client, const std::string& sectionKey,
                                         const std::string& artistKey) {
    std::vector<MediaItem> tracks;
    MediaItem artist;
    if (!client.fetchMediaDetails(artistKey, artist)) return tracks;

    auto byArtist = [&](const MediaItem& t) {
        return t.type == "track" &&
               (t.grandparentRatingKey == artistKey ||
                matchKey(t.grandparentTitle) == matchKey(artist.title));
    };

    // The lot, a page of 500 at a time (it stopped at the first 500). The
    // results are checked against the artist, so a server that ignores the
    // filter cannot hand back the whole library: a page with none of theirs
    // ends it.
    if (!sectionKey.empty()) {
        constexpr int kPage = 500, kMax = 5000;
        for (int offset = 0; offset < kMax; offset += kPage) {
            std::vector<MediaItem> page;
            if (!client.fetchLibraryContent(sectionKey, page, 10, kPage, offset, nullptr,
                                            "&artist.id=" + artistKey))
                break;
            size_t theirs = 0;
            for (auto& t : page)
                if (byArtist(t)) { tracks.push_back(std::move(t)); theirs++; }
            if (theirs == 0 || (int)page.size() < kPage) break;
        }
        if (!tracks.empty()) return tracks;
        brls::Logger::warning("MediaBrowser: no tracks of artist {} in one request; album by "
                              "album", artistKey);
    }

    // Otherwise album by album.
    std::vector<MediaItem> albums;
    if (!client.fetchChildren(artistKey, albums)) return tracks;
    for (size_t i = 0; i < albums.size() && i < 30; i++) {
        std::vector<MediaItem> albumTracks;
        if (!client.fetchChildren(albums[i].ratingKey, albumTracks)) continue;
        for (auto& t : albumTracks)
            if (t.type == "track") tracks.push_back(std::move(t));
    }
    return tracks;
}

// A random mix from the first music library that is not hidden.
std::vector<MediaItem> fetchLibraryMix(PlexClient& client) {
    std::vector<MediaItem> tracks;
    std::vector<LibrarySection> sections;
    if (!client.fetchLibrarySections(sections)) return tracks;
    for (const auto& s : sections) {
        if (s.type != "artist" || isHiddenLibrary(s.key)) continue;
        std::vector<MediaItem> items;
        if (client.fetchLibraryContent(s.key, items, 10, 100, 0, nullptr, "&sort=random")) {
            for (auto& t : items)
                if (t.type == "track") tracks.push_back(std::move(t));
        }
        if (!tracks.empty()) break;
    }
    return tracks;
}

// A genre's name matched against each visible music library's genres, exact
// match first. Returns {section, genre key}, or empty strings.
std::pair<std::string, std::string> findGenre(PlexClient& client, const std::string& name) {
    const std::string want = matchKey(name);
    if (want.empty()) return {};
    std::vector<LibrarySection> sections;
    if (!client.fetchLibrarySections(sections)) return {};
    std::pair<std::string, std::string> partial;
    for (const auto& s : sections) {
        if (s.type != "artist" || isHiddenLibrary(s.key)) continue;
        std::vector<GenreItem> genres;
        if (!client.fetchGenreItems(s.key, genres)) continue;
        for (const auto& g : genres) {
            const std::string have = matchKey(g.title);
            if (have == want) return {s.key, g.key};
            if (partial.first.empty() && !have.empty() &&
                (have.find(want) != std::string::npos || want.find(have) != std::string::npos))
                partial = {s.key, g.key};
        }
    }
    return partial;
}

// A shuffled mix of a genre: Plex tags genres on albums, so this takes the
// tracks of up to 15 of the genre's albums picked at random.
std::vector<MediaItem> fetchGenreMix(PlexClient& client, const std::string& sectionKey,
                                     const std::string& genreKey) {
    std::vector<MediaItem> tracks;
    std::vector<MediaItem> albums;
    if (!client.fetchByGenreKey(sectionKey, genreKey, albums, 9)) return tracks;
    std::shuffle(albums.begin(), albums.end(), std::mt19937(std::random_device{}()));
    for (size_t i = 0; i < albums.size() && i < 15; i++) {
        std::vector<MediaItem> albumTracks;
        if (!client.fetchChildren(albums[i].ratingKey, albumTracks)) continue;
        for (auto& t : albumTracks)
            if (t.type == "track") tracks.push_back(std::move(t));
    }
    return tracks;
}

void playMediaId(const std::string& requestedId, uint64_t request) {
    if (!ensureClientReady()) return;
    if (superseded(request, requestedId)) return;

    const bool shuffle = startsWith(requestedId, kShufflePrefix);
    const std::string mediaId = shuffle ? suffixAfter(requestedId, kShufflePrefix) : requestedId;

    PlexClient& client = PlexClient::getInstance();
    std::vector<MediaItem> tracks;
    int startIndex = 0;
    // Whether the user picked one track or a whole album/playlist. Only
    // matters for the queue-preserving actions: picking a single track must
    // enqueue that track, not the album it happens to sit on.
    bool singlePick = false;

    if (startsWith(mediaId, "ptrack/")) {
        // A track picked inside a playlist: play it with the playlist as
        // context so the queue continues through the playlist, not the
        // track's album.
        singlePick = true;
        const std::string rest = suffixAfter(mediaId, "ptrack/");
        const size_t slash = rest.find('/');
        if (slash == std::string::npos) return;
        const std::string playlistId = rest.substr(0, slash);
        const std::string trackKey   = rest.substr(slash + 1);

        std::vector<PlaylistItem> items;
        if (client.fetchPlaylistItems(playlistId, items)) {
            for (const auto& pi : items) tracks.push_back(pi.media);
            for (size_t i = 0; i < tracks.size(); i++) {
                if (tracks[i].ratingKey == trackKey) { startIndex = (int)i; break; }
            }
        }
        if (tracks.empty()) {
            // Playlist fetch failed — fall back to the track on its own.
            MediaItem track;
            if (client.fetchMediaDetails(trackKey, track)) tracks.push_back(track);
        }
    } else if (startsWith(mediaId, "track/")) {
        singlePick = true;
        // A single track: play it in the context of its album so the queue
        // continues past it, exactly as picking a track in the app does.
        MediaItem track;
        if (!client.fetchMediaDetails(suffixAfter(mediaId, "track/"), track)) return;

        if (!track.parentRatingKey.empty() &&
            client.fetchChildren(track.parentRatingKey, tracks) && !tracks.empty()) {
            for (size_t i = 0; i < tracks.size(); i++) {
                if (tracks[i].ratingKey == track.ratingKey) {
                    startIndex = (int)i;
                    break;
                }
            }
        } else {
            tracks.push_back(track);
        }
    } else if (startsWith(mediaId, "album/")) {
        client.fetchChildren(suffixAfter(mediaId, "album/"), tracks);
    } else if (startsWith(mediaId, "playlist/")) {
        std::vector<PlaylistItem> items;
        if (client.fetchPlaylistItems(suffixAfter(mediaId, "playlist/"), items)) {
            for (const auto& pi : items) tracks.push_back(pi.media);
        }
    } else if (startsWith(mediaId, "artistsongs/")) {
        // artistsongs/<section>/<artist>: everything by an artist, shuffled.
        const std::string rest = suffixAfter(mediaId, "artistsongs/");
        const size_t slash = rest.find('/');
        if (slash == std::string::npos) return;
        tracks = fetchArtistTracks(client, rest.substr(0, slash), rest.substr(slash + 1));
    } else if (mediaId == "librarymix") {
        tracks = fetchLibraryMix(client);
    } else if (startsWith(mediaId, "genremix/")) {
        // genremix/<section>/<genre key>
        const std::string rest = suffixAfter(mediaId, "genremix/");
        const size_t slash = rest.find('/');
        if (slash == std::string::npos) return;
        tracks = fetchGenreMix(client, rest.substr(0, slash), rest.substr(slash + 1));
    }

    if (tracks.empty()) {
        brls::Logger::warning("MediaBrowser: nothing playable for {}", mediaId);
        return;
    }

    // A shuffle request mixes what is about to play. A single song stays
    // where it is: there is nothing to mix before it starts.
    if ((shuffle || startsWith(mediaId, "artistsongs/")) && !singlePick) {
        std::shuffle(tracks.begin(), tracks.end(), std::mt19937(std::random_device{}()));
        startIndex = 0;
    }
    brls::Logger::info("MediaBrowser: {} -> {} track(s){}", mediaId, tracks.size(),
                       shuffle ? ", shuffled" : "");

    brls::sync([tracks, startIndex, singlePick, request, mediaId]() {
        if (superseded(request, mediaId)) return;
        MusicQueue& queue = MusicQueue::getInstance();
        TrackDefaultAction action =
            vitaplex::Application::getInstance().getSettings().trackDefaultAction;

        // ASK_EACH_TIME cannot ask — the whole point of browsing from a
        // watch or head unit is that nobody is at the phone. Fall back to
        // PLAY_NOW_REPLACE rather than PLAY_NOW_CLEAR: the pick still starts
        // playing immediately, which is what "play" means in a media
        // browser, but a queue the user never asked to clear survives.
        if (action == TrackDefaultAction::ASK_EACH_TIME)
            action = TrackDefaultAction::PLAY_NOW_REPLACE;

        // Nothing to preserve when the queue is empty, and "clear" wants the
        // full album/playlist context so playback continues past the pick.
        // Both need the player activity.
        if (queue.isEmpty() || action == TrackDefaultAction::PLAY_NOW_CLEAR) {
            // singlePick doubles as "startIndex is a choice": asking a head unit
            // for a whole album should let shuffle pick where it opens, rather
            // than pinning whatever happens to be first.
            auto open = [tracks, startIndex, singlePick]() {
                brls::Application::pushActivity(
                    PlayerActivity::createWithQueue(tracks, startIndex, singlePick));
            };
            // A player already on screen is replaced, not covered: each voice
            // request or car pick used to stack one more player, and leaving
            // took one Back per request.
            const auto stack = brls::Application::getActivitiesStack();
            if (!stack.empty() && dynamic_cast<PlayerActivity*>(stack.back())) {
                brls::Logger::info("MediaBrowser: replacing the open player");
                brls::Application::popActivity(brls::TransitionAnimation::NONE, open);
            } else {
                open();
            }
            return;
        }

        // Queue-preserving actions operate on exactly what was picked.
        std::vector<MediaItem> picked;
        if (singlePick && startIndex < (int)tracks.size())
            picked.push_back(tracks[(size_t)startIndex]);
        else
            picked = tracks;
        if (picked.empty()) return;

        // insertTrackAfterCurrent puts each item directly after the current
        // track, so inserting back-to-front leaves them in playing order.
        auto insertAfterCurrent = [&]() {
            for (size_t i = picked.size(); i-- > 0;)
                queue.insertTrackAfterCurrent(picked[i]);
        };

        switch (action) {
            case TrackDefaultAction::PLAY_NEXT:
                insertAfterCurrent();
                brls::Application::notify("Playing next: " + picked.front().title);
                break;

            case TrackDefaultAction::ADD_TO_BOTTOM:
                queue.addTracks(picked);
                brls::Application::notify("Added to queue: " + picked.front().title);
                break;

            case TrackDefaultAction::PLAY_NOW_REPLACE:
            default: {
                // Jump to the inserted track by index rather than calling
                // playNext(): under RepeatMode::ONE playNext() deliberately
                // stays on the current track, so it would report success
                // while the pick never played. insertTrackAfterCurrent puts
                // the first item at currentIndex + 1 (and keeps the shuffle
                // order in step), so that is the target either way.
                const int target = queue.getCurrentIndex() + 1;
                insertAfterCurrent();
                if (queue.playTrack(target))
                    brls::Application::notify("Now playing: " + picked.front().title);
                break;
            }
        }
    });
}

// Words of three letters or more, lowercased, punctuation dropped.
std::vector<std::string> wordsOf(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text + " ") {
        if (std::isalnum((unsigned char)c)) {
            cur += (char)std::tolower((unsigned char)c);
        } else {
            if (cur.size() >= 3) out.push_back(cur);
            cur.clear();
        }
    }
    return out;
}

std::string trimSpaces(const std::string& s) {
    size_t a = s.find_first_not_of(" \t,.!?");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t,.!?");
    return s.substr(a, b - a + 1);
}

bool endsWith(const std::string& s, const std::string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// Words that stand for "some music" rather than a title: "songs by Green Day",
// "play some music".
bool isGenericMusic(const std::string& lowered) {
    static const std::set<std::string> kGeneric = {
        "song", "songs", "music", "something", "anything", "stuff", "tracks", "track",
        "everything", "all", "all songs", "all music", "all the songs", "all the music",
        "some music", "some songs", "a song", "a few songs", "the songs", "the music",
        "my music", "my songs", "my library", "random", "random songs", "random music",
        "a mix", "a random mix"};
    return kGeneric.count(trimSpaces(lowered)) > 0;
}

// What a spoken request asked for, once the filler words are off.
struct SpokenQuery {
    std::string text;      // what to search for (lowercased)
    std::string plain;     // as said, less "shuffle" and the app's name
    std::string kind;      // "track", "album", "playlist", "artist" or "" for any
    bool shuffle = false;
};

SpokenQuery parseSpokenQuery(const std::string& query) {
    SpokenQuery q;
    std::string t = trimSpaces(lowerCase(query));

    auto dropFront = [&](const std::string& w) {
        if (startsWith(t, w)) { t = trimSpaces(t.substr(w.size())); return true; }
        return false;
    };
    auto dropBack = [&](const std::string& w) {
        if (endsWith(t, w)) { t = trimSpaces(t.substr(0, t.size() - w.size())); return true; }
        return false;
    };

    for (const char* app : {" on vitaplex", " on vita plex", " on vitastream", " on vita stream"})
        dropBack(app);

    dropFront("play ");  // the Assistant usually takes it off, not always
    if (dropFront("shuffle ")) q.shuffle = true;
    for (const char* w : {" on shuffle", " in shuffle", " shuffled", " on random", " randomly"})
        if (dropBack(w)) q.shuffle = true;
    if (t == "shuffle") { q.shuffle = true; t.clear(); }
    q.plain = t;

    // "the album X", "album X", "X album" and the like.
    // Titles can hold these words too ("Song 2", "Band of Horses"), which is
    // why the phrase as said is searched first.
    static const std::pair<const char*, const char*> kKinds[] = {
        {"song", "track"}, {"track", "track"}, {"album", "album"},
        {"playlist", "playlist"}, {"artist", "artist"}, {"band", "artist"}};
    for (const auto& k : kKinds) {
        const std::string w = k.first;
        const bool atBack = w == "song" || w == "album" || w == "playlist";
        if (dropFront("the " + w + " ") || dropFront(w + " ") ||
            (atBack && dropBack(" " + w))) {
            q.kind = k.second;
            break;
        }
    }
    // "my road trip playlist": "my" goes only with a playlist, so "My Way"
    // stays as it is.
    if (q.kind == "playlist") dropFront("my ");

    q.text = t;
    return q;
}

// Spellings to try when a search finds nothing: without a leading "the",
// with or without a trailing "s", and spelled-out letters joined ("ac dc").
std::vector<std::string> nearSpellings(const std::string& term) {
    std::vector<std::string> out;
    auto add = [&](const std::string& v) {
        const std::string t = trimSpaces(v);
        if (!t.empty() && t != term &&
            std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
    };
    if (startsWith(term, "the ")) add(term.substr(4));
    if (endsWith(term, "s")) add(term.substr(0, term.size() - 1));
    else add(term + "s");

    // "a c d c" or "ac dc" -> "acdc".
    std::string joined;
    bool allShort = true;
    int parts = 0;
    for (const auto& w : [&] {
             std::vector<std::string> ws;
             std::string cur;
             for (char c : term + " ") {
                 if (c == ' ') { if (!cur.empty()) ws.push_back(cur); cur.clear(); }
                 else cur += c;
             }
             return ws;
         }()) {
        parts++;
        if (w.size() > 2) allShort = false;
        joined += w;
    }
    if (allShort && parts > 1) add(joined);

    // Punctuation dropped: "don't stop" -> "dont stop", "simon & garfunkel"
    // -> "simon and garfunkel".
    add(matchKey(term));
    return out;
}

// How many of the spoken words appear in the item's artist or album name.
// Speech recognition mangles names ("Daniel rustige"), so this only ranks
// results; it never rules one out.
int hintWordsMatched(const MediaItem& m, const std::string& hint) {
    std::string owner;
    if (m.type == "track")       owner = m.grandparentTitle + " " + m.parentTitle;
    else if (m.type == "album")  owner = m.parentTitle;
    else if (m.type == "artist") owner = m.title;
    const std::string have = matchKey(owner);
    int n = 0;
    for (const auto& w : wordsOf(matchKey(hint)))
        if (have.find(w) != std::string::npos) n++;
    return n;
}

std::string mediaIdFor(const MediaItem& m) {
    if (m.type == "album")    return "album/" + m.ratingKey;
    if (m.type == "playlist") return "playlist/" + m.ratingKey;
    if (m.type == "track")    return "track/" + m.ratingKey;
    if (m.type == "artist")   return "artistsongs/" + m.librarySectionKey + "/" + m.ratingKey;
    return {};
}

// Playlists by name. Plex's search does not always list playlists, and
// "my road trip playlist" is said by name.
std::string findPlaylist(PlexClient& client, const std::string& name) {
    std::vector<Playlist> playlists;
    if (!client.fetchMusicPlaylists(playlists)) return {};
    const std::string want = matchKey(name);
    const Playlist* best = nullptr;
    int bestScore = 0;
    for (const auto& p : playlists) {
        const std::string t = matchKey(p.title);
        int sc = 0;
        if (t == want) sc = 3;
        else if (startsWith(t, want)) sc = 2;
        else if (t.find(want) != std::string::npos || want.find(t) != std::string::npos) sc = 1;
        if (sc > bestScore) { bestScore = sc; best = &p; }
    }
    return best ? "playlist/" + best->ratingKey : std::string();
}

// One search against the library.
//  - With no hint, the broadest music hit wins: an artist (all their songs)
//    or an album is a whole listening session, a track three minutes.
//  - With a hint, from "<title> by <artist>" or "<title> from <album>", the
//    title is what was asked for, so the item whose title matches wins and
//    the hint breaks ties.
//  - kind, when said ("the album X"), keeps only that type. "*" is any type,
//    but the title has to match.
std::string resolveOneSearch(PlexClient& client, const std::string& query,
                             const std::string& hint, const std::string& kind) {
    std::vector<MediaItem> results;
    if (!client.search(query, results) || results.empty()) return {};

    const std::string want = matchKey(query);

    // 3 exact, 2 starts with, 1 contains either way, 0 none.
    auto exactness = [&](const MediaItem& m) {
        const std::string t = matchKey(m.title);
        if (t == want) return 3;
        if (startsWith(t, want)) return 2;
        if (t.find(want) != std::string::npos ||
            (!t.empty() && want.find(t) != std::string::npos)) return 1;
        return 0;
    };

    // Higher is better; -1 means not a candidate.
    auto score = [&](const MediaItem& m) -> int {
        int base;
        if (m.type == "artist")        base = 40;
        else if (m.type == "album")    base = 30;
        else if (m.type == "playlist") base = 20;
        else if (m.type == "track")    base = 10;
        else                           return -1;   // movies, shows: not music
        if (!kind.empty() && kind != "*" && m.type != kind) return -1;
        const int ex = exactness(m);
        if (hint.empty()) {
            // A kind was said, so the title has to match something.
            if (!kind.empty() && ex == 0) return -1;
            return base + ex;
        }

        // The title has to match something, and an artist named like the
        // title is not what was asked for.
        if (ex == 0 || m.type == "artist") return -1;
        return ex * 100 + hintWordsMatched(m, hint) * 10 + base / 10;
    };

    const MediaItem* best = nullptr;
    int bestScore = 0;
    for (const auto& m : results) {
        if (isHiddenLibrary(m.librarySectionKey)) continue;
        const int s = score(m);
        if (s > bestScore) { bestScore = s; best = &m; }
    }
    return best ? mediaIdFor(*best) : std::string();
}

// The last try for a misheard name: Plex's voice search, which matches
// titles by edit distance ("daniel rustige" still finds a near spelling)
// where /hubs/search, matching parts of words, finds nothing. It is much
// slower, so it only runs once everything else has failed, and only a
// close result is taken: within a third of the words' length in edits.
// kind narrows it to that type; a hint ("<title> by <artist>") breaks ties.
std::string resolveVoiceSearch(PlexClient& client, const std::string& query,
                               const std::string& hint, const std::string& kind) {
    const std::string want = matchKey(query);
    if (want.empty()) return {};
    int type = 0;
    if (kind == "artist")        type = 8;
    else if (kind == "album")    type = 9;
    else if (kind == "track")    type = 10;
    else if (kind == "playlist") type = 15;

    std::vector<MediaItem> results;
    std::vector<int> distances;
    if (!client.voiceSearch(query, type, 10, results, distances) || results.empty()) {
        brls::Logger::info("MediaBrowser: voice search \"{}\": nothing", query);
        return {};
    }
    const int maxDistance = std::max(1, (int)want.size() / 3);

    const MediaItem* best = nullptr;
    int bestDistance = 0, bestRank = 0;
    for (size_t i = 0; i < results.size(); i++) {
        const MediaItem& m = results[i];
        const int d = i < distances.size() ? distances[i] : -1;
        int base;
        if (m.type == "artist")        base = 4;
        else if (m.type == "album")    base = 3;
        else if (m.type == "playlist") base = 2;
        else if (m.type == "track")    base = 1;
        else continue;                       // movies, shows: not music
        if (type != 0 && m.type != kind) continue;
        if (isHiddenLibrary(m.librarySectionKey)) continue;
        brls::Logger::info("MediaBrowser: voice search \"{}\": {} \"{}\" distance {}", query,
                           m.type, m.title, d);
        if (d < 0 || d > maxDistance) continue;
        // Nearest first; then the most of the hint's words; then the
        // broadest kind, as resolveOneSearch has it.
        const int rank = (hint.empty() ? 0 : hintWordsMatched(m, hint)) * 10 + base;
        if (!best || d < bestDistance || (d == bestDistance && rank > bestRank)) {
            best = &m;
            bestDistance = d;
            bestRank = rank;
        }
    }
    if (!best) {
        brls::Logger::info("MediaBrowser: voice search \"{}\": none within {} edit(s)", query,
                           maxDistance);
        return {};
    }
    brls::Logger::info("MediaBrowser: voice search \"{}\" -> {} \"{}\" (distance {})", query,
                       best->type, best->title, bestDistance);
    return mediaIdFor(*best);
}

// resolveOneSearch, then the near spellings of the term.
std::string searchWithSpellings(PlexClient& client, const std::string& term,
                                const std::string& hint, const std::string& kind) {
    std::string id = resolveOneSearch(client, term, hint, kind);
    if (!id.empty()) return id;
    for (const auto& v : nearSpellings(term)) {
        brls::Logger::info("MediaBrowser: trying \"{}\"", v);
        id = resolveOneSearch(client, v, hint, kind);
        if (!id.empty()) return id;
    }
    return {};
}

// An artist by name, for "songs by <artist>".
std::string findArtistSongs(PlexClient& client, const std::string& artist) {
    return searchWithSpellings(client, artist, "", "artist");
}

// How alike two words are, 0 to 1, by edit distance: "constitution" and
// "continuation" come out near 0.67, "amalee" and "emily" lower.
double wordLikeness(const std::string& a, const std::string& b) {
    if (a == b) return 1.0;
    if (a.empty() || b.empty()) return 0.0;
    std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); j++) prev[j] = j;
    for (size_t i = 1; i <= a.size(); i++) {
        cur[0] = i;
        for (size_t j = 1; j <= b.size(); j++) {
            const size_t sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, sub});
        }
        std::swap(prev, cur);
    }
    const double longest = (double)std::max(a.size(), b.size());
    return 1.0 - (double)prev[b.size()] / longest;
}

// How well a spoken title fits a real one, 0 to 1: each word counts by how
// alike it is to its closest word in the title (from 0.6 up; less is a
// different word), over the longer of the two.
double titleLikeness(const std::string& spoken, const std::string& title) {
    const std::vector<std::string> said = wordsOf(matchKey(spoken));
    const std::vector<std::string> real = wordsOf(matchKey(title));
    if (said.empty() || real.empty()) return 0.0;
    double sum = 0.0;
    for (const auto& w : said) {
        double best = 0.0;
        for (const auto& r : real) best = std::max(best, wordLikeness(w, r));
        if (best >= 0.6) sum += best;
    }
    return sum / (double)std::max(said.size(), real.size());
}

// How alike two phrases are as wholes, 0 to 1: letters to change over the
// longer, case and punctuation set aside (matchKey). "caleb house" is 0.64
// like "caleb hyles" and 0.55 like "empty house".
double phraseLikeness(const std::string& a, const std::string& b) {
    return wordLikeness(matchKey(a), matchKey(b));
}

// The words said are an artist's name misheard: as many words, the first the
// same, each other one starting with the same letter ("caleb house" for
// "caleb hyles", "taylor swiss" for "taylor swift"). Spelling alone can't
// tell "house" from "hyles" (0.2 alike); this lines the words up instead.
bool soundsLikeName(const std::string& said, const std::string& name) {
    const std::vector<std::string> s = wordsOf(matchKey(said)), n = wordsOf(matchKey(name));
    if (s.size() < 2 || s.size() != n.size() || s[0] != n[0]) return false;
    for (size_t i = 1; i < s.size(); i++)
        if (s[i].empty() || n[i].empty() || s[i][0] != n[i][0]) return false;
    return true;
}

// The artist's song that the spoken title sounds most like, for when the
// title was misheard ("The World's Constitution" for "The World's
// Continuation"). artistId is an artistsongs/<section>/<artist> id.
std::string closestArtistTrack(PlexClient& client, const std::string& artistId,
                               const std::string& spokenTitle) {
    const std::string rest = suffixAfter(artistId, "artistsongs/");
    const size_t slash = rest.find('/');
    if (slash == std::string::npos) return {};
    const std::vector<MediaItem> tracks =
        fetchArtistTracks(client, rest.substr(0, slash), rest.substr(slash + 1));

    const MediaItem* best = nullptr;
    double bestScore = 0.0;
    for (const auto& t : tracks) {
        const double sc = titleLikeness(spokenTitle, t.title);
        if (sc > bestScore) { bestScore = sc; best = &t; }
    }
    if (!best || bestScore < 0.5) {
        brls::Logger::info("MediaBrowser: no song of {} tracks sounds like \"{}\"",
                           tracks.size(), spokenTitle);
        return {};
    }
    brls::Logger::info("MediaBrowser: \"{}\" sounds most like \"{}\" ({:.2f})", spokenTitle,
                       best->title, bestScore);
    return "track/" + best->ratingKey;
}

// What the Assistant itself made of the request, when it says: the type it
// took it to be (EXTRA_MEDIA_FOCUS) and the names it heard for each part.
struct SpokenFields {
    std::string focus;     // "artist", "album", "track", "playlist", "genre" or ""
    std::string title;
    std::string artist;
    std::string album;
    std::string playlist;
    std::string genre;
    bool any() const {
        return !title.empty() || !artist.empty() || !album.empty() || !playlist.empty() ||
               !genre.empty();
    }
};

// A request the Assistant has already split up: search for each part as it
// was heard. Empty when that finds nothing; the words as said are tried next.
// said: the request as spoken, lowercased with the filler off (SpokenQuery::text).
std::string resolveSpokenFields(PlexClient& client, const SpokenFields& f,
                                const std::string& said) {
    if (!f.any()) return {};
    brls::Logger::info("MediaBrowser: Assistant heard focus=\"{}\" title=\"{}\" artist=\"{}\" "
                       "album=\"{}\" playlist=\"{}\" genre=\"{}\"",
                       f.focus, f.title, f.artist, f.album, f.playlist, f.genre);
    std::string id;

    // "Play some jazz": a shuffled mix of the genre.
    if (f.focus == "genre" ||
        (!f.genre.empty() && f.title.empty() && f.artist.empty() && f.album.empty())) {
        const std::string name = !f.genre.empty() ? f.genre : f.title;
        const auto g = findGenre(client, name);
        if (!g.first.empty()) return std::string(kShufflePrefix) + "genremix/" + g.first + "/" + g.second;
        if (f.focus == "genre") return {};
    }

    if (f.focus == "playlist" || (!f.playlist.empty() && f.focus.empty())) {
        const std::string name = !f.playlist.empty() ? f.playlist : f.title;
        if (!name.empty()) {
            id = findPlaylist(client, name);
            if (id.empty()) id = searchWithSpellings(client, name, "", "playlist");
        }
        return id;
    }

    if (f.focus == "artist" || (f.focus.empty() && f.title.empty() && f.album.empty())) {
        if (!f.artist.empty()) id = findArtistSongs(client, f.artist);
        // "Free by Caleb house": the Assistant gave the artist (Caleb Hyles)
        // and no title, and all of their songs played. The words before "by",
        // unless they stand for any music ("songs by"), are a song of theirs
        // when one sounds like them; else the artist plays as asked.
        const size_t by = f.title.empty() ? said.find(" by ") : std::string::npos;
        if (startsWith(id, "artistsongs/") && by != std::string::npos) {
            const std::string song = trimSpaces(said.substr(0, by));
            if (!wordsOf(song).empty() && !isGenericMusic(song)) {
                brls::Logger::info("MediaBrowser: \"{}\" said before \"by\": a song of {}?",
                                   song, f.artist);
                const std::string track = closestArtistTrack(client, id, song);
                if (!track.empty()) return track;
            }
        }
        return id;
    }

    if (f.focus == "album" || (f.focus.empty() && f.title.empty() && !f.album.empty())) {
        const std::string name = !f.album.empty() ? f.album : f.title;
        if (!name.empty()) id = searchWithSpellings(client, name, f.artist, "album");
        return id;
    }

    // A song, said or taken to be one.
    if (!f.title.empty()) {
        id = searchWithSpellings(client, f.title, f.artist + " " + f.album, "track");
        // An artist's name taken for a song's: "Caleb house" (Caleb Hyles,
        // misheard) came as a song titled "Caleb house", and Plex's search
        // found "Empty House" by Caleb Hyles ("caleb" in the artist,
        // "house" in the title), which played. When no artist was given and
        // the words are the song's artist's name, near (0.7, 0.1 above the
        // title) or misheard word for word (soundsLikeName) and still more
        // like it than the title, the artist plays.
        if (startsWith(id, "track/") && f.artist.empty()) {
            MediaItem t;
            if (client.fetchMediaDetails(id.substr(6), t) && !t.grandparentTitle.empty()) {
                const double asArtist = phraseLikeness(f.title, t.grandparentTitle);
                const double asTitle = phraseLikeness(f.title, t.title);
                if ((asArtist >= 0.7 && asArtist >= asTitle + 0.1) ||
                    (soundsLikeName(f.title, t.grandparentTitle) && asArtist > asTitle)) {
                    const std::string artist = findArtistSongs(client, t.grandparentTitle);
                    if (!artist.empty()) {
                        brls::Logger::info("MediaBrowser: \"{}\" sounds like the artist {} "
                                           "({:.2f}) more than the song \"{}\" ({:.2f}): "
                                           "the artist", f.title, t.grandparentTitle,
                                           asArtist, t.title, asTitle);
                        return artist;
                    }
                }
            }
        }
        if (!id.empty()) return id;
        if (!f.artist.empty()) {
            const std::string artist = findArtistSongs(client, f.artist);
            if (startsWith(artist, "artistsongs/"))
                id = closestArtistTrack(client, artist, f.title);
        }
    }
    return id;
}

// Turn a spoken query into something playable.
//
// Assistant hands over free text. Plex's search matches the whole phrase, so
// anything extra in it ("the album", "by <artist>", a misheard name) finds
// nothing. In order:
//  1. Filler off: "shuffle", "the song/album/playlist", "my ... playlist".
//     The type said is kept, and so is shuffle.
//  2. Just "music", "something": a random mix of the library.
//  3. "<generic> by <artist>" ("songs by Green Day"): all of the artist's songs.
//  4. The whole phrase, as said and then as cleaned up.
//  5. "<title> by <artist>" / "<title> from <album>": the title, ranked by
//     how much of the rest matches; then the part after on its own.
//  6. Each of those with near spellings.
// All of that comes after the Assistant's own reading, when it sent one.
//
//  7. The artist named at the end or the start ("the world's continuation
//     amalee"), then their song that sounds most like the rest.
//
// Returns a media id for playMediaId(), with kShufflePrefix when shuffle was
// asked for, or empty when nothing in the music library matched.
std::string resolveSearchQuery(PlexClient& client, const std::string& query,
                               const SpokenFields& fields) {
    const SpokenQuery q = parseSpokenQuery(query);
    const std::string prefix = q.shuffle ? kShufflePrefix : "";
    auto done = [&](const std::string& id) { return id.empty() ? id : prefix + id; };

    // The Assistant's own split first ("title: The World's Continuation,
    // artist: AmaLee"), then the guesses below from the words alone.
    if (const std::string id = resolveSpokenFields(client, fields, q.text); !id.empty())
        return done(id);

    if (q.text.empty() || isGenericMusic(q.text)) {
        brls::Logger::info("MediaBrowser: \"{}\" -> a mix of the library", query);
        return kShufflePrefix + std::string("librarymix");
    }

    // Split "<title> by <artist>" / "<title> from <album>" at the last one.
    std::string title, hint;
    bool byArtist = false;
    for (const char* sep : {" by ", " from "}) {
        const size_t at = q.text.rfind(sep);
        if (at == std::string::npos) continue;
        if (!title.empty() && at < title.size()) continue;
        title    = trimSpaces(q.text.substr(0, at));
        hint     = trimSpaces(q.text.substr(at + std::strlen(sep)));
        byArtist = std::string(sep) == " by ";
    }

    // "songs by Green Day": everything by the artist.
    if (byArtist && !hint.empty() && (title.empty() || isGenericMusic(title))) {
        brls::Logger::info("MediaBrowser: all songs by \"{}\"", hint);
        const std::string id = findArtistSongs(client, hint);
        if (!id.empty()) return done(id);
    }

    // The whole phrase, first as said (titles do start with "My" or "Song"),
    // then cleaned up, with the type said. As said, only a title match
    // counts: Plex's search can return near misses for a long phrase.
    std::string id;
    if (q.plain != q.text) id = resolveOneSearch(client, q.plain, "", "*");
    if (id.empty() && q.kind == "playlist") id = findPlaylist(client, q.text);
    if (id.empty()) id = resolveOneSearch(client, q.text, "", q.kind);
    if (!id.empty()) return done(id);

    if (!title.empty() && !wordsOf(title).empty()) {
        brls::Logger::info("MediaBrowser: trying the title \"{}\" ({} \"{}\")", title,
                           byArtist ? "artist" : "album", hint);
        id = searchWithSpellings(client, title, hint, q.kind);
        if (!id.empty()) return done(id);
    }
    if (!hint.empty() && !wordsOf(hint).empty()) {
        brls::Logger::info("MediaBrowser: trying the {} \"{}\"",
                           byArtist ? "artist" : "album", hint);
        id = searchWithSpellings(client, hint, "", byArtist ? "artist" : "album");
        // A song was asked for by an artist that was found: their closest
        // song, and all of their songs only when none comes close.
        if (byArtist && startsWith(id, "artistsongs/") && !title.empty() &&
            q.kind != "album" && q.kind != "playlist") {
            const std::string track = closestArtistTrack(client, id, title);
            if (!track.empty()) return done(track);
        }
        if (!id.empty()) return done(id);
    }

    if (title.empty()) {
        for (const auto& v : nearSpellings(q.text)) {
            brls::Logger::info("MediaBrowser: trying \"{}\"", v);
            id = resolveOneSearch(client, v, "", q.kind);
            if (!id.empty()) return done(id);
        }

        // An artist at the end or the start, and a song of theirs that
        // sounds like the rest. Up to three words for the artist, the
        // shortest first.
        if (q.kind.empty() || q.kind == "track") {
            std::vector<std::string> words;
            {
                std::string cur;
                for (char c : q.text + " ") {
                    if (c == ' ') { if (!cur.empty()) words.push_back(cur); cur.clear(); }
                    else cur += c;
                }
            }
            auto join = [&](size_t from, size_t to) {
                std::string out;
                for (size_t i = from; i < to; i++) out += (out.empty() ? "" : " ") + words[i];
                return out;
            };
            for (size_t n = 1; n <= 3 && n < words.size(); n++) {
                const std::pair<std::string, std::string> splits[] = {
                    {join(words.size() - n, words.size()), join(0, words.size() - n)},
                    {join(0, n), join(n, words.size())}};
                for (const auto& sp : splits) {
                    if (wordsOf(sp.first).empty() || wordsOf(sp.second).empty()) continue;
                    const std::string artist = resolveOneSearch(client, sp.first, "", "artist");
                    if (!startsWith(artist, "artistsongs/")) continue;
                    brls::Logger::info("MediaBrowser: artist \"{}\", song \"{}\"", sp.first,
                                       sp.second);
                    const std::string track = closestArtistTrack(client, artist, sp.second);
                    if (!track.empty()) return done(track);
                }
            }
        }
    }

    // Last: the words name a genre ("play classic rock").
    if (title.empty() && q.kind.empty()) {
        const auto g = findGenre(client, q.text);
        if (!g.first.empty()) {
            brls::Logger::info("MediaBrowser: \"{}\" is a genre", q.text);
            return std::string(kShufflePrefix) + "genremix/" + g.first + "/" + g.second;
        }
    }

    // Nothing found: Plex's voice search for a misheard name, once for the
    // title (or the whole phrase), then for the artist or album named.
    if (id.empty()) {
        const std::string term = title.empty() ? q.text : title;
        if (!wordsOf(term).empty()) id = resolveVoiceSearch(client, term, hint, q.kind);
        if (id.empty() && !hint.empty() && !wordsOf(hint).empty()) {
            id = resolveVoiceSearch(client, hint, "", byArtist ? "artist" : "album");
            if (byArtist && startsWith(id, "artistsongs/") && !title.empty() &&
                q.kind != "album" && q.kind != "playlist") {
                const std::string track = closestArtistTrack(client, id, title);
                if (!track.empty()) return done(track);
            }
        }
        if (!id.empty()) return done(id);
    }
    return {};
}

}  // namespace

extern "C" {

/**
 * Called from LibraryBrowserService.onCreate() — a Java thread with the app
 * classloader, so this is the one place the service class can be looked up
 * reliably. Caches what deliverRows() needs and seeds the data directory from
 * the service's Context, which is how a cold process finds the saved config
 * without SDL's JNI setup having run.
 */
JNIEXPORT void JNICALL
Java_org_VitaPlex_app_LibraryBrowserService_nativeInit(JNIEnv* env, jclass cls,
                                                       jstring jFilesDir) {
    if (env->GetJavaVM(&g_vm) != JNI_OK) g_vm = nullptr;

    if (!g_serviceClass) g_serviceClass = (jclass)env->NewGlobalRef(cls);
    if (!g_deliverMethod) {
        g_deliverMethod = env->GetStaticMethodID(
            cls, "deliverChildren", "(I[Ljava/lang/String;[Ljava/lang/String;"
                                    "[Ljava/lang/String;[Ljava/lang/String;[I)V");
        if (!g_deliverMethod) env->ExceptionClear();
    }

    if (jFilesDir) {
        const char* raw = env->GetStringUTFChars(jFilesDir, nullptr);
        if (raw) {
            setAndroidDataDir(raw);
            env->ReleaseStringUTFChars(jFilesDir, raw);
        }
    }

    brls::Logger::info("MediaBrowser: native bridge ready (vm={}, deliver={})",
                       g_vm != nullptr, g_deliverMethod != nullptr);
}

JNIEXPORT void JNICALL
Java_org_VitaPlex_app_LibraryBrowserService_nativeLoadChildren(JNIEnv* env, jclass,
                                                               jstring jParentId, jint token) {
    const char* raw = jParentId ? env->GetStringUTFChars(jParentId, nullptr) : nullptr;
    std::string parentId = raw ? raw : "";
    if (raw) env->ReleaseStringUTFChars(jParentId, raw);

    // info, not debug: a cold service process never runs the app's
    // setLogLevel(), so it sits at borealis' LOG_INFO default and a debug line
    // here would be invisible — exactly when this trace matters most. Browse
    // requests are user-paced, so this is not a hot path.
    brls::Logger::info("MediaBrowser: loadChildren({}) token={}", parentId, (int)token);

    // Plex lookups are blocking HTTP, so they must not run on the binder thread
    // that delivered onLoadChildren. Deliver straight from the worker: the JNI
    // refs cached in nativeInit make that safe without the borealis loop, which
    // is what lets browsing work when the service was bound cold.
    asyncRun([parentId, token]() {
        if (!ensureClientReady()) {
            std::vector<BrowseRow> row(1);
            row[0].id    = "__signed_out__";
            row[0].title = "Sign in to " APP_DISPLAY_NAME " to browse your library";
            row[0].flags = 0;  // neither browsable nor playable
            deliverRows((int)token, row);
            return;
        }
        std::vector<BrowseRow> rows = resolveNode(parentId);
        brls::Logger::info("MediaBrowser: {} -> {} row(s)", parentId, rows.size());
        deliverRows((int)token, rows);
    });
}

JNIEXPORT void JNICALL
Java_org_VitaPlex_app_LibraryBrowserService_nativePlayFromMediaId(JNIEnv* env, jclass,
                                                                  jstring jMediaId) {
    const char* raw = jMediaId ? env->GetStringUTFChars(jMediaId, nullptr) : nullptr;
    std::string mediaId = raw ? raw : "";
    if (raw) env->ReleaseStringUTFChars(jMediaId, raw);

    brls::Logger::info("MediaBrowser: playFromMediaId({})", mediaId);
    const uint64_t request = ++g_playRequest;
    asyncRun([mediaId, request]() { playMediaId(mediaId, request); });
}

/**
 * "Hey Google, play <something> on VitaPlex" — MediaSessionCompat's
 * onPlayFromSearch, routed through the browser service so it shares the same
 * cold-bind client bootstrap.
 *
 * An empty query means "play something": Assistant sends it for a bare "play
 * music", and the contract is to start *any* reasonable playback rather than
 * fail. Resuming what's already queued is the least surprising answer.
 */
JNIEXPORT void JNICALL
Java_org_VitaPlex_app_LibraryBrowserService_nativePlayFromSearch(
    JNIEnv* env, jclass, jstring jQuery, jstring jFocus, jstring jTitle, jstring jArtist,
    jstring jAlbum, jstring jPlaylist, jstring jGenre) {
    auto str = [env](jstring js) {
        const char* raw = js ? env->GetStringUTFChars(js, nullptr) : nullptr;
        std::string out = raw ? raw : "";
        if (raw) env->ReleaseStringUTFChars(js, raw);
        return out;
    };
    const std::string query = str(jQuery);
    SpokenFields fields;
    fields.focus    = str(jFocus);
    fields.title    = str(jTitle);
    fields.artist   = str(jArtist);
    fields.album    = str(jAlbum);
    fields.playlist = str(jPlaylist);
    fields.genre    = str(jGenre);

    brls::Logger::info("MediaBrowser: playFromSearch({})", query);
    const uint64_t request = ++g_playRequest;

    // "Play music", or a plain play with nothing published: resume what is
    // queued, or with nothing queued, a random mix of the library. The queue
    // is checked before connecting, so a queue of downloads still resumes
    // with the server out of reach.
    if (query.empty() && !fields.any()) {
        brls::sync([request]() {
            if (!MusicQueue::getInstance().isEmpty()) {
                MusicController::getInstance().playPause(true);
                return;
            }
            brls::Logger::info("MediaBrowser: nothing queued, playing a mix of the library");
            asyncRun([request]() {
                playMediaId(std::string(kShufflePrefix) + "librarymix", request);
            });
        });
        return;
    }

    asyncRun([query, fields, request]() {
        if (!ensureClientReady()) return;
        if (superseded(request, "\"" + query + "\"")) return;

        const std::string mediaId =
            resolveSearchQuery(PlexClient::getInstance(), query, fields);
        if (mediaId.empty()) {
            brls::Logger::warning("MediaBrowser: no music match for \"{}\"", query);
            return;
        }
        playMediaId(mediaId, request);
    });
}

/**
 * Android TV global search: the system's search app queries
 * SearchSuggestionProvider, which calls straight through to here.
 *
 * Synchronous on purpose — the provider is already on a binder thread and the
 * system blocks on the answer, so hopping to a worker would only add latency.
 * Rows come back flat, four strings each: rating key, title, subtitle, art URI.
 */
JNIEXPORT jobjectArray JNICALL
Java_org_VitaPlex_app_SearchSuggestionProvider_nativeSearchSuggestions(JNIEnv* env, jclass,
                                                                       jstring jQuery) {
    const char* raw = jQuery ? env->GetStringUTFChars(jQuery, nullptr) : nullptr;
    std::string query = raw ? raw : "";
    if (raw) env->ReleaseStringUTFChars(jQuery, raw);

    jclass strCls = env->FindClass("java/lang/String");
    if (query.empty() || !ensureClientReady()) return env->NewObjectArray(0, strCls, nullptr);

    std::vector<MediaItem> results;
    if (!PlexClient::getInstance().search(query, results))
        return env->NewObjectArray(0, strCls, nullptr);

    // The search UI shows a handful of cards; sending the whole result set
    // would be rows nobody scrolls to, over a binder transaction.
    constexpr size_t kMaxRows = 20;
    PlexClient& client = PlexClient::getInstance();

    std::vector<std::string> flat;
    flat.reserve(kMaxRows * 4);
    for (const auto& m : results) {
        if (flat.size() >= kMaxRows * 4) break;
        if (m.ratingKey.empty()) continue;
        if (isHiddenLibrary(m.librarySectionKey)) continue;
        // People and other non-playable hits have nothing to open.
        if (m.type == "person" || m.type == "tag") continue;

        std::string subtitle;
        if (m.mediaType == MediaType::EPISODE) subtitle = m.grandparentTitle;
        else if (m.year > 0)                   subtitle = std::to_string(m.year);
        else                                   subtitle = m.type;

        flat.push_back(m.ratingKey);
        flat.push_back(m.title);
        flat.push_back(subtitle);
        flat.push_back(artUri(client, !m.thumb.empty() ? m.thumb : m.grandparentThumb));
    }

    jobjectArray arr = env->NewObjectArray((jsize)flat.size(), strCls, nullptr);
    if (!arr) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return nullptr;
    }
    for (jsize i = 0; i < (jsize)flat.size(); i++) {
        jstring s = env->NewStringUTF(flat[(size_t)i].c_str());
        env->SetObjectArrayElement(arr, i, s);
        env->DeleteLocalRef(s);
    }
    return arr;
}

}  // extern "C"

#endif  // __ANDROID__
