#include "canvas.h"

#include "font8x16.h"
#include "sdk_requirements.h"
#include "ui_font.h"

#include <algorithm>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>

namespace {

constexpr int kPhysW = 960;
constexpr int kPhysH = 540;

// Portrait mapping: logical (lx,ly) on 540x960 → panel (px,py) on 960x540.
inline void toPhysical(int lx, int ly, int& px, int& py) {
  px = ly;
  py = (kPhysH - 1) - lx;
}

inline void setPhysPixel(uint8_t* fb, uint16_t wb, int px, int py, bool black) {
  if (px < 0 || py < 0 || px >= kPhysW || py >= kPhysH || !fb) return;
  const uint32_t idx = static_cast<uint32_t>(py) * wb + static_cast<uint32_t>(px / 8);
  const uint8_t mask = static_cast<uint8_t>(0x80 >> (px & 7));
  if (black) {
    fb[idx] = static_cast<uint8_t>(fb[idx] & ~mask);
  } else {
    fb[idx] = static_cast<uint8_t>(fb[idx] | mask);
  }
}

inline void setPlanePixel(uint8_t* plane, uint16_t wb, int px, int py, bool set) {
  if (!plane || px < 0 || py < 0 || px >= kPhysW || py >= kPhysH) return;
  const uint32_t idx = static_cast<uint32_t>(py) * wb + static_cast<uint32_t>(px / 8);
  const uint8_t mask = static_cast<uint8_t>(0x80 >> (px & 7));
  if (set) plane[idx] = static_cast<uint8_t>(plane[idx] | mask);
  else plane[idx] = static_cast<uint8_t>(plane[idx] & ~mask);
}

// Set or clear pixels [x0, x1) of one packed row; bit 7 of byte 0 is pixel 0.
inline void setRowBits(uint8_t* row, int x0, int x1, bool set) {
  if (!row || x0 >= x1) return;
  const int i0 = x0 >> 3;
  const int i1 = (x1 - 1) >> 3;
  uint8_t head = static_cast<uint8_t>(0xFFu >> (x0 & 7));
  const uint8_t tail = static_cast<uint8_t>(0xFFu << (7 - ((x1 - 1) & 7)));
  if (i0 == i1) head &= tail;
  row[i0] = set ? static_cast<uint8_t>(row[i0] | head) : static_cast<uint8_t>(row[i0] & ~head);
  if (i0 == i1) return;
  if (i1 > i0 + 1) memset(row + i0 + 1, set ? 0xFF : 0x00, static_cast<size_t>(i1 - i0 - 1));
  row[i1] = set ? static_cast<uint8_t>(row[i1] | tail) : static_cast<uint8_t>(row[i1] & ~tail);
}

// A logical rectangle is one contiguous span per panel row: logical column lx
// is panel row 539-lx and logical rows y..y+h are panel pixels y..y+h. Filling
// spans instead of single pixels is what keeps full-screen clears and big text
// off the critical path between a tap and its refresh.
void fillLogicalSpans(int x, int y, int w, int h, bool white, int lsb, int msb, uint8_t* fb, uint8_t* planeL,
                      uint8_t* planeM, uint16_t wb) {
  const int lx0 = std::max(0, x);
  const int lx1 = std::min(kPhysH, x + w);
  const int px0 = std::max(0, y);
  const int px1 = std::min(kPhysW, y + h);
  if (lx0 >= lx1 || px0 >= px1) return;
  for (int lx = lx0; lx < lx1; ++lx) {
    const uint32_t off = static_cast<uint32_t>((kPhysH - 1) - lx) * wb;
    setRowBits(fb + off, px0, px1, white);
    if (planeL) setRowBits(planeL + off, px0, px1, lsb != 0);
    if (planeM) setRowBits(planeM + off, px0, px1, msb != 0);
  }
}

}  // namespace

EInkDisplay display(-1, -1, -1, -1, -1, -1);

