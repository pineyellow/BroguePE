#include <math.h>
#include <stdlib.h>
#include <SDL_image.h>
#include "platform.h"
#include "tiles.h"

#include "android-touch.h"
#include "GlobalsBase.h"

static enum RenderMode renderMode = RENDER_TITLE;
static int modalNestCount = 0;
// Replaying a game behind the loading screen opens and closes the same menus the player did.
// Closing them goes back to the loading screen, not to the game.
static boolean modalOverLoading = false;
static boolean messageArchiveActive = false;
static boolean victoryScreenActive = false;

#define PI  3.14159265358979323846

#define PNG_WIDTH    2048   // width (px) of the source PNG
#define PNG_HEIGHT   5568   // height (px) of the source PNG
#define TILE_WIDTH    128   // width (px) of a single tile in the source PNG
#define TILE_HEIGHT   232   // height (px) of a single tile in the source PNG
#define TILE_ROWS      24   // number of rows in the source PNG
#define TILE_COLS      16   // number of columns in the source PNG
#define TEXT_X_HEIGHT 100   // height (px) of the 'x' outline
#define TEXT_BASELINE  46   // height (px) of the blank space below the 'x' outline
#define MAX_TILE_SIZE  64   // maximum width or height (px) of screen tiles before we switch to linear interpolation
#define CAMERA_SMOOTH_FOLLOW_LERP 0.10f
#define CAMERA_FAST_FOLLOW_LERP 0.25f
#define CAMERA_VERY_FAST_FOLLOW_LERP 0.40f
#define CAMERA_REFERENCE_FRAME_MS 36.0
// A frame identical to the one on screen is not drawn again, except this often
// in case the display lost it without telling us.
#define FRAME_KEEPALIVE_MS 500
// How long every frame is drawn after the surface may have been replaced. The
// first frame sent to a new surface does not always reach the display.
#define FRAME_SETTLE_MS 500

#ifndef NDEBUG
#define DEBUG_FPS_SAMPLE_MS 500.0
#endif

// Horizontal position of the top message log and bottom flavor text.
// Measured in character cells: negative moves left, positive moves right.
static float androidMessageTextXOffsetCells = 0.0f;

// Horizontal position of the left sidebar. Positive moves right. Touches on
// sidebar entries follow it through sidebarOffsetPixels().
static float androidSidebarXOffsetCells = 2.0f;

static Uint64 cameraLastUpdateCounter = 0;
// Whether the camera followed the player on the last frame, and the sizes of the map layer and
// the screen then. updateCamera() compares them to see the zoom change.
static boolean cameraFollowedLastFrame = false;
static int cameraLastZoomW = 0, cameraLastZoomH = 0;
static int cameraLastScreenW = 0, cameraLastScreenH = 0;
// When the last frame, drawn or skipped, was finished with.
static Uint64 frameSlotEndCounter = 0;

#ifndef NDEBUG
static Uint64 debugFpsSampleStartCounter = 0;
static unsigned int debugFpsPresentedFrames = 0;
#endif

static float constrainCameraPan(float pan, int contentSize, int screenSize) {
    if (contentSize <= screenSize) {
        return 0.0f;
    }

    float limit = (contentSize - screenSize) / 2.0f;
    return fmaxf(-limit, fminf(limit, pan));
}

void calculateDungeonViewport(int screenWidth, int screenHeight, float zoom,
                              float *panX, float *panY, SDL_Rect *viewport) {
    int fitWidth = screenHeight * 16 / 10;
    int fitHeight = screenHeight;
    if (fitWidth > screenWidth) {
        fitWidth = screenWidth;
        fitHeight = screenWidth * 10 / 16;
    }

    viewport->w = (int)(fitWidth * zoom);
    viewport->h = (int)(fitHeight * zoom);
    *panX = constrainCameraPan(*panX, viewport->w, screenWidth);
    *panY = constrainCameraPan(*panY, viewport->h, screenHeight);
    viewport->x = (screenWidth - viewport->w) / 2 + (int)roundf(*panX);
    viewport->y = (screenHeight - viewport->h) / 2 + (int)roundf(*panY);
}

void resetCameraFrameClock(void) {
    cameraLastUpdateCounter = SDL_GetPerformanceCounter();
}

static float cameraFollowAlpha(float referenceAlpha, double elapsedMs) {
    if (elapsedMs <= 0.0) return 0.0f;

    // Preserve the old 36 ms follow speed while rendering at any refresh rate.
    float alpha = 1.0f - powf(1.0f - referenceAlpha,
                              (float)(elapsedMs / CAMERA_REFERENCE_FRAME_MS));
    return alpha > 1.0f ? 1.0f : alpha;
}

static float cameraReferenceAlpha(void) {
    switch (androidCameraFollowMode) {
        case ANDROID_CAMERA_FOLLOW_INSTANT:
            return 1.0f;
        case ANDROID_CAMERA_FOLLOW_VERY_FAST:
            return CAMERA_VERY_FAST_FOLLOW_LERP;
        case ANDROID_CAMERA_FOLLOW_FAST:
            return CAMERA_FAST_FOLLOW_LERP;
        case ANDROID_CAMERA_FOLLOW_SMOOTH:
        default:
            return CAMERA_SMOOTH_FOLLOW_LERP;
    }
}

#ifndef NDEBUG
static void recordDebugPresentedFrame(void) {
    Uint64 now = SDL_GetPerformanceCounter();
    Uint64 frequency = SDL_GetPerformanceFrequency();
    if (!debugFpsSampleStartCounter || !frequency) {
        debugFpsSampleStartCounter = now;
        debugFpsPresentedFrames = 0;
        return;
    }

    debugFpsPresentedFrames++;
    double elapsedMs = (double)(now - debugFpsSampleStartCounter) * 1000.0
        / (double)frequency;
    if (elapsedMs >= DEBUG_FPS_SAMPLE_MS) {
        int fps = (int)lround(debugFpsPresentedFrames * 1000.0 / elapsedMs);
        androidUpdateDebugFps(fps);
        debugFpsSampleStartCounter = now;
        debugFpsPresentedFrames = 0;
    }
}
#endif

int sidebarOffsetPixels(int rowCenterY, float cellWidth) {
    int offset = (int)roundf(androidSidebarXOffsetCells * cellWidth);
    int radius = androidTopLeftCornerRadiusPx;
    int centerX = androidTopLeftCornerCenterXPx;
    int centerY = androidTopLeftCornerCenterYPx;

    if (radius > 0 && rowCenterY < centerY) {
        float dy = (float)rowCenterY - centerY;
        float inside = (float)radius * radius - dy * dy;
        if (inside > 0.0f) {
            int safeX = (int)ceilf(centerX - sqrtf(inside));
            offset = max(offset, safeX);
        }
    }
    return offset;
}


// How each tile should be processed:
//  -  's' = stretch: tile stretches to fill the space
//  -  'f' = fit: preserve aspect ratio (but tile can stretch up to 20%)
//  -  't' = text: characters must line up vertically (max. stretch 40%)
//  -  '#' = symbols: other Unicode characters (max. stretch 40%)
static const char TileProcessing[TILE_ROWS][TILE_COLS+1] = {
    "ffffffffffffffff", "ssssssssssssssss", "#t##########t#t#", "tttttttttttt###t",
    "#ttttttttttttttt", "ttttttttttt#####", "#ttttttttttttttt", "ttttttttttt#####",
    "################", "################", "################", "################",
    "tttttttttttttttt", "ttttttt#tttttttt", "tttttttttttttttt", "ttttttt#tttttttt",
    "ffsfsfsffsssssss", "ssfsfsffffffffff", "fffffffffffffsff", "ffffffffffffffff",
    "fsssfffffffffffs", "fsffffffffffffff", "ffffssssffssffff", "ffffsfffffssssff"
};

typedef struct ScreenTile {
    short foreRed, foreGreen, foreBlue; // foreground color (0..100)
    short backRed, backGreen, backBlue; // background color (0..100)
    short charIndex;    // index of the glyph to draw
    short needsRefresh; // true if the tile has changed since the last screen refresh, else false
} ScreenTile;

static SDL_Window *Win = NULL;      // the SDL window
static SDL_Surface *TilesPNG;       // source PNG
static SDL_Texture *Textures[4];    // textures used by the renderer to draw tiles
static int numTextures = 0;         // how many textures are available in `Textures`
static int8_t tilePadding[TILE_ROWS][TILE_COLS];  // how many black lines are at the top/bottom of each tile in the source PNG
static boolean tileEmpty[TILE_ROWS][TILE_COLS];   // true if a tile is completely black in the source PNG, else false

// How much should a corner of a tile be shifted by before its downscaling, to improve its sharpness.
// The first two dimensions are the tile's coordinates (row and column, both zero-based).
// The third dimension is either 0 for shifts along the horizontal axis, or 1 for the vertical axis.
// The fourth dimention is the downscaling operation's target size (width for horizontal axis, height for vertical).
// The last dimension is 0 for top/left, 1 for bottom/right, 2 for center.
// The values stored in tileShifts are signed integers. Unit is 1/10th of a pixel.
static int8_t tileShifts[TILE_ROWS][TILE_COLS][2][MAX_TILE_SIZE][3];

