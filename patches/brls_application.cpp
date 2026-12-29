/*
    Copyright 2019-2020 natinusala
    Copyright 2019 p-sam
    Copyright 2020 WerWolv
    Copyright 2021 XITRIX

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.
*/

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <yoga/YGNode.h>
#include <yoga/event/event.h>

#include <algorithm>
#include <borealis/core/application.hpp>
#include <borealis/core/font.hpp>
#include <borealis/core/i18n.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/core/time.hpp>
#include <borealis/core/util.hpp>
#include <borealis/views/bottom_bar.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/cells/cell_bool.hpp>
#include <borealis/views/cells/cell_input.hpp>
#include <borealis/views/cells/cell_radio.hpp>
#include <borealis/views/cells/cell_selector.hpp>
#include <borealis/views/cells/cell_slider.hpp>
#include <borealis/views/h_scrolling_frame.hpp>
#include <borealis/views/header.hpp>
#include <borealis/views/hint.hpp>
#include <borealis/views/image.hpp>
#include <borealis/views/progress_spinner.hpp>
#include <borealis/views/rectangle.hpp>
#include <borealis/views/recycler.hpp>
#include <borealis/views/sidebar.hpp>
#include <borealis/views/slider.hpp>
#include <borealis/views/tab_frame.hpp>
#include <borealis/views/widgets/account.hpp>
#include <borealis/views/widgets/battery.hpp>
#include <borealis/views/widgets/wireless.hpp>
#include <borealis/views/debug_layer.hpp>
#include <stdexcept>
#include <string>

#ifndef YG_ENABLE_EVENTS
#error Please enable Yoga events with the YG_ENABLE_EVENTS define
#endif

#include <chrono>
#include <set>
#include <thread>
#include <typeinfo>

#if defined(ANDROID)
// Queried once per frame to find out whether a GL draw surface is actually
// bound — see glSurfaceIsLive(). Must stay at global scope: including it inside
// namespace brls would give the EGL entry points the wrong linkage.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#endif

#if defined(ANDROID) || defined(IOS)
// Defined in the patched nanovg.c: re-uploads the whole font atlas to the GPU.
// Declared here because borealis does not patch nanovg.h.
struct NVGcontext;
extern "C" void nvgMarkFontAtlasDirty(NVGcontext* ctx);

// Resource icons (Image::setImageFromRes) are uploaded straight to the GPU and
// their handle is then kept in TextureCache, so one that was uploaded without a
// drawing surface would stay blank for the rest of the session. Marking the
// cache dirty on resume makes the next lookup miss and re-upload — the same
// mechanism borealis itself uses when the window is resized.
#include <borealis/core/cache_helper.hpp>
#endif

#define BUTTOM_REPEAT_TRIGGER 250000 // 250ms
#define BUTTON_REPEAT_DELAY   100000 // 100 ms

namespace brls
{

// VitaPlex patch: the UI thread, set by init (Application::isMainThread).
static std::thread::id g_mainThread;

bool Application::init()
{
    // The UI thread: invalidate() defers layout only here (flushLayout).
    g_mainThread = std::this_thread::get_id();

    Application::inited        = false;
    Application::quitRequested = false;

    if (Application::ORIGINAL_WINDOW_WIDTH == 0)
        Application::ORIGINAL_WINDOW_WIDTH = 1280;
    if (Application::ORIGINAL_WINDOW_HEIGHT == 0)
        Application::ORIGINAL_WINDOW_HEIGHT = 720;

    // Init platform
    Application::platform = Platform::createPlatform();
    Application::notificationManager = new NotificationManager();

    if (!Application::platform)
    {
        fatal("Did not find a valid platform");
        return false;
    }

    Logger::info("Using platform {}", platform->getName());

    // Init i18n
    loadTranslations();

    Threading::start();

    Application::inited = true;

    return true;
}

void Application::createWindow(std::string windowTitle)
{
    if (!Application::inited)
    {
        fatal("Please call brls::Application::init() before calling brls::Application::createWindow().");
        return;
    }

    if (VideoContext::sizeW == 0 || VideoContext::sizeH == 0)
    {
        // Create a window with a default size and position
        Application::getPlatform()->createWindow(windowTitle, ORIGINAL_WINDOW_WIDTH, ORIGINAL_WINDOW_HEIGHT);
    }
    else
    {
        // Creates a window based on the window position and size data from the last non-full-screen mode
        Application::getPlatform()->createWindow(windowTitle, VideoContext::sizeW, VideoContext::sizeH,
            VideoContext::posX, VideoContext::posY);
    }

    // Load most commonly used sounds
    AudioPlayer* audioPlayer = Application::getAudioPlayer();
    for (enum Sound sound : {
             SOUND_FOCUS_CHANGE,
             SOUND_FOCUS_ERROR,
             SOUND_CLICK,
         })
        audioPlayer->load(sound);

    // Init rng
    std::srand(std::time(nullptr));

    // Init static variables
    Application::currentFocus = nullptr;
    Application::title        = windowTitle;

    // Init yoga
    YGConfig* defaultConfig       = YGConfigGetDefault();
    defaultConfig->setUseWebDefaults(true);
    using namespace facebook;

    facebook::yoga::Event::subscribe([](const YGNode& node, facebook::yoga::Event::Type eventType, facebook::yoga::Event::Data eventData)
        {
        View* view = (View*)node.getContext();

        if (!view)
            return;

        if (eventType == facebook::yoga::Event::NodeLayout)
            view->onLayout(); });

    // Load fonts and setup fallbacks
    Application::platform->getFontLoader()->loadFonts();

    // Register built-in XML views
    Application::registerBuiltInXMLViews();

    Application::getWindowCreationDoneEvent()->fire();
}

#if defined(ANDROID) || defined(IOS)
namespace
{
    // Mobile only: the OS tears down our GL/EGL drawing surface whenever the app
    // is backgrounded. We keep the main loop running there on purpose
    // (SDL_ANDROID_BLOCK_ON_PAUSE=0) so background music transport + the
    // auto-advance / timeline timers keep ticking, but we must not draw without a
    // live surface — nanovg would upload the next track's glyphs and cover image
    // against a dead context, the uploads silently fail, and the font atlas +
    // image textures come back corrupted (garbled title/artist, black cover) on
    // return. These gate the render so we only draw with a valid surface.
    bool g_appForeground       = true;  // false between background/foreground
    int  g_resumeWarmupFrames  = 0;     // skip a few draws after resume to let
                                        // SDL recreate the surface first
    bool g_glWasLive           = true;  // previous iteration's surface state,
                                        // used to catch the dead->live edge