namespace {
int gCleanEvery = 3;
bool gHoldCleanRefresh = false;
int gUiTextSize = 1;  // 0=Small 10×20, 1=Medium 12×24, 2=Large 14×28
uint8_t* gGrayLsb = nullptr;
uint8_t* gGrayMsb = nullptr;
bool gGrayUsed = false;
uint32_t gGhostDebt = 0;
bool gCleanPending = false;
bool gForceClean = true;
uint32_t gCleanDueMs = 0;
uint32_t gLastInputMs = 0;
// A settle clean is one to two seconds of waveform the next tap has to wait
// out. Starting one under a finger that is about to tap again is what made the
// hub feel slow, so a settle waits for this much quiet after the last touch.
constexpr uint32_t kSettleQuietMs = 900;
// The panel rails park after every waveform. Once the glass has sat parked, a
// fast refresh comes up dirty: the pixels it skips as unchanged no longer
// match what the driver thinks they hold, and a header above a scrolling list
// greys. CrossInk (the aurora CrossPoint build, freeink-sdk 8cae731) answers
// with the rule kept here: the first fast push after this much quiet goes out
// as a clean frame instead, and pushes that follow it quickly stay fast.
constexpr uint32_t kPanelRestMs = 800;
uint32_t gLastPanelActiveMs = 0;

constexpr uint32_t kFullArea = static_cast<uint32_t>(kScreenW) * kScreenH;

enum class GlassState : uint8_t {
  FullClean,
  FullFast,
  WindowDirty,
};

GlassState gGlassState = GlassState::WindowDirty;

struct WindowJob {
  bool pending = false;
  bool settle = true;
  CanvasRect rect{};
};

WindowJob gFastJob;
WindowJob gKeyRestore;

const char* glassStateName() {
  switch (gGlassState) {
    case GlassState::FullClean: return "clean";
    case GlassState::FullFast: return "fast";
    case GlassState::WindowDirty: return "window";
  }
  return "unknown";
}

void notePanelActive() { gLastPanelActiveMs = millis(); }

bool panelRested() {
  if (display.windowRefreshBusy()) {
    notePanelActive();
    return false;
  }
  return millis() - gLastPanelActiveMs >= kPanelRestMs;
}

void addGhostDebt(uint32_t area) {
  gGhostDebt = std::min<uint32_t>(UINT32_MAX - area, gGhostDebt) + area;
}

bool fastBudgetSpent(uint32_t nextArea = 0) {
  const uint64_t debt = static_cast<uint64_t>(gGhostDebt) + nextArea;
  return debt >= static_cast<uint64_t>(kFullArea) * static_cast<uint32_t>(gCleanEvery);
}

void recordFullClean() {
  gGlassState = GlassState::FullClean;
  gGhostDebt = 0;
  gCleanPending = false;
  gForceClean = false;
}

void recordFullFast(uint32_t changedArea) {
  gGlassState = GlassState::FullFast;
  addGhostDebt(changedArea);
}

void armFullClean(uint32_t delayMs) {
  gCleanPending = true;
  gCleanDueMs = millis() + delayMs;
}

const char* intentName(CanvasRefreshIntent intent) {
  switch (intent) {
    case CanvasRefreshIntent::InteractiveLocal: return "local";
    case CanvasRefreshIntent::InteractiveViewport: return "viewport";
    case CanvasRefreshIntent::Navigation: return "navigation";
    case CanvasRefreshIntent::Progress: return "progress";
    case CanvasRefreshIntent::StaticQuality: return "quality";
    case CanvasRefreshIntent::Sleep: return "sleep";
  }
  return "unknown";
}

CanvasRect clippedRect(CanvasRect r) {
  if (r.x < 0) {
    r.w += r.x;
    r.x = 0;
  }
  if (r.y < 0) {
    r.h += r.y;
    r.y = 0;
  }
  if (r.x >= kScreenW || r.y >= kScreenH || r.w <= 0 || r.h <= 0) return {0, 0, 0, 0};
  if (r.w > kScreenW - r.x) r.w = kScreenW - r.x;
  if (r.h > kScreenH - r.y) r.h = kScreenH - r.y;
  return r;
}

CanvasRect toPhysicalRect(CanvasRect logical) {
  logical = clippedRect(logical);
  if (logical.w <= 0 || logical.h <= 0) return {0, 0, 0, 0};
  return {logical.y, kPhysH - logical.x - logical.w, logical.h, logical.w};
}

bool flushWindowJob() {
  if (!gFastJob.pending) return true;
  if (display.windowRefreshBusy()) return false;
  const CanvasRect native = toPhysicalRect(gFastJob.rect);
  if (native.w <= 0 || native.h <= 0) {
    gFastJob.pending = false;
    return true;
  }
  if (!display.displayWindowDeferred(native.x, native.y, native.w, native.h, EInkDisplay::FAST_REFRESH)) {
    return false;
  }
  notePanelActive();
  addGhostDebt(static_cast<uint32_t>(gFastJob.rect.w) * gFastJob.rect.h);
  gFastJob.pending = false;
  gGlassState = GlassState::WindowDirty;
  if (gFastJob.settle || fastBudgetSpent()) armFullClean(800);
  return true;
}

void clearGrayPlanes() {
  const size_t bytes = display.getBufferSize();
  if (gGrayLsb) memset(gGrayLsb, 0, bytes);
  if (gGrayMsb) memset(gGrayMsb, 0, bytes);
  gGrayUsed = false;
}

// Blocking: the frame is on the glass when this returns (sleep, quality).
// Deferred: queue it or report the panel busy (settle). PreferDeferred: queue
// it, or wait for the panel and refresh in place (navigation).
enum class CleanPush : uint8_t { Blocking, Deferred, PreferDeferred };

bool presentCleanFrame(const char* reason, CleanPush push = CleanPush::Blocking) {
  feedTaskWatchdog();
  const uint32_t started = millis();
  const bool gray = gGrayUsed && gGrayLsb && gGrayMsb && display.supportsGrayFrame();
  if (gray) display.copyGrayscaleBuffers(gGrayLsb, gGrayMsb);
  // The driver copies the frame before it returns, so the framebuffer is free
  // to redraw while a queued clean runs.
  bool queued = false;
  if (push != CleanPush::Blocking) {
    queued = display.displayFrameDeferred(EInkDisplay::HALF_REFRESH, gray);
    if (!queued && push == CleanPush::Deferred) return false;
  }
  if (!queued) {
    if (gray) display.displayGrayscaleFrame(EInkDisplay::HALF_REFRESH, false);
    else display.displayBuffer(EInkDisplay::HALF_REFRESH, false);
  }
  gFastJob.pending = false;
  gKeyRestore.pending = false;
  Serial.printf("[epd] intent=%s mode=%s gray=%d refresh=%lu ms debt=%lu state=%s\n", reason,
                queued ? "clean-queued" : "clean", gray ? 1 : 0, static_cast<unsigned long>(millis() - started),
                static_cast<unsigned long>(gGhostDebt), glassStateName());
  recordFullClean();
  notePanelActive();
  return true;
}
}  // namespace

