#include <unistd.h>
#include <limits.h>
#include <SDL_image.h>
#include "platform.h"
#include "tiles.h"

#include "android-touch.h"

#define PAUSE_BETWEEN_EVENT_POLLING     1L
#define TERRAIN_COLOR_DANCE_INTERVAL_MS 36ULL
#define AUTOMATION_SCHEDULE_RESET_LAG_MS 100ULL
#define MAX_REMAPS  128

boolean androidAppInBackground = false;

struct keypair {
    char from;
    char to;
};

static struct keypair remapping[MAX_REMAPS];
static size_t nremaps = 0;
static enum graphicsModes showGraphics = TEXT_GRAPHICS;

static rogueEvent lastEvent;
static boolean shutdownRequested = false;
static boolean foregroundRedrawPending = false;


static void setShutdownEvent(rogueEvent *event) {
    event->eventType = KEYSTROKE;
    event->param1 = ESCAPE_KEY;
    event->param2 = 0;
    event->controlKey = false;
    event->shiftKey = false;
}


static void requestShutdown(void) {
    if (shutdownRequested) return;

    shutdownRequested = true;
    SDL_Log("Brogue lifecycle: SDL_QUIT received; saving and returning from SDL_main");
    int statusCode = quitImmediately();

    // Let the current menu or gameplay input unwind through its normal exit
    // conditions. SDL_main must return to SDLActivity instead of terminating
    // Android's process from the SDL worker thread.
    rogue.gameHasEnded = true;
    rogue.nextGame = NG_QUIT;
    rogue.gameExitStatusCode = statusCode;
}


static void sdlfatal(char *file, int line) {
    fprintf(stderr, "Fatal SDL error (%s:%d): %s\n", file, line, SDL_GetError());
    exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
}


static void imgfatal(char *file, int line) {
    fprintf(stderr, "Fatal SDL_image error (%s:%d): %s\n", file, line, IMG_GetError());
    exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
}


/*
If the key is to be processed, returns true and updates event. False
otherwise. This function only listens for keypresses which do not produce
corresponding TextInputEvents.
*/
static boolean eventFromKey(rogueEvent *event, SDL_Keycode key) {
    event->param1 = -1;

    switch (key) {
        case SDLK_ESCAPE:
            event->param1 = ESCAPE_KEY;
            return true;
        case SDLK_UP:
            event->param1 = UP_ARROW;
            return true;
        case SDLK_DOWN:
            event->param1 = DOWN_ARROW;
            return true;
        case SDLK_RIGHT:
            event->param1 = RIGHT_ARROW;
            return true;
        case SDLK_LEFT:
            event->param1 = LEFT_ARROW;
            return true;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            event->param1 = RETURN_KEY;
            return true;
        case SDLK_BACKSPACE:
            event->param1 = DELETE_KEY;
            return true;
        case SDLK_TAB:
            event->param1 = TAB_KEY;
            return true;
        case SDLK_HOME:
            event->param1 = CURSOR_TOGGLE_KEY;
            return true;
        case SDLK_F2:
        case SDLK_PRINTSCREEN:
            event->param1 = SCREENSHOT_KEY;
            return true;
    }

    /*
    Only process keypad events when we're holding a modifier, as there is no
    TextInputEvent then.
    */
    if (event->shiftKey || event->controlKey) {
        switch (key) {
            case SDLK_KP_0:
                event->param1 = NUMPAD_0;
                return true;
            case SDLK_KP_1:
                event->param1 = NUMPAD_1;
                return true;
            case SDLK_KP_2:
                event->param1 = NUMPAD_2;
                return true;
            case SDLK_KP_3:
                event->param1 = NUMPAD_3;
                return true;
            case SDLK_KP_4:
                event->param1 = NUMPAD_4;
                return true;
            case SDLK_KP_5:
                event->param1 = NUMPAD_5;
                return true;
            case SDLK_KP_6:
                event->param1 = NUMPAD_6;
                return true;
            case SDLK_KP_7:
                event->param1 = NUMPAD_7;
                return true;
            case SDLK_KP_8:
                event->param1 = NUMPAD_8;
                return true;
            case SDLK_KP_9:
                event->param1 = NUMPAD_9;
                return true;
        }
    }

    // Ctrl+letter doesn't give a TextInputEvent
    if (event->controlKey && key >= SDLK_a && key <= SDLK_z) {
        event->param1 = 'a' + (key - SDLK_a);
        if (event->shiftKey) event->param1 -= 'a' - 'A';
        return true;
    }

    return false;
}