    // Is a GL draw surface actually bound right now?
    //
    // SDL_APP_WILLENTERFOREGROUND — which is what drives g_appForeground — is
    // fired from Android's onResume(), BEFORE surfaceCreated() hands SDL a new
    // EGLSurface. Resuming was therefore gated only by a fixed warm-up frame
    // count, i.e. a guess: whenever the surface took longer than that to come
    // back, the first frames drew against an unbound context and silently lost
    // every texture and glyph they uploaded. EGL answers the question exactly —
    // eglMakeCurrent(NO_SURFACE) is precisely what SDL does on surfaceDestroyed,
    // and a bound draw surface is precisely the condition under which a GL call
    // lands — so ask it instead of counting frames.
    bool glSurfaceIsLive()
    {
#if defined(ANDROID)
        return eglGetCurrentContext() != EGL_NO_CONTEXT &&
               eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE;
#else
        // iOS/tvOS have no EGL to interrogate; there the lifecycle event plus
        // the warm-up frames remain the best signal available.
        return true;
#endif
    }

#if defined(ANDROID)
    // Keep the GL viewport and the UI's size on the surface's real size.
    //
    // A foldable switching screens while the app is away (folded onto the
    // cover screen, then opened) gives the app a new surface of another shape.
    // The resize SDL reports for it can arrive while there is no surface, or
    // not at all, and the glViewport it queues may run before the new surface
    // is bound: the app came back drawing the inner screen's layout into the
    // cover screen, stretched sideways and cut off. EGL knows the surface's
    // size for certain, so check it before each frame.
    void matchSurfaceSize()
    {
        EGLDisplay dpy  = eglGetCurrentDisplay();
        EGLSurface surf = eglGetCurrentSurface(EGL_DRAW);
        if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE)
            return;
        EGLint w = 0, h = 0;
        if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &w) || !eglQuerySurface(dpy, surf, EGL_HEIGHT, &h) ||
            w <= 0 || h <= 0)
            return;

        GLint vp[4] = { 0, 0, 0, 0 };
        glGetIntegerv(GL_VIEWPORT, vp);
        if (vp[0] != 0 || vp[1] != 0 || vp[2] != w || vp[3] != h)
            glViewport(0, 0, w, h);

        // The size the UI was last asked to take; the resize itself is applied
        // after a short delay, which asking again each frame would keep pushing back.
        static EGLint askedW = 0, askedH = 0;
        if ((EGLint)Application::windowWidth == w && (EGLint)Application::windowHeight == h)
        {
            askedW = askedH = 0;
            return;
        }
        if (askedW == w && askedH == h)
            return;
        askedW = w;
        askedH = h;
        Logger::info("Surface is {}x{} but the UI is {}x{}: resizing", w, h,
            Application::windowWidth, Application::windowHeight);
        Application::onWindowResized(w, h);
    }
#endif
}
#endif

bool Application::isWindowForeground()
{
#if defined(ANDROID) || defined(IOS)
    // Report foreground only once the post-resume warm-up is done AND a draw
    // surface is really bound. Callers use the false->true edge to retry GL work
    // (cover re-upload, deferred thumbnail textures), so this must never report
    // true while an upload would still be dropped on the floor.
    return g_appForeground && g_resumeWarmupFrames == 0 && glSurfaceIsLive();
#else
    return true;
#endif
}

bool Application::canUploadTextures()
{
#if defined(ANDROID) || defined(IOS)
    // Only the two conditions that actually decide whether a GL call lands: the
    // app is not backgrounded, and a draw surface is bound. The warm-up frames
    // are excluded on purpose — they delay *drawing* after a resume, and making
    // uploads wait for them would drop images that were perfectly safe to
    // upload.
    return g_appForeground && glSurfaceIsLive();
#else
    return true;
#endif
}

bool Application::mainLoop()
{
    return Application::platform->runLoop(internalMainLoop);
}

// VitaPlex patch: this iteration's timings (frameTimingsCallback), filled
// by internalMainLoop and frame().
static Application::FrameTimings g_frameTimings;
static bool g_timeFrame = false;
static Time g_timeMark  = 0;

// The time since the last mark, which moves to now; 0 when not timing.
static Time frameLap()
{
    if (!g_timeFrame)
        return 0;
    const Time now = getCPUTimeUsec();
    const Time lap = now - g_timeMark;
    g_timeMark     = now;
    return lap;
}

bool Application::internalMainLoop()
{
    Time currentTime = getCPUTimeUsec();
    Application::frameDeltaTime = Application::frameStartTime == 0 ? 0 : currentTime - Application::frameStartTime;
    Application::frameStartTime = currentTime;
    Application::updateFPS();
    Application::setActiveEvent(false);

    g_timeFrame = (bool)frameTimingsCallback;
    if (g_timeFrame)
    {
        g_frameTimings = FrameTimings();
        g_timeMark     = Application::frameStartTime;
    }

    // Main loop callback
    if (!Application::platform->mainLoopIteration() || Application::quitRequested)
    {
        Application::getWindowShouldCloseEvent()->fire();
        Threading::clearPendingSyncTasks();
        Application::frame();
        Application::exit();
        return false;
    }
    g_frameTimings.poll = frameLap();

    // Mouse and touch
    if (Application::blockInputsTokens == 0)
    {
        Application::processInput();
    }
    else
    {
        Logger::verbose("input blocked (tokens={})", Application::blockInputsTokens);
        if (!muteSounds)
            Application::getAudioPlayer()->play(Sound::SOUND_CLICK_ERROR);
    }

    g_frameTimings.input = frameLap();

    // Animations
#ifndef SIMPLE_HIGHLIGHT
    updateHighlightAnimation();
#endif
    Ticking::updateTickings();
    g_frameTimings.anim = frameLap();

    // What the input and animations left to lay out, once, before drawing.
    flushLayout();
    g_frameTimings.layout = frameLap();

    // Render. On mobile, skip drawing while backgrounded (no GL surface) and for
    // a few warm-up frames after returning, so we never upload textures against a
    // dead/just-recreated context. The logic above/below (timers, input, sync
    // tasks) still runs every iteration, so background music keeps working.
#if defined(ANDROID) || defined(IOS)
    {
        static bool s_focusHooked = false;
        if (!s_focusHooked)
        {
            s_focusHooked = true;
            Application::getWindowFocusChangedEvent()->subscribe([](bool focused) {
                g_appForeground = focused;
                if (focused)
                    g_resumeWarmupFrames = 4;  // let SDL rebuild the surface
            });
        }

        // Only draw with a surface EGL confirms is bound. The warm-up frames are
        // kept on top of that as a small settling delay (and are the only gate
        // on iOS, which has no EGL to query).
        bool canDraw = g_appForeground && glSurfaceIsLive();

        if (canDraw && g_resumeWarmupFrames > 0)
        {
            g_resumeWarmupFrames--;
            canDraw = false;
        }

        if (canDraw)
        {
#if defined(ANDROID)
            matchSurfaceSize();
#endif
            if (!g_glWasLive)
            {
                // First frame back on a live surface. Anything nanovg tried to
                // upload while we were unbound was discarded, and fontstash had
                // already cleared its dirty rect, so those glyphs would render
                // as blank gaps forever. Re-upload the atlas once to repair it.
                if (NVGcontext* vg = Application::getNVGContext())
                    nvgMarkFontAtlasDirty(vg);

                // Same story for resource icons whose texture was created while
                // we had no surface: drop them from the cache so the next use
                // re-decodes and re-uploads instead of reusing a blank handle.
                TextureCache::instance().cache.markAllDirty();
                g_glWasLive = true;
            }
            Application::frame();
        }
        else
        {
            g_glWasLive = false;
        }
    }
#else
    Application::frame();
#endif

    frameLap();  // frame() timed its own parts

    // Run sync functions
    Threading::performSyncTasks();
    g_frameTimings.sync = frameLap();

    // Trigger RunLoop subscribers
    runLoopEvent.fire();
    g_frameTimings.runLoop = frameLap();

    // Free views deletion pool.
    // Destructors can enqueue children. Process this frame's original entries
    // without holding iterators across deletion; new entries wait until next frame.
    // (borealis 77e1cc07; timedDelete is VitaPlex's frame profiler.)
    for (size_t pending = Application::deletionPool.size(); pending > 0; --pending)
    {
        auto* view = Application::deletionPool.front();
        Application::deletionPool.pop_front();
        if (!view->isPtrLocked())
        {
            timedDelete(view);
        }
        else
        {
            Application::deletionPool.push_back(view);
            brls::Logger::verbose("Application: will delete view: {}", view->describe());
        }
    }

    if (g_timeFrame)
    {
        g_frameTimings.deletion   = frameLap();
        g_frameTimings.start      = Application::frameStartTime;
        g_frameTimings.total      = getCPUTimeUsec() - Application::frameStartTime;
        g_frameTimings.tickings   = Ticking::runningTickings.size();
        g_frameTimings.activities = Application::activitiesStack.size();
        if (frameTimingsCallback)
            frameTimingsCallback(g_frameTimings);
    }

    if (Application::limitedFrameTime > 0)
    {
        Time deltaTime = getCPUTimeUsec() - frameStartTime;
        Time interval  = Application::limitedFrameTime - deltaTime;
        if (interval > 0)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(interval));
        }
    }

    return true;
}