static ScreenTile dungeonTiles[ROWS][COLS]; // dungeon layer (rendered at 2x zoom)
static ScreenTile loadingTiles[ROWS][COLS]; // fixed screen-space loading progress
static ScreenTile uiTiles[ROWS][COLS];     // UI layer (sidebar, messages, bottom bar, modals — rendered at 1x)
static boolean modalOverlayCells[ROWS][COLS]; // explicit modal UI cells inside the dungeon region

// Creature alerts follow the camera, but their glyphs use the fixed UI scale.
static struct {
    ScreenTile tiles[COLS];
    int length;
    short x, y, opacity;
    color background;
} dungeonAlert;

void setDungeonAlert(const char *text, short x, short y,
                     const color *fore, const color *back, short opacity) {
    dungeonAlert.opacity = clamp(opacity, 0, 100);
    if (!dungeonAlert.opacity) return;
    dungeonAlert.x = x;
    dungeonAlert.y = y;
    dungeonAlert.background = *back;
    int i;
    for (i = 0; i < COLS && text[i]; i++) {
        dungeonAlert.tiles[i] = (ScreenTile){
            .charIndex = fontIndex(text[i]),
            .foreRed = fore->red, .foreGreen = fore->green, .foreBlue = fore->blue
        };
    }
    dungeonAlert.length = i;
}

boolean plotToUiLayer = false; // set by commitDraws/refreshScreen to route plotChar → updateTile

static ScreenTile titleScreenTiles[ROWS][TITLE_COLS];

// Everything that went into the frame the display is showing. A frame that
// would come out the same is not drawn again.
#define FRAME_STATE_VALUES 32
static struct {
    boolean valid;      // false forces the next frame to be drawn
    Uint64 ticks;       // when it was drawn
    Uint64 forcedUntil; // every frame is drawn until then
    int state[FRAME_STATE_VALUES];  // the inputs which are not tiles
    ScreenTile dungeon[ROWS][COLS];
    ScreenTile ui[ROWS][COLS];
    ScreenTile loading[ROWS][COLS];
    ScreenTile title[ROWS][TITLE_COLS];
    ScreenTile alert[COLS];
    boolean modalCells[ROWS][COLS];
} presentedFrame;

void forceFrames(void) {
    presentedFrame.valid = false;
    presentedFrame.forcedUntil = SDL_GetTicks64() + FRAME_SETTLE_MS;
}

void updateTitleScreenTile(int row, int column, enum displayGlyph glyph,
    short foreRed, short foreGreen, short foreBlue,
    short backRed, short backGreen, short backBlue)
{
    if (column < 0 || column >= TITLE_COLS || row < 0 || row >= ROWS) return;
    titleScreenTiles[row][column] = (ScreenTile){
        .foreRed   = foreRed,
        .foreGreen = foreGreen,
        .foreBlue  = foreBlue,
        .backRed   = backRed,
        .backGreen = backGreen,
        .backBlue  = backBlue,
        .charIndex = fontIndex(glyph),
        .needsRefresh = 1
    };
}

static void clearOverlayRegion(void) {
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++)
            if (x >= STAT_BAR_WIDTH && y >= MESSAGE_LINES && y < ROWS - 2) {
                uiTiles[y][x] = (ScreenTile){0};
                uiDisplayBuffer.cells[x][y] = (cellDisplayBuffer){ .character = ' ' };
            }
}

void setRenderMode(enum RenderMode mode) {
    renderMode = mode;
    modalNestCount = 0;
    modalOverLoading = false;
    if (mode == RENDER_GAMEPLAY) {
        clearOverlayRegion();
        cameraLastUpdateCounter = 0;
    } else if (mode == RENDER_TITLE)
        memset(uiTiles, 0, sizeof(uiTiles));
    else if (mode == RENDER_LOADING)
        memset(loadingTiles, 0, sizeof(loadingTiles));
}

enum RenderMode getRenderMode(void) { return renderMode; }

void setVictoryScreenActive(boolean active) {
    victoryScreenActive = active;
}

void setLoadingProgress(unsigned long amount, unsigned long maximum) {
    static const char label[] = "[     Loading...   ]";
    const int barWidth = (int)sizeof(label) - 1;
    const int startX = (COLS - barWidth) / 2;
    const int row = ROWS / 2;
    double filled = maximum > 0
        ? (double)barWidth * min(amount, maximum) / (double)maximum
        : 0.0;
    int boundary = (int)floor(filled);
    short boundaryDarken = (short)round(75.0 * (1.0 - (filled - boundary)));

    memset(loadingTiles, 0, sizeof(loadingTiles));
    for (int i = 0; i < barWidth; i++) {
        color background = darkPurple;
        if (i > boundary) {
            applyColorAverage(&background, &black, 75);
        } else if (i == boundary && boundary < barWidth) {
            applyColorAverage(&background, &black, boundaryDarken);
        }

        color foreground = white;
        applyColorAverage(&foreground, &background, 33);
        loadingTiles[row][startX + i] = (ScreenTile){
            .foreRed = foreground.red,
            .foreGreen = foreground.green,
            .foreBlue = foreground.blue,
            .backRed = background.red,
            .backGreen = background.green,
            .backBlue = background.blue,
            .charIndex = fontIndex(label[i]),
            .needsRefresh = 1
        };
    }
    if (renderMode == RENDER_LOADING) {
        updateScreen();
    }
}

void enterModalMode(void) {
    if (modalNestCount++ == 0) {
        memset(modalOverlayCells, 0, sizeof(modalOverlayCells));
        modalOverLoading = renderMode == RENDER_LOADING;
        renderMode = RENDER_MODAL;
    }
}

void exitModalMode(void) {
    if (--modalNestCount <= 0) {
        modalNestCount = 0;
        renderMode = modalOverLoading ? RENDER_LOADING : RENDER_GAMEPLAY;
        modalOverLoading = false;
        memset(modalOverlayCells, 0, sizeof(modalOverlayCells));
        clearOverlayRegion();
    }
}

void markModalOverlayCell(short x, short y) {
    if (x >= 0 && x < COLS && y >= 0 && y < ROWS) {
        modalOverlayCells[y][x] = true;
    }
}

void setMessageArchiveActive(boolean active) {
    messageArchiveActive = active;
}

boolean isMessageArchiveActive(void) {
    return messageArchiveActive;
}

static int baseTileWidth = -1;      // width (px) of tiles in the smallest texture (`Textures[0]`)
static int baseTileHeight = -1;     // height (px) of tiles in the smallest texture (`Textures[0]`)
static SDL_atomic_t rendererRecoveryPending;


int windowWidth = -1;               // the SDL window's width (in "screen units", not pixels)
int windowHeight = -1;              // the SDL window's height (in "screen units", not pixels)
boolean fullScreen = false;         // true if the window should be full-screen, else false
boolean softwareRendering = false;  // true if hardware acceleration is disabled (by choice or by force)


/// Prints the fatal error message provided by SDL then closes the app.
static void sdlfatal(char *file, int line) {
    fprintf(stderr, "Fatal SDL error (%s:%d): %s\n", file, line, SDL_GetError());
    exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
}


/// Prints the fatal error message provided by SDL_image then closes the app.
static void imgfatal(char *file, int line) {
    fprintf(stderr, "Fatal SDL_image error (%s:%d): %s\n", file, line, IMG_GetError());
    exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
}


#if !SDL_VERSION_ATLEAST(2, 0, 5)

SDL_Surface *SDL_CreateRGBSurfaceWithFormat(Uint32 flags, int width, int height, int depth, Uint32 format) {
    Uint32 r, g, b, a;
    if (!SDL_PixelFormatEnumToMasks(format, &depth, &r, &g, &b, &a)) sdlfatal(__FILE__, __LINE__);
    return SDL_CreateRGBSurface(flags, width, height, depth, r, g, b, a);
}

#endif


/// Returns the numbers of black lines at the top and bottom of a given glyph in the source PNG.
///
/// For example, if the glyph has 30 black lines at the top and 40 at the bottom, the function
/// returns 30 (the least of the two).
///
/// In case the glyph is very small, the function never returns more than TILE_HEIGHT / 4.
/// This is to avoid drawing the glyph more than twice its size relative to other glyphs
/// when the window's aspect ratio is very large (super wide).
///
static int getPadding(int row, int column) {
    int padding;
    Uint32 *pixels = TilesPNG->pixels; // each pixel is encoded as 0xffRRGGBB
    for (padding = 0; padding < TILE_HEIGHT / 4; padding++) {
        for (int x = 0; x < TILE_WIDTH; x++) {
            int y1 = padding;
            int y2 = TILE_HEIGHT - padding - 1;
            if (pixels[(x + column * TILE_WIDTH) + (y1 + row * TILE_HEIGHT) * PNG_WIDTH] & 0xffffffU ||
                pixels[(x + column * TILE_WIDTH) + (y2 + row * TILE_HEIGHT) * PNG_WIDTH] & 0xffffffU)
            {
                return padding;
            }
        }
    }
    return padding;
}


