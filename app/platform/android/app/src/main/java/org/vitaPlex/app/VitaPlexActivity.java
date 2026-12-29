package org.VitaPlex.app;
import android.app.Activity;
import android.app.PendingIntent;
import android.app.PictureInPictureParams;
import android.app.RemoteAction;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.app.UiModeManager;
import android.database.ContentObserver;
import android.graphics.drawable.Icon;
import android.graphics.PixelFormat;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.util.Rational;
import android.util.SparseArray;
import android.util.SparseLongArray;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.Surface;

import java.util.ArrayList;
import java.util.List;

import org.libsdl.app.BorealisHandler;
import org.libsdl.app.PlatformUtils;
import org.libsdl.app.SDLActivity;

public class VitaPlexActivity extends SDLActivity
{
    private static final String TAG = "VitaPlex";

    // Set from native code (via setVideoPlaybackState) while a video is
    // playing so onUserLeaveHint knows to auto-enter PiP when the user hits
    // Home. Also captures the current video aspect ratio so the system PiP
    // window can match it.
    private static volatile boolean sVideoPlaying = false;
    private static volatile int sVideoAspectNum = 16;
    private static volatile int sVideoAspectDen = 9;

    // PiP action plumbing. Android's PiP window shows user-supplied action
    // buttons (up to 3) via PictureInPictureParams.setActions. Each button
    // fires a PendingIntent broadcast; we route those broadcasts back into
    // the mpv player via a JNI trampoline.
    static final String PIP_ACTION = "org.VitaPlex.app.PIP_ACTION";
    static final String PIP_EXTRA_CODE = "action_code";
    static final int ACTION_SEEK_BACK = 1;
    static final int ACTION_PLAY_PAUSE = 2;
    static final int ACTION_SEEK_FORWARD = 3;
    private static BroadcastReceiver sPipReceiver;

    /** Native trampoline implemented in src/utils/pip.cpp. */
    private static native void nativePipAction(int code);

    /**
     * Called by the PiP BroadcastReceiver when the user taps a control
     * button in the PiP window. Forwards to native via JNI on whatever
     * thread it runs on — native bounces onto the main thread internally.
     */
    public static void onPipActionReceived(int code) {
        try {
            nativePipAction(code);
        } catch (Throwable t) {
            Log.w(TAG, "nativePipAction failed", t);
        }
    }