static boolean _modifierHeld(int mod) {
    SDL_Keymod km = SDL_GetModState();
    return mod == 0 && (km & (KMOD_LSHIFT | KMOD_RSHIFT))
        || mod == 1 && (km & (KMOD_LCTRL | KMOD_RCTRL));
}


static char applyRemaps(char c) {
    for (size_t i=0; i < nremaps; i++) {
        if (remapping[i].from == c) return remapping[i].to;
    }
    return c;
}


/*
If an event is available, returns true and updates returnEvent. Otherwise
it returns false and an error event. This function also processes
platform-specific inputs/behaviours.
*/
static boolean pollBrogueEvent(rogueEvent *returnEvent, boolean textInput) {
    static int mx = 0, my = 0;

    returnEvent->eventType = EVENT_ERROR;
    returnEvent->shiftKey = _modifierHeld(0);
    returnEvent->controlKey = _modifierHeld(1);

    if (shutdownRequested) {
        setShutdownEvent(returnEvent);
        return true;
    }

    SDL_Event event;
    boolean ret = false;

    // Deliver any queued touch events (e.g. pending MOUSE_UP) without waiting for SDL
    if (androidTouchEvent(NULL, returnEvent))
        return true;

    // ~ for (int i=0; i < 100 && SDL_PollEvent(&event); i++) {
    while (SDL_PollEvent(&event)) {
        if (androidTouchEvent(&event, returnEvent))
            return true;
        if (event.type == SDL_QUIT) {
            requestShutdown();
            setShutdownEvent(returnEvent);
            return true;
        } else if (event.type == SDL_APP_WILLENTERBACKGROUND) {
            androidAppInBackground = true;
            foregroundRedrawPending = false;
            // Pair restoration UI with SDL's actual lifecycle transition. A
            // Java-only cold start behind the lock screen may pause without a
            // corresponding native foreground event.
            androidSetRestoringVisible(true);
            androidResetTouchState();
            SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYUP);
            SDL_FlushEvents(SDL_FINGERDOWN, SDL_FINGERMOTION);
            SDL_Log("Brogue lifecycle: native event loop entered background");
            // Android is about to pause us — snapshot the save so the user
            // can resume even if the OS kills the process while backgrounded.
            // Only snapshot when an active game is in progress; on the title
            // screen there's nothing meaningful to write.
            if (rogue.gameInProgress && !rogue.gameHasEnded) {
                androidWriteSaveFile();
            }
            continue;
        } else if (event.type == SDL_USEREVENT
                && event.user.code == ANDROID_SETTINGS_CHANGED_EVENT_CODE) {
            // Java stores absolute values. Apply them on this thread without
            // returning an input event that an inspection modal would consume
            // merely to dismiss itself.
            androidApplySettings();
            if (rogue.gameInProgress && !rogue.gameHasEnded) {
                displayLevel();
                refreshSideBar(-1, -1, false);
            }
            continue;
        } else if (event.type == SDL_RENDER_DEVICE_RESET) {
            // Defer graphics work until queued Android context and surface
            // events have drained and the replacement surface is drawable.
            requestRendererRecovery();
            continue;
        } else if (event.type == SDL_APP_DIDENTERFOREGROUND) {
            androidAppInBackground = false;
            // SDL restores the existing EGL context itself. If that fails it
            // sends SDL_RENDER_DEVICE_RESET, which requests the full rebuild.
            // A healthy context only needs a fresh frame.
            foregroundRedrawPending = true;
            continue;
        } else if (event.type == SDL_RENDER_TARGETS_RESET
                || (event.type == SDL_WINDOWEVENT
                    && (event.window.event == SDL_WINDOWEVENT_EXPOSED
                        || event.window.event == SDL_WINDOWEVENT_RESTORED))) {
            if (event.type == SDL_RENDER_TARGETS_RESET) {
                requestRendererRecovery();
            } else if (!androidAppInBackground) {
                foregroundRedrawPending = true;
            }
            continue;
        } else if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_RESIZED) {
            resizeWindow(event.window.data1, event.window.data2);
        } else if (event.type == SDL_KEYDOWN) {
            SDL_Keycode key = event.key.keysym.sym;

            if (key == SDLK_PAGEUP) {
                resizeWindow(max(windowWidth * 11/10, windowWidth + 1), max(windowHeight * 11/10, windowHeight + 1));
                continue;
            } else if (key == SDLK_PAGEDOWN) {
                fullScreen = false;
                resizeWindow(max(windowWidth * 10/11, 1), max(windowHeight * 10/11, 1));
                continue;
            } else if (key == SDLK_F11 || key == SDLK_F12
                    || key == SDLK_RETURN && (SDL_GetModState() & KMOD_ALT)) {
                fullScreen = !fullScreen;
                resizeWindow(-1, -1);  // Reset to starting resolution
                continue;
            }

            if (eventFromKey(returnEvent, key)) {
                returnEvent->eventType = KEYSTROKE;
                return true;
            }
        } else if (event.type == SDL_TEXTINPUT && (unsigned char)(event.text.text[0]) < 0x80) {
            /*
            It's difficult/impossible to check what characters are on the
            shifts of keys. So to detect '&', '>' etc. reliably we need to
            listen for text input events as well as keydowns. This results
            in hybrid keyboard code, where Brogue KEYSTROKEs can come from
            different SDL events.
            */
            char c = event.text.text[0];

            if (!textInput) {
                c = applyRemaps(c);
                if (c == '=' || c == '+') {
                    resizeWindow(max(windowWidth * 11/10, windowWidth + 1), max(windowHeight * 11/10, windowHeight + 1));
                } else if (c == '-') {
                    fullScreen = false;
                    resizeWindow(max(windowWidth * 10/11, 1), max(windowHeight * 10/11, 1));
                }
            }

            returnEvent->eventType = KEYSTROKE;
            returnEvent->param1 = c;
            // ~ printf("textinput %s\n", event.text.text);
            return true;
        } else if (event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) {
            if (event.button.button == SDL_BUTTON_LEFT) {
                // A left click is delivered on release; a left drag pans the camera.
                if (androidMouseButton(event.type == SDL_MOUSEBUTTONDOWN,
                                       event.button.x, event.button.y, returnEvent)) {
                    return true;
                }
            } else if (event.button.button == SDL_BUTTON_RIGHT) {
                if (event.type == SDL_MOUSEBUTTONDOWN) {
                    returnEvent->eventType = RIGHT_MOUSE_DOWN;
                } else {
                    returnEvent->eventType = RIGHT_MOUSE_UP;
                }
                int xcell, ycell;
                androidCellFromPixel(event.button.x, event.button.y, &xcell, &ycell);
                returnEvent->param1 = xcell;
                returnEvent->param2 = ycell;
                return true;
            }
        } else if (event.type == SDL_MOUSEMOTION) {
            // We don't want to return on a mouse motion event, because only the last
            // in the queue is important. That's why we just set ret=true
            if (androidMouseMotion(event.motion.x, event.motion.y)) {
                continue;
            }
            int xcell, ycell;
            androidCellFromPixel(event.motion.x, event.motion.y, &xcell, &ycell);
            if (xcell != mx || ycell != my) {
                returnEvent->eventType = MOUSE_ENTERED_CELL;
                returnEvent->param1 = xcell;
                returnEvent->param2 = ycell;
                mx = xcell;
                my = ycell;
                ret = true;
            }
        } else if (event.type == SDL_MOUSEWHEEL) {
            androidMouseWheel(event.wheel.y);
        }
    }

    if (!androidAppInBackground) {
        boolean rebuildRenderer = consumeRendererRecoveryRequest();
        if (rebuildRenderer || foregroundRedrawPending) {
            if (rebuildRenderer) {
                SDL_Log("Brogue lifecycle: renderer reset reported; rebuilding resources");
                resetRendererResources();
            } else {
                SDL_Log("Brogue lifecycle: foreground surface ready; reusing renderer");
            }

            foregroundRedrawPending = false;
            resetCameraFrameClock();
            refreshScreen();
            forceFrames();
            updateScreen();
            androidSetRestoringVisible(false);
            SDL_Log("Brogue lifecycle: foreground frame presented");
        }
    }

    return ret;
}