void canvasBegin() {
  display.begin();
  const size_t bytes = display.getBufferSize();
  gGrayLsb = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  gGrayMsb = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!gGrayLsb || !gGrayMsb) {
    if (gGrayLsb) heap_caps_free(gGrayLsb);
    if (gGrayMsb) heap_caps_free(gGrayMsb);
    gGrayLsb = gGrayMsb = nullptr;
    Serial.println("[epd] grayscale masks unavailable; using black/white");
  }
  canvasClear();
}

void canvasClear() {
  display.clearScreen(0xFF);
  clearGrayPlanes();
}

void canvasRequestCleanRefresh() {
  gForceClean = true;
  armFullClean(0);
}

bool canvasRequestIdleClean() {
  if (gCleanPending || (gGhostDebt == 0 && gGlassState == GlassState::FullClean)) return false;
  canvasRequestCleanRefresh();
  return true;
}

void canvasSetCleanEvery(int n) {
  if (n < 1) n = 1;
  if (n > 30) n = 30;
  gCleanEvery = n;
}

int canvasCleanEvery() { return gCleanEvery; }

void canvasSetUiTextSize(int level) {
  if (level < 0) level = 0;
  if (level > 2) level = 2;
  gUiTextSize = level;
}

int canvasUiTextSize() { return gUiTextSize; }

int canvasBodyCellW() {
  switch (gUiTextSize) {
    case 0:
      return 10;
    case 2:
      return 14;
    default:
      return 12;
  }
}

int canvasBodyCellH() {
  switch (gUiTextSize) {
    case 0:
      return 20;
    case 2:
      return 28;
    default:
      return 24;
  }
}

int canvasTitleCellW() {
  switch (gUiTextSize) {
    case 0:
      return 16;
    case 2:
      return 20;
    default:
      return 18;
  }
}

int canvasTitleCellH() {
  switch (gUiTextSize) {
    case 0:
      return 32;
    case 2:
      return 40;
    default:
      return 36;
  }
}

void canvasPresent(EInkDisplay::RefreshMode mode) {
  gFastJob.pending = false;
  gKeyRestore.pending = false;
  feedTaskWatchdog();
  const uint32_t started = millis();
  const bool clean = mode != EInkDisplay::FAST_REFRESH;
  const bool gray = clean && gGrayUsed && gGrayLsb && gGrayMsb && display.supportsGrayFrame();
  if (gray) {
    display.copyGrayscaleBuffers(gGrayLsb, gGrayMsb);
    display.displayGrayscaleFrame(mode, false);
  } else {
    display.displayBuffer(mode, false);
  }
  Serial.printf("[epd] intent=direct mode=%s gray=%d refresh=%lu ms\n", clean ? "clean" : "fast",
                gray ? 1 : 0, static_cast<unsigned long>(millis() - started));
  if (clean) {
    recordFullClean();
  } else {
    recordFullFast(kFullArea);
  }
  notePanelActive();
}

void canvasPresentFastDelta(CanvasRect changed, uint32_t settleMs) {
  changed = clippedRect(changed);
  if (changed.w <= 0 || changed.h <= 0) return;
  const uint32_t area = static_cast<uint32_t>(changed.w) * changed.h;
  if (gForceClean) {
    // A scrub is already on its way and will carry this change.
    armFullClean(settleMs);
    Serial.printf("[epd] intent=delta mode=defer area=%lu debt=%lu state=%s due=%lu\n",
                  static_cast<unsigned long>(area), static_cast<unsigned long>(gGhostDebt), glassStateName(),
                  static_cast<unsigned long>(settleMs));
    return;
  }
  feedTaskWatchdog();
  const uint32_t started = millis();
  // Panel_EPD skips a pixel only when its new request, LUT bank offset
  // included, matches the last one. After a clean push (another bank) or
  // window pushes (part of the glass on another bank), a full-frame FAST
  // mismatches nearly every pixel and re-drives the whole screen through the
  // fast bank -- seconds after a clean page landed, that turns it grey. Only
  // a glass the fast bank drove last takes the full-frame diff.
  const bool full = gGlassState == GlassState::FullFast;
  if (full) {
    display.displayBuffer(EInkDisplay::FAST_REFRESH, false);
    recordFullFast(area);
  } else {
    const CanvasRect native = toPhysicalRect(changed);
    display.displayWindow(native.x, native.y, native.w, native.h, false);
    addGhostDebt(area);
    gGlassState = GlassState::WindowDirty;
  }
  notePanelActive();
  if (fastBudgetSpent()) armFullClean(settleMs);
  Serial.printf("[epd] intent=delta mode=%s area=%lu refresh=%lu ms debt=%lu state=%s clean=%d\n",
                full ? "fast" : "fast-window", static_cast<unsigned long>(area),
                static_cast<unsigned long>(millis() - started), static_cast<unsigned long>(gGhostDebt),
                glassStateName(), gCleanPending ? 1 : 0);
}