void Application::updateFPS()
{
    static Time start = getCPUTimeUsec();
    static size_t index = 0;

    index++;
    // update FPS every second
    if (Application::frameStartTime - start > 1000000) {
        Application::globalFPS = index;
        start = Application::frameStartTime;
        index = 0;
    }
}

const ControllerState& Application::getControllerState()
{
    return controllerState;
}

void Application::processInput()
{
    static ControllerState oldControllerState = {};

    // Input
    std::vector<RawTouchState> rawTouch;
    RawMouseState rawMouse;

    InputManager* inputManager = Application::platform->getInputManager();
    inputManager->runloopStart();
    inputManager->updateTouchStates(&rawTouch);
    inputManager->updateMouseStates(&rawMouse);
    inputManager->updateUnifiedControllerState(&controllerState);

    if (isSwapInputKeys())
    {
        bool swapKeys[ControllerButton::_BUTTON_MAX];
        for (int i = 0; i < ControllerButton::_BUTTON_MAX; i++)
            swapKeys[i] = controllerState.buttons[InputManager::mapControllerState((ControllerButton)i)];

        for (int i = 0; i < ControllerButton::_BUTTON_MAX; i++)
            controllerState.buttons[i] = swapKeys[i];
    }

    std::vector<TouchState> touchState;
    for (auto& i : rawTouch)
    {
        auto old = std::find_if(std::begin(currentTouchState), std::end(currentTouchState), [rawTouch, &i](TouchState touch)
            { return touch.fingerId == i.fingerId; });

        if (old != std::end(currentTouchState))
        {
            touchState.push_back(InputManager::computeTouchState(i, *old));
        }
        else
        {
            TouchState state;
            state.fingerId = i.fingerId;
            touchState.push_back(InputManager::computeTouchState(i, state));
        }
    }

    for (auto& i : currentTouchState)
    {
        if (i.phase == TouchPhase::NONE)
            continue;

        auto old = std::find_if(std::begin(rawTouch), std::end(rawTouch), [&i](RawTouchState touch)
            { return touch.fingerId == i.fingerId; });

        if (old == std::end(rawTouch))
        {
            touchState.push_back(InputManager::computeTouchState(RawTouchState(), i));
        }
    }

    for (auto& i : touchState)
    {
        if (i.phase == TouchPhase::NONE)
        {
            i.view = nullptr;
            break;
        }
        else if (!i.view || i.phase == TouchPhase::START)
        {
            Point position = i.position;
            Application::setInputType(InputType::TOUCH);
            Application::setDrawCoursor(false);

            // Search for first responder, which will be the root of recognition tree
            if (!Application::activitiesStack.empty())
                i.view = Application::activitiesStack[Application::activitiesStack.size() - 1]
                             ->getContentView()
                             ->hitTest(position);
        }

        if (i.view && i.phase != TouchPhase::NONE)
        {
            Sound sound = i.view->gestureRecognizerRequest(i, MouseState(), i.view);
            float pitch = 1;
            if (sound == SOUND_TOUCH)
            {
                // Play touch sound with random pitch
                pitch = (rand() % 10) / 10.0f + 1.0f;
            }
            Application::getAudioPlayer()->play(sound, pitch);
        }
    }
    currentTouchState = touchState;

    MouseState mouseState = InputManager::computeMouseState(rawMouse, currentMouseState);

    if (mouseState.offset.x != 0 || mouseState.offset.y != 0 || mouseState.scroll.x != 0 || mouseState.scroll.y != 0 || mouseState.leftButton != TouchPhase::NONE || mouseState.middleButton != TouchPhase::NONE || mouseState.rightButton != TouchPhase::NONE)
    {
        Application::setInputType(InputType::TOUCH);
        Application::setDrawCoursor(true);
    }

    if (mouseState.scroll.x == 0 && mouseState.scroll.y == 0 && mouseState.leftButton == TouchPhase::NONE && mouseState.middleButton == TouchPhase::NONE && mouseState.rightButton == TouchPhase::NONE)
        mouseState.view = nullptr;
    else if (mouseState.view == nullptr)
    {
        Point position = mouseState.position;

        // Search for first responder, which will be the root of recognition tree
        if (!Application::activitiesStack.empty())
            mouseState.view = Application::activitiesStack[Application::activitiesStack.size() - 1]
                                  ->getContentView()
                                  ->hitTest(position);
    }
    currentMouseState = mouseState;

    if (mouseState.view)
    {
        Sound sound = mouseState.view->gestureRecognizerRequest(TouchState(), mouseState, mouseState.view);
        float pitch = 1;
        if (sound == SOUND_TOUCH)
        {
            // Play touch sound with random pitch
            pitch = (rand() % 10) / 10.0f + 1.0f;
        }
        Application::getAudioPlayer()->play(sound, pitch);
    }

    // Trigger controller events
    bool repeating                  = false;
    Time cpuTime = getCPUTimeUsec();

    for (int i = 0; i < _BUTTON_MAX; i++)
    {
        // Hold-A-to-open-menu shim. When enabled (e.g. on Android TV
        // via Application::setHoldAToOpenMenu), defer BUTTON_A click
        // firing to button release and turn long-holds into a
        // synthetic BUTTON_GUIDE press. Every other button behaves
        // exactly as before, and when the shim is off this branch is
        // a single bool check so non-Android paths take the original
        // code unmodified.
        if (i == BUTTON_A && holdAToOpenMenu)
        {
            if (controllerState.buttons[BUTTON_A])
            {
                if (!oldControllerState.buttons[BUTTON_A])
                {
                    // Just pressed — start the timer, don't fire yet.
                    holdAStartedAt   = cpuTime;
                    holdAFiredAsMenu = false;
                }
                else if (!holdAFiredAsMenu && holdAStartedAt > 0)
                {
                    Time elapsedUs = cpuTime - holdAStartedAt;
                    if (elapsedUs >= static_cast<Time>(holdAToOpenMenuThresholdMs) * 1000)
                    {
                        // Held past the threshold — synthesize a GUIDE
                        // press, which the app routes to BUTTON_START
                        // (the Options/Menu action) via the rootBox
                        // handler in main_activity.cpp.
                        holdAFiredAsMenu = true;
                        Application::onControllerButtonPressed(BUTTON_GUIDE, false);
                    }
                }
            }
            else if (oldControllerState.buttons[BUTTON_A])
            {
                // Just released. If we never crossed the hold
                // threshold, this was a tap — fire the deferred click
                // now. Otherwise the GUIDE press already fired; the
                // click is intentionally swallowed.
                if (!holdAFiredAsMenu)
                    Application::onControllerButtonPressed(BUTTON_A, false);
                holdAStartedAt   = 0;
                holdAFiredAsMenu = false;
            }
            controllerState.repeatingButtonStop[BUTTON_A] = 0;
            continue;
        }

        if (controllerState.buttons[i])
        {
            repeating = controllerState.repeatingButtonStop[i] > 0 && cpuTime > controllerState.repeatingButtonStop[i];

            if (repeating)
                controllerState.repeatingButtonStop[i] = cpuTime + BUTTON_REPEAT_DELAY;

            if (!oldControllerState.buttons[i])
                controllerState.repeatingButtonStop[i] = cpuTime + BUTTOM_REPEAT_TRIGGER;

            if (!oldControllerState.buttons[i] || repeating)
                Application::onControllerButtonPressed((enum ControllerButton)i, repeating);
        } else {
            controllerState.repeatingButtonStop[i] = 0;
        }
    }

    oldControllerState = controllerState;

    // Trigger keyboard events
    const bool ctrlPressed  = inputManager->getKeyboardKeyState(BRLS_KBD_KEY_LEFT_CONTROL) || inputManager->getKeyboardKeyState(BRLS_KBD_KEY_RIGHT_CONTROL);
    const bool altPressed   = inputManager->getKeyboardKeyState(BRLS_KBD_KEY_LEFT_ALT) || inputManager->getKeyboardKeyState(BRLS_KBD_KEY_RIGHT_ALT);
    const bool shiftPressed = inputManager->getKeyboardKeyState(BRLS_KBD_KEY_LEFT_SHIFT) || inputManager->getKeyboardKeyState(BRLS_KBD_KEY_RIGHT_SHIFT);
    const bool metaPressed  = inputManager->getKeyboardKeyState(BRLS_KBD_KEY_LEFT_SUPER) || inputManager->getKeyboardKeyState(BRLS_KBD_KEY_RIGHT_SUPER);
    for (size_t i = 0; i < watchedKeys.size(); i++)
    {
        auto& watchedKey    = watchedKeys[i];
        auto& oldWatchedKey = oldWatchedKeys[i];

        const BrlsKeyboardScancode scancode = watchedKey.getScancode();
        if (scancode == BRLS_KBD_KEY_UNKNOWN)
        {
            continue;
        }

        watchedKey.pressed = inputManager->getKeyboardKeyState(scancode);
        if (static_cast<bool>(watchedKey.getModifiers() & BRLS_KBD_MODIFIER_SHIFT) != shiftPressed ||
            static_cast<bool>(watchedKey.getModifiers() & BRLS_KBD_MODIFIER_CTRL) != ctrlPressed ||
            static_cast<bool>(watchedKey.getModifiers() & BRLS_KBD_MODIFIER_ALT) != altPressed ||
            static_cast<bool>(watchedKey.getModifiers() & BRLS_KBD_MODIFIER_META) != metaPressed)
        {
            // If the key is pressed but the modifiers are not, unpressed it
            watchedKey.pressed = false;
        }

        if (watchedKey.pressed)
        {
            repeating = watchedKey.repeatingStop > 0 && cpuTime > watchedKey.repeatingStop;

            if (repeating)
                watchedKey.repeatingStop = cpuTime + BUTTON_REPEAT_DELAY;

            if (!oldWatchedKey.pressed)
                watchedKey.repeatingStop = cpuTime + BUTTOM_REPEAT_TRIGGER;

            if (!oldWatchedKey.pressed || repeating)
                onKeyboardPressed(watchedKey.key, repeating);
        }
        else
        {
            watchedKey.repeatingStop = 0;
        }

        oldWatchedKeys[i] = watchedKeys[i];
    }
}

