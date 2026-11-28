#include "SakuraHomeActivity.h"

#include <Bitmap.h>
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "ThcraftHomeWidgets.h"
#include "components/UITheme.h"
#include "components/themes/thcraft/ThcraftTheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {

constexpr fui::ActionId TOUCH_ACTION = 1;
// Positions below are for the 480x800 pictures. A smaller set is the same
// picture scaled to a shorter screen, so they scale by height / 800.
constexpr int ART_WIDTH = 480;
constexpr int ART_HEIGHT = 800;
// A screen up to this much shorter (the 528x792 X3) loses rows from the
// picture's blank bottom strip, where the button hints go.
constexpr int ART_MAX_CROP = 8;

struct ArtSet {
  int16_t height;
  const char* dir;
};
// Picture sets on the SD card, largest first. Keep in sync with SIZES in
// scripts/generate_sakura_theme.py. 768 is for the 552x768 EEGO A4.
constexpr ArtSet ART_SETS[] = {{800, "/themes/sakura"}, {768, "/themes/sakura/768"}};
// Night mode pictures, in this folder inside each set's folder. Keep in sync
// with NIGHT_FOLDER in the script.
constexpr char NIGHT_FOLDER[] = "/night";

constexpr int PETAL_FRAMES = 3;
// How long a tapped sign stays on screen, after its refresh, before it opens.
constexpr unsigned long TAP_LOOK_MS = 300;
constexpr int LABEL_PADDING = 4;
constexpr int FOCUS_INSET = 3;
constexpr int FOCUS_RADIUS = 6;

struct Box {
  int16_t x, y, width, height;
};

// Inner white area of each sign in the picture, in Sign order. Keep in sync
// with SIGNS in scripts/generate_sakura_theme.py, which checks them.
constexpr Box SIGNS[] = {{43, 206, 105, 51}, {338, 213, 106, 49}, {26, 375, 107, 50}, {358, 443, 106, 50},
                         {53, 625, 99, 49},  {180, 653, 115, 55}, {328, 627, 106, 51}};
// Header area inside the picture's header box; its contents are centered vertically.
constexpr Box HEADER{16, 6, 448, 70};
constexpr int HEADER_GAP = 12;
// Area for the missing-pictures message, between the signs.
constexpr Box MESSAGE{60, 280, 360, 80};

// Picture per focused sign, in Sign order; "center" when none is focused.
constexpr const char* POSES[] = {"up-left", "up-right", "left", "right", "down-left", "down", "down-right"};
constexpr const char* NO_FOCUS_POSE = "center";
// Up and Down follow the picture; Left and Right step through Sign order.
constexpr int8_t UP[] = {0, 1, 0, 1, 2, 3, 3};
constexpr int8_t DOWN[] = {2, 3, 4, 6, 4, 5, 6};

static_assert(sizeof(SIGNS) / sizeof(SIGNS[0]) == 7 && sizeof(POSES) / sizeof(POSES[0]) == 7 && sizeof(UP) == 7 &&
              sizeof(DOWN) == 7);

// A 480x800 position or length on pictures `height` pixels tall.
int fit(const int value, const int height) { return value * height / ART_HEIGHT; }

Rect at(const Box& box, const int originX, const int originY, const int height) {
  return Rect{originX + fit(box.x, height), originY + fit(box.y, height), fit(box.width, height),
              fit(box.height, height)};
}

fui::Rect toFui(const Rect& r) {
  return fui::Rect{static_cast<int16_t>(r.x), static_cast<int16_t>(r.y), static_cast<int16_t>(r.width),
                   static_cast<int16_t>(r.height)};
}

int originX(const GfxRenderer& renderer, const int height) {
  return (renderer.getScreenWidth() - fit(ART_WIDTH, height)) / 2;
}
int originY(const GfxRenderer& renderer, const int height) {
  return std::max(0, (renderer.getScreenHeight() - height) / 2);
}