void canvasPresentFor(CanvasRefreshIntent intent, CanvasRect dirty) {
  gFastJob.pending = false;
  gKeyRestore.pending = false;
  dirty = clippedRect(dirty);
  if (dirty.w <= 0 || dirty.h <= 0) return;

  if (intent == CanvasRefreshIntent::StaticQuality || intent == CanvasRefreshIntent::Sleep) {
    presentCleanFrame(intentName(intent));
    return;
  }

  const CanvasRect native = toPhysicalRect(dirty);
  const bool full = dirty.x == 0 && dirty.y == 0 && dirty.w == kScreenW && dirty.h == kScreenH;
  const uint32_t area = static_cast<uint32_t>(dirty.w) * dirty.h;
  const bool navigation = full && intent == CanvasRefreshIntent::Navigation;
  const bool cleanNavigation = navigation &&
                               (gForceClean || gCleanPending || gGlassState == GlassState::WindowDirty ||
                                gGrayUsed || fastBudgetSpent(area) || panelRested());
  feedTaskWatchdog();
  const uint32_t started = millis();
  if (cleanNavigation) {
    presentCleanFrame(intentName(intent), CleanPush::PreferDeferred);
    return;
  } else if (full) {
    display.displayBuffer(EInkDisplay::FAST_REFRESH, false);
    recordFullFast(area);
  } else {
    display.displayWindow(native.x, native.y, native.w, native.h, false);
    addGhostDebt(area);
    gGlassState = GlassState::WindowDirty;
  }
  notePanelActive();
  const uint32_t elapsed = millis() - started;

  uint32_t settleMs = 700;
  switch (intent) {
    case CanvasRefreshIntent::InteractiveLocal: settleMs = 1800; break;
    case CanvasRefreshIntent::InteractiveViewport: settleMs = 800; break;
    case CanvasRefreshIntent::Navigation: settleMs = 650; break;
    case CanvasRefreshIntent::Progress: settleMs = 2000; break;
    default: break;
  }
  const bool scheduleClean = !navigation && (!full || gForceClean || fastBudgetSpent());
  if (scheduleClean) armFullClean(gForceClean ? 200 : settleMs);
  Serial.printf(
      "[epd] intent=%s mode=fast logical=%d,%d %dx%d native=%d,%d %dx%d refresh=%lu ms debt=%lu state=%s "
      "clean=%d due=%lu\n",
      intentName(intent), dirty.x, dirty.y, dirty.w, dirty.h, native.x, native.y, native.w, native.h,
      static_cast<unsigned long>(elapsed), static_cast<unsigned long>(gGhostDebt), glassStateName(),
      scheduleClean ? 1 : 0, static_cast<unsigned long>(scheduleClean ? (gForceClean ? 200 : settleMs) : 0));
}

void canvasPresentWindowFast(CanvasRect dirty, bool settle) {
  dirty = clippedRect(dirty);
  if (dirty.w <= 0 || dirty.h <= 0) return;
  // A scroll that starts on a rested panel opens with one clean frame (queued,
  // so touch keeps flowing); the steps right behind it stay fast windows.
  if (!settle && !gFastJob.pending && panelRested()) {
    presentCleanFrame("rested", CleanPush::PreferDeferred);
    return;
  }
  // The newest frame wins. A full-screen settle queued for the previous
  // screen would flash over this interaction, so drop it.
  gCleanPending = false;
  gForceClean = false;
  gGlassState = GlassState::WindowDirty;
  gFastJob.pending = true;
  gFastJob.settle = settle;
  gFastJob.rect = dirty;
  flushWindowJob();
}

bool canvasFlashInvertedKey(CanvasRect dirty) {
  dirty = clippedRect(dirty);
  if (dirty.w <= 0 || dirty.h <= 0) return false;
  if (display.windowRefreshBusy() || gFastJob.pending) return false;
  const bool sameKey = gKeyRestore.pending && gKeyRestore.rect.x == dirty.x && gKeyRestore.rect.y == dirty.y &&
                       gKeyRestore.rect.w == dirty.w && gKeyRestore.rect.h == dirty.h;
  if (gKeyRestore.pending && !sameKey) {
    gFastJob.pending = true;
    gFastJob.settle = true;
    gFastJob.rect = gKeyRestore.rect;
    if (!flushWindowJob()) {
      gFastJob.pending = false;
      return false;
    }
    gKeyRestore.pending = false;
    if (display.windowRefreshBusy()) return false;
  }
  gFastJob.pending = true;
  gFastJob.settle = true;
  gFastJob.rect = dirty;
  if (!flushWindowJob()) {
    gFastJob.pending = false;
    return false;
  }
  return true;
}

void canvasArmKeyRestore(CanvasRect dirty) {
  dirty = clippedRect(dirty);
  if (dirty.w <= 0 || dirty.h <= 0) return;
  gKeyRestore.pending = true;
  gKeyRestore.rect = dirty;
}

void canvasArmFullClean(uint32_t delayMs) { armFullClean(delayMs); }

void canvasServiceRefresh() {
  flushWindowJob();
  if (gKeyRestore.pending && !gFastJob.pending && !display.windowRefreshBusy()) {
    gFastJob.pending = true;
    gFastJob.settle = true;
    gFastJob.rect = gKeyRestore.rect;
    if (flushWindowJob()) gKeyRestore.pending = false;
    else gFastJob.pending = false;
  }
  if (gFastJob.pending || display.windowRefreshBusy()) {
    notePanelActive();
    return;
  }
  if (!gCleanPending || gHoldCleanRefresh) return;
  if (static_cast<int32_t>(millis() - gCleanDueMs) < 0) return;
  // An explicit scrub goes now; a background settle waits for the finger.
  if (!gForceClean && millis() - gLastInputMs < kSettleQuietMs) return;
  presentCleanFrame("settle", CleanPush::Deferred);
}

void canvasNoteInput() { gLastInputMs = millis(); }

void feedTaskWatchdog() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
}