static void _gameLoop(void) {
    shutdownRequested = false;
    foregroundRedrawPending = false;
    // Android may start SDL again in the same process after the Activity was
    // closed. Do not inherit the previous SDL instance's background state.
    androidAppInBackground = false;

    char *path = SDL_GetPrefPath("Yellow Pine", "Brogue PE");
    if (!path || chdir(path) != 0) {
        fprintf(stderr, "Failed to find or change to the save directory\n");
        exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
    }
    fprintf(stderr, "Save path: %s\n", path);
    androidExtractAssets(path);
    path[strlen(path) - 1] = '\0';  // remove trailing separator
    strcpy(dataDirectory, path);
    free(path);

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    // A real mouse is handled as a mouse; without this SDL also reports each
    // click as a finger tap and the engine sees it twice.
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
    if (SDL_Init(SDL_INIT_VIDEO) < 0) sdlfatal(__FILE__, __LINE__);

    if (!(IMG_Init(IMG_INIT_PNG) & IMG_INIT_PNG)) imgfatal(__FILE__, __LINE__);

    initTiles();

    lastEvent.eventType = EVENT_ERROR;

    fullScreen = true;
    resizeWindow(windowWidth, windowHeight);

    rogueMain();

    shutdownTiles();
    IMG_Quit();
    SDL_Quit();
}