// The largest picture set the panel can show, or nullptr. Home is always
// portrait, but a reader going home may still be in landscape.
const ArtSet* artSetFor(const GfxRenderer& renderer) {
  const int width = std::min(renderer.getDisplayWidth(), renderer.getDisplayHeight());
  const int height = std::max(renderer.getDisplayWidth(), renderer.getDisplayHeight());
  for (const ArtSet& set : ART_SETS) {
    if (width >= fit(ART_WIDTH, set.height) && height >= set.height - ART_MAX_CROP) return &set;
  }
  return nullptr;
}

}  // namespace

SakuraHomeActivity::SakuraHomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                       const HomeMenuItem initialMenuItem, const bool cleanInitialRefresh)
    : Activity("Home", renderer, mappedInput),
      UiAppHost(renderer),
      artDir(ART_SETS[0].dir),
      initialMenuItem(initialMenuItem),
      cleanInitialRefresh(cleanInitialRefresh) {}

bool SakuraHomeActivity::fitsScreen(const GfxRenderer& renderer) { return artSetFor(renderer) != nullptr; }

void SakuraHomeActivity::onEnter() {
  Activity::onEnter();
  // goHome() checked fitsScreen(), so a set always fits here.
  const ArtSet* set = artSetFor(renderer);
  artHeight = set ? set->height : ART_HEIGHT;
  artDir = set ? set->dir : ART_SETS[0].dir;
  firstRenderDone.store(false, std::memory_order_relaxed);
  hasPlugins = SETTINGS.pluginsEnabled != 0;
  hasOpdsServers = OPDS_STORE.hasServers();
  resumePath.clear();
  for (const auto& book : RECENT_BOOKS.getBooks()) {
    if (RecentBooksStore::isMissing(book)) continue;
    resumePath = book.path;
    break;
  }
  for (int i = 0; i < SIGN_COUNT; ++i) {
    // The larger font when the label fits, else the smaller one, shortened if still too wide.
    const char* label = signLabel(static_cast<Sign>(i));
    const int maxWidth = fit(SIGNS[i].width, artHeight) - 2 * LABEL_PADDING;
    labelFonts[i] =
        renderer.getTextWidth(UI_12_FONT_ID, label, EpdFontFamily::BOLD) <= maxWidth ? UI_12_FONT_ID : UI_10_FONT_ID;
    labels[i] = renderer.truncatedText(labelFonts[i], label, maxWidth, EpdFontFamily::BOLD);
  }
  // The tagline stops short of the widest clock. 0 is the widest digit, so
  // these strings bound every time the format can show.
  const int bigFont = ThcraftTheme::bigFontId();
  const int clockWidth = SETTINGS.clockFormat == 1
                             ? std::max(renderer.getTextWidth(bigFont, "00:00 AM", EpdFontFamily::BOLD),
                                        renderer.getTextWidth(bigFont, "00:00 PM", EpdFontFamily::BOLD))
                             : renderer.getTextWidth(bigFont, "00:00", EpdFontFamily::BOLD);
  tagline = renderer.truncatedText(SMALL_FONT_ID, tr(STR_THCRAFT_TAGLINE),
                                   (fit(HEADER.width, artHeight) - clockWidth) / 2 - HEADER_GAP);
  applyInitialFocus();
  petalFrame = 0;
  tapped.store(-1, std::memory_order_relaxed);
  tapShown.store(false, std::memory_order_relaxed);

  resetUi();
  app.on(TOUCH_ACTION, &SakuraHomeActivity::onTouchAction, this);
  app.setScreen(&SakuraHomeActivity::screenFn, this);
  requestUpdate();
}

void SakuraHomeActivity::onExit() {
  Activity::onExit();
  closeRouting();
  for (auto& label : labels) std::string().swap(label);
  std::string().swap(resumePath);
  std::string().swap(tagline);
}