    /**
     * Called from native code to publish the current video playback state.
     * Enables Home-button auto-PiP and caches the aspect ratio for it.
     */
    public static void setVideoPlaybackState(boolean playing, int aspectNum, int aspectDen) {
        sVideoPlaying = playing;
        if (aspectNum > 0 && aspectDen > 0) {
            Rational r = pipAspect(aspectNum, aspectDen);
            sVideoAspectNum = r.getNumerator();
            sVideoAspectDen = r.getDenominator();
        }
        // Keep the window's PiP params current while playing. From API 31 the
        // system can enter PiP itself on a gesture-nav swipe, but only if the
        // params were already registered — onUserLeaveHint fires too late for
        // that, and going through it gives a visible transition instead of the
        // video morphing into the window.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            final Activity activity = (Activity) mSingleton;
            if (activity != null) {
                activity.runOnUiThread(new Runnable() {
                    @Override public void run() { PiPS.refreshParams(activity); }
                });
            }
        }
    }

    /**
     * A video's size as a picture-in-picture ratio Android takes: within
     * [0.4184, 2.39] (the Builder throws outside it), clamped to the nearest
     * end. Out of range it used to become 16:9, so a 1280x530 film (2.415:1)
     * got a 16:9 window with wide bars; clamped, it gets 2.39:1 and a sliver.
     */
    static Rational pipAspect(int num, int den) {
        if (num <= 0 || den <= 0) return new Rational(16, 9);
        float ratio = (float) num / (float) den;
        if (ratio > 2.39f) return new Rational(239, 100);
        if (ratio < 0.4184f) return new Rational(4184, 10000);
        return new Rational(num, den);
    }

    @Override
    protected void onUserLeaveHint() {
        super.onUserLeaveHint();
        // User is leaving the app (e.g. Home button). If a video is playing,
        // try to seamlessly enter Picture-in-Picture so playback continues in
        // a small window instead of stopping.
        // From API 31 the system already auto-entered from the registered
        // params, so doing it again here would fight that.
        if (sVideoPlaying && Build.VERSION.SDK_INT < Build.VERSION_CODES.S) {
            try {
                enterPiP(sVideoAspectNum, sVideoAspectDen);
            } catch (Throwable t) {
                Log.w(TAG, "onUserLeaveHint: enterPiP failed", t);
            }
        }
    }

    /**
     * Whether this device can decode 2160p in the codec we actually stream.
     * Android spans TV boxes that handle 4K comfortably and budget phones that
     * don't, so the 4K transcode tier is offered from the codec list rather
     * than assumed from the platform. Called once from native
     * (platform_android.cpp).
     *
     * AVC only, deliberately. The transcode profile asks Plex for
     * videoCodec=h264, and most TV SoCs decode 2160p in HEVC or VP9 while
     * capping H.264 at 1080p — so accepting an HEVC 4K decoder here says yes to
     * a device that then has to software-decode the H.264 stream we send it.
     * If 4K over HEVC is ever wanted, the transcode target has to change first
     * and this check follows it.
     */
    public static boolean supports4KDecode() {
        try {
            MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
            for (MediaCodecInfo info : list.getCodecInfos()) {
                if (info.isEncoder()) continue;
                for (String type : info.getSupportedTypes()) {
                    if (!type.equalsIgnoreCase(MediaFormat.MIMETYPE_VIDEO_AVC)) continue;
                    try {
                        MediaCodecInfo.VideoCapabilities caps =
                            info.getCapabilitiesForType(type).getVideoCapabilities();
                        // Rate as well as size: a decoder can accept 2160p
                        // dimensions and still not sustain a frame rate at them,
                        // which is choppy playback rather than an outright
                        // failure. 30fps is the floor worth offering.
                        if (caps != null && caps.areSizeAndRateSupported(3840, 2160, 30.0)) {
                            Log.i(TAG, "4K H.264 decode available via " + info.getName());
                            return true;
                        }
                    } catch (Throwable inner) {
                        // One vendor codec throwing on query must not abandon
                        // the whole list — the next entry may well answer.
                        Log.w(TAG, "4K probe skipped codec " + info.getName(), inner);
                    }
                }
            }
            Log.i(TAG, "no hardware 4K H.264 decoder; 4K tier hidden");
        } catch (Throwable t) {
            // An unusable probe shouldn't cost us the settings screen.
            Log.w(TAG, "4K decode probe failed", t);
        }
        return false;
    }

    /**
     * Public Context accessor for MediaNotification, which posts the music
     * media-session notification but isn't an SDLActivity subclass and so can't
     * reach the protected singleton directly.
     */
    public static Context getAppContext() {
        return getContext();
    }

    /**
     * Hand a log file to the system share sheet.
     *
     * The log is written to Context.getFilesDir(), which is app-private
     * internal storage. That is NOT the Android/data/<pkg>/files folder a
     * file manager shows — no file manager can reach getFilesDir() at all,
     * so a log there can be read in Settings and never sent anywhere. This
     * is the way off the device.
     *
     * `name` is a bare filename, not a path: ApkProvider resolves it inside
     * filesDir/VitaPlex and refuses anything it does not serve.
     */
    public static void shareLog(final String name) {
        final Activity activity = (Activity) mSingleton;
        if (activity == null) return;
        activity.runOnUiThread(new Runnable() {
            @Override public void run() {
                try {
                    // Same provider the updater uses; content:// because a
                    // file:// URI throws FileUriExposedException on API 24+.
                    Uri uri = Uri.parse("content://" + activity.getPackageName()
                                        + ".apkprovider/" + name);
                    Intent send = new Intent(Intent.ACTION_SEND);
                    send.setType("text/plain");
                    send.putExtra(Intent.EXTRA_STREAM, uri);
                    send.putExtra(Intent.EXTRA_SUBJECT, "VitaPlex log");
                    send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    // The grant has to be on the chooser too, or the app the
                    // user picks is handed a Uri it cannot open.
                    Intent chooser = Intent.createChooser(send, "Send log");
                    chooser.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    activity.startActivity(chooser);
                } catch (Exception e) {
                    Log.e(TAG, "shareLog(" + name + ") failed", e);
                }
            }
        });
    }

    // Audio session id shared with mpv's AudioTrack output, so a system
    // equalizer can attach to what we play. Minted once and kept for the life
    // of the process — mpv is configured with it at init and the AudioEffect
    // broadcast has to name the same id.
    private static int sAudioSessionId = 0;

    /** Called from native (mpv init). 0 means "no session available". */
    public static int audioSessionId() {
        if (sAudioSessionId != 0) return sAudioSessionId;
        try {
            Context ctx = getAppContext();
            android.media.AudioManager am = ctx != null
                    ? (android.media.AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE)
                    : null;
            if (am != null) sAudioSessionId = am.generateAudioSessionId();
        } catch (Throwable t) {
            Log.w(TAG, "generateAudioSessionId failed", t);
        }
        return sAudioSessionId;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mSurface.getHolder().setFormat(PixelFormat.RGBA_8888);

        // A deep link that cold-started us. Native isn't up yet, so it is held
        // until the UI asks for it (takePendingDeepLink).
        rememberDeepLink(getIntent());
        handlePlayFromSearch(getIntent());

        // Android 13+ gates notifications behind a runtime grant; ask once so the
        // music media notification can be posted. Denial is non-fatal (the
        // notification just won't show).
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            try {
                if (checkSelfPermission("android.permission.POST_NOTIFICATIONS")
                        != PackageManager.PERMISSION_GRANTED) {
                    requestPermissions(new String[]{"android.permission.POST_NOTIFICATIONS"}, 1001);
                }
            } catch (Throwable t) {
                Log.w(TAG, "POST_NOTIFICATIONS request failed", t);
            }
        }

        PlatformUtils.borealisHandler = new BorealisHandler();
        _setAppScreenBrightness(_getSystemScreenBrightness());
        getContentResolver().registerContentObserver(
                Settings.System.getUriFor(Settings.System.SCREEN_BRIGHTNESS),
                true,
                brightnessObserver);
    }

    private void _setAppScreenBrightness(float value) {
        PlatformUtils.setAppScreenBrightness(this, value);
    }

    private float _getSystemScreenBrightness() {
        return PlatformUtils.getSystemScreenBrightness(this);
    }

    private final ContentObserver brightnessObserver = new ContentObserver(new Handler()) {
        @Override
        public void onChange(boolean selfChange) {
            _setAppScreenBrightness(_getSystemScreenBrightness());
        }
    };

    public static Surface getMpvSurface() {
        if (mSurface == null) {
            return null;
        }
        return mSurface.getHolder().getSurface();
    }

    /**
     * Request to enter Android's native Picture-in-Picture mode.
     *
     * Called from native code via JNI when the user hits the PiP button
     * during video playback. Aspect ratio is clamped to Android's allowed
     * [0.4183, 2.39] range.
     *
     * @param aspectNum aspect ratio numerator (e.g. video width)
     * @param aspectDen aspect ratio denominator (e.g. video height)
     * @return true if the PiP request was issued, false if unsupported or
     *         the system refused it.
     */
    // ---- Deep links ----
    //
    // plex:// , vitaplex:// and app.plex.tv links. Anything carrying a
    // /library/metadata/<key> opens that item; anything else just opens the
    // app, which is what a link we can't read should do.
    //
    // The link is held rather than pushed because a cold start has no native
    // library loaded and no borealis loop to push onto. The UI collects it once
    // it is ready; a link that arrives while the app is already running is
    // stored the same way and picked up on the next poll.
    private static volatile String sPendingDeepLink;

    /** Native trampoline: implemented in src/platform/platform_android.cpp. */
    private static native void nativeDeepLink();

    private static void rememberDeepLink(Intent intent) {
        try {
            if (intent == null || !Intent.ACTION_VIEW.equals(intent.getAction())) return;
            android.net.Uri uri = intent.getData();
            if (uri == null) return;
            sPendingDeepLink = uri.toString();
            Log.i(TAG, "deep link: " + sPendingDeepLink);
        } catch (Throwable t) {
            Log.w(TAG, "rememberDeepLink failed", t);
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        // singleInstance, so a second link arrives here rather than in onCreate.
        rememberDeepLink(intent);
        handlePlayFromSearch(intent);
        // Unlike a cold start there is a running UI, so nudge it to collect the
        // link now instead of waiting for the next thing that happens to poll.
        try {
            nativeDeepLink();
        } catch (Throwable t) {
            Log.w(TAG, "nativeDeepLink unavailable", t);
        }
    }

    /**
     * The Assistant's "play <x> on VitaPlex" (MEDIA_PLAY_FROM_SEARCH): played
     * as the media session's onPlayFromSearch plays it, through the browser
     * service, which matches the words against the music library. An empty
     * query asks for "some music": native resumes what is queued.
     */
    private void handlePlayFromSearch(Intent intent) {
        if (intent == null
                || !android.provider.MediaStore.INTENT_ACTION_MEDIA_PLAY_FROM_SEARCH.equals(intent.getAction()))
            return;
        try {
            String query = intent.getStringExtra(android.app.SearchManager.QUERY);
            Log.i(TAG, "play from search: \"" + (query != null ? query : "") + "\"");
            // The browser service may not be bound yet: it is given this
            // activity's context to load the library and reach the server with.
            LibraryBrowserService.ensureNativeForSearch(this);
            MediaNotification.getSession(this);
            MediaNotification.showStarting();
            LibraryBrowserService.playFromSearch(query != null ? query.trim() : "",
                    intent.getExtras());
        } catch (Throwable t) {
            Log.w(TAG, "play from search failed", t);
        }
    }

    /** Called from native. Returns the pending link and clears it, or null. */
    public static String takePendingDeepLink() {
        String link = sPendingDeepLink;
        sPendingDeepLink = null;
        return link;
    }

    // ---- System caption styling ----
    //
    // Android's accessibility settings carry a subtitle size, colour, edge and
    // background that every media app is expected to honour. VitaPlex styled
    // subtitles only from its own defaults, so a user who had set large
    // high-contrast captions system-wide got small white text anyway.
    //
    // Returned as a flat int[] so the JNI side stays one call:
    //   [0] font scale x1000
    //   [1] foreground ARGB   [2] background ARGB   [3] edge ARGB
    //   [4] edge type (0 none, 1 outline, 2 drop shadow, 3 raised, 4 depressed)
    //   [5] which of those the user actually set: bit0 fg, bit1 bg, bit2 edge
    // Null when the platform has no caption manager, which leaves the app's own
    // styling alone.
    public static int[] captionStyle() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.KITKAT) return null;
        try {
            Context ctx = getAppContext();
            android.view.accessibility.CaptioningManager cm = ctx != null
                ? (android.view.accessibility.CaptioningManager)
                      ctx.getSystemService(Context.CAPTIONING_SERVICE)
                : null;
            if (cm == null) return null;

            android.view.accessibility.CaptioningManager.CaptionStyle st = cm.getUserStyle();
            int flags = 0;
            if (st != null && st.hasForegroundColor()) flags |= 1;
            if (st != null && st.hasBackgroundColor()) flags |= 2;
            if (st != null && st.hasEdgeColor())       flags |= 4;

            return new int[] {
                Math.round(cm.getFontScale() * 1000f),
                st != null ? st.foregroundColor : 0xFFFFFFFF,
                st != null ? st.backgroundColor : 0x00000000,
                st != null ? st.edgeColor : 0xFF000000,
                st != null ? st.edgeType : 0,
                flags,
            };
        } catch (Throwable t) {
            Log.w(TAG, "captionStyle failed", t);
            return null;
        }
    }

    // ---- Audio passthrough ----
    //
    // Which surround codecs the current output can take as a bitstream, as a
    // bitmask: 1 AC3, 2 E-AC3, 4 DTS, 8 DTS-HD, 16 TrueHD. Without this mpv
    // decodes Dolby/DTS to PCM and downmixes it, so an AVR that could have
    // rendered 5.1 gets stereo.
    //
    // Two probes because the good one is recent: from API 29 AudioTrack can be
    // asked directly whether an encoding plays back untouched, which is
    // authoritative. Below that, the union of the encodings the HDMI-ish output
    // devices advertise is the best the platform offers.
    public static int passthroughCodecs() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) return 0;
        try {
            Context ctx = getAppContext();
            android.media.AudioManager am = ctx != null
                    ? (android.media.AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE)
                    : null;
            if (am == null) return 0;

            final int[] encodings = {
                android.media.AudioFormat.ENCODING_AC3,
                android.media.AudioFormat.ENCODING_E_AC3,
                android.media.AudioFormat.ENCODING_DTS,
                android.media.AudioFormat.ENCODING_DTS_HD,
                android.media.AudioFormat.ENCODING_DOLBY_TRUEHD,
            };

            int mask = 0;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                android.media.AudioAttributes attrs = new android.media.AudioAttributes.Builder()
                        .setUsage(android.media.AudioAttributes.USAGE_MEDIA)
                        .setContentType(android.media.AudioAttributes.CONTENT_TYPE_MOVIE)
                        .build();
                for (int i = 0; i < encodings.length; i++) {
                    android.media.AudioFormat fmt = new android.media.AudioFormat.Builder()
                            .setEncoding(encodings[i])
                            .setSampleRate(48000)
                            .setChannelMask(android.media.AudioFormat.CHANNEL_OUT_5POINT1)
                            .build();
                    if (android.media.AudioTrack.isDirectPlaybackSupported(fmt, attrs))
                        mask |= (1 << i);
                }
            } else {
                for (android.media.AudioDeviceInfo dev
                        : am.getDevices(android.media.AudioManager.GET_DEVICES_OUTPUTS)) {
                    if (!carriesCompressedAudio(dev.getType())) continue;
                    int[] devEnc = dev.getEncodings();
                    if (devEnc == null) continue;
                    for (int e : devEnc) {
                        for (int i = 0; i < encodings.length; i++) {
                            if (e == encodings[i]) mask |= (1 << i);
                        }
                    }
                }
            }
            Log.i(TAG, "audio passthrough mask = " + mask);
            return mask;
        } catch (Throwable t) {
            Log.w(TAG, "passthroughCodecs failed", t);
            return 0;
        }
    }

    // Outputs that can carry a compressed bitstream. A speaker or a headset
    // cannot, and claiming otherwise would hand an AVR stream to a phone.
    private static boolean carriesCompressedAudio(int type) {
        if (type == android.media.AudioDeviceInfo.TYPE_HDMI
            || type == android.media.AudioDeviceInfo.TYPE_HDMI_ARC
            || type == android.media.AudioDeviceInfo.TYPE_LINE_DIGITAL
            || type == android.media.AudioDeviceInfo.TYPE_AUX_LINE) return true;
        // HDMI eARC is API 31; named by value so this still compiles for 23.
        return Build.VERSION.SDK_INT >= 31 && type == 29;
    }

    // ---- Display mode: match the panel's refresh rate to the content ----
    //
    // A 23.976fps film shown on a 60Hz panel is displayed with a 3:2 pulldown
    // cadence: two frames get three refreshes and the next gets two, which is
    // the judder you see on slow pans. Asking the window for a display mode
    // whose refresh rate is a whole multiple of the content rate removes it.
    //
    // Only the refresh rate is changed — the mode must keep the current
    // resolution, so this never downgrades a 4K panel to reach a nicer rate.

    private static int sOriginalModeId = 0;   // 0 = never changed it

    /**
     * Called from native when a file's frame rate becomes known. Pass 0 to
     * hand the display back to whatever mode it was in.
     */
    public static void setPreferredRefreshRate(final float contentFps) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) return;   // getSupportedModes is API 23
        final Activity activity = (Activity) mSingleton;
        if (activity == null) return;
        activity.runOnUiThread(new Runnable() {
            @Override public void run() {
                try { applyRefreshRate(activity, contentFps); }
                catch (Throwable t) { Log.w(TAG, "setPreferredRefreshRate failed", t); }
            }
        });
    }

    private static void applyRefreshRate(Activity activity, float contentFps) {
        android.view.Display display = activity.getWindowManager().getDefaultDisplay();
        if (display == null) return;
        android.view.WindowManager.LayoutParams lp = activity.getWindow().getAttributes();

        if (sOriginalModeId == 0) sOriginalModeId = display.getMode().getModeId();
        if (contentFps <= 0f) {
            if (lp.preferredDisplayModeId != sOriginalModeId) {
                lp.preferredDisplayModeId = sOriginalModeId;
                activity.getWindow().setAttributes(lp);
                Log.i(TAG, "refresh rate: restored mode " + sOriginalModeId);
            }
            return;
        }

        android.view.Display.Mode current = display.getMode();
        android.view.Display.Mode[] modes = display.getSupportedModes();
        if (modes == null || modes.length < 2) return;   // nothing to switch to

        // Score every mode at the current resolution by how close its refresh
        // rate is to a whole multiple of the content rate, preferring the
        // lowest multiple that fits so a 24fps film lands on 24 rather than 120.
        android.view.Display.Mode best = null;
        double bestError = Double.MAX_VALUE;
        for (android.view.Display.Mode m : modes) {
            if (m.getPhysicalWidth() != current.getPhysicalWidth()
                || m.getPhysicalHeight() != current.getPhysicalHeight()) continue;
            final double rate = m.getRefreshRate();
            final long multiple = Math.round(rate / contentFps);
            if (multiple < 1) continue;
            // Relative error, so 23.976 vs 24.000 (0.1%) beats 50 vs 47.95 (4%).
            double error = Math.abs(rate - contentFps * multiple) / rate;
            if (error > 0.01) continue;              // more than 1% off is not a match
            error += (multiple - 1) * 1e-4;          // tie-break toward the lowest multiple
            if (error < bestError) { bestError = error; best = m; }
        }
        if (best == null) {
            Log.i(TAG, "refresh rate: no mode matches " + contentFps + "fps");
            return;
        }
        if (lp.preferredDisplayModeId == best.getModeId()) return;
        lp.preferredDisplayModeId = best.getModeId();
        activity.getWindow().setAttributes(lp);
        Log.i(TAG, "refresh rate: " + contentFps + "fps -> " + best.getRefreshRate()
                   + "Hz (mode " + best.getModeId() + ")");
    }

    /**
     * Whether the display can show HDR at all. Called from native at mpv init
     * to decide between passing HDR through and tone-mapping it down.
     */
    public static boolean displaySupportsHdr() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.N) return false;
        try {
            final Activity activity = (Activity) mSingleton;
            if (activity == null) return false;
            android.view.Display display = activity.getWindowManager().getDefaultDisplay();
            if (display == null) return false;
            android.view.Display.HdrCapabilities caps = display.getHdrCapabilities();
            return caps != null && caps.getSupportedHdrTypes() != null
                   && caps.getSupportedHdrTypes().length > 0;
        } catch (Throwable t) {
            Log.w(TAG, "displaySupportsHdr failed", t);
            return false;
        }
    }

    public static boolean enterPiP(int aspectNum, int aspectDen) {
        final Activity activity = (Activity) mSingleton;
        if (activity == null) {
            Log.w(TAG, "enterPiP: no activity instance");
            return false;
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            // API 26+: typed params with aspect ratio. The call is in a
            // dedicated helper class so the PictureInPictureParams class
            // reference doesn't appear in this method's bytecode, avoiding
            // class-verification issues on pre-O devices.
            return PiPO.enter(activity, aspectNum, aspectDen);
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            // API 24-25: no-arg call without aspect ratio.
            activity.runOnUiThread(new Runnable() {
                @Override
                public void run() {
                    try {
                        activity.enterPictureInPictureMode();
                    } catch (Throwable t) {
                        Log.w(TAG, "enterPictureInPictureMode (legacy) failed", t);
                    }
                }
            });
            return true;
        }
        return false;
    }

    /**
     * API 26+ helper. Isolated in a nested class so the containing class
     * can be loaded on pre-O devices without triggering verifier errors
     * from references to PictureInPictureParams / Rational / RemoteAction.
     */
    /**
     * API 31+ PiP extras, in their own class so the S-only method references
     * never appear in bytecode that older devices verify.
     *
     * autoEnterEnabled lets the system take the app into PiP on the gesture-nav
     * swipe-up, which is both smoother and the only way it happens at all on
     * devices where onUserLeaveHint is not delivered for that gesture.
     * sourceRectHint tells it which part of the window is the video, so the
     * transition morphs that rectangle into the PiP window instead of
     * cross-fading the whole screen. seamlessResize is off because that is for
     * content that can resize without a visual break (a live camera feed); a
     * decoded video frame cannot.
     */
    private static final class PiPS {
        static void refreshParams(Activity activity) {
            try {
                PackageManager pm = activity.getPackageManager();
                if (pm != null
                    && !pm.hasSystemFeature(PackageManager.FEATURE_PICTURE_IN_PICTURE)) return;

                PictureInPictureParams.Builder b = new PictureInPictureParams.Builder()
                    .setAspectRatio(new Rational(sVideoAspectNum, sVideoAspectDen))
                    .setAutoEnterEnabled(sVideoPlaying)
                    .setSeamlessResizeEnabled(false);

                android.view.View content =
                    activity.findViewById(android.R.id.content);
                if (content != null && content.getWidth() > 0 && content.getHeight() > 0) {
                    int[] xy = new int[2];
                    content.getLocationOnScreen(xy);
                    b.setSourceRectHint(new android.graphics.Rect(
                        xy[0], xy[1],
                        xy[0] + content.getWidth(), xy[1] + content.getHeight()));
                }
                activity.setPictureInPictureParams(b.build());
            } catch (Throwable t) {
                Log.w(TAG, "PiP params refresh failed", t);
            }
        }
    }

    private static final class PiPO {
        static boolean enter(final Activity activity, int aspectNum, int aspectDen) {
            // Not all Android builds (stock Android TV without the PiP
            // system feature, some form factors) report PiP support.
            // Check before calling so we don't hit an IllegalStateException.
            PackageManager pm = activity.getPackageManager();
            if (pm != null && !pm.hasSystemFeature(PackageManager.FEATURE_PICTURE_IN_PICTURE)) {
                Log.w(TAG, "enterPiP: device does not report PiP support");
                return false;
            }

            // Clamp aspect ratio to Android's accepted [0.4184, 2.39]
            // range to avoid IllegalArgumentException from the Builder.
            final Rational safe = pipAspect(aspectNum, aspectDen);
            final int safeNum = safe.getNumerator();
            final int safeDen = safe.getDenominator();

            activity.runOnUiThread(new Runnable() {
                @Override
                public void run() {
                    try {
                        registerPipReceiverIfNeeded(activity);
                        PictureInPictureParams.Builder builder =
                            new PictureInPictureParams.Builder()
                                .setAspectRatio(new Rational(safeNum, safeDen))
                                .setActions(buildActions(activity));
                        activity.enterPictureInPictureMode(builder.build());
                    } catch (Throwable t) {
                        Log.w(TAG, "enterPictureInPictureMode failed", t);
                    }
                }
            });
            return true;
        }

        /**
         * Build the three RemoteActions shown on the PiP window:
         * seek-back 10s, play/pause, seek-forward 10s.
         */
        private static List<RemoteAction> buildActions(Activity activity) {
            List<RemoteAction> actions = new ArrayList<>(3);
            actions.add(makeAction(activity, android.R.drawable.ic_media_rew,
                                   "Rewind", ACTION_SEEK_BACK));
            actions.add(makeAction(activity, android.R.drawable.ic_media_pause,
                                   "Play/Pause", ACTION_PLAY_PAUSE));
            actions.add(makeAction(activity, android.R.drawable.ic_media_ff,
                                   "Fast Forward", ACTION_SEEK_FORWARD));
            return actions;
        }

        private static RemoteAction makeAction(Activity activity, int iconRes,
                                               String title, int actionCode) {
            Intent intent = new Intent(PIP_ACTION)
                .setPackage(activity.getPackageName())
                .putExtra(PIP_EXTRA_CODE, actionCode);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                flags |= PendingIntent.FLAG_IMMUTABLE;
            }
            PendingIntent pi = PendingIntent.getBroadcast(
                activity, actionCode, intent, flags);
            Icon icon = Icon.createWithResource(activity, iconRes);
            return new RemoteAction(icon, title, title, pi);
        }

        private static void registerPipReceiverIfNeeded(Activity activity) {
            if (sPipReceiver != null) return;
            sPipReceiver = new BroadcastReceiver() {
                @Override
                public void onReceive(Context context, Intent intent) {
                    if (intent == null || !PIP_ACTION.equals(intent.getAction())) return;
                    int code = intent.getIntExtra(PIP_EXTRA_CODE, 0);
                    onPipActionReceived(code);
                }
            };
            IntentFilter filter = new IntentFilter(PIP_ACTION);
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                // API 33+: explicit exported flag required for non-system
                // broadcasts. Our intent is package-targeted so NOT_EXPORTED
                // is correct and prevents other apps from triggering it.
                activity.registerReceiver(sPipReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
            } else {
                activity.registerReceiver(sPipReceiver, filter);
            }
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();

        getContentResolver().unregisterContentObserver(brightnessObserver);

        // Unregister the PiP broadcast receiver if it was installed.
        if (sPipReceiver != null) {
            try {
                unregisterReceiver(sPipReceiver);
            } catch (Throwable ignored) {
                // Already unregistered or never registered on this activity.
            }
            sPipReceiver = null;
        }

        // Android does not recommend using exit(0) directly,
        // but borealis heavily uses static variables,
        // which can cause some problems when reloading the program.

        // In SDL3, we can use SDL_HINT_ANDROID_ALLOW_RECREATE_ACTIVITY to control the behavior

        // In SDL2, Force exit of the app.
        System.exit(0);
    }

    @Override
    protected String[] getLibraries() {
        // Load SDL2 and borealis demo app
        return new String[] {
                "curl",
                "SDL2",
                "VitaPlex"
        };
    }

    /**
     * Check if a key event comes from a basic TV remote (SOURCE_DPAD but not
     * a full gamepad).  TV remotes are detected as joysticks by SDL because
     * they report SOURCE_DPAD, but their KEYCODE_BACK should map to BUTTON_B
     * (navigation back), not BUTTON_BACK (gamepad select).  By returning true
     * here we allow dispatchKeyEvent to reroute those keys through the
     * keyboard path where borealis maps them correctly.
     */
    private boolean isTvRemoteEvent(KeyEvent event) {
        InputDevice device = event.getDevice();
        if (device == null) return false;
        int sources = device.getSources();
        boolean isDpad = (sources & InputDevice.SOURCE_DPAD) == InputDevice.SOURCE_DPAD;
        boolean isGamepad = (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
        boolean isJoystick = (sources & InputDevice.SOURCE_CLASS_JOYSTICK) != 0;
        // A TV remote has SOURCE_DPAD but not SOURCE_GAMEPAD or SOURCE_JOYSTICK
        return isDpad && !isGamepad && !isJoystick;
    }

    /**
     * Map Android media keys to direct mpv actions.
     *
     * Returning null means the key is not a media-control command that should
     * bypass Borealis input handling.
     */
    private Integer mapMediaKeyToMpvAction(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE:
            case KeyEvent.KEYCODE_MEDIA_PLAY:
            case KeyEvent.KEYCODE_MEDIA_PAUSE:
            case KeyEvent.KEYCODE_MEDIA_STOP:
                return ACTION_PLAY_PAUSE;
            case KeyEvent.KEYCODE_MEDIA_REWIND:
            case KeyEvent.KEYCODE_MEDIA_PREVIOUS:
                return ACTION_SEEK_BACK;
            case KeyEvent.KEYCODE_MEDIA_FAST_FORWARD:
            case KeyEvent.KEYCODE_MEDIA_NEXT:
                return ACTION_SEEK_FORWARD;
            default:
                return null;
        }
    }

    // Arrow presses held at least this long. borealis' natural scrolling (a
    // season's episode row among others) slides a row for as long as an arrow
    // is held, 1000 px a second. A TV remote's press lasts a good part of a
    // second; Home Assistant's remote card sends each press as an instant
    // down and up, so the row slid one frame (a few pixels) per press and
    // never reached the next card. Shorter presses have their release held
    // back to this; a new press of the same arrow releases the last at once.
    private static final long MIN_ARROW_HOLD_MS = 150;
    private final Handler mArrowHandler = new Handler();
    private final SparseLongArray mArrowDownAt = new SparseLongArray();
    private final SparseArray<Runnable> mArrowPendingUp = new SparseArray<>();

    private void arrowDown(int key) {
        Runnable pending = mArrowPendingUp.get(key);
        if (pending != null) {
            mArrowHandler.removeCallbacks(pending);
            mArrowPendingUp.remove(key);
            SDLActivity.onNativeKeyUp(key);
        }
        mArrowDownAt.put(key, SystemClock.uptimeMillis());
        SDLActivity.onNativeKeyDown(key);
    }

    private void arrowUp(final int key) {
        long held = SystemClock.uptimeMillis() - mArrowDownAt.get(key, 0L);
        if (held >= MIN_ARROW_HOLD_MS) {
            SDLActivity.onNativeKeyUp(key);
            return;
        }
        Runnable up = new Runnable() {
            @Override
            public void run() {
                if (mArrowPendingUp.get(key) != this) return;
                mArrowPendingUp.remove(key);
                SDLActivity.onNativeKeyUp(key);
            }
        };
        Runnable old = mArrowPendingUp.get(key);
        if (old != null) mArrowHandler.removeCallbacks(old);
        mArrowPendingUp.put(key, up);
        mArrowHandler.postDelayed(up, MIN_ARROW_HOLD_MS - held);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (SDLActivity.mBrokenLibraries) {
            return false;
        }

        int keyCode = event.getKeyCode();

        // Let Android handle volume/camera/zoom as usual
        if (keyCode == KeyEvent.KEYCODE_VOLUME_DOWN ||
            keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            keyCode == KeyEvent.KEYCODE_CAMERA ||
            keyCode == KeyEvent.KEYCODE_ZOOM_IN ||
            keyCode == KeyEvent.KEYCODE_ZOOM_OUT) {
            return false;
        }

        // Which device sent which key, into the app's log: remotes that are
        // not the TV's own (Home Assistant's remote card, a phone remote app,
        // ADB) come from virtual devices with their own sources.
        // Not letters or digits: what is typed (a password) stays out of the log.
        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0
                && !event.isPrintingKey()) {
            InputDevice dev = event.getDevice();
            try {
                NetworkMonitor.nativeLog("key " + KeyEvent.keyCodeToString(keyCode) + " from '"
                        + (dev != null ? dev.getName() : "none") + "' sources 0x"
                        + Integer.toHexString(dev != null ? dev.getSources() : event.getSource())
                        + (dev != null && dev.isVirtual() ? " (virtual)" : ""));
            } catch (Throwable ignored) {
            }
        }

        // The D-pad and OK of a remote that has no sticks: Home Assistant's
        // remote card ('virtual-remote', sources 0x701: keyboard, D-pad and
        // gamepad, no joystick axes), phone remote apps, ADB. A TV log
        // (build 2204) had 94 of its arrow and OK presses reach the app and
        // move nothing ("focus changes: 0") while its Back, which already
        // takes the keyboard path below, worked: SDL's controller path drops
        // them. They take the keyboard path too, where SDL makes the arrows
        // arrow keys (borealis' D-pad) and ENTER makes RETURN (A).
        // DPAD_CENTER becomes ENTER: as itself SDL makes it SELECT, which
        // borealis maps to nothing. A controller with sticks is left alone.
        if (keyCode == KeyEvent.KEYCODE_DPAD_UP || keyCode == KeyEvent.KEYCODE_DPAD_DOWN
                || keyCode == KeyEvent.KEYCODE_DPAD_LEFT || keyCode == KeyEvent.KEYCODE_DPAD_RIGHT
                || keyCode == KeyEvent.KEYCODE_DPAD_CENTER || keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER) {
            InputDevice dev = event.getDevice();
            int sources = dev != null ? dev.getSources() : event.getSource();
            boolean sticks = (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
            if (!sticks) {
                int sent = (keyCode == KeyEvent.KEYCODE_DPAD_CENTER
                        || keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER) ? KeyEvent.KEYCODE_ENTER : keyCode;
                if (sent != KeyEvent.KEYCODE_ENTER) {   // an arrow
                    if (event.getAction() == KeyEvent.ACTION_DOWN) {
                        if (event.getRepeatCount() == 0) arrowDown(sent);
                        return true;   // a hold's repeats: the key is still down
                    } else if (event.getAction() == KeyEvent.ACTION_UP) {
                        arrowUp(sent);
                        return true;
                    }
                }
                if (event.getAction() == KeyEvent.ACTION_DOWN) {
                    SDLActivity.onNativeKeyDown(sent);
                    return true;
                } else if (event.getAction() == KeyEvent.ACTION_UP) {
                    SDLActivity.onNativeKeyUp(sent);
                    return true;
                }
            }
        }

        // KEYCODE_BACK and DPAD_CENTER must always go through the keyboard
        // path regardless of input source. Without this, DPAD-source remotes
        // route them through SDL's joystick handler where BACK becomes
        // BUTTON_BACK (wrong, should be BUTTON_B) and DPAD_CENTER may not
        // map to BUTTON_A at all. Forcing the keyboard path ensures:
        //   BACK → SDL_SCANCODE_AC_BACK → BUTTON_B (navigation back)
        //   DPAD_CENTER → SDL_SCANCODE_RETURN → BUTTON_A (confirm/select)
        if (keyCode == KeyEvent.KEYCODE_BACK ) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) {
                SDLActivity.onNativeKeyDown(keyCode);
                return true;
            } else if (event.getAction() == KeyEvent.ACTION_UP) {
                SDLActivity.onNativeKeyUp(keyCode);
                return true;
            }
        }

        // Media keys from any source — TV remote, USB or Bluetooth keyboard,
        // headset. Sent straight to mpv for both video and audio/music playback,
        // whether we are in PiP or fullscreen. Handling them here also settles
        // who wins: a foreground activity sees media buttons before the media
        // session does, so this is the single path rather than racing the
        // MediaSessionCompat callback that serves them when we are backgrounded.
        Integer mediaAction = mapMediaKeyToMpvAction(keyCode);
        if (mediaAction != null) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) {
                onPipActionReceived(mediaAction);
            }
            // Consume both DOWN and UP so this key never reaches Borealis.
            return true;
        }

        // For TV remote events, bypass the joystick handler for keys that need
        // keyboard-path mapping or translation to mapped keycodes.
        if (isTvRemoteEvent(event)) {
            int translatedKey = keyCode;
            switch (keyCode) {
                case KeyEvent.KEYCODE_ENTER:
                case KeyEvent.KEYCODE_MENU:
                    // Pass through as-is — SDL maps them to scancodes
                    // that borealis already handles (RETURN, MENU)
                    break;
                default:
                    // D-pad and other keys go through normal SDL dispatch
                    return super.dispatchKeyEvent(event);
            }
            if (event.getAction() == KeyEvent.ACTION_DOWN) {
                SDLActivity.onNativeKeyDown(translatedKey);
                return true;
            } else if (event.getAction() == KeyEvent.ACTION_UP) {
                SDLActivity.onNativeKeyUp(translatedKey);
                return true;
            }
        }

        return super.dispatchKeyEvent(event);
    }

    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        // Keep Android behavior simple and consistent: allow both portrait and landscape.
        // This matches users' expectation on phones/tablets/TVs and supports natural rotation.
        int req = ActivityInfo.SCREEN_ORIENTATION_FULL_USER;
        Log.v(TAG, "setOrientationBis(): forcing FULL_USER (w=" + w + ", h=" + h
                + ", resizable=" + resizable + ", hint=" + hint + ")");
        setRequestedOrientation(req);
    }

}