void Application::addToWatchedKeys(const BrlsKeyCombination key)
{
    if (key.code == BRLS_KBD_KEY_UNKNOWN)
        return;
    if (watchedKeysMap.count(key) == 0 || watchedKeysMap[key] <= 0)
    {
        watchedKeysMap[key] = 0;
        watchedKeys.emplace_back(key);
        oldWatchedKeys.emplace_back(key);
    }
    watchedKeysMap[key] = watchedKeysMap[key] + 1;
}

void Application::removeWatchedKeys(const BrlsKeyCombination key)
{
    if (key.code == BRLS_KBD_KEY_UNKNOWN)
        return;
    if (watchedKeysMap.count(key) == 0 || watchedKeysMap[key] <= 0)
    {
        // Key is not watched, nothing to do
        return;
    }
    watchedKeysMap[key] = watchedKeysMap[key] - 1;
    if (watchedKeysMap[key] > 0)
    {
        // Key is still watched, nothing to do
        return;
    }

    // Key is not watched anymore, remove it from the lists
    for (auto it = watchedKeys.begin(); it != watchedKeys.end(); ++it)
    {
        if (it->key == key)
        {
            watchedKeys.erase(it);
            break;
        }
    }
    for (auto it = oldWatchedKeys.begin(); it != oldWatchedKeys.end(); ++it)
    {
        if (it->key == key)
        {
            oldWatchedKeys.erase(it);
            break;
        }
    }
}

Platform* Application::getPlatform()
{
    return Application::platform;
}

AudioPlayer* Application::getAudioPlayer()
{
    return Application::platform->getAudioPlayer();
}

void Application::quit()
{
    Application::quitRequested = true;
}

void Application::navigate(FocusDirection direction, bool repeating)
{
    // Dismiss if repeating the same
    if (repeating && Application::repetitionOldFocus == Application::currentFocus)
        return;

    Application::repetitionOldFocus = Application::currentFocus;

    // Dismiss navigation if input type was changed
    if (Application::setInputType(InputType::GAMEPAD))
        return;

    View* currentFocus = Application::currentFocus;

    // VitaPlex patch: no current focus (an activity pushed with nothing to
    // focus then): the first direction pressed focuses the top activity's
    // default focus, if it has one now.
    if (!currentFocus)
    {
        if (!Application::activitiesStack.empty())
        {
            View* first = Application::activitiesStack.back()->getDefaultFocus();
            if (first)
                Application::giveFocus(first);
        }
        return;
    }

    View* nextFocus = nullptr;

    // Handle custom navigation routes
    // By View ptr
    if (currentFocus->hasCustomNavigationRouteByPtr(direction))
    {
        nextFocus = currentFocus->getCustomNavigationRoutePtr(direction);

        if (!nextFocus)
            Logger::warning("Tried to follow a navigation route that leads to a nullptr view! (from=\"{}\", direction={})", currentFocus->describe(), std::to_string((int)direction));
    }
    // By ID
    else if (currentFocus->hasCustomNavigationRouteById(direction))
    {
        std::string id = currentFocus->getCustomNavigationRouteId(direction);
        nextFocus      = currentFocus->getNearestView(id);

        if (!nextFocus)
            Logger::warning("Tried to follow a navigation route that leads to an unknown view ID! (from=\"{}\", direction={}, targetId=\"{}\")", currentFocus->describe(), std::to_string((int)direction), id);
    }
    // Do nothing if current focus doesn't have a parent
    // (in which case there is nothing to traverse)
    else if (currentFocus->hasParent())
    {
        // Get next view to focus by traversing the views tree upwards
        nextFocus = currentFocus->getNextFocus(direction, currentFocus);
    }

    // No view to focus at the end of the traversal: wiggle and return
    if (!nextFocus)
    {
        Application::getAudioPlayer()->play(SOUND_FOCUS_ERROR);
        Application::currentFocus->shakeHighlight(direction);
        return;
    }

    // If new focus not the same as now, play sound and give it focus
    if (nextFocus->getDefaultFocus() && Application::getCurrentFocus() != nextFocus->getDefaultFocus() && nextFocus->getVisibility() == Visibility::VISIBLE)
    {
        enum Sound focusSound = nextFocus->getFocusSound();
        Application::getAudioPlayer()->play(focusSound);
        Application::giveFocus(nextFocus);
    }
    else
    {
        Application::currentFocus->shakeHighlight(direction);
    }
}