/// Tells if a tile is completely empty (black) in the source PNG.
static boolean isTileEmpty(int row, int column) {
    Uint32 *pixels = TilesPNG->pixels; // each pixel is encoded as 0xffRRGGBB
    for (int y = 0; y < TILE_HEIGHT; y++) {
        for (int x = 0; x < TILE_WIDTH; x++) {
            if (pixels[(x + column * TILE_WIDTH) + (y + row * TILE_HEIGHT) * PNG_WIDTH] & 0xffffffU) {
                return false;
            }
        }
    }
    return true;
}


/// Downscales a tile to the specified size.
///
/// The downscaling is performed in linear color space, rather than in gamma-compressed space which would cause
/// dimming (average of a black pixel and a white pixel should be 50% grey = 0.5 luminance = 187 sRGB, not 128).
/// To simplify the computation, we assume a gamma of 2.0.
///
/// The tile is logically split into 16 parts (sliced by 3 vertical lines and 3 horizontal ones), so that:
///
///  -  the four corners can be positioned to preserve the tile's aspect ratio,
///     possibly filling the blank spaces at the top and bottom;
///  -  the top, bottom, left, right, and center areas can be independently aligned
///     with output pixels to improve sharpness. This is achieved by adding pre-computed
///     sub-pixel shifts to the target coordinates as we map source pixels to target pixels.
///
/// Some tiles, like walls and doors, always stretch to fill the space regardless of aspect ratio.
/// Other tiles must preserve aspect ratio, but we allow up to 20% stretch for graphic tiles and
/// 40% for text tiles.
///
/// For text tiles (letters, digits, punctuation signs), the characters' x-height and baseline
/// (corresponding to the top and bottom of "x") are pixel-aligned regardless of outlines.
/// This ensures that all letters neatly line up without jumping up and down.
/// We also reduce perceived boldness by applying a custom brightness curve;
/// it makes the text more legible at the smaller sizes.
///
/// Wall tops are diagonal sine waves, approximately 4 pixels apart.
///
/// \param surface the target surface
/// \param tileWidth width (px) of tiles in the target surface
/// \param tileHeight height (px) of tiles in the target surface
/// \param row row (zero-based) on which the tile is located in both the source PNG and the target surface
/// \param column column (zero-based) in which the tile is located in both the source PNG and the target surface
/// \param optimizing pass true when optimizing tiles, else false
/// \return estimated amount of blur in the resulting tile (when optimizing)
///
static double downscaleTile(SDL_Surface *surface, int tileWidth, int tileHeight, int row, int column, boolean optimizing) {
    int8_t noShifts[3] = {0, 0, 0};
    int padding = tilePadding[row][column];         // how much blank spaces there is at the top and bottom of the source tile
    char processing = TileProcessing[row][column];  // how should this tile be processed?

    // Size of the area the glyph must fit into
    int fitWidth = max(1, baseTileWidth);
    int fitHeight = max(1, baseTileHeight);

    // Number of sine waves that can fit in the tile (for wall tops)
    const int numHorizWaves = max(2, min(6, round(fitWidth * .25)));
    const int numVertWaves = max(2, min(11, round(fitHeight * .25)));

    // Size of the downscaled glyph
    int glyphWidth, glyphHeight;

    // accumulator for pixel values (linear color space), encoded as
    // 0xCCCCCCCCSSSSSSSS where C is a counter and S is a sum of squares
    uint64_t *values = malloc(tileWidth * tileHeight * sizeof(uint64_t));
    memset(values, 0, tileWidth * tileHeight * sizeof(uint64_t));
    double blur = 0;

    // if the tile is empty, we can skip the downscaling
    if (tileEmpty[row][column]) goto downscaled;

    // decide how large we can draw the glyph
    if (processing == 's' || optimizing) {
        // stretch
        glyphWidth = fitWidth = tileWidth;
        glyphHeight = fitHeight = tileHeight;
    } else if (processing == 'f') {
        // fit
        int hi = fitHeight * TILE_HEIGHT / (TILE_HEIGHT - 2 * padding);
        int lo = max(1, min(fitHeight, round(1.2 * fitWidth * TILE_HEIGHT / TILE_WIDTH)));
        glyphHeight = max(lo, min(hi, round((double)fitWidth * TILE_HEIGHT / TILE_WIDTH)));
        glyphWidth = max(1, min(fitWidth, round(1.2 * glyphHeight * TILE_WIDTH / TILE_HEIGHT)));
    } else {
        // text
        glyphWidth = max(1, min(fitWidth, round(1.4 * fitHeight * TILE_WIDTH / TILE_HEIGHT)));
        glyphHeight = max(1, min(fitHeight, round(1.4 * fitWidth * TILE_HEIGHT / TILE_WIDTH)));
    }

    // map source pixels to target pixels...
    int scaledX[TILE_WIDTH], scaledY[TILE_HEIGHT];
    int stop0, stop1, stop2, stop3, stop4;
    double map0, map1, map2, map3, map4;
    int8_t *shifts;

    // ... horizontally:

    // horizontal coordinates on the source tile for the left border (stop0), 3 taps (stop1, 2, 3), and right border (stop4)
    stop0 = 0;
    stop1 = TILE_WIDTH / 5;   // 20%
    stop2 = TILE_WIDTH / 2;   // 50%
    stop3 = TILE_WIDTH * 4/5; // 80%
    stop4 = TILE_WIDTH;

    // corresponding coordinates on the target tile, taking into account centering and sub-pixel positioning
    shifts = (glyphWidth > MAX_TILE_SIZE ? noShifts : tileShifts[row][column][0][glyphWidth - 1]);
    map0 = (fitWidth - glyphWidth + (shifts[0] + shifts[1] < 0 ? 1 : 0)) / 2;
    map1 = map0 + glyphWidth * (double)(stop1 - stop0) / (stop4 - stop0) + shifts[0] * 0.1;
    map2 = map0 + glyphWidth * (double)(stop2 - stop0) / (stop4 - stop0) + shifts[2] * 0.1;
    map3 = map0 + glyphWidth * (double)(stop3 - stop0) / (stop4 - stop0) + shifts[1] * 0.1;
    map4 = map0 + glyphWidth;

    // now we can interpolate the horizontal coordinates for all pixels
    for (int x = stop0; x < stop1; x++) scaledX[x] = map0 + (map1 - map0) * (x - stop0) / (stop1 - stop0);
    for (int x = stop1; x < stop2; x++) scaledX[x] = map1 + (map2 - map1) * (x - stop1) / (stop2 - stop1);
    for (int x = stop2; x < stop3; x++) scaledX[x] = map2 + (map3 - map2) * (x - stop2) / (stop3 - stop2);
    for (int x = stop3; x < stop4; x++) scaledX[x] = map3 + (map4 - map3) * (x - stop3) / (stop4 - stop3);

    // ... vertically:

    if (processing == 't') {
        // vertical coordinates on the source tile for the top edge (stop0), stem (stop1), "x" (stop2, stop3), and bottom edge (stop4)
        stop4 = TILE_HEIGHT;
        stop3 = stop4 - TEXT_BASELINE;
        stop2 = stop3 - TEXT_X_HEIGHT;
        stop1 = stop2 / 3;
        stop0 = 0;
    } else {
        // vertical coordinates on the source tile for the top edge (stop0), 3 taps (stop1, 2, 3), and bottom edge (stop4)
        stop0 = 0;
        stop1 = TILE_HEIGHT / 5;   // 20%
        stop2 = TILE_HEIGHT / 2;   // 50%
        stop3 = TILE_HEIGHT * 4/5; // 80%
        stop4 = TILE_HEIGHT;
    }

    // corresponding coordinates on the target tile, taking into account centering
    map0 = (fitHeight - glyphHeight) / 2;
    map1 = map0 + glyphHeight * (double)(stop1 - stop0) / (stop4 - stop0);
    map2 = map0 + glyphHeight * (double)(stop2 - stop0) / (stop4 - stop0);
    map3 = map0 + glyphHeight * (double)(stop3 - stop0) / (stop4 - stop0);
    map4 = map0 + glyphHeight;

    // for text tiles, we must exactly align stops #2 and #3 with output pixels
    if (processing == 't') {
        map3 += round(map2) - map2;
        map2 = round(map2);
        map3 = max(map2 + 1, round(map3));
        map1 = map0 + (map2 - map0) / 3;
    }

    // now add sub-pixel positioning (for text tiles, we have shifts[1] == shifts[2] == 0)
    shifts = (glyphHeight > MAX_TILE_SIZE ? noShifts : tileShifts[row][column][1][glyphHeight - 1]);
    map1 += shifts[0] * 0.1;
    map2 += shifts[2] * 0.1;
    map3 += shifts[1] * 0.1;

    // finally we can interpolate the vertical coordinates for all pixels
    for (int y = 0; y < stop0; y++) scaledY[y] = -1; // not mapped (can happen with fitted tiles)
    for (int y = stop0; y < stop1; y++) scaledY[y] = map0 + (map1 - map0) * (y - stop0) / (stop1 - stop0);
    for (int y = stop1; y < stop2; y++) scaledY[y] = map1 + (map2 - map1) * (y - stop1) / (stop2 - stop1);
    for (int y = stop2; y < stop3; y++) scaledY[y] = map2 + (map3 - map2) * (y - stop2) / (stop3 - stop2);
    for (int y = stop3; y < stop4; y++) scaledY[y] = map3 + (map4 - map3) * (y - stop3) / (stop4 - stop3);
    for (int y = stop4; y < TILE_HEIGHT; y++) scaledY[y] = -1; // not mapped (can happen with fitted tiles)

    // downscale source tile to accumulator
    for (int y0 = 0; y0 < TILE_HEIGHT; y0++) {
        int y1 = scaledY[y0];
        if (y1 < 0 || y1 >= tileHeight) continue;
        uint64_t *dst = &values[y1 * tileWidth];
        Uint32 *src = TilesPNG->pixels; // each pixel is encoded as 0xffRRGGBB
        src += (column * TILE_WIDTH) + (row * TILE_HEIGHT + y0) * PNG_WIDTH;
        for (int x0 = 0; x0 < TILE_WIDTH; x0++) {
            uint64_t value = src[x0] & 0xffU;
            dst[scaledX[x0]] += (value * value) | 0x100000000U; // (gamma = 2.0, count = 1)
        }
        // interpolate skipped lines, if any
        if (y1 >= 2 && y0 >= 1 && scaledY[y0 - 1] == y1 - 2) {
            for (int x1 = 0; x1 < tileWidth; x1++) {
                dst[x1 - tileWidth] = dst[x1 - 2*tileWidth] + dst[x1];
            }
        }
    }
    downscaled:

    // procedural wall tops: diagonal sine waves
    if ((row == 16 && column == 2 || row == 21 && column == 1 || row == 22 && column == 4) && !optimizing) {
        for (int y = 0; y < tileHeight; y++) {
            if (row != 21 && (y > tileHeight / 2 || (values[y * tileWidth] & 0xffffffffU))) break;
            for (int x = 0; x < tileWidth; x++) {
                double value = sin(2. * PI * ((double)x / tileWidth * numHorizWaves
                                            + (double)y / tileHeight * numVertWaves)) / 2. + 0.5;
                values[y * tileWidth + x] = (uint64_t)round(255 * 255 * value * value) | 0x100000000U;
            }
        }
    }

    // convert accumulator to image transparency
    for (int y = 0; y < tileHeight; y++) {
        Uint32 *pixel = surface->pixels; // each pixel is encoded as 0xAARRGGBB
        pixel += (column * tileWidth) + (row * tileHeight + y) * surface->w;
        for (int x = 0; x < tileWidth; x++) {
            uint64_t value = values[y * tileWidth + x];

            // average light intensity (linear scale, 0 .. 255*255)
            value = ((value >> 32) ? (value & 0xffffffffU) / (value >> 32) : 0);

            // metric for "blurriness": black (0) and white (255*255) pixels count for 0, gray pixels for 1
            if (optimizing) blur += sin(PI/(255*255) * value);

            // make text look less bold, at the cost of accuracy
            if (processing == 't' || processing == '#') {
                value = (value < 255*255/2 ? value / 2 : value * 3/2 - 255*255/2);
            }

            // opacity (gamma-compressed, 0 .. 255)
            uint32_t alpha = (value == 0 ? 0 : value > 64770 ? 255 : round(sqrt(value)));

            *pixel++ = (alpha << 24) | 0xffffffU;
        }
    }

    free(values);
    return blur; // (used by the optimizer)
}