void canvasWaitIdle() {
  while (display.windowRefreshBusy()) {
    feedTaskWatchdog();
    delay(5);
  }
}

void canvasCancelPendingClean() {
  gCleanPending = false;
  gForceClean = false;
}

void canvasSetHoldCleanRefresh(bool hold) {
  gHoldCleanRefresh = hold;
  if (!hold && gCleanPending && static_cast<int32_t>(millis() - gCleanDueMs) >= 0) {
    gCleanDueMs = millis();
  }
}

void canvasNuclearFlash() {
  gHoldCleanRefresh = false;
  // Drive every pixel off white through the fast bank, then scrub toward white.
  clearGrayPlanes();
  display.clearScreen(0x00);
  canvasPresent(EInkDisplay::FAST_REFRESH);
  display.clearScreen(0xFF);
  canvasPresent(EInkDisplay::HALF_REFRESH);
}

void canvasSetPixel(int x, int y, bool black) {
  uint8_t* fb = display.getFrameBuffer();
  if (!fb) return;
  int px = 0, py = 0;
  toPhysical(x, y, px, py);
  const uint16_t wb = display.getDisplayWidthBytes();
  setPhysPixel(fb, wb, px, py, black);
  setPlanePixel(gGrayLsb, wb, px, py, false);
  setPlanePixel(gGrayMsb, wb, px, py, false);
}

void canvasFillRect(int x, int y, int w, int h, bool black) {
  if (w <= 0 || h <= 0) return;
  uint8_t* fb = display.getFrameBuffer();
  if (!fb) return;
  fillLogicalSpans(x, y, w, h, !black, 0, 0, fb, gGrayLsb, gGrayMsb, display.getDisplayWidthBytes());
}

namespace {

uint8_t takePackedBits(const uint8_t* src, int stride, int bit, int n) {
  const int i = bit >> 3;
  const int off = bit & 7;
  const uint16_t hi = (src && i >= 0 && i < stride) ? src[i] : 0;
  const uint16_t lo = (src && i + 1 >= 0 && i + 1 < stride) ? src[i + 1] : 0;
  const uint16_t window = static_cast<uint16_t>((hi << 8) | lo);
  const int shift = 16 - off - n;
  if (shift < 0 || n <= 0 || n > 8) return 0;
  return static_cast<uint8_t>((window >> shift) & ((1u << n) - 1));
}

// Source bit 1 is black. The panel buffer stores black as a clear bit.
void depositInverted(uint8_t* row, uint8_t* grayL, uint8_t* grayM, int x, uint8_t chunk, int n) {
  const int dOff = x & 7;
  const int shift = 8 - dOff - n;
  const uint8_t mask = static_cast<uint8_t>(((1u << n) - 1) << shift);
  const uint8_t placed = static_cast<uint8_t>(chunk << shift);
  const uint8_t inverted = static_cast<uint8_t>((~placed) & mask);
  uint8_t& b = row[x >> 3];
  b = static_cast<uint8_t>((b & static_cast<uint8_t>(~mask)) | inverted);
  if (grayL) grayL[x >> 3] = static_cast<uint8_t>(grayL[x >> 3] & static_cast<uint8_t>(~mask));
  if (grayM) grayM[x >> 3] = static_cast<uint8_t>(grayM[x >> 3] & static_cast<uint8_t>(~mask));
}

}  // namespace

void canvasBlitColumnBits(int destX, int destY, int width, int height, const uint8_t* bits, int stride) {
  if (!bits || width <= 0 || height <= 0 || stride <= 0) return;
  uint8_t* fb = display.getFrameBuffer();
  if (!fb) return;
  const uint16_t wb = display.getDisplayWidthBytes();
  const int xEnd = destX + width;
  for (int lx = destX; lx < xEnd; ++lx) {
    if (((lx - destX) & 31) == 0) feedTaskWatchdog();
    int px0 = 0, py = 0;
    toPhysical(lx, destY, px0, py);
    if (py < 0 || py >= kPhysH) continue;
    uint8_t* row = fb + static_cast<uint32_t>(py) * wb;
    uint8_t* grayL = gGrayLsb ? gGrayLsb + static_cast<uint32_t>(py) * wb : nullptr;
    uint8_t* grayM = gGrayMsb ? gGrayMsb + static_cast<uint32_t>(py) * wb : nullptr;
    const uint8_t* col = bits + static_cast<size_t>(lx - destX) * stride;
    int srcBit = 0;
    int x = px0;
    int left = height;
    while (left > 0 && x < kPhysW) {
      if (x < 0) {
        const int skip = -x;
        srcBit += skip;
        left -= skip;
        x = 0;
        continue;
      }
      const int sOff = srcBit & 7;
      const int dOff = x & 7;
      int n = 8 - sOff;
      if (n > 8 - dOff) n = 8 - dOff;
      if (n > left) n = left;
      if (n <= 0) break;
      if ((x >> 3) >= wb) break;
      depositInverted(row, grayL, grayM, x, takePackedBits(col, stride, srcBit, n), n);
      x += n;
      srcBit += n;
      left -= n;
    }
  }
}

void canvasFillGrayRect(int x, int y, int w, int h, bool light) {
  if (w <= 0 || h <= 0 || !gGrayLsb || !gGrayMsb) return;
  uint8_t* fb = display.getFrameBuffer();
  if (!fb) return;
  gGrayUsed = true;
  fillLogicalSpans(x, y, w, h, true, light ? 0 : 1, light ? 1 : 0, fb, gGrayLsb, gGrayMsb,
                   display.getDisplayWidthBytes());
}