const char* SakuraHomeActivity::signLabel(const Sign sign) const {
  switch (sign) {
    case Sign::Library:
      return tr(STR_LIBRARY);
    case Sign::Continue:
      return tr(STR_RESUME);
    case Sign::Connect:
      return tr(STR_CONNECT);
    case Sign::Online:
      return !hasPlugins && hasOpdsServers ? tr(STR_NAV_OPDS) : tr(STR_PLUGINS);
    case Sign::Stats:
      return tr(STR_NAV_STATS);
    case Sign::Files:
      return tr(STR_NAV_FILES);
    case Sign::Settings:
      return tr(STR_SETTINGS_TITLE);
  }
  return "";
}

void SakuraHomeActivity::applyInitialFocus() {
  Sign sign = resumePath.empty() ? Sign::Library : Sign::Continue;
  switch (initialMenuItem) {
    case HomeMenuItem::NONE:
      break;
    case HomeMenuItem::FILE_BROWSER:
      sign = Sign::Files;
      break;
    case HomeMenuItem::LIBRARY:
      sign = Sign::Library;
      break;
    case HomeMenuItem::PLUGINS:
      sign = Sign::Online;
      break;
    case HomeMenuItem::OPDS_BROWSER:
      // OPDS is in File Transfer unless the Online sign opens it.
      sign = !hasPlugins && hasOpdsServers ? Sign::Online : Sign::Connect;
      break;
    case HomeMenuItem::FILE_TRANSFER:
      sign = Sign::Connect;
      break;
    case HomeMenuItem::SETTINGS_MENU:
      sign = Sign::Settings;
      break;
    case HomeMenuItem::STATS_SCREEN:
      sign = Sign::Stats;
      break;
  }
  focus = static_cast<int>(sign);
}

void SakuraHomeActivity::moveFocus(const int sign) {
  if (sign == focus) return;
  focus = sign;
  petalFrame = (petalFrame + 1) % PETAL_FRAMES;
  requestUpdate();
}

void SakuraHomeActivity::activate(const Sign sign) {
  switch (sign) {
    case Sign::Library:
      activityManager.goToLibrary();
      return;
    case Sign::Continue:
      if (!resumePath.empty()) activityManager.goToReader(resumePath);
      return;
    case Sign::Connect:
      activityManager.goToFileTransfer();
      return;
    case Sign::Online:
      if (!hasPlugins && hasOpdsServers) {
        activityManager.goToBrowser();
      } else {
        activityManager.goToPlugins();
      }
      return;
    case Sign::Stats:
      activityManager.goToReadingStats();
      return;
    case Sign::Files:
      activityManager.goToFileBrowser();
      return;
    case Sign::Settings:
      activityManager.goToSettings();
      return;
  }
}

void SakuraHomeActivity::onTouchAction(const fui::ActionEvent& event, void* user) {
  auto& self = *static_cast<SakuraHomeActivity*>(user);
  self.pendingTouch = event.value;
  self.app.clearTapFlash();
}

void SakuraHomeActivity::screenFn(UiScreen& screen, void* user) {
  // Only touch targets: the visuals are drawn with GfxRenderer before renderUi().
  auto& self = *static_cast<SakuraHomeActivity*>(user);
  auto& frame = screen.frame();
  const int x = originX(self.renderer, self.artHeight);
  const int y = originY(self.renderer, self.artHeight);
  for (int i = 0; i < SIGN_COUNT; ++i) {
    frame.hit(toFui(at(SIGNS[i], x, y, self.artHeight)), TOUCH_ACTION, static_cast<int16_t>(i), fui::InputTouch);
  }
}