void Application::onControllerButtonPressed(enum ControllerButton button, bool repeating)
{

    // Actions
    if (Application::handleAction(ACTION_GAMEPAD, button, repeating))
        return;

    // Navigation
    // Only navigate if the button hasn't been consumed by an action
    // (allows overriding DPAD buttons using actions)
    switch (button)
    {
        case BUTTON_NAV_DOWN:
            Application::navigate(FocusDirection::DOWN, repeating);
            return;
        case BUTTON_NAV_UP:
            Application::navigate(FocusDirection::UP, repeating);
            return;
        case BUTTON_NAV_LEFT:
            Application::navigate(FocusDirection::LEFT, repeating);
            return;
        case BUTTON_NAV_RIGHT:
            Application::navigate(FocusDirection::RIGHT, repeating);
            return;
        default:
            break;
    }

    // Only play the error sound if no action applied
    Application::getAudioPlayer()->play(SOUND_CLICK_ERROR);
}

void Application::onKeyboardPressed(BrlsKeyCombination key, bool repeating)
{
    Application::handleAction(ACTION_KEYBOARD, key, repeating);
}

bool Application::setInputType(InputType type)
{
    if (type == Application::inputType)
        return false;

    Application::inputType = type;
    globalInputTypeChangeEvent.fire(type);

    if (type == InputType::GAMEPAD)
    {
        Application::setDrawCoursor(false);
        // VitaPlex patch: there may be no focus. pushActivity clears it when
        // the new activity has nothing to take it yet (the video player with
        // its controls hidden), and a button pressed after a touch then came
        // here with none: a null pointer on Android's Back, after the screen
        // had been touched, with a video open (builds 2118 to 2121).
        if (Application::currentFocus)
            Application::currentFocus->onFocusGained();
    }

    return true;
}

View* Application::getCurrentFocus()
{
    return Application::currentFocus;
}

void Application::setAutomaticDeactivation(bool value)
{
    Application::deactivatedBehavior = value;
}

bool Application::getAutomaticDeactivation()
{
    return Application::deactivatedBehavior;
}

bool Application::hasActiveEvent()
{
#if defined(__SWITCH__) || defined(__PS4__)
    // Switch and PS4 do not support waiting for events - always render
    return true;
#else
    if (!Application::deactivatedBehavior || activeEvent || Application::frameStartTime - lastActiveTime < Application::deactivatedTime)
        return true;
    return false;
#endif
}

void Application::setActiveEvent(bool value)
{
#ifndef __SWITCH__
    Application::activeEvent = value;
    if (value)
    {
        lastActiveTime = getCPUTimeUsec();
    }
#endif
}

void Application::setDeactivatedTime(int millisecond)
{
    Application::deactivatedTime = millisecond * 1000;
}

void Application::setDeactivatedFPS(int value)
{
    Application::deactivatedFPS = value;
}

int Application::getDeactivatedFPS()
{
    return Application::deactivatedFPS;
}

double Application::getDeactivatedFrameTime()
{
    return 1.0 / Application::deactivatedFPS;
}

bool Application::handleAction(const ActionType type, const int button, const bool repeating)
{
    // Dismiss if input type was changed
    if (type == ACTION_GAMEPAD && button == BUTTON_A && setInputType(InputType::GAMEPAD))
        return false;

    if (Application::activitiesStack.empty())
        return false;

    View* hintParent = Application::currentFocus;
    std::set<int> consumedButtons;

    if (!hintParent)
        hintParent = Application::activitiesStack[Application::activitiesStack.size() - 1]->getContentView();

    while (hintParent)
    {
        // A listener may change the very list it was called from (register
        // its button again, hide or show what it sits on) or take the view
        // away under it (pop its activity): walked through a reference to
        // that list, the next step read an action that was no longer there
        // (a null pointer, VitaPlex Android build 2118, Back with a video
        // playing). So a copy of the list, which keeps its actions alive,
        // and the parent read before any listener runs.
        const std::vector<std::shared_ptr<Action>> actions = hintParent->getActions();
        View* const nextParent = hintParent->getParent();

        for (const auto& action : actions)
        {
            if (!action)
                continue;

            if (action->getType() != type)
                continue;

            if (action->getButton() != button)
                continue;

            if (consumedButtons.find(action->getButton()) != consumedButtons.end())
                continue;

            if (action->isAvailable() && (!repeating || action->isAllowRepeating()))
            {
                if (action->getActionListener()(hintParent))
                {
                    setInputType(InputType::GAMEPAD);
                    if (type == ACTION_GAMEPAD && button == BUTTON_A)
                        hintParent->playClickAnimation();

                    getAudioPlayer()->play(action->getSound());

                    consumedButtons.insert(action->getButton());
                }
            }
        }

        // The button taken: nothing further up can take it again, and the
        // views up there may have gone with what the listener did.
        if (!consumedButtons.empty())
            return true;

        hintParent = nextParent;
    }

    return !consumedButtons.empty();
}

void Application::frame()
{
    VideoContext* videoContext = Application::platform->getVideoContext();

    // Frame context
    FrameContext frameContext = FrameContext();

    frameContext.pixelRatio = (float)Application::windowWidth / (float)Application::windowHeight;
    frameContext.vg         = Application::getNVGContext();
    frameContext.fontStash  = &Application::fontStash;
    frameContext.theme      = Application::getTheme();

    frameLap();
    g_frameTimings.drawn = true;

    // Begin frame and clear
    videoContext->beginFrame();
    videoContext->clear(Application::getTheme().getColor("brls/clear"));
    g_frameTimings.begin = frameLap();
    float scaleFactor = videoContext->getScaleFactor();

    nvgBeginFrame(frameContext.vg, Application::windowWidth, Application::windowHeight, scaleFactor);
    // VitaPlex patch: the UI starts at the safe area's corner.
    nvgTranslate(frameContext.vg, Application::safeInsetLeft, Application::safeInsetTop);
    nvgScale(frameContext.vg, Application::windowScale, Application::windowScale);

    std::vector<View*> viewsToDraw;

    // Draw all activities in the stack
    // until we find one that's not translucent
    for (size_t i = 0; i < Application::activitiesStack.size(); i++)
    {
        Activity* activity = Application::activitiesStack[Application::activitiesStack.size() - 1 - i];

        View* view = activity->getContentView();
        if (view)
            viewsToDraw.push_back(view);

        if (!activity->isTranslucent())
            break;
    }

    for (size_t i = 0; i < viewsToDraw.size(); i++)
    {
        View* view = viewsToDraw[viewsToDraw.size() - 1 - i];
        view->frame(&frameContext);
    }

    if (currentFocus && Application::getInputType() != InputType::TOUCH)
    {
        currentFocus->frameHighlight(&frameContext);
    }

    // Notifications
    Application::notificationManager->frame(&frameContext);

    if (isDrawCursor())
    {
        getPlatform()->getInputManager()->drawCursor(frameContext.vg);
    }

    if (debuggingViewEnabled)
    {
        if (!debugLayer)
            debugLayer = new DebugLayer();

        debugLayer->frame(&frameContext);
    }

    g_frameTimings.views = frameLap();

    // End frame
    nvgResetTransform(Application::getNVGContext()); // scale
    nvgEndFrame(Application::getNVGContext());
    g_frameTimings.nvgEnd = frameLap();

    Application::platform->getVideoContext()->endFrame();
    g_frameTimings.end = frameLap();
}