static long lastDelayTime = 0;
static Uint64 automationPauseDeadline = 0;

// Like SDL_Delay, but reduces the delay if time has passed since the last delay
static void _delayUpTo(short ms) {
    if (androidAppInBackground && ms < 50) {
        ms = 50;
    }

    long curTime = SDL_GetTicks();
    long timeDiff = curTime - lastDelayTime;
    ms -= timeDiff;

    if (ms > 0) {
        SDL_Delay(ms);
    } // else delaying further would go past the time we want to delay until

    lastDelayTime = SDL_GetTicks();
}

static boolean pauseWasInterrupted(PauseBehavior behavior) {
    if (lastEvent.eventType != EVENT_ERROR
        && (lastEvent.eventType != MOUSE_ENTERED_CELL || behavior.interuptForMouseMove)) {
        return true;
    }

    return pollBrogueEvent(&lastEvent, false)
        && lastEvent.eventType != EVENT_ERROR
        && (lastEvent.eventType != MOUSE_ENTERED_CELL || behavior.interuptForMouseMove);
}

static boolean _pauseForMilliseconds(short ms, PauseBehavior behavior) {
    if (shutdownRequested) return true;

    // A recording also moves the player every pause, so it keeps drawing at the
    // display's rate like travel and explore do.
    if ((rogue.automationActive || rogue.playbackMode) && !androidAppInBackground && ms > 0) {
        Uint64 now = SDL_GetTicks64();

        if (!automationPauseDeadline) {
            automationPauseDeadline = now + (Uint64)ms;
        } else {
            automationPauseDeadline += (Uint64)ms;
            if (now > automationPauseDeadline + AUTOMATION_SCHEDULE_RESET_LAG_MS) {
                // Do not replay missed automation time in a burst after a real stall.
                automationPauseDeadline = now;
            }
        }

        do {
            Uint64 renderStart = SDL_GetTicks64();
            updateScreen();

            if (pauseWasInterrupted(behavior)) {
                automationPauseDeadline = 0;
                lastDelayTime = SDL_GetTicks();
                return true;
            }

            now = SDL_GetTicks64();
            if (now < automationPauseDeadline && now == renderStart) {
                // VSync normally paces this loop. Avoid spinning if a driver
                // returns from presentation without waiting for a refresh.
                SDL_Delay(1);
                now = SDL_GetTicks64();
            }
        } while (now < automationPauseDeadline);

        lastDelayTime = SDL_GetTicks();
        return false;
    }

    automationPauseDeadline = 0;
    updateScreen();
    _delayUpTo(ms);

    return pauseWasInterrupted(behavior);
}


static void _nextKeyOrMouseEvent(rogueEvent *returnEvent, boolean textInput, boolean colorsDance) {
    if (shutdownRequested) {
        setShutdownEvent(returnEvent);
        return;
    }

    updateScreen();

    if (lastEvent.eventType != EVENT_ERROR) {
        *returnEvent = lastEvent;
        lastEvent.eventType = EVENT_ERROR;
        if (returnEvent->eventType == KEYSTROKE) androidKeystrokeDelivered();
        return;
    }

    Uint64 nextColorDanceTime = SDL_GetTicks64();

    while (true) {
        Uint64 now = SDL_GetTicks64();
        if (colorsDance && now >= nextColorDanceTime) {
            shuffleTerrainColors(3, true);
            commitDraws();

            // Preserve the original 36 ms cadence without replaying missed
            // updates in a burst after a stall or lifecycle transition.
            nextColorDanceTime += ((now - nextColorDanceTime)
                / TERRAIN_COLOR_DANCE_INTERVAL_MS + 1)
                * TERRAIN_COLOR_DANCE_INTERVAL_MS;
        }

        updateScreen();

        if (pollBrogueEvent(returnEvent, textInput)) break;
        // A poll can stop at SDL's end marker from an earlier pass, leaving a
        // finger-lift unread; poll again so it ends the swipe before a repeat.
        if (!textInput && (pollBrogueEvent(returnEvent, textInput)
                || androidSwipeRepeatEvent(returnEvent))) break;

        _delayUpTo(PAUSE_BETWEEN_EVENT_POLLING);
    }

    if (returnEvent->eventType == KEYSTROKE) androidKeystrokeDelivered();
}