void SakuraHomeActivity::loop() {
  // A tapped sign opens once Sakura has been seen looking at it; other input waits.
  const int sign = tapped.load(std::memory_order_relaxed);
  if (sign >= 0) {
    if (tapShown.load(std::memory_order_acquire) &&
        millis() - tapShownMs.load(std::memory_order_relaxed) >= TAP_LOOK_MS) {
      tapped.store(-1, std::memory_order_relaxed);
      tapShown.store(false, std::memory_order_relaxed);
      activate(static_cast<Sign>(sign));
    }
    return;
  }

  pendingTouch = -1;
  const auto touch = routeTouch(mappedInput);
  // Resume without a book opens nothing, so it gets no look either.
  const bool opensSomething = pendingTouch != static_cast<int>(Sign::Continue) || !resumePath.empty();
  if (touch.snap.touchReleased && pendingTouch >= 0 && pendingTouch < SIGN_COUNT && opensSomething) {
    focus = pendingTouch;
    petalFrame = (petalFrame + 1) % PETAL_FRAMES;
    tapped.store(pendingTouch, std::memory_order_release);
    requestUpdate();
    return;
  }

  // Back opens the book being read, as on the standard home.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && !resumePath.empty()) {
    activityManager.goToReader(resumePath);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activate(static_cast<Sign>(focus));
    return;
  }
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left},
                                       [this] { moveFocus((focus + SIGN_COUNT - 1) % SIGN_COUNT); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right},
                                       [this] { moveFocus((focus + 1) % SIGN_COUNT); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [this] { moveFocus(UP[focus]); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down}, [this] { moveFocus(DOWN[focus]); });
}

bool SakuraHomeActivity::drawPicture(const int x, const int y, const int lookAt) const {
  const char* pose = lookAt >= 0 ? POSES[lookAt] : NO_FOCUS_POSE;
  // Night mode has its own pictures: a dark room with Sakura, the cat and the
  // lamp lit. The whole home is inverted (see below), so they are stored
  // inverted, which also keeps their black pixels, and draw time, low.
  const char* night = display.isInverted() ? NIGHT_FOLDER : "";
  char path[56];
  snprintf(path, sizeof(path), "%s%s/%s-%d.bmp", artDir, night, pose, petalFrame);
  HalFile file;
  if (!Storage.openFileForRead("SAKURA", path, file)) return false;
  bool drawn = false;
  Bitmap bitmap(file);
  const int width = fit(ART_WIDTH, artHeight);
  if (bitmap.parseHeaders() == BmpReaderError::Ok && bitmap.getWidth() == width && bitmap.getHeight() == artHeight) {
    drawn = renderer.drawBitmap(bitmap, x, y, width, artHeight);
    // drawBitmap keeps a picture's colors in Night mode by flipping its area.
    // The picture is the whole screen and the header and signs go on top, so
    // flip it back: the home then follows Night mode like other screens.
    if (drawn) renderer.preserveImagePolarity(x, y, width, artHeight);
  }
  file.close();
  if (!drawn) LOG_ERR("SAKURA", "Cannot draw %s", path);
  return drawn;
}