void Application::exit()
{

    exitEvent.fire();
    Logger::info("Exiting...");

    Application::clear();

    // Free views deletion pool, including children enqueued by destructors.
    while (!Application::deletionPool.empty())
    {
        auto* view = Application::deletionPool.front();
        Application::deletionPool.pop_front();
        delete view;
    }

    Application::deletionPool.clear();

    Threading::stop();

    exitDoneEvent.fire();

    delete Application::notificationManager;
    delete Application::platform;
}

void Application::setGlobalQuit(bool enabled)
{
    Application::globalQuitEnabled = enabled;
    for (auto it = Application::activitiesStack.begin(); it != Application::activitiesStack.end(); ++it)
    {
        if (enabled)
            Application::gloablQuitIdentifier = (*it)->registerExitAction();
        else
            (*it)->unregisterAction(Application::gloablQuitIdentifier);
    }
}

void Application::setFPSStatus(bool enabled)
{
    Application::globalFPSToggleEnabled = enabled;
    if (!enabled)
        Application::globalFPS = 60;
}

bool Application::getFPSStatus()
{
    return Application::globalFPSToggleEnabled;
}

size_t Application::getFPS()
{
    return Application::globalFPS;
}

float Application::getFrameTime()
{
    return Application::frameDeltaTime / 1000000.0f;
}

void Application::setLimitedFPS(size_t fps)
{
    Application::limitedFrameTime = fps == 0 ? 0 : 1000000.0f / fps;
}

void Application::setSwapInterval(int interval)
{
    Application::platform->getVideoContext()->setSwapInterval(interval);
}

void Application::notify(const std::string& text)
{
    Application::notificationManager->notify(text);
}

static std::vector<View*> g_deferredLayout;
static bool g_layingOut = false;
void Application::noteSlowSyncTask(const char* typeName, Time us)
{
    if (slowSyncTasks.size() < 64)
        slowSyncTasks.emplace_back(typeName ? typeName : "?", us);
}

// The time the views being deleted inside the current delete took, for the
// one deleting them to take out of its own.
static Time g_deleteChildUs = 0;

void Application::timedDelete(View* view)
{
    const char* type = typeid(*view).name();
    const Time start = getCPUTimeUsec();
    const Time outer = g_deleteChildUs;
    g_deleteChildUs  = 0;
    delete view;
    const Time all = getCPUTimeUsec() - start;
    auto& entry    = deleteSamples[type];
    entry.first += all - g_deleteChildUs;
    entry.second += 1;
    g_deleteChildUs = outer + all;
}

bool Application::isMainThread()
{
    return std::this_thread::get_id() == g_mainThread;
}

void Application::deferLayout(View* view)
{
    if (std::find(g_deferredLayout.begin(), g_deferredLayout.end(), view) == g_deferredLayout.end())
        g_deferredLayout.push_back(view);
    layoutPending = true;
}

// A cell under a popup was on the focus stack, to get the focus back when
// the popup closed; its grid was rebuilt meanwhile, the cell deleted, and
// closing the popup gave the focus to freed memory. The next button press
// walked the freed view's actions (a Vita crash dump: data abort in
// handleAction copying a MediaItemCell's action list, its memory reused).
void Application::forgetFocus(View* view)
{
    for (View*& v : focusStack)
        if (v == view) v = nullptr;
}

void Application::forgetLayout(View* view)
{
    g_deferredLayout.erase(std::remove(g_deferredLayout.begin(), g_deferredLayout.end(), view), g_deferredLayout.end());
    layoutPending = !g_deferredLayout.empty();
}

void Application::flushLayout(View* reader)
{
    if (!layoutPending || g_layingOut || !isMainThread())
        return;
    layoutReaders[reader ? typeid(*reader).name() : "(scheduled: before drawing or after a focus change)"]++;
    g_layingOut = true;
    // A layout's onLayout handlers may invalidate again: a few rounds.
    for (int round = 0; round < 8 && !g_deferredLayout.empty(); round++)
    {
        std::vector<View*> views;
        views.swap(g_deferredLayout);
        layoutPending = false;
        // Each view's root now: a view noted as a root may have been added
        // to a parent since.
        std::vector<View*> roots;
        for (View* view : views)
        {
            View* root = view;
            while (root->hasParent() && !root->isDetached())
                root = root->getParent();
            if (std::find(roots.begin(), roots.end(), root) == roots.end())
                roots.push_back(root);
        }
        for (View* root : roots)
            YGNodeCalculateLayout(root->getYGNode(), YGUndefined, YGUndefined, YGDirectionLTR);
    }
    layoutPending = !g_deferredLayout.empty();
    g_layingOut   = false;
}

void Application::giveFocus(View* view)
{
    View* oldFocus = Application::currentFocus;
    View* newFocus = view ? view->getDefaultFocus() : nullptr;

    if (oldFocus != newFocus && newFocus != nullptr)
    {
        // VitaPlex patch: each part timed for the frame profiler.
        Time mark = g_timeFrame ? getCPUTimeUsec() : 0;
        auto lap  = [&mark](Time& into) {
            if (!g_timeFrame)
                return;
            const Time now = getCPUTimeUsec();
            into += now - mark;
            mark = now;
        };
        if (g_timeFrame)
            g_frameTimings.focusChanges++;

        if (oldFocus)
            oldFocus->onFocusLost();
        lap(g_frameTimings.focusLost);

        Application::currentFocus = newFocus;
        Application::globalFocusChangeEvent.fire(newFocus);
        lap(g_frameTimings.focusEvent);

        if (newFocus)
        {
            newFocus->onFocusGained();
            Logger::debug("Giving focus to {}", newFocus->describe());
        }
        // Laid out once for the whole change, however many labels and
        // visibilities the old and new focus changed (flushLayout).
        flushLayout();
        lap(g_frameTimings.focusGained);

        Application::globalHintsUpdateEvent.fire();
        lap(g_frameTimings.focusHints);
    }
}

bool Application::popActivity(TransitionAnimation animation, std::function<void(void)> cb, bool free)
{
    if (Application::activitiesStack.size() <= 1) // never pop the first activity
        return false;

    Application::blockInputs();

    Activity* last = Application::activitiesStack[Application::activitiesStack.size() - 1];
    last->willDisappear(true);

    last->setInFadeAnimation(true);

    bool fade = animation == TransitionAnimation::FADE;

    Activity* toShow = nullptr;
    // Animate the old activity immediately
    if (Application::activitiesStack.size() > 1)
    {
        toShow = Application::activitiesStack[Application::activitiesStack.size() - 2];
        toShow->hide([]() {}, false, 0);
        toShow->onResume();
        toShow->show([]() {}, false, 0);
    }

    // Focus
    if (!Application::focusStack.empty())
    {
        View* newFocus = Application::focusStack[Application::focusStack.size() - 1];

        // VitaPlex patch: the saved view was deleted meanwhile
        // (forgetFocus): the activity shown again picks its own focus.
        if (!newFocus)
        {
            if (toShow)
                Application::giveFocus(toShow->getContentView());
        }
        else if (!toShow || newFocus->getParentActivity() == toShow)
        {
            Logger::debug("Giving focus to {}, and removing it from the focus stack", newFocus->describe());
            Application::giveFocus(newFocus);
        }
        else if (toShow)
        {
            Application::giveFocus(toShow->getContentView());
        }

        Application::focusStack.pop_back();
    }

    // Hide animation (and show previous activity, if any)
    last->hide([last, cb, free]()
        {
        // last is not always the top of the stack, for example, during the animation, another activity is pushed
        for (auto i = activitiesStack.begin(); i != activitiesStack.end(); ++i) {
            if ( *i == last ) {
                Application::activitiesStack.erase(i);
                break;
            }
        }
        cb();
        brls::Logger::debug("Start delete top activity");
        if(free) delete last;
        brls::Logger::debug("Top activity deleted");

        Application::unblockInputs(); },
        fade, last->getShowAnimationDuration(animation));

    return true;
}