/// Finds the best possible sub-pixel alignments of tiles for their downscaling at every possible size.
/// Results are recorded into `tileShifts`.
///
/// This is a slow function (takes ~2 minutes) so the results are saved to disk and reloaded when Brogue starts.
/// After you modify the PNG, you should also delete "tiles.bin" and run Brogue so that the new tiles get optimized.
static void optimizeTiles(void) {
    SDL_Window *window = SDL_CreateWindow("Brogue", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 400, 300, 0);

    for (int row = 0; row < TILE_ROWS; row++) {
        for (int column = 0; column < TILE_COLS; column++) {
            if (tileEmpty[row][column]) continue;
            char processing = TileProcessing[row][column];

            // show what we are doing
            char title[100];
            sprintf(title, "Brogue - Optimizing tile %d / %d ...\n", row * TILE_COLS + column + 1, TILE_ROWS * TILE_COLS);
            SDL_SetWindowTitle(window, title);
            SDL_Surface *winSurface = SDL_GetWindowSurface(window);
            if (!winSurface) sdlfatal(__FILE__, __LINE__);
            if (SDL_BlitSurface(TilesPNG, &(SDL_Rect){.x=column*TILE_WIDTH, .y=row*TILE_HEIGHT, .w=TILE_WIDTH, .h=TILE_HEIGHT},
                    winSurface, &(SDL_Rect){.x=0, .y=0, .w=TILE_WIDTH, .h=TILE_HEIGHT}) < 0) sdlfatal(__FILE__, __LINE__);
            if (SDL_UpdateWindowSurface(window) < 0) sdlfatal(__FILE__, __LINE__);

            // detect closing the window
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT) {
                    SDL_Quit();
                    fprintf(stderr, "Aborted.\n");
                    exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
                }
            }

            // horizontal shifts
            baseTileHeight = MAX_TILE_SIZE;
            for (baseTileWidth = 5; baseTileWidth <= MAX_TILE_SIZE; baseTileWidth++) {
                int8_t *shifts = tileShifts[row][column][0][baseTileWidth - 1];
                SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormat(0, baseTileWidth * TILE_COLS, baseTileHeight * TILE_ROWS, 32, SDL_PIXELFORMAT_ARGB8888);
                if (!surface) sdlfatal(__FILE__, __LINE__);

                for (int i = 0; i < 3; i++) {
                    for (int idx = 0; idx < (processing == 't' || processing == '#' ? 2 : 3); idx++) {
                        double bestResult = 1e20;
                        int8_t bestShift = 0;
                        int8_t midShift = (idx == 2 ? (shifts[0] + shifts[1]) / 2 : 0);
                        for (int8_t shift = midShift - 5; shift <= midShift + 5; shift++) {
                            shifts[idx] = shift;
                            if (processing == 't' || processing == '#') {
                                shifts[2] = (shifts[0] + shifts[1]) / 2;
                            }
                            double blur = downscaleTile(surface, baseTileWidth, baseTileHeight, row, column, true);
                            if (blur < bestResult) {
                                bestResult = blur;
                                bestShift = shift;
                            }
                        }
                        shifts[idx] = bestShift;
                        if (processing == 't' || processing == '#') {
                            shifts[2] = (shifts[0] + shifts[1]) / 2;
                        }
                    }
                }

                SDL_FreeSurface(surface);
            }

            // vertical shifts
            baseTileWidth = MAX_TILE_SIZE;
            for (baseTileHeight = 7; baseTileHeight <= MAX_TILE_SIZE; baseTileHeight++) {
                int8_t *shifts = tileShifts[row][column][1][baseTileHeight - 1];
                SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormat(0, baseTileWidth * TILE_COLS, baseTileHeight * TILE_ROWS, 32, SDL_PIXELFORMAT_ARGB8888);
                if (!surface) sdlfatal(__FILE__, __LINE__);

                for (int i = 0; i < 3; i++) {
                    for (int idx = 0; idx < (processing == 't' ? 1 : 3); idx++) {
                        double bestResult = 1e20;
                        int8_t bestShift = 0;
                        int8_t midShift = (idx == 2 ? (shifts[0] + shifts[1]) / 2 : 0);
                        for (int8_t shift = midShift - 5; shift <= midShift + 5; shift++) {
                            shifts[idx] = shift;
                            double blur = downscaleTile(surface, baseTileWidth, baseTileHeight, row, column, true);
                            if (blur < bestResult) {
                                bestResult = blur;
                                bestShift = shift;
                            }
                        }
                        shifts[idx] = bestShift;
                    }
                }

                SDL_FreeSurface(surface);
            }
        }
    }
    SDL_DestroyWindow(window);
}


/// Loads the PNG and analyses it.
void initTiles(void) {
    char filename[BROGUE_FILENAME_MAX];
    sprintf(filename, "%s/assets/tiles.png", dataDirectory);

    // are we running Brogue from the correct folder to begin with?
    if (!fileExists(filename)) {
        fprintf(stderr, "Error: \"%s\" not found!\n", filename);
        exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
    }

    // load the large PNG
    SDL_Surface *image = IMG_Load(filename);
    if (!image) imgfatal(__FILE__, __LINE__);
    TilesPNG = SDL_ConvertSurfaceFormat(image, SDL_PIXELFORMAT_ARGB8888, 0);
    if (!TilesPNG) sdlfatal(__FILE__, __LINE__);
    SDL_FreeSurface(image);

    // measure padding
    for (int row = 0; row < TILE_ROWS; row++) {
        for (int column = 0; column < TILE_COLS; column++) {
            tileEmpty[row][column] = isTileEmpty(row, column);
            tilePadding[row][column] = (TileProcessing[row][column] == 'f' ? getPadding(row, column) : 0);
        }
    }

    // load shifts
    sprintf(filename, "%s/assets/tiles.bin", dataDirectory);
    FILE *file = fopen(filename, "rb");
    if (file) {
        fread(tileShifts, 1, sizeof(tileShifts), file);
        fclose(file);
    } else {
        fprintf(stderr, "\"%s\" not found. Re-generating it...\n", filename);
        optimizeTiles();
        file = fopen(filename, "wb");
        if (!file) {
            fprintf(stderr, "Error: could not write to \"%s\"\n", filename);
            exit(EXIT_STATUS_FAILURE_PLATFORM_ERROR);
        }
        fwrite(tileShifts, 1, sizeof(tileShifts), file);
        fclose(file);
    }
}