void canvasDrawRect(int x, int y, int w, int h, bool black) {
  if (w <= 0 || h <= 0) return;
  canvasFillRect(x, y, w, 1, black);
  canvasFillRect(x, y + h - 1, w, 1, black);
  canvasFillRect(x, y, 1, h, black);
  canvasFillRect(x + w - 1, y, 1, h, black);
}

void canvasDrawRoundRect(int x, int y, int w, int h, int r, bool black) {
  if (r <= 0 || r * 2 >= w || r * 2 >= h) {
    canvasDrawRect(x, y, w, h, black);
    return;
  }
  canvasFillRect(x + r, y, w - 2 * r, 1, black);
  canvasFillRect(x + r, y + h - 1, w - 2 * r, 1, black);
  canvasFillRect(x, y + r, 1, h - 2 * r, black);
  canvasFillRect(x + w - 1, y + r, 1, h - 2 * r, black);
  int f = 1 - r, ddfx = 1, ddfy = -2 * r, cx = 0, cy = r;
  while (cx < cy) {
    if (f >= 0) {
      cy--;
      ddfy += 2;
      f += ddfy;
    }
    cx++;
    ddfx += 2;
    f += ddfx;
    canvasSetPixel(x + r - cx, y + r - cy, black);
    canvasSetPixel(x + r - cy, y + r - cx, black);
    canvasSetPixel(x + w - 1 - r + cx, y + r - cy, black);
    canvasSetPixel(x + w - 1 - r + cy, y + r - cx, black);
    canvasSetPixel(x + r - cx, y + h - 1 - r + cy, black);
    canvasSetPixel(x + r - cy, y + h - 1 - r + cx, black);
    canvasSetPixel(x + w - 1 - r + cx, y + h - 1 - r + cy, black);
    canvasSetPixel(x + w - 1 - r + cy, y + h - 1 - r + cx, black);
  }
}

namespace {

bool roundContains(int lx, int ly, int w, int h, int r) {
  if (lx < 0 || ly < 0 || lx >= w || ly >= h) return false;
  if (r <= 0 || r * 2 >= w || r * 2 >= h) return true;
  if (lx >= r && lx < w - r) return true;
  if (ly >= r && ly < h - r) return true;
  const int dx = lx < r ? (r - 1) - lx : lx - (w - r);
  const int dy = ly < r ? (r - 1) - ly : ly - (h - r);
  return dx >= 0 && dy >= 0 && dx * dx + dy * dy <= r * r;
}

bool pixelBlack(const uint8_t* fb, uint16_t wb, int px, int py) {
  const uint32_t idx = static_cast<uint32_t>(py) * wb + static_cast<uint32_t>(px / 8);
  const uint8_t mask = static_cast<uint8_t>(0x80 >> (px & 7));
  return (fb[idx] & mask) == 0;
}

}  // namespace

void canvasInvertRoundRect(int x, int y, int w, int h, int r) {
  if (w <= 0 || h <= 0) return;
  uint8_t* fb = display.getFrameBuffer();
  if (!fb) return;
  const uint16_t wb = display.getDisplayWidthBytes();
  for (int ly = 0; ly < h; ++ly) {
    if ((ly & 31) == 0) feedTaskWatchdog();
    for (int lx = 0; lx < w; ++lx) {
      if (!roundContains(lx, ly, w, h, r)) continue;
      int px = 0, py = 0;
      toPhysical(x + lx, y + ly, px, py);
      if (px < 0 || py < 0 || px >= kPhysW || py >= kPhysH) continue;
      setPhysPixel(fb, wb, px, py, !pixelBlack(fb, wb, px, py));
      setPlanePixel(gGrayLsb, wb, px, py, false);
      setPlanePixel(gGrayMsb, wb, px, py, false);
    }
  }
}

void canvasFillRoundRect(int x, int y, int w, int h, int r, bool black) {
  if (w <= 0 || h <= 0) return;
  if (r <= 0 || r * 2 >= w || r * 2 >= h) {
    canvasFillRect(x, y, w, h, black);
    return;
  }
  canvasFillRect(x + r, y, w - 2 * r, h, black);
  canvasFillRect(x, y + r, r, h - 2 * r, black);
  canvasFillRect(x + w - r, y + r, r, h - 2 * r, black);
  for (int dy = 0; dy < r; ++dy) {
    for (int dx = 0; dx < r; ++dx) {
      if (dx * dx + dy * dy <= r * r) {
        canvasSetPixel(x + r - 1 - dx, y + r - 1 - dy, black);
        canvasSetPixel(x + w - r + dx, y + r - 1 - dy, black);
        canvasSetPixel(x + r - 1 - dx, y + h - r + dy, black);
        canvasSetPixel(x + w - r + dx, y + h - r + dy, black);
      }
    }
  }
}