std::vector<Activity*> Application::getActivitiesStack()
{
    return activitiesStack;
}

// VitaPlex patch: a view tree, as far as focus goes: each view's type, id,
// visibility and focusability, four levels down, at most 60 lines.
static void logFocusTree(View* view, int depth)
{
    static int lines = 0;
    if (depth == 0)
        lines = 0;
    if (!view || depth > 4 || lines >= 60)
        return;
    lines++;
    const char* vis = view->getVisibility() == Visibility::VISIBLE ? "visible" : view->getVisibility() == Visibility::GONE ? "gone" : "invisible";
    Logger::info("pushActivity:   {}{} {}{}", std::string(depth * 2, ' '), view->describe(), vis, view->isFocusable() ? " focusable" : "");
    if (Box* box = dynamic_cast<Box*>(view))
        for (View* child : box->getChildren())
            logFocusTree(child, depth + 1);
}

void Application::pushActivity(Activity* activity, TransitionAnimation animation)
{
    Application::blockInputs();

    // Focus
    if (!Application::activitiesStack.empty() && Application::currentFocus != nullptr)
    {
        Logger::debug("Pushing {} to the focus stack", Application::currentFocus->describe());
        Application::focusStack.push_back(Application::currentFocus);
    }

    // Create the activity content view
    activity->setContentView(activity->createContentView());
    activity->onContentAvailable();
    activity->resizeToFitWindow();

    if (!Application::activitiesStack.empty())
    {
        Activity* last = Application::activitiesStack[Application::activitiesStack.size() - 1];
        last->onPause();
    }

    bool fadeIn = animation == TransitionAnimation::FADE || animation == TransitionAnimation::SLIDE_LEFT || animation == TransitionAnimation::SLIDE_RIGHT; // wait for the old activity animation to be done before showing the new one?

    if (Application::globalQuitEnabled)
        Application::gloablQuitIdentifier = activity->registerExitAction();

    // Layout and prepare activity
    activity->willAppear(true);
    View* newFocus = activity->getDefaultFocus();
    if (newFocus)
    {
        Application::giveFocus(newFocus);
    }
    else
    {
        // VitaPlex patch: nothing in the new activity can take focus yet (its
        // focusable views hidden until something shows them). The focus was
        // left on the activity below, which then took every button press
        // while the new one showed: the video player's controls never came
        // up (build 2089). With no focus, presses go to the top activity's
        // content view and its actions (handleAction), and the first
        // direction pressed focuses its default focus (navigate). The views
        // that might have taken focus are logged.
        Logger::info("pushActivity: no view to focus in the new activity; focus cleared");
        logFocusTree(activity->getContentView(), 0);
        if (Application::currentFocus)
            Application::currentFocus->onFocusLost();
        Application::currentFocus = nullptr;
        Application::globalHintsUpdateEvent.fire();
    }

    if (!fadeIn) // No animations
    {
        brls::Logger::debug("push activity to the stack");
        Application::activitiesStack.push_back(activity);
        Application::unblockInputs();
    }
    else
    {
        activity->hide([]() {}, false, 0);

        brls::Logger::debug("push activity to the stack");
        Application::activitiesStack.push_back(activity);
        float duration = activity->getShowAnimationDuration(animation);
        activity->show([]()
            { Application::unblockInputs(); },
            duration > 0, duration);
    }
}

void Application::clear()
{
    for (Activity* activity : Application::activitiesStack)
    {
        activity->willDisappear(true);
        delete activity;
    }

    Application::focusStack.clear();
    Application::activitiesStack.clear();
}

Theme Application::getTheme()
{
    if (Application::getThemeVariant() == ThemeVariant::LIGHT)
        return Theme::getLightTheme();
    else
        return Theme::getDarkTheme();
}

ThemeVariant Application::getThemeVariant()
{
    return Application::platform->getThemeVariant();
}

ImeManager* Application::getImeManager()
{
    return Application::platform->getImeManager();
}

std::string Application::getLocale()
{
    return Application::getPlatform()->getLocale();
}

void Application::addToFreeQueue(View* view)
{
    if (std::find(deletionPool.cbegin(), deletionPool.cend(), view) != deletionPool.cend())
        return;

    brls::Logger::verbose("Application::addToFreeQueue {}", view->describe());

    Application::deletionPool.push_back(view);
}

void Application::onViewDestroyed(View* view)
{
    // The view is in its destructor: forget every reference we may hold
    // without firing any event on it. giveFocus(nullptr) is a no-op by design.
    if (Application::currentFocus == view)
    {
        Application::currentFocus = nullptr;

        // A null focus kills button navigation; schedule a fallback refocus
        // on the next iteration if the focus is still orphaned.
        sync([]() {
            if (!Application::currentFocus && !Application::activitiesStack.empty())
                Application::giveFocus(Application::activitiesStack[Application::activitiesStack.size() - 1]->getDefaultFocus());
        });
    }

    if (Application::repetitionOldFocus == view)
        Application::repetitionOldFocus = nullptr;

    // The focus stack also holds raw pointers popped/freed by popActivity.
    // VitaPlex patch: nulled where they stand (forgetFocus) rather than
    // erased, as this copy's focus stack has always been read with gaps.
    Application::forgetFocus(view);

    Application::tryDeinitFirstResponder(view);
}

void Application::tryDeinitFirstResponder(View* view)
{
    if (!view)
        return;

    // Interrupt current gestures if presented
    for (size_t i = 0; i < currentTouchState.size(); i++)
    {
        if (currentTouchState[i].view == view)
        {
            currentTouchState[i].view->interruptGestures(false);
            currentTouchState[i].view = nullptr;
        }
    }

    if (currentMouseState.view == view)
    {
        currentMouseState.view->interruptGestures(false);
        currentMouseState.view = nullptr;
    }
}

bool Application::loadFontFromFile(std::string fontName, std::string filePath)
{
    int handle = nvgCreateFont(Application::getNVGContext(), fontName.c_str(), filePath.c_str());

    if (handle == FONT_INVALID)
    {
        Logger::warning("Could not load the font \"{}\"", fontName);
        return false;
    }

    Application::fontStash[fontName] = handle;
    return true;
}

bool Application::loadFontFromMemory(std::string fontName, void* address, size_t size, bool freeData)
{
    int handle = nvgCreateFontMem(Application::getNVGContext(), fontName.c_str(), (unsigned char*)address, size, freeData);

    if (handle == FONT_INVALID)
    {
        Logger::warning("Could not load the font \"{}\"", fontName);
        return false;
    }

    Application::fontStash[fontName] = handle;
    return true;
}

void Application::crash(std::string text)
{
    // To be implemented
}

void Application::blockInputs(bool muteSounds)
{
    Application::muteSounds |= muteSounds;
    Application::blockInputsTokens += 1;
    getGlobalHintsUpdateEvent()->fire();
    Logger::debug("Adding an inputs block token (tokens={})", Application::blockInputsTokens);
}