/// Creates the textures to fit a specific output size
/// (which is equal to the window size on standard DPI displays, but can be larger on HiDPI).
///
/// We build up to 4 textures, with different tile sizes. Each texture has all the tiles on it.
/// The first texture (`Textures[0]`) is always present, and is always the smallest of the bunch.
///
/// The reason for having tiles of different sizes ready to be drawn on screen is that the window
/// width is usually not a multiple of 100 (the `COLS` constant), and height not a multiple of 34
/// (`ROWS`). Since tiles must have integer dimensions, that means some tiles must be larger by
/// 1 pixel than others, so that we can cover the window without black padding on the sides nor
/// columns/rows of blank pixels between tiles.
///
/// Android always uses one large texture with linear interpolation so pinch
/// zoom never rebuilds four CPU-downscaled atlases. Other platforms switch to
/// that path only when screen tiles would exceed 64x64 pixels.
///
/// To ensure compatibility with older OpenGL drivers, texture dimensions are always powers of 2.
///
/// \param outputWidth renderer's output width
/// \param outputHeight renderer's output height
///
void invalidateTextures(void) {
    for (int i = 0; i < 4; i++) {
        if (Textures[i]) {
            SDL_DestroyTexture(Textures[i]);
            Textures[i] = NULL;
        }
    }
    baseTileWidth = -1;
    baseTileHeight = -1;
    forceFrames();
}

void resetRendererResources(void) {
    invalidateTextures();
    if (Win != NULL) {
        SDL_Renderer *renderer = SDL_GetRenderer(Win);
        if (renderer) {
            SDL_DestroyRenderer(renderer);
        }
    }
}

void shutdownTiles(void) {
    invalidateTextures();

    if (Win != NULL) {
        SDL_Renderer *renderer = SDL_GetRenderer(Win);
        if (renderer) {
            SDL_DestroyRenderer(renderer);
        }
        SDL_DestroyWindow(Win);
        Win = NULL;
    }

    if (TilesPNG != NULL) {
        SDL_FreeSurface(TilesPNG);
        TilesPNG = NULL;
    }

    numTextures = 0;
    SDL_AtomicSet(&rendererRecoveryPending, 0);
    resetCameraFrameClock();
}

void requestRendererRecovery(void) {
    SDL_AtomicSet(&rendererRecoveryPending, 1);
}

int consumeRendererRecoveryRequest(void) {
    return SDL_AtomicCAS(&rendererRecoveryPending, 1, 0);
}


static void createTextures(SDL_Renderer *renderer, int outputWidth, int outputHeight) {

    // choose tile size
    double tileAspectRatio = (double)(outputWidth * ROWS) / (outputHeight * COLS);
#ifdef BROGUE_ANDROID
    // This size depends on the viewport aspect ratio, not the pinch-zoom scale,
    // so the atlas remains reusable throughout a zoom gesture.
    int newBaseTileWidth = max(1, min(TILE_WIDTH, round(TILE_HEIGHT * tileAspectRatio)));
    int newBaseTileHeight = max(1, min(TILE_HEIGHT, round(TILE_WIDTH / tileAspectRatio)));

    // Older mobile GPUs can advertise or attempt very large textures but fail
    // when the backing surface and texture consume too much memory. Keep the
    // Android atlas within both the renderer's reported limits and a 4096px
    // compatibility ceiling, scaling both axes together to preserve glyphs.
    SDL_RendererInfo rendererInfo;
    int maxAtlasWidth = 4096;
    int maxAtlasHeight = 4096;
    if (SDL_GetRendererInfo(renderer, &rendererInfo) == 0) {
        if (rendererInfo.max_texture_width > 0) {
            maxAtlasWidth = min(maxAtlasWidth, rendererInfo.max_texture_width);
        }
        if (rendererInfo.max_texture_height > 0) {
            maxAtlasHeight = min(maxAtlasHeight, rendererInfo.max_texture_height);
        }
    }
    double atlasScale = min(1.0,
        min((double)maxAtlasWidth / (newBaseTileWidth * TILE_COLS),
            (double)maxAtlasHeight / (newBaseTileHeight * TILE_ROWS)));
    newBaseTileWidth = max(1, (int)floor(newBaseTileWidth * atlasScale));
    newBaseTileHeight = max(1, (int)floor(newBaseTileHeight * atlasScale));
#else
    int newBaseTileWidth = max(1, outputWidth / COLS);
    int newBaseTileHeight = max(1, outputHeight / ROWS);
    if (newBaseTileWidth >= MAX_TILE_SIZE || newBaseTileHeight >= MAX_TILE_SIZE) {
        newBaseTileWidth = max(1, min(TILE_WIDTH, round(TILE_HEIGHT * tileAspectRatio)));
        newBaseTileHeight = max(1, min(TILE_HEIGHT, round(TILE_WIDTH / tileAspectRatio)));
    }
#endif

    // if tile size has not changed, we don't need to rebuild the tiles
    if (baseTileWidth == newBaseTileWidth && baseTileHeight == newBaseTileHeight) {
        return;
    }

    baseTileWidth = newBaseTileWidth;
    baseTileHeight = newBaseTileHeight;

    // destroy the old textures
    for (int i = 0; i < 4; i++) {
        if (Textures[i]) SDL_DestroyTexture(Textures[i]);
        Textures[i] = NULL;
    }

    // choose the number of textures
#ifdef BROGUE_ANDROID
    numTextures = 1;
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
#else
    if (baseTileWidth >= MAX_TILE_SIZE || baseTileHeight >= MAX_TILE_SIZE) {
        numTextures = 1;
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    } else {
        numTextures = 4;
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    }
#endif

    // The original image will be resized to 4 possible sizes:
    //  -  Textures[0]: tiles are   W   x   H   pixels
    //  -  Textures[1]: tiles are (W+1) x   H   pixels
    //  -  Textures[2]: tiles are   W   x (H+1) pixels
    //  -  Textures[3]: tiles are (W+1) x (H+1) pixels

    for (int i = 0; i < numTextures; i++) {

        // choose dimensions
        int tileWidth = baseTileWidth + (i == 1 || i == 3 ? 1 : 0);
        int tileHeight = baseTileHeight + (i == 2 || i == 3 ? 1 : 0);
        int surfaceWidth = 1, surfaceHeight = 1;
        while (surfaceWidth < tileWidth * TILE_COLS) surfaceWidth *= 2;
        while (surfaceHeight < tileHeight * TILE_ROWS) surfaceHeight *= 2;

        // downscale the tiles
        SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormat(0, surfaceWidth, surfaceHeight, 32, SDL_PIXELFORMAT_ARGB8888);
        if (!surface) sdlfatal(__FILE__, __LINE__);
        for (int row = 0; row < TILE_ROWS; row++) {
            for (int column = 0; column < TILE_COLS; column++) {
                downscaleTile(surface, tileWidth, tileHeight, row, column, false);
            }
        }

        // convert to texture
        Textures[i] = SDL_CreateTextureFromSurface(renderer, surface);
        if (!Textures[i]) sdlfatal(__FILE__, __LINE__);
        if (SDL_SetTextureBlendMode(Textures[i], SDL_BLENDMODE_BLEND) < 0) sdlfatal(__FILE__, __LINE__);
        SDL_FreeSurface(surface);
    }
}


/// Updates the screen buffer.
///
/// \param row row on screen (between 0 and ROWS-1)
/// \param column column on screen (between 0 and COLS-1)
/// \param charIndex glyph number (e.g 48 for "@", 281 for Dragon)
/// \param foreRed red component of the foreground color (0..100)
/// \param foreGreen green component of the foreground color (0..100)
/// \param foreBlue blue component of the foreground color (0..100)
/// \param backRed red component of the background color (0..100)
/// \param backGreen green component of the background color (0..100)
/// \param backBlue blue component of the background color (0..100)
///
void updateTile(int row, int column, short charIndex,
    short foreRed, short foreGreen, short foreBlue,
    short backRed, short backGreen, short backBlue)
{
    ScreenTile tile = {
        .foreRed   = foreRed,
        .foreGreen = foreGreen,
        .foreBlue  = foreBlue,
        .backRed   = backRed,
        .backGreen = backGreen,
        .backBlue  = backBlue,
        .charIndex = charIndex,
        .needsRefresh = 1
    };

    // Route to the correct layer based on plotToUiLayer flag,
    // which is set by commitDraws/refreshScreen before each buffer pass.
    if (plotToUiLayer) {
        uiTiles[row][column] = tile;
    } else {
        dungeonTiles[row][column] = tile;
    }
}