void canvasFillGrayRoundRect(int x, int y, int w, int h, int r, bool light) {
  if (w <= 0 || h <= 0) return;
  if (r <= 0 || r * 2 >= w || r * 2 >= h) {
    canvasFillGrayRect(x, y, w, h, light);
    return;
  }
  canvasFillGrayRect(x + r, y, w - 2 * r, h, light);
  canvasFillGrayRect(x, y + r, r, h - 2 * r, light);
  canvasFillGrayRect(x + w - r, y + r, r, h - 2 * r, light);
  for (int dy = 0; dy < r; ++dy) {
    for (int dx = 0; dx < r; ++dx) {
      if (dx * dx + dy * dy <= r * r) {
        canvasFillGrayRect(x + r - 1 - dx, y + r - 1 - dy, 1, 1, light);
        canvasFillGrayRect(x + w - r + dx, y + r - 1 - dy, 1, 1, light);
        canvasFillGrayRect(x + r - 1 - dx, y + h - r + dy, 1, 1, light);
        canvasFillGrayRect(x + w - r + dx, y + h - r + dy, 1, 1, light);
      }
    }
  }
}

void canvasDrawLine(int x0, int y0, int x1, int y1, bool black) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  for (;;) {
    canvasSetPixel(x0, y0, black);
    if (x0 == x1 && y0 == y1) break;
    const int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

int canvasCaptionCellW() { return gUiTextSize >= 2 ? 12 : 10; }
int canvasCaptionCellH() { return gUiTextSize >= 2 ? 24 : 20; }

int canvasTextHeight(int scale) {
  if (scale <= 0) return canvasCaptionCellH();
  if (scale == 1) return canvasBodyCellH();
  if (scale == 2) return canvasTitleCellH();
  return kFont8x16H * scale;
}

int canvasTextWidth(const char* text, int scale) {
  if (!text) return 0;
  int n = 0;
  for (const char* p = text; *p && *p != '\n'; ++p) ++n;
  if (scale <= 0) return n * canvasCaptionCellW();
  if (scale == 1) return n * canvasBodyCellW();
  if (scale == 2) return n * canvasTitleCellW();
  return n * kFont8x16W * scale;
}

namespace {

const UiFont* uiFontFor(int scale, bool bold) {
  // Captions are the body face one size down, so secondary text reads as
  // secondary at every text-size setting.
  if (scale <= 0) {
    if (gUiTextSize >= 2) return bold ? &kUiBold12 : &kUiBody12;
    return bold ? &kUiBold10 : &kUiBody10;
  }
  if (scale == 1) {
    switch (gUiTextSize) {
      case 0: return bold ? &kUiBold10 : &kUiBody10;
      case 2: return bold ? &kUiBold14 : &kUiBody14;
      default: return bold ? &kUiBold12 : &kUiBody12;
    }
  }
  if (scale == 2) {
    switch (gUiTextSize) {
      case 0: return &kUiTitle16;
      case 2: return &kUiTitle20;
      default: return &kUiTitle18;
    }
  }
  if (scale == 3) return &kUiSplash24;
  return nullptr;
}

// Ink one glyph byte (8 pixels down a logical column) into its panel row.
// Only set bits are written, so text keeps whatever background is under it.
inline void inkColumnByte(uint8_t* row, uint8_t* grayL, uint8_t* grayM, int px, uint8_t bits, bool black) {
  if (px >= 0 && px + 8 <= kPhysW) {
    const int i = px >> 3;
    const int off = px & 7;
    const uint8_t hi = static_cast<uint8_t>(bits >> off);
    const uint8_t lo = off ? static_cast<uint8_t>(bits << (8 - off)) : 0;
    if (black) row[i] = static_cast<uint8_t>(row[i] & ~hi);
    else row[i] = static_cast<uint8_t>(row[i] | hi);
    if (grayL) grayL[i] = static_cast<uint8_t>(grayL[i] & ~hi);
    if (grayM) grayM[i] = static_cast<uint8_t>(grayM[i] & ~hi);
    if (!lo) return;
    if (black) row[i + 1] = static_cast<uint8_t>(row[i + 1] & ~lo);
    else row[i + 1] = static_cast<uint8_t>(row[i + 1] | lo);
    if (grayL) grayL[i + 1] = static_cast<uint8_t>(grayL[i + 1] & ~lo);
    if (grayM) grayM[i + 1] = static_cast<uint8_t>(grayM[i + 1] & ~lo);
    return;
  }
  for (int b = 0; b < 8; ++b) {
    const int p = px + b;
    if (!(bits & (0x80u >> b)) || p < 0 || p >= kPhysW) continue;
    const uint8_t mask = static_cast<uint8_t>(0x80u >> (p & 7));
    if (black) row[p >> 3] = static_cast<uint8_t>(row[p >> 3] & ~mask);
    else row[p >> 3] = static_cast<uint8_t>(row[p >> 3] | mask);
    if (grayL) grayL[p >> 3] = static_cast<uint8_t>(grayL[p >> 3] & ~mask);
    if (grayM) grayM[p >> 3] = static_cast<uint8_t>(grayM[p >> 3] & ~mask);
  }
}

// A logical glyph column is a run of one panel row, so each column is `stride`
// byte writes rather than a call per pixel.
void drawUiGlyph(const UiFont& font, int x, int y, char ch, bool black) {
  uint8_t* fb = display.getFrameBuffer();
  if (!fb) return;
  const uint16_t wb = display.getDisplayWidthBytes();
  if (ch < kUiFontFirst || ch > kUiFontLast) ch = '?';
  const uint8_t* glyph = font.bits + static_cast<size_t>(ch - kUiFontFirst) * font.cellW * font.stride;
  for (int col = 0; col < font.cellW; ++col) {
    const int lx = x + col;
    if (lx < 0 || lx >= kPhysH) continue;
    const uint32_t off = static_cast<uint32_t>((kPhysH - 1) - lx) * wb;
    uint8_t* grayL = gGrayLsb ? gGrayLsb + off : nullptr;
    uint8_t* grayM = gGrayMsb ? gGrayMsb + off : nullptr;
    const uint8_t* bits = glyph + col * font.stride;
    for (int k = 0; k < font.stride; ++k) {
      const uint8_t b = pgm_read_byte(&bits[k]);
      if (b) inkColumnByte(fb + off, grayL, grayM, y + k * 8, b, black);
    }
  }
}

}  // namespace

void canvasDrawColumnBitmap(int x, int y, int w, int h, const uint8_t* bits, bool black) {
  uint8_t* fb = display.getFrameBuffer();
  if (!fb || !bits || w <= 0 || h <= 0) return;
  const uint16_t wb = display.getDisplayWidthBytes();
  const int stride = (h + 7) / 8;
  for (int col = 0; col < w; ++col, bits += stride) {
    const int lx = x + col;
    if (lx < 0 || lx >= kPhysH) continue;
    const uint32_t off = static_cast<uint32_t>((kPhysH - 1) - lx) * wb;
    uint8_t* grayL = gGrayLsb ? gGrayLsb + off : nullptr;
    uint8_t* grayM = gGrayMsb ? gGrayMsb + off : nullptr;
    for (int k = 0; k < stride; ++k) {
      const uint8_t b = pgm_read_byte(&bits[k]);
      if (b) inkColumnByte(fb + off, grayL, grayM, y + k * 8, b, black);
    }
  }
}

void canvasDrawString(int x, int y, const char* text, bool black, int scale, bool bold) {
  if (!text) return;
  if (const UiFont* font = uiFontFor(scale < 0 ? 0 : scale, bold && scale <= 1)) {
    const int rowGap = scale <= 2 ? 2 : scale;
    int cx = x;
    for (const char* p = text; *p; ++p) {
      if (*p == '\n') {
        cx = x;
        y += font->cellH + rowGap;
        continue;
      }
      if (*p != ' ') drawUiGlyph(*font, cx, y, *p, black);
      cx += font->cellW;
    }
    return;
  }
  if (scale < 1) scale = 1;
  int cellW = kFont8x16W * scale;
  int cellH = kFont8x16H * scale;
  int rowGap = scale;
  if (scale <= 1) {
    cellW = canvasBodyCellW();
    cellH = canvasBodyCellH();
    rowGap = 2;
  } else if (scale == 2) {
    cellW = canvasTitleCellW();
    cellH = canvasTitleCellH();
    rowGap = 2;
  }
  int cx = x;
  for (const char* p = text; *p; ++p) {
    if (*p == '\n') {
      cx = x;
      y += cellH + rowGap;
      continue;
    }
    char ch = *p;
    if (ch < kFont8x16First || ch > kFont8x16Last) ch = '?';
    const uint8_t* glyph = &kFont8x16[(ch - kFont8x16First) * kFont8x16H];
    for (int row = 0; row < kFont8x16H; ++row) {
      const uint8_t bits = pgm_read_byte(&glyph[row]);
      const int y0 = y + (row * cellH) / kFont8x16H;
      const int y1 = y + ((row + 1) * cellH) / kFont8x16H;
      const int ph = std::max(1, y1 - y0);
      for (int col = 0; col < kFont8x16W; ++col) {
        if (!(bits & (0x80u >> col))) continue;
        const int x0 = cx + (col * cellW) / kFont8x16W;
        const int x1 = cx + ((col + 1) * cellW) / kFont8x16W;
        const int pw = std::max(1, x1 - x0);
        if (pw == 1 && ph == 1) canvasSetPixel(x0, y0, black);
        else canvasFillRect(x0, y0, pw, ph, black);
        if (bold && scale <= 1) {
          if (ph == 1) canvasSetPixel(x0 + pw, y0, black);
          else canvasFillRect(x0 + pw, y0, 1, ph, black);
        }
      }
    }
    cx += cellW;
  }
}

namespace {
uint8_t* gCapture = nullptr;
size_t gCaptureBytes = 0;
}  // namespace

bool canvasCaptureFrame() {
  canvasReleaseCapture();
  uint8_t* fb = display.getFrameBuffer();
  const size_t n = display.getBufferSize();
  if (!fb || n == 0) return false;
  gCapture = static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!gCapture) gCapture = static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_8BIT));
  if (!gCapture) return false;
  memcpy(gCapture, fb, n);
  gCaptureBytes = n;
  return true;
}

void canvasReleaseCapture() {
  if (gCapture) heap_caps_free(gCapture);
  gCapture = nullptr;
  gCaptureBytes = 0;
}

bool canvasHasCapture() { return gCapture != nullptr && gCaptureBytes > 0; }

const uint8_t* canvasCapturedFrame() { return gCapture; }

size_t canvasCapturedBytes() { return gCaptureBytes; }

void canvasRestoreCapture() {
  uint8_t* fb = display.getFrameBuffer();
  if (!fb || !gCapture || gCaptureBytes != display.getBufferSize()) return;
  memcpy(fb, gCapture, gCaptureBytes);
  clearGrayPlanes();
}

void canvasDiscardGray() { clearGrayPlanes(); }

void canvasTouchToLogical(float nx, float ny, int& x, int& y) {
  // Inverse of portrait tap mapping.
  const int px = static_cast<int>(nx * static_cast<float>(kPhysW - 1) + 0.5f);
  const int py = static_cast<int>(ny * static_cast<float>(kPhysH - 1) + 0.5f);
  x = (kPhysH - 1) - py;
  y = px;
}