void SakuraHomeActivity::drawHeader(const Rect h, const struct tm* local) const {
  // Name and tagline on the left, a large clock in the middle, battery on the right.
  const int titleHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int textY = h.y + (h.height - titleHeight - renderer.getLineHeight(SMALL_FONT_ID)) / 2;
  renderer.drawText(UI_12_FONT_ID, h.x, textY, tr(STR_CROSSPOINT), true, EpdFontFamily::BOLD);
  renderer.drawText(SMALL_FONT_ID, h.x, textY + titleHeight, tagline.c_str());

  if (local) {
    char time[12];
    thcraft_widgets::formatClock(time, sizeof(time), *local);
    const int font = ThcraftTheme::bigFontId();
    const int width = renderer.getTextWidth(font, time, EpdFontFamily::BOLD);
    renderer.drawText(font, h.x + (h.width - width) / 2, h.y + (h.height - renderer.getLineHeight(font)) / 2, time,
                      true, EpdFontFamily::BOLD);
  }

  const ThemeMetrics& metrics = UITheme::getInstance().getMetrics();
  const uint16_t percent = powerManager.getBatteryPercentage();
  int x = h.x + h.width - metrics.batteryWidth;
  const int iconY = h.y + (h.height - metrics.batteryHeight) / 2;
  BaseTheme::drawBatteryOutline(renderer, x, iconY, metrics.batteryWidth, metrics.batteryHeight);
  GUI.fillBatteryIcon(renderer, Rect{x, iconY, metrics.batteryWidth, metrics.batteryHeight}, percent);
  if (SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_ALWAYS) {
    char text[8];
    snprintf(text, sizeof(text), "%u%%", static_cast<unsigned>(percent));
    x -= renderer.getTextWidth(UI_10_FONT_ID, text) + 6;
    renderer.drawText(UI_10_FONT_ID, x, h.y + (h.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2, text);
  }
}

void SakuraHomeActivity::drawSigns(const int x, const int y, const bool pictureDrawn, const int lookAt) const {
  for (int i = 0; i < SIGN_COUNT; ++i) {
    const Rect sign = at(SIGNS[i], x, y, artHeight);
    if (!pictureDrawn) renderer.drawRoundedRect(sign.x, sign.y, sign.width, sign.height, 1, FOCUS_RADIUS, true);
    const bool focused = i == lookAt;
    if (focused) {
      renderer.fillRoundedRect(sign.x + FOCUS_INSET, sign.y + FOCUS_INSET, sign.width - 2 * FOCUS_INSET,
                               sign.height - 2 * FOCUS_INSET, FOCUS_RADIUS, Color::Black);
    }
    const int lineHeight = renderer.getLineHeight(labelFonts[i]);
    UITheme::drawCenteredText(renderer, sign, labelFonts[i], sign.y + (sign.height - lineHeight) / 2, labels[i].c_str(),
                              !focused, EpdFontFamily::BOLD);
  }
  if (!pictureDrawn) {
    UITheme::drawCenteredWrappedText(renderer, at(MESSAGE, x, y, artHeight), UI_10_FONT_ID, tr(STR_SAKURA_ART_MISSING),
                                     3);
  }
}

void SakuraHomeActivity::render(RenderLock&&) {
  const unsigned long started = millis();
  renderer.clearScreen();
  const int x = originX(renderer, artHeight);
  const int y = originY(renderer, artHeight);
  // Touch boards show no cursor, only the sign just tapped.
  const int tap = tapped.load(std::memory_order_acquire);
  const int lookAt = tap >= 0 ? tap : BoardConfig::hasTouch() ? -1 : focus;
  const bool pictureDrawn = drawPicture(x, y, lookAt);
  struct tm now{};
  Rect header = at(HEADER, x, y, artHeight);
  // Keep the header below a bezel that hides the top rows (24 on the EEGO A4).
  int hiddenTop = 0, right = 0, bottom = 0, left = 0;
  renderer.getOrientedViewableTRBL(&hiddenTop, &right, &bottom, &left);
  const int covered = std::max(0, hiddenTop - header.y);
  header.y += covered;
  header.height -= covered;
  drawHeader(header, halClock.localTime(now) ? &now : nullptr);
  drawSigns(x, y, pictureDrawn, lookAt);
  renderUi();

  const auto hints = mappedInput.mapLabels(resumePath.empty() ? "" : tr(STR_RESUME), tr(STR_OPEN), tr(STR_DIR_LEFT),
                                           tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
  const bool firstFrame = !firstRenderDone.load(std::memory_order_relaxed);
  renderer.displayBuffer(cleanInitialRefresh && firstFrame ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  firstRenderDone.store(true, std::memory_order_relaxed);
  if (tap >= 0) {
    tapShownMs.store(millis(), std::memory_order_relaxed);
    tapShown.store(true, std::memory_order_release);
  }
  LOG_DBG("SAKURA", "render %lu ms", millis() - started);
}