/// Renders a tile grid to the screen.
/// `tilePtr` points to the first element of a [rows][cols] ScreenTile array.
/// `cols`, `rows` are the grid dimensions.
/// `backgroundOnly` skips glyphs, allowing backgrounds to fill a wider surface.
static void renderTilesEx(SDL_Renderer *renderer, ScreenTile *tilePtr,
                          int cols, int rows,
                          int ofsX, int ofsY, int width, int height,
                          boolean backgroundOnly) {
    for (int step = -1; step < (backgroundOnly ? 0 : numTextures); step++) {
        for (int x = 0; x < cols; x++) {
            int tileWidth = ((x+1) * width / cols) - (x * width / cols);
            if (tileWidth == 0) continue;

            for (int y = 0; y < rows; y++) {
                int tileHeight = ((y+1) * height / rows) - (y * height / rows);
                if (tileHeight == 0) continue;

                ScreenTile *tile = &tilePtr[y * cols + x];

                if (step < 0) {
                    if (tile->backRed == 0 && tile->backGreen == 0 && tile->backBlue == 0)
                        continue;

                    SDL_Rect dest = {
                        ofsX + x * width / cols,
                        ofsY + y * height / rows,
                        tileWidth, tileHeight
                    };
                    if (SDL_SetRenderDrawColor(renderer,
                        round(2.55 * tile->backRed),
                        round(2.55 * tile->backGreen),
                        round(2.55 * tile->backBlue), 255) < 0) sdlfatal(__FILE__, __LINE__);
                    if (SDL_RenderFillRect(renderer, &dest) < 0) sdlfatal(__FILE__, __LINE__);

                } else {
                    int textureIndex = (numTextures < 4 ? 0 : (tileWidth > baseTileWidth ? 1 : 0) + (tileHeight > baseTileHeight ? 2 : 0));
                    if (step != textureIndex) continue;

                    int tileRow    = tile->charIndex / 16;
                    int tileColumn = tile->charIndex % 16;

                    if (tileEmpty[tileRow][tileColumn]
                            && !(tileRow == 21 && tileColumn == 1))
                        continue;

                    SDL_Rect src = {
                        (baseTileWidth  + (step == 1 || step == 3 ? 1 : 0)) * tileColumn,
                        (baseTileHeight + (step == 2 || step == 3 ? 1 : 0)) * tileRow,
                        baseTileWidth  + (step == 1 || step == 3 ? 1 : 0),
                        baseTileHeight + (step == 2 || step == 3 ? 1 : 0)
                    };
                    SDL_Rect dest = {
                        ofsX + x * width / cols,
                        ofsY + y * height / rows,
                        tileWidth, tileHeight
                    };
                    if (SDL_SetTextureColorMod(Textures[step],
                        round(2.55 * tile->foreRed),
                        round(2.55 * tile->foreGreen),
                        round(2.55 * tile->foreBlue)) < 0) sdlfatal(__FILE__, __LINE__);
                    if (SDL_RenderCopy(renderer, Textures[step], &src, &dest) < 0) sdlfatal(__FILE__, __LINE__);
                }
            }
        }
    }
}

static void renderTiles(SDL_Renderer *renderer, ScreenTile tiles[ROWS][COLS],
                        int ofsX, int ofsY, int width, int height) {
    renderTilesEx(renderer, &tiles[0][0], COLS, ROWS, ofsX, ofsY, width, height, false);
}

// The pan that puts a cell at the centre of the screen, along one axis, for a map layer `content`
// pixels across. Near the map's edges the cell can't be centred, so it stops at the nearest pan
// the map allows.
static float cameraTargetPan(int cell, int cells, int content, int screen) {
    float target = screen / 2.0f - (cell + 0.5f) * content / cells - (screen - content) / 2.0f;
    float limit = fmaxf(0.0f, (content - screen) / 2.0f);
    return fmaxf(-limit, fminf(limit, target));
}

// Moves the gameplay camera towards the player and works out where the dungeon
// layer lands on screen.
static void updateCamera(int screenW, int screenH, int fitW, int fitH,
                         float effectiveZoom, boolean inGame, SDL_Rect *dungeonViewport) {
    Uint64 cameraUpdateCounter = SDL_GetPerformanceCounter();
    Uint64 performanceFrequency = SDL_GetPerformanceFrequency();
    double cameraElapsedMs = cameraLastUpdateCounter && performanceFrequency
        ? (double)(cameraUpdateCounter - cameraLastUpdateCounter) * 1000.0
            / (double)performanceFrequency
        : CAMERA_REFERENCE_FRAME_MS;
    cameraLastUpdateCounter = cameraUpdateCounter;

    int zoomW = (int)(fitW * effectiveZoom);
    int zoomH = (int)(fitH * effectiveZoom);

    // Auto-center view unless Android free-look has detached the camera.
    // At full-map zoom, the legal pan naturally converges to zero instead of
    // switching to a separate camera mode.
    boolean following = inGame && !androidCameraDetached;
    if (following) {
        int centerX, centerY;
        if (inGame) {
            centerX = player.loc.x + STAT_BAR_WIDTH + 1;
            centerY = player.loc.y + MESSAGE_LINES;
        } else {
            centerX = COLS / 2;
            centerY = ROWS / 2;
        }
        // Near map edges the player cannot physically be screen-centered.
        // Compare against the nearest reachable pan so fast recenter can end.
        float targetPanX = cameraTargetPan(centerX, COLS, zoomW, screenW);
        float targetPanY = cameraTargetPan(centerY, ROWS, zoomH, screenH);

        // The pan is in screen pixels, so a zoom moves the pan the player needs. Move the pan
        // with it, keeping the camera as far behind the player as it was: the player stays put on
        // screen through the zoom, and the camera goes on following at its own speed.
        if (!androidCameraSnap && cameraFollowedLastFrame
                && screenW == cameraLastScreenW && screenH == cameraLastScreenH
                && (zoomW != cameraLastZoomW || zoomH != cameraLastZoomH)) {
            androidPanX += targetPanX - cameraTargetPan(centerX, COLS, cameraLastZoomW, screenW);
            androidPanY += targetPanY - cameraTargetPan(centerY, ROWS, cameraLastZoomH, screenH);
        }

        if (androidCameraSnap) {
            androidPanX = targetPanX;
            androidPanY = targetPanY;
            androidCameraSnap = false;
            androidCameraFastRecenter = false;
        } else {
            float referenceAlpha = cameraReferenceAlpha();
            float followLerp = cameraFollowAlpha(referenceAlpha, cameraElapsedMs);
            androidPanX += (targetPanX - androidPanX) * followLerp;
            androidPanY += (targetPanY - androidPanY) * followLerp;

            if (androidCameraFastRecenter
                    && fabsf(targetPanX - androidPanX) < 0.5f
                    && fabsf(targetPanY - androidPanY) < 0.5f) {
                androidPanX = targetPanX;
                androidPanY = targetPanY;
                androidCameraFastRecenter = false;
            }
        }
    }
    cameraFollowedLastFrame = following;
    cameraLastZoomW = zoomW;
    cameraLastZoomH = zoomH;
    cameraLastScreenW = screenW;
    cameraLastScreenH = screenH;

    calculateDungeonViewport(screenW, screenH, effectiveZoom,
                             &androidPanX, &androidPanY, dungeonViewport);
}

// Gathers the inputs of a frame which are not tiles.
static void describeFrame(int state[FRAME_STATE_VALUES], int outputWidth, int outputHeight,
                          const SDL_Rect *dungeonViewport) {
    boolean alertVisible = dungeonAlert.opacity > 0 && dungeonAlert.length > 0;
    // updateScreen() reads the output size back from the first two.
    const int values[] = {
        outputWidth,
        outputHeight,
        renderMode,
        victoryScreenActive,
        messageArchiveActive,
        rogue.gameInProgress,
        dungeonViewport->x,
        dungeonViewport->y,
        dungeonViewport->w,
        dungeonViewport->h,
        androidTopLeftCornerRadiusPx,
        androidTopLeftCornerCenterXPx,
        androidTopLeftCornerCenterYPx,
        (int)lroundf(androidSidebarXOffsetCells * 1000.0f),
        (int)lroundf(androidMessageTextXOffsetCells * 1000.0f),
        player.loc.x,
        player.loc.y,
        alertVisible ? dungeonAlert.opacity : 0,
        alertVisible ? dungeonAlert.length : 0,
        alertVisible ? dungeonAlert.x : 0,
        alertVisible ? dungeonAlert.y : 0,
        alertVisible ? dungeonAlert.background.red : 0,
        alertVisible ? dungeonAlert.background.green : 0,
        alertVisible ? dungeonAlert.background.blue : 0,
    };
    // Fails the build if the list outgrows the room kept for it.
    (void)sizeof(char[SDL_arraysize(values) <= FRAME_STATE_VALUES ? 1 : -1]);

    memset(state, 0, FRAME_STATE_VALUES * sizeof(int));
    memcpy(state, values, sizeof(values));
}

