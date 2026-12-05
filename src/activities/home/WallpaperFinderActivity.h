#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

// Online wallpapers, opened from the wallpaper picker ("Online").
// Shows random X4 wallpapers from readme.club's public API as a 3x2 grid of
// thumbs, 12 at a time; the last cell ("More") adds 12 more. Tapping one
// offers to set it as the desktop wallpaper (saved in /wallpapers) or to add
// it to the sleep images (saved in /sleep), as a 480x800 BMP.
//
// WiFi: the usual WiFi list, which joins a saved network by itself. The
// device restarts to the desktop when the screen closes, like the other WiFi
// screens.
//
// Memory: the thumbs live on the SD card (/.crosspoint/wallpaper_finder) and
// are painted from there. RAM holds up to 48 id/title pairs.
class WallpaperFinderActivity final : public UiListActivity {
 public:
  WallpaperFinderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  bool preventAutoSleep() override;

 private:
  static constexpr int COLUMNS = 3;
  static constexpr int ROWS = 2;
  static constexpr int PAGE_ITEMS = COLUMNS * ROWS;

  enum class State : uint8_t { Wifi, Working, Picking, Message };

  struct Photo {
    std::string id;  // readme.club's UUID; the URLs are made from it
    std::string title;
  };

  // The photos, then "More" while there is room for another batch.
  int listCount() const override;
  bool hasMoreEntry() const;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  const char* headerTitle() const override;
  bool handleCustomInput() override;

  void onWifiConnected();
  // Adds a batch of random photos with their thumbs; ends in Picking or Message.
  void findPhotos();
  enum class Fetch : uint8_t { Failed, Skip, Ok };
  // Asks for one random wallpaper. Skip: an answer this screen cannot use.
  Fetch readRandom(Photo& photo, std::string& thumbUrl);
  void saveChoice(int index, bool asDesktop);
  void setStatus(const char* message);
  void showMessage(const char* message);
  std::string thumbPath(int index) const;

  State state = State::Wifi;
  // Points at the i18n table or statusBuf; read by the render task.
  const char* status = nullptr;
  char statusBuf[96] = {};
  std::vector<Photo> photos;
  int thumbW = 0;
  int thumbH = 0;
  int drawnTop = -1;                   // first entry of the page last built, -1 = none yet
  freeink::ui::TextStyle labelText{};  // the "More" cell
  // WiFi is up, or "More" was picked: loop() gets a batch.
  bool findPending = false;
  // Dismissing the message shows the grid again (after a save, or a "More"
  // that found nothing).
  bool returnToGrid = false;
  unsigned long workEndedMs = 0;
  OptionPopup popup;
};
