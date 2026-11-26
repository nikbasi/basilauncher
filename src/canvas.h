#pragma once

#include <Arduino.h>
#include <EInkDisplay.h>

// Logical portrait UI. FreeInk framebuffer is native landscape 960x540;
// canvas maps logical → physical with a 90° CW portrait transform
// (90° CW: phyX=ly, phyY=539-lx). Matches how the reader holds the T5
// (USB / home button at the bottom).
constexpr int kScreenW = 540;
constexpr int kScreenH = 960;

extern EInkDisplay display;

struct CanvasRect {
  int x = 0;
  int y = 0;
  int w = kScreenW;
  int h = kScreenH;
};

enum class CanvasRefreshIntent : uint8_t {
  InteractiveLocal,
  InteractiveViewport,
  Navigation,
  Progress,
  StaticQuality,
  Sleep,
};

void canvasBegin();
void canvasClear();
void canvasPresent(EInkDisplay::RefreshMode mode = EInkDisplay::HALF_REFRESH);
// Activity-aware presentation. Navigation chooses one FAST or HALF waveform;
// interactive rectangles use FAST and settle through canvasArmFullClean().
// Rectangles are logical portrait coordinates.
void canvasPresentFor(CanvasRefreshIntent intent, CanvasRect dirty = {});
// FAST refresh for a small chrome change in `changed` (logical portrait).
// Goes out full-frame only while the whole glass was last driven through the
// fast bank; otherwise only `changed` is refreshed, as a window.
void canvasPresentFastDelta(CanvasRect changed, uint32_t settleMs = 700);
// Paint is already in the 1-bit framebuffer. Queue a fast window and return
// without waiting for the waveform. A later call replaces one still waiting.
// With settle, a clean refresh follows shortly after; without it, only once
// the fast budget (canvasSetCleanEvery) is spent, like a full-frame page turn.
void canvasPresentWindowFast(CanvasRect dirty, bool settle = true);
// The framebuffer already shows this key inverted. Copy it now if the panel is
// idle, then the caller restores the buffer. The matching normal frame is
// pushed later and is not replaced by a text-field window.
bool canvasFlashInvertedKey(CanvasRect dirty);
void canvasArmKeyRestore(CanvasRect dirty);
// Full-screen clean after a pause. Re-tags white, so the top and bottom clear.
// A windowed scrub leaves those edges alone.
void canvasArmFullClean(uint32_t delayMs);
void canvasServiceRefresh();
// Touch is down or just lifted. Background settle cleans wait for a short
// quiet gap after this so they do not start under the next tap.
void canvasNoteInput();
// Wait until a queued refresh has finished. Call before a reboot or anything
// else that cuts the panel off mid-waveform.
void canvasWaitIdle();
// Feed the task watchdog from a long render or wait. A no-op on a task the
// watchdog does not watch (the Arduino loop task, by default), where
// esp_task_wdt_reset() would only log "task not found".
void feedTaskWatchdog();
void canvasCancelPendingClean();
// While held, a queued clean waits until the active gesture or text entry ends.
void canvasSetHoldCleanRefresh(bool hold);
void canvasRequestCleanRefresh();
// Request an idle clean only if visible fast work exists and no clean is queued.
bool canvasRequestIdleClean();
void canvasSetCleanEvery(int n);  // 1..30 full-screen-equivalents of FAST work
int canvasCleanEvery();

// Black → white flash so the next redraw/FULL can dig out ghosts that a plain
// clean bank would skip on already-white pixels.
void canvasNuclearFlash();

void canvasSetPixel(int x, int y, bool black);
void canvasFillRect(int x, int y, int w, int h, bool black);
// Column-major 1-bit image: column x is `stride` bytes, bit y set means black.
// Writes the portrait rectangle straight into the panel buffer.
void canvasBlitColumnBits(int destX, int destY, int width, int height, const uint8_t* bits, int stride);
void canvasDrawRect(int x, int y, int w, int h, bool black);
void canvasDrawRoundRect(int x, int y, int w, int h, int r, bool black);
void canvasFillRoundRect(int x, int y, int w, int h, int r, bool black);
// Flip the 1-bit pixels inside the same rounded shape canvasFillRoundRect paints.
void canvasInvertRoundRect(int x, int y, int w, int h, int r);
// True grayscale is reserved for stable/refined frames. Interactive FAST
// frames leave these pixels white, avoiding a high-churn 1-bit dither pattern.
void canvasFillGrayRect(int x, int y, int w, int h, bool light = true);
void canvasFillGrayRoundRect(int x, int y, int w, int h, int r, bool light = true);
void canvasDrawLine(int x0, int y0, int x1, int y1, bool black);

// UI text in JetBrains Mono bitmaps (src/ui_font.h). Every size follows the
// text-size setting: scale 0 is a caption (one step below body), 1 is body,
// 2 is a title, 3 is the splash. bold picks the bold face for scales 0 and 1.
// Text only inks its own pixels; the background under it is kept.
void canvasDrawString(int x, int y, const char* text, bool black = true, int scale = 1, bool bold = false);
int canvasTextWidth(const char* text, int scale = 1);
int canvasTextHeight(int scale = 1);
// Column-major 1-bit bitmap (ui_icons.h layout): (h + 7) / 8 bytes per column,
// bit 7 of a column's first byte is the top row. Only set bits are inked.
void canvasDrawColumnBitmap(int x, int y, int w, int h, const uint8_t* bits, bool black = true);

// Copy the current 1-bit frame into PSRAM. The viewer chips are drawn after this,
// so the copy stays a clean photo. Restore copies it back without freeing it.
bool canvasCaptureFrame();
void canvasReleaseCapture();
bool canvasHasCapture();
const uint8_t* canvasCapturedFrame();
size_t canvasCapturedBytes();
void canvasRestoreCapture();
// Drop grayscale masks so a restored black/white frame is not composited with old gray.
void canvasDiscardGray();

// UI text size: 0=Small, 1=Medium (default), 2=Large. Affects scale 1 and 2.
void canvasSetUiTextSize(int level);
int canvasUiTextSize();
int canvasCaptionCellW();
int canvasCaptionCellH();
int canvasBodyCellW();  // pixel width of one body glyph at current size
int canvasBodyCellH();

// Panel-native normalized touch (0..1 landscape) → portrait logical pixels.
void canvasTouchToLogical(float nx, float ny, int& x, int& y);