static boolean frameChanged(const int state[FRAME_STATE_VALUES]) {
    Uint64 now = SDL_GetTicks64();
    if (!presentedFrame.valid
            || now < presentedFrame.forcedUntil
            || now - presentedFrame.ticks >= FRAME_KEEPALIVE_MS) {
        return true;
    }

    int alertLength = dungeonAlert.opacity > 0 ? dungeonAlert.length : 0;
    return memcmp(state, presentedFrame.state, sizeof(presentedFrame.state)) != 0
        || memcmp(dungeonTiles, presentedFrame.dungeon, sizeof(dungeonTiles)) != 0
        || memcmp(uiTiles, presentedFrame.ui, sizeof(uiTiles)) != 0
        || memcmp(loadingTiles, presentedFrame.loading, sizeof(loadingTiles)) != 0
        || memcmp(titleScreenTiles, presentedFrame.title, sizeof(titleScreenTiles)) != 0
        || memcmp(modalOverlayCells, presentedFrame.modalCells, sizeof(modalOverlayCells)) != 0
        || memcmp(dungeonAlert.tiles, presentedFrame.alert, alertLength * sizeof(ScreenTile)) != 0;
}

static void presentFrame(SDL_Renderer *renderer, const int state[FRAME_STATE_VALUES]) {
    SDL_RenderPresent(renderer);
#ifndef NDEBUG
    recordDebugPresentedFrame();
#endif

    // Mark all tiles clean
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++)
            dungeonTiles[y][x].needsRefresh = 0;
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++)
            uiTiles[y][x].needsRefresh = 0;

    memcpy(presentedFrame.state, state, sizeof(presentedFrame.state));
    memcpy(presentedFrame.dungeon, dungeonTiles, sizeof(dungeonTiles));
    memcpy(presentedFrame.ui, uiTiles, sizeof(uiTiles));
    memcpy(presentedFrame.loading, loadingTiles, sizeof(loadingTiles));
    memcpy(presentedFrame.title, titleScreenTiles, sizeof(titleScreenTiles));
    memcpy(presentedFrame.modalCells, modalOverlayCells, sizeof(modalOverlayCells));
    memcpy(presentedFrame.alert, dungeonAlert.tiles, sizeof(presentedFrame.alert));
    presentedFrame.ticks = SDL_GetTicks64();
    presentedFrame.valid = true;
    frameSlotEndCounter = SDL_GetPerformanceCounter();
}

// How long the display takes to show one frame.
static double frameIntervalMs(void) {
    static Uint64 checkedTicks = 0;
    static double interval = 1000.0 / 60.0;

    Uint64 now = SDL_GetTicks64();
    if (!checkedTicks || now - checkedTicks >= 1000) {
        float rate = androidDisplayRefreshRate();
        if (rate >= 24.0f && rate <= 480.0f) interval = 1000.0 / rate;
        checkedTicks = now;
    }
    return interval;
}

// Presenting a frame holds the caller until the display is ready for another.
// A skipped frame takes just as long, so nothing runs faster for not drawing.
static void waitOutSkippedFrame(void) {
    Uint64 frequency = SDL_GetPerformanceFrequency();
    Uint64 slotEnd = frameSlotEndCounter
        + (Uint64)(frameIntervalMs() * (double)frequency / 1000.0);
    Uint64 now = SDL_GetPerformanceCounter();

    if (frameSlotEndCounter && frequency && now < slotEnd) {
        Uint32 ms = (Uint32)(((slotEnd - now) * 1000 + frequency / 2) / frequency);
        if (ms > 0) SDL_Delay(ms);
        // Count from when the sleep should have ended, so that waking late
        // shortens the next wait instead of adding up.
        frameSlotEndCounter = slotEnd;
    } else {
        frameSlotEndCounter = now;
    }
}

