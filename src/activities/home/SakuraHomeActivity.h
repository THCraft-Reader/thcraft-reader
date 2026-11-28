#pragma once

#include <array>
#include <atomic>
#include <ctime>
#include <string>

#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "components/UiAppHost.h"
#include "components/themes/BaseTheme.h"
#include "util/ButtonNavigator.h"

// Sakura theme home: a full-screen picture from /themes/sakura with seven
// signs. Moving the focus redraws the picture with Sakura looking at the
// focused sign and the next petal frame, in the refresh the focus change
// already needs; nothing redraws on a timer. On touch boards a tapped sign is
// shown the same way for a moment before it opens. The pictures come from
// scripts/generate_sakura_theme.py.
class SakuraHomeActivity final : public Activity, private UiAppHost {
 public:
  SakuraHomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, HomeMenuItem initialMenuItem,
                     bool cleanInitialRefresh);

  // The pictures are 480x800 portrait, or 460x768 for the EEGO A4; smaller
  // panels use the default home.
  static bool fitsScreen(const GfxRenderer& renderer);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }

 private:
  // Picture order: left to right, top to bottom.
  enum class Sign : uint8_t { Library, Continue, Connect, Online, Stats, Files, Settings };
  static constexpr int SIGN_COUNT = 7;

  static void screenFn(UiScreen& screen, void* user);
  static void onTouchAction(const freeink::ui::ActionEvent& event, void* user);

  void applyInitialFocus();
  void moveFocus(int sign);
  void activate(Sign sign);
  const char* signLabel(Sign sign) const;
  // lookAt: the sign Sakura looks at and highlights, or -1 for none.
  bool drawPicture(int originX, int originY, int lookAt) const;
  void drawHeader(Rect rect, const struct tm* local) const;
  void drawSigns(int originX, int originY, bool pictureDrawn, int lookAt) const;

  ButtonNavigator buttonNavigator;
  std::array<std::string, SIGN_COUNT> labels;
  std::array<int, SIGN_COUNT> labelFonts{};
  std::string resumePath;  // Empty without a book to resume.
  std::string tagline;     // Shortened to leave room for the clock.
  int artHeight = 800;     // Height of the picture set this screen uses.
  const char* artDir;      // Its folder; the 480x800 set until onEnter() picks one.
  int focus = 0;
  int petalFrame = 0;
  int pendingTouch = -1;
  bool hasPlugins = false;
  bool hasOpdsServers = false;
  // Written by the render task, read by the next render.
  std::atomic<bool> firstRenderDone{false};
  // Tapped sign waiting to open, or -1. Set by loop(); render() reports when it is on screen.
  std::atomic<int> tapped{-1};
  std::atomic<bool> tapShown{false};
  std::atomic<unsigned long> tapShownMs{0};
  const HomeMenuItem initialMenuItem;
  const bool cleanInitialRefresh;
};