/* Returns the atlas index for the text-font version of a glyph. */
int textFontIndex(enum displayGlyph glyph) {
    // These are the only non-ASCII glyphs which always come from the font sheet
    if (glyph == G_UP_ARROW) return 0x90;
    if (glyph == G_DOWN_ARROW) return 0x91;
    if (glyph == G_LEFT_TRIANGLE) return 0x8e;

    if (glyph < 128) {
        // ASCII characters map directly
        return glyph;
    } else {
        unsigned int code = glyphToUnicode(glyph);
        switch (code) {
            case U_MIDDLE_DOT: return 0x80;
            case U_FOUR_DOTS: return 0x81;
            case U_DIAMOND: return 0x82;
            case U_FLIPPED_V: return 0x83;
            case U_ARIES: return 0x84;
            case U_ESZETT: return 0xdf;
            case U_ANKH: return 0x85;
            case U_MUSIC_NOTE: return 0x86;
            case U_CIRCLE: return 0x87;
            case U_LIGHTNING_BOLT: return 0x99;
            case U_FILLED_CIRCLE: return 0x89;
            case U_NEUTER: return 0x8a;
            case U_U_ACUTE: return 0xda;
            case U_CURRENCY: return 0xa4;
            case U_UP_ARROW: return 0x90;
            case U_DOWN_ARROW: return 0x91;
            case U_LEFT_ARROW: return 0x92;
            case U_RIGHT_ARROW: return 0x93;
            case U_OMEGA: return 0x96;
            case U_CIRCLE_BARS: return 0x8c;
            case U_FILLED_CIRCLE_BARS: return 0x8d;
            case U_LEFT_TRIANGLE: return 0x8e;

            default:
                brogueAssert(code < 256);
                return code;
        }
    }
}

/*
Returns the index of the sprite representing the given glyph. Sprites <256 are
from the text font sheet, 256+ are from the tiles sheet.
*/
int fontIndex(enum displayGlyph glyph) {
    if (glyph >= 128
            && glyph != G_UP_ARROW
            && glyph != G_DOWN_ARROW
            && (showGraphics == TILES_GRAPHICS
                || (showGraphics == HYBRID_GRAPHICS && isEnvironmentGlyph(glyph)))) {
        // Tile glyphs have sprite indices starting at 256.
        // -2 disregards the two font-only arrow glyphs.
        return glyph + 128 - 2;
    }
    return textFontIndex(glyph);
}


static void _plotChar(
    enum displayGlyph inputChar,
    short x, short y,
    short foreRed, short foreGreen, short foreBlue,
    short backRed, short backGreen, short backBlue
) {
    updateTile(y, x, fontIndex(inputChar),
        foreRed, foreGreen, foreBlue,
        backRed, backGreen, backBlue);
}


static void _remap(const char *from, const char *to) {
    if (nremaps < MAX_REMAPS) {
        remapping[nremaps].from = from[0];
        remapping[nremaps].to = to[0];
        nremaps++;
    }
}


/*
 * Take screenshot in current working directory (ScreenshotN.png)
 */
static boolean _takeScreenshot(void) {
    SDL_Surface *screenshot = captureScreen();
    if (!screenshot) return false;

    // choose filename
    char screenshotFilepath[BROGUE_FILENAME_MAX];
    getAvailableFilePath(screenshotFilepath, "Screenshot", SCREENSHOT_SUFFIX);
    strcat(screenshotFilepath, SCREENSHOT_SUFFIX);

    // save to PNG
    IMG_SavePNG(screenshot, screenshotFilepath);
    SDL_FreeSurface(screenshot);

    return true;
}


static enum graphicsModes _setGraphicsMode(enum graphicsModes mode) {
    showGraphics = mode;
    refreshScreen();
    updateScreen();
    return mode;
}


struct brogueConsole sdlConsole = {
    _gameLoop,
    _pauseForMilliseconds,
    _nextKeyOrMouseEvent,
    _plotChar,
    _remap,
    _modifierHeld,
    NULL,
    _takeScreenshot,
    _setGraphicsMode
};