/// Draws everything on screen, unless it already shows exactly that.
///
/// OpenGL drivers don't like alternating between different textures too much, so we
/// first draw the background colors then do 4 passes over the tiles, one pass per texture.
///
void updateScreen(void) {
    if (!Win || androidAppInBackground) return;

    SDL_Renderer *renderer = SDL_GetRenderer(Win);
    if (!renderer) {
        Uint32 rendererFlags = SDL_RENDERER_PRESENTVSYNC;
        if (softwareRendering) rendererFlags |= SDL_RENDERER_SOFTWARE;
        renderer = SDL_CreateRenderer(Win, -1, rendererFlags);
        if (!renderer) sdlfatal(__FILE__, __LINE__);

        if (SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE) < 0) sdlfatal(__FILE__, __LINE__);

        SDL_RendererInfo info;
        if (SDL_GetRendererInfo(renderer, &info) < 0) sdlfatal(__FILE__, __LINE__);
        softwareRendering = (strcmp(info.name, "software") == 0);
        forceFrames();
    }

    int outputWidth, outputHeight;
    if (SDL_GetRendererOutputSize(renderer, &outputWidth, &outputHeight) < 0) sdlfatal(__FILE__, __LINE__);
    if (outputWidth == 0 || outputHeight == 0) return;

    int offsetX = 0, offsetY = 0;
    int screenW = outputWidth, screenH = outputHeight;
    int fitW = outputHeight * 16 / 10;
    int fitH = outputHeight;
    if (fitW > outputWidth) {
        fitW = outputWidth;
        fitH = outputWidth * 10 / 16;
    }

    // Loading and victory are fixed screen-space UI, independent of gameplay
    // camera pan and zoom.
    boolean fixedScreen = renderMode == RENDER_LOADING || victoryScreenActive;
    float effectiveZoom = (renderMode != RENDER_TITLE) ? androidZoomLevel : 1.0f;
    boolean inGame = (renderMode != RENDER_TITLE);
    SDL_Rect dungeonViewport = {0, 0, 0, 0};

    if (!fixedScreen) {
        if (inGame) {
            // Clear UI regions from the map layer so they don't render
            // behind the overlay (sidebar, messages, bottom bar)
            for (int y = 0; y < ROWS; y++)
                for (int x = 0; x < COLS; x++)
                    if (x < STAT_BAR_WIDTH || y < MESSAGE_LINES || y >= ROWS - 2)
                        dungeonTiles[y][x] = (ScreenTile){0};
        }

        updateCamera(screenW, screenH, fitW, fitH, effectiveZoom, inGame, &dungeonViewport);
    }

    int frameState[FRAME_STATE_VALUES];
    describeFrame(frameState, outputWidth, outputHeight, &dungeonViewport);
    if (presentedFrame.valid
            && (frameState[0] != presentedFrame.state[0]
                || frameState[1] != presentedFrame.state[1])) {
        // A different output size means a different surface.
        forceFrames();
    }
    if (!frameChanged(frameState)) {
        waitOutSkippedFrame();
        return;
    }

    if (!softwareRendering) {
        if (SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0) < 0) sdlfatal(__FILE__, __LINE__);
        if (SDL_RenderClear(renderer) < 0) sdlfatal(__FILE__, __LINE__);
    }

    if (renderMode == RENDER_LOADING) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        createTextures(renderer, fitW, fitH);
        renderTiles(renderer, loadingTiles,
                    (screenW - fitW) / 2, (screenH - fitH) / 2, fitW, fitH);
        presentFrame(renderer, frameState);
        return;
    }

    // Extend only the victory background across the physical display. Keep
    // text on the centered 16:10 grid at its normal size and position.
    if (victoryScreenActive) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        createTextures(renderer, fitW, fitH);
        renderTilesEx(renderer, &uiTiles[0][0], COLS, ROWS,
                      0, 0, screenW, screenH, true);
        renderTiles(renderer, uiTiles,
                    (screenW - fitW) / 2, (screenH - fitH) / 2, fitW, fitH);
        presentFrame(renderer, frameState);
        return;
    }

    int cx = dungeonViewport.x;
    int cy = dungeonViewport.y;
    int zoomW = dungeonViewport.w;
    int zoomH = dungeonViewport.h;

    offsetX = cx;
    offsetY = cy;
    outputWidth = zoomW;
    outputHeight = zoomH;

    createTextures(renderer, outputWidth, outputHeight);

    // Pass 1: render the map/title layer
    if (!inGame) {
        renderTilesEx(renderer, &titleScreenTiles[0][0], TITLE_COLS, ROWS,
                      0, 0, screenW, screenH, false);
    } else {
        renderTiles(renderer, dungeonTiles, offsetX, offsetY, outputWidth, outputHeight);
    }

    // Dim the zoomed dungeon when a modal overlay is active
    if (renderMode == RENDER_MODAL) {
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 160);
        SDL_RenderFillRect(renderer, NULL);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    }

    // Pass 2: render the UI layer (uiTiles)
    // Sidebar columns are pinned flush-left; everything else is centered.
    if (inGame) {
        int uiW = fitW;
        int uiH = fitH;
        int uiBaseX = (screenW - uiW) / 2;
        int uiBaseY = (screenH - uiH) / 2;

        for (int step = -1; step < numTextures; step++) {
            for (int x = 0; x < COLS; x++) {
                int tileWidth = ((x+1) * uiW / COLS) - (x * uiW / COLS);
                if (tileWidth == 0) continue;

                // Sidebar columns render flush-left, others centered
                int destX = (x < STAT_BAR_WIDTH)
                    ? x * uiW / COLS
                    : uiBaseX + x * uiW / COLS;

                for (int y = 0; y < ROWS; y++) {
                    int tileHeight = ((y+1) * uiH / ROWS) - (y * uiH / ROWS);
                    if (tileHeight == 0) continue;

                    ScreenTile *tile = &uiTiles[y][x];
                    boolean dungeonInterior = x >= STAT_BAR_WIDTH
                        && y >= MESSAGE_LINES && y < ROWS - 2;
                    // While a game modal is open, only cells deliberately
                    // painted by a modal overlay may occupy the fixed UI
                    // layer over the dungeon. This rejects leaked map draws
                    // in Tiles, ASCII and Hybrid modes alike.
                    if (dungeonInterior
                            && rogue.gameInProgress
                            && renderMode == RENDER_MODAL
                            && !modalOverlayCells[y][x]) {
                        continue;
                    }
                    // Graphical map sprites belong exclusively to dungeonTiles.
                    // Reject any stale/leaked copy before the fixed 1x UI pass.
                    if (dungeonInterior && tile->charIndex >= 256) {
                        continue;
                    }
                    int destY = uiBaseY + y * uiH / ROWS;
                    int rowDestX = destX;
                    if (x < STAT_BAR_WIDTH) {
                        rowDestX += sidebarOffsetPixels(
                            destY + tileHeight / 2, (float)uiW / COLS);
                    } else if (x >= STAT_BAR_WIDTH
                            && (messageArchiveActive
                                || y < MESSAGE_LINES || y == ROWS - 2)) {
                        rowDestX += (int)roundf(
                            androidMessageTextXOffsetCells * uiW / COLS);
                    }

                    if (step < 0) {
                        if (tile->backRed == 0 && tile->backGreen == 0 && tile->backBlue == 0)
                            continue;
                        SDL_Rect dest = {rowDestX, destY, tileWidth, tileHeight};
                        if (SDL_SetRenderDrawColor(renderer,
                            round(2.55 * tile->backRed),
                            round(2.55 * tile->backGreen),
                            round(2.55 * tile->backBlue), 255) < 0) sdlfatal(__FILE__, __LINE__);
                        if (SDL_RenderFillRect(renderer, &dest) < 0) sdlfatal(__FILE__, __LINE__);
                    } else {
                        int textureIndex = (numTextures < 4 ? 0 : (tileWidth > baseTileWidth ? 1 : 0) + (tileHeight > baseTileHeight ? 2 : 0));
                        if (step != textureIndex) continue;

                        int tileRow    = tile->charIndex / 16;
                        int tileColumn = tile->charIndex % 16;
                        if (tileEmpty[tileRow][tileColumn]
                                && !(tileRow == 21 && tileColumn == 1))
                            continue;

                        SDL_Rect src = {
                            (baseTileWidth  + (step == 1 || step == 3 ? 1 : 0)) * tileColumn,
                            (baseTileHeight + (step == 2 || step == 3 ? 1 : 0)) * tileRow,
                            baseTileWidth  + (step == 1 || step == 3 ? 1 : 0),
                            baseTileHeight + (step == 2 || step == 3 ? 1 : 0)
                        };
                        SDL_Rect dest = {rowDestX, destY, tileWidth, tileHeight};
                        if (SDL_SetTextureColorMod(Textures[step],
                            round(2.55 * tile->foreRed),
                            round(2.55 * tile->foreGreen),
                            round(2.55 * tile->foreBlue)) < 0) sdlfatal(__FILE__, __LINE__);
                        if (SDL_RenderCopy(renderer, Textures[step], &src, &dest) < 0) sdlfatal(__FILE__, __LINE__);
                    }
                }
            }
        }
    }

    // Position in camera space; size in UI space. This bypasses sidebar layout.
    if (inGame && dungeonAlert.opacity > 0 && dungeonAlert.length > 0) {
        int width = dungeonAlert.length * fitW / COLS;
        int height = max(1, fitH / ROWS);
        int centerX = cx + (int)lroundf((dungeonAlert.x + 0.5f) * zoomW / COLS);
        int centerY = cy + (int)lroundf((dungeonAlert.y + 0.5f) * zoomH / ROWS);
        // These alerts belong to the player. The label's offset anchor may
        // leave the viewport while the player is still visible.
        int playerLeft = cx + mapToWindowX(player.loc.x) * zoomW / COLS;
        int playerRight = cx + (mapToWindowX(player.loc.x) + 1) * zoomW / COLS;
        int playerTop = cy + mapToWindowY(player.loc.y) * zoomH / ROWS;
        int playerBottom = cy + (mapToWindowY(player.loc.y) + 1) * zoomH / ROWS;
        if (playerLeft < screenW && playerRight > 0
                && playerTop < screenH && playerBottom > 0) {
            SDL_Rect rect = {clamp(centerX - width / 2, 0, screenW - width),
                             clamp(centerY - height / 2, 0, screenH - height), width, height};
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer,
                round(2.55 * dungeonAlert.background.red),
                round(2.55 * dungeonAlert.background.green),
                round(2.55 * dungeonAlert.background.blue),
                dungeonAlert.opacity * 255 / 100);
            SDL_RenderFillRect(renderer, &rect);
            // Match the existing flash: letters disappear halfway through the fade.
            int alpha = max(0, dungeonAlert.opacity * 2 - 100) * 255 / 100;
            for (int i = 0; i < numTextures; i++) SDL_SetTextureAlphaMod(Textures[i], alpha);
            renderTilesEx(renderer, dungeonAlert.tiles, dungeonAlert.length, 1,
                          rect.x, rect.y, width, height, false);
            for (int i = 0; i < numTextures; i++) SDL_SetTextureAlphaMod(Textures[i], 255);
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
        }
    }

    presentFrame(renderer, frameState);
}


/*
Creates or resizes the game window with the currently loaded font.
*/
void resizeWindow(int width, int height) {

    SDL_DisplayMode mode;
    if (SDL_GetCurrentDisplayMode(0, &mode) < 0) sdlfatal(__FILE__, __LINE__);

    // By default the window will have an aspect ratio of 16:10
    // and either 80% of monitor width or 80% of monitor height, whichever is smaller
    if (width < 0) width = min(mode.w * 8/10, mode.h * 8*16/(10*10));
    if (height < 0) height = width * 10/16;

    // go to fullscreen mode if the window is as big as the screen
    if (width >= mode.w && height >= mode.h) fullScreen = true;

    if (Win == NULL) {
        // create the window (--no-gpu also turns off HiDPI)
        Win = SDL_CreateWindow("Brogue",
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height,
            SDL_WINDOW_RESIZABLE | (softwareRendering ? 0 : SDL_WINDOW_ALLOW_HIGHDPI)
            | (fullScreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
        if (!Win) sdlfatal(__FILE__, __LINE__);

        // set its icon
        char filename[BROGUE_FILENAME_MAX];
        sprintf(filename, "%s/assets/icon.png", dataDirectory);
        SDL_Surface *icon = IMG_Load(filename);
        if (!icon) imgfatal(__FILE__, __LINE__);
        SDL_SetWindowIcon(Win, icon);
        SDL_FreeSurface(icon);
    }

    if (fullScreen) {
        if (!(SDL_GetWindowFlags(Win) & SDL_WINDOW_FULLSCREEN_DESKTOP)) {
            // switch to fullscreen mode
            if (SDL_SetWindowFullscreen(Win, SDL_WINDOW_FULLSCREEN_DESKTOP) < 0) sdlfatal(__FILE__, __LINE__);
        }
    } else {
        if (SDL_GetWindowFlags(Win) & SDL_WINDOW_FULLSCREEN_DESKTOP) {
            // switch to windowed mode
            if (SDL_SetWindowFullscreen(Win, 0) < 0) sdlfatal(__FILE__, __LINE__);
        } else {
            // what is the current size?
            SDL_GetWindowSize(Win, &windowWidth, &windowHeight);
            if (windowWidth != width || windowHeight != height) {
                // resize the window
                SDL_SetWindowSize(Win, width, height);
                SDL_RestoreWindow(Win);
            }
        }
    }

    SDL_GetWindowSize(Win, &windowWidth, &windowHeight);
    refreshScreen();
    updateScreen();
}


SDL_Surface *captureScreen(void) {
    if (!Win) return NULL;

    // get the renderer
    SDL_Renderer *renderer = SDL_GetRenderer(Win);
    if (!renderer) return NULL;

    // get its size
    int outputWidth, outputHeight;
    if (SDL_GetRendererOutputSize(renderer, &outputWidth, &outputHeight) < 0) sdlfatal(__FILE__, __LINE__);
    if (outputWidth == 0 || outputHeight == 0) return NULL;

    // take a screenshot
    SDL_Surface *screenshot = SDL_CreateRGBSurfaceWithFormat(0, outputWidth, outputHeight, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!screenshot) sdlfatal(__FILE__, __LINE__);
    if (SDL_RenderReadPixels(renderer, NULL, SDL_PIXELFORMAT_ARGB8888, screenshot->pixels, outputWidth * 4) < 0) sdlfatal(__FILE__, __LINE__);
    return screenshot;
}