void Application::unblockInputs()
{
    Application::blockInputsTokens -= 1;

    if (Application::blockInputsTokens <= 0)
        muteSounds = false;

    getGlobalHintsUpdateEvent()->fire();
    Logger::debug("Removing an inputs block token (tokens={})", Application::blockInputsTokens);
}

bool Application::isInputBlocks()
{
    return Application::blockInputsTokens > 0;
}

void Application::setSwapInputKeys(bool swap)
{
    swapInputKeys = swap;
    getGlobalHintsUpdateEvent()->fire();
}

NVGcontext* Application::getNVGContext()
{
    return Application::platform->getVideoContext()->getNVGContext();
}

void Application::setCommonFooter(std::string footer)
{
    Application::commonFooter = footer;
}

std::string* Application::getCommonFooter()
{
    return &Application::commonFooter;
}

void Application::setWindowSize(int width, int height)
{
    Application::windowWidth  = width;
    Application::windowHeight = height;

    // VitaPlex patch: lay the UI out inside the safe area (see
    // safeAreaInsetsProvider). An implausible answer counts as none.
    float insetL = 0, insetT = 0, insetR = 0, insetB = 0;
    if (Application::safeAreaInsetsProvider)
        Application::safeAreaInsetsProvider(width, height, &insetL, &insetT, &insetR, &insetB);
    if (insetL < 0 || insetT < 0 || insetR < 0 || insetB < 0 || insetL + insetR >= width / 2.0f ||
        insetT + insetB >= height / 2.0f)
        insetL = insetT = insetR = insetB = 0;
    Application::safeInsetLeft   = insetL;
    Application::safeInsetTop    = insetT;
    Application::safeInsetRight  = insetR;
    Application::safeInsetBottom = insetB;
    const float usableWidth  = (float)width - insetL - insetR;
    const float usableHeight = (float)height - insetT - insetB;

    // Rescale UI
    Application::windowScale   = usableWidth / (float)ORIGINAL_WINDOW_WIDTH;
    Application::contentWidth  = (float)ORIGINAL_WINDOW_WIDTH;
    Application::contentHeight = std::ceil(usableHeight / Application::windowScale);

    for (Activity* activity : Application::activitiesStack)
        activity->onWindowSizeChanged();

    brls::Application::setActiveEvent(true);
}

void Application::onWindowResized(int width, int height)
{
    // Trigger event when Window size is stable
    static size_t iter = 0;
    brls::cancelDelay(iter);
    iter = brls::delay(100, [width, height]()
        {
            Application::setWindowSize(width, height);
            Application::getWindowSizeChangedEvent()->fire();

            Logger::info("Window size changed to {}x{}, content size: {}x{} windowScale: {}",
                width, height, contentWidth, contentHeight, Application::windowScale);
            brls::Logger::info("scale factor: {}",
                Application::getPlatform()->getVideoContext()->getScaleFactor());
        });
}

void Application::setWindowPosition(int x, int y)
{
    Application::windowXPos = x;
    Application::windowYPos = y;
}

void Application::onWindowReposition(int x, int y)
{
    static size_t iter = 0;
    brls::cancelDelay(iter);
    iter = brls::delay(500, [x, y]()
        {
            Logger::info("Window position changed to {}x{}", x, y);
            Application::setWindowPosition(x, y); });
}

std::string Application::getTitle()
{
    return Application::title;
}

GenericEvent* Application::getGlobalFocusChangeEvent()
{
    return &Application::globalFocusChangeEvent;
}

VoidEvent* Application::getGlobalHintsUpdateEvent()
{
    return &Application::globalHintsUpdateEvent;
}

Event<InputType>* Application::getGlobalInputTypeChangeEvent()
{
    return &Application::globalInputTypeChangeEvent;
}

VoidEvent* Application::getRunLoopEvent()
{
    return &Application::runLoopEvent;
}

VoidEvent* Application::getExitEvent()
{
    return &Application::exitEvent;
}

VoidEvent* Application::getExitDoneEvent()
{
    return &Application::exitDoneEvent;
}

VoidEvent* Application::getWindowSizeChangedEvent()
{
    return &Application::windowSizeChangedEvent;
}

VoidEvent* Application::getWindowCreationDoneEvent()
{
    return &Application::windowCreationDoneEvent;
}

VoidEvent* Application::getWindowShouldCloseEvent()
{
    return &Application::windowShouldCloseEvent;
}

Event<bool>* Application::getWindowFocusChangedEvent()
{
    return &Application::windowFocusChangedEvent;
}

int Application::getFont(std::string fontName)
{
    if (Application::fontStash.count(fontName) == 0)
        return FONT_INVALID;

    return Application::fontStash[fontName];
}

int Application::getDefaultFont()
{
    // borealis 0c0988d4: on Switch the Standard shared font is now primary
    // and carries the fallbacks (CJK, icons), as on the other platforms.
    // borealis 82327fea: looked up once (it is asked for on every label).
    // Kept only once valid, so a call before the fonts are loaded is not
    // remembered as no font.
    static int regular = FONT_INVALID;
    if (regular == FONT_INVALID) regular = Application::getFont(FONT_REGULAR);
    return regular;
}

bool Application::XMLViewsRegisterContains(std::string name)
{
    return Application::xmlViewsRegister.count(name) > 0;
}

XMLViewCreator Application::getXMLViewCreator(std::string name)
{
    return Application::xmlViewsRegister[name];
}

void Application::registerBuiltInXMLViews()
{
    Application::registerXMLView("brls:Box", Box::create);
    Application::registerXMLView("brls:Rectangle", Rectangle::create);
    Application::registerXMLView("brls:AppletFrame", AppletFrame::create);
    Application::registerXMLView("brls:Label", Label::create);
    Application::registerXMLView("brls:TabFrame", TabFrame::create);
    Application::registerXMLView("brls:Sidebar", Sidebar::create);
    Application::registerXMLView("brls:Header", Header::create);
    Application::registerXMLView("brls:ScrollingFrame", ScrollingFrame::create);
    Application::registerXMLView("brls:HScrollingFrame", HScrollingFrame::create);
    Application::registerXMLView("brls:RecyclerFrame", RecyclerFrame::create);
    Application::registerXMLView("brls:Image", Image::create);
    Application::registerXMLView("brls:Padding", Padding::create);
    Application::registerXMLView("brls:Button", Button::create);
    Application::registerXMLView("brls:CheckBox", CheckBox::create);
    Application::registerXMLView("brls:Hints", Hints::create);
    Application::registerXMLView("brls:Slider", Slider::create);
    Application::registerXMLView("brls:BottomBar", BottomBar::create);
    Application::registerXMLView("brls:ProgressSpinner", ProgressSpinner::create);

    // Cells
    Application::registerXMLView("brls:DetailCell", DetailCell::create);
    Application::registerXMLView("brls:RadioCell", RadioCell::create);
    Application::registerXMLView("brls:BooleanCell", BooleanCell::create);
    Application::registerXMLView("brls:SelectorCell", SelectorCell::create);
    Application::registerXMLView("brls:InputCell", InputCell::create);
    Application::registerXMLView("brls:InputNumericCell", InputNumericCell::create);
    Application::registerXMLView("brls:SliderCell", SliderCell::create);

    // Widgets
    Application::registerXMLView("brls:Account", AccountWidget::create);
    Application::registerXMLView("brls:Battery", BatteryWidget::create);
    Application::registerXMLView("brls:Wireless", WirelessWidget::create);
}

void Application::registerXMLView(std::string name, XMLViewCreator creator)
{
    Application::xmlViewsRegister[name] = creator;
}

} // namespace brls
