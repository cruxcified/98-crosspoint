// Reached only from the wallpaper picker, which needs PSRAM.
#ifdef BOARD_HAS_PSRAM

#include "WallpaperFinderActivity.h"

#include <ArduinoJson.h>
#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Txt.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "components/Win98Wallpaper.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "util/BookCacheUtils.h"

namespace fui = freeink::ui;

namespace {
constexpr char FINDER_DIR[] = "/.crosspoint/wallpaper_finder";
constexpr char SLEEP_DIR[] = "/sleep";
// readme.club's public API (no key, 100 requests a minute). x4_ready asks for
// wallpapers made for the X4's 480x800 screen.
constexpr char RANDOM_URL[] = "https://www.readme.club/api/random-wallpaper?format=x4_ready";
constexpr char DOWNLOAD_URL[] = "https://www.readme.club/api/wallpapers/";
constexpr size_t BATCH = 12;
constexpr size_t MAX_PHOTOS = 48;
// Random picks repeat; stop a batch after this many requests.
constexpr int MAX_ATTEMPTS = 20;
// A slow link can make each request wait up to a minute; start no new one
// after this.
constexpr unsigned long MAX_BATCH_MS = 90 * 1000;
// A reply is ~1.5 KB; more means it is not the reply we expect.
constexpr size_t MAX_REPLY_BYTES = 8 * 1024;
// A 32-bit 480x800 BMP is 1.5 MB; bigger files are not screen images.
constexpr uint32_t MAX_FILE_BYTES = 2 * 1024 * 1024;
// Thumbs seen so far are 10-125 KB.
constexpr size_t MAX_THUMB_BYTES = 512 * 1024;
constexpr size_t MAX_URL = 300;
constexpr int SCREEN_W = 480;
constexpr int SCREEN_H = 800;
constexpr size_t MAX_TITLE = 80;
// Longest file name made from a title, before ".bmp".
constexpr size_t MAX_NAME = 60;
constexpr int GRID_GAP = 12;
constexpr int RING_GAP = 3;
constexpr int RING_WIDTH = 3;
constexpr int RING_ROOM = RING_GAP + RING_WIDTH;

std::string downloadUrl(const std::string& id) { return DOWNLOAD_URL + id + "/proxy-download?format=original"; }

// The id goes into URLs and file names, so take only a UUID.
bool isUuid(const char* text) {
  if (strlen(text) != 36) return false;
  for (int i = 0; i < 36; i++) {
    const char c = text[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !isxdigit(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

// Keeps ASCII letters, digits and a few marks, so the text is a FAT-safe name.
std::string cleanName(const std::string& text) {
  std::string name;
  for (const char c : text) {
    if (name.size() >= MAX_NAME) break;
    const bool keep =
        (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr(" -_',()&!", c) != nullptr;
    if (keep && !(c == ' ' && (name.empty() || name.back() == ' '))) name += c;
  }
  while (!name.empty() && name.back() == ' ') name.pop_back();
  return name;
}

// "<dir>/<title> <id start>.bmp". The id keeps the name apart from the
// user's files; saving the same wallpaper again replaces its earlier copy.
std::string savePathFor(const char* dir, const std::string& title, const std::string& id) {
  std::string name = cleanName(title);
  if (name.empty()) name = "Wallpaper";
  return std::string(dir) + "/" + name + " " + id.substr(0, 8) + ".bmp";
}

// Downloads url to path; gives up when the server says it is over maxBytes.
bool downloadCapped(const std::string& url, const std::string& path, const size_t maxBytes) {
  bool tooBig = false;
  const auto result = HttpDownloader::downloadToFile(
      url, path,
      [&tooBig, maxBytes](const size_t done, const size_t total) {
        if (done > maxBytes || total > maxBytes) tooBig = true;
      },
      &tooBig);
  if (tooBig) LOG_ERR("WPF", "File over %u bytes: %s", static_cast<unsigned>(maxBytes), url.c_str());
  return result == HttpDownloader::OK && !tooBig;
}

// True for a progressive JPEG, which JPEGDEC decodes only at 1/8 size.
bool isProgressiveJpeg(HalFile& file) {
  uint8_t b[4];
  if (!file.seek(0) || file.read(b, 2) != 2 || b[0] != 0xFF || b[1] != 0xD8) return false;
  // Walk the segments up to the frame header.
  for (int i = 0; i < 64; i++) {
    if (file.read(b, 4) != 4 || b[0] != 0xFF) return false;
    if (b[1] == 0xC2) return true;
    if (b[1] == 0xC0 || b[1] == 0xC1 || b[1] == 0xDA) return false;
    const size_t length = (static_cast<size_t>(b[2]) << 8) | b[3];
    if (length < 2 || !file.seekCur(static_cast<int64_t>(length) - 2)) return false;
  }
  return false;
}

// Leaves at `out` a BMP that the sleep screen and the desktop can draw: a BMP
// as it came (most are), or a baseline JPEG converted to a screen-sized BMP.
// A progressive JPEG would come out blurry, so it fails instead.
bool makeBmp(const std::string& in, const std::string& out) {
  HalFile file;
  if (!Storage.openFileForRead("WPF", in, file)) return false;
  Bitmap bmp(file);
  const BmpReaderError bmpError = bmp.parseHeaders();
  if (bmpError == BmpReaderError::Ok) {
    file.close();
    return Storage.replaceFile(in.c_str(), out.c_str());
  }
  if (bmpError != BmpReaderError::NotBMP) {
    LOG_ERR("WPF", "Unusable BMP: %s", Bitmap::errorToString(bmpError));
    return false;
  }
  if (isProgressiveJpeg(file) || !file.seek(0)) {
    LOG_ERR("WPF", "Not a BMP or baseline JPEG");
    return false;
  }
  HalFile dst;
  bool ok = Storage.openFileForWrite("WPF", out, dst) && JpegToBmpConverter::jpegFileToBmpStream(file, dst);
  if (dst.isOpen()) ok = dst.close() && ok;
  return ok;
}

// HttpDownloader's floor for a TLS session; below it wolfSSL can fail mid-stream or abort.
bool enoughHeapForTls() {
  if (ESP.getFreeHeap() >= HttpDownloader::MIN_TLS_FREE_HEAP &&
      ESP.getMaxAllocHeap() >= HttpDownloader::MIN_TLS_MAX_ALLOC) {
    return true;
  }
  LOG_ERR("WPF", "Low heap for download (%u free, %u max block)", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  return false;
}
}  // namespace

WallpaperFinderActivity::WallpaperFinderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("WallpaperFinder", renderer, mappedInput) {}

void WallpaperFinderActivity::onEnter() {
  UiListActivity::onEnter();

  // Thumbs have the wallpapers' 3:5 shape (480x800); the converter makes
  // them 0.6 times their height wide, so the height is a multiple of 5.
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const fui::CoverGridProps defaults;
  const int areaWidth = safe.width - 2 * metrics.contentSidePadding;
  const int areaHeight = safe.height - metrics.topPadding - metrics.headerHeight - 2 * metrics.verticalSpacing;
  const int scrollRoom = defaults.scrollIndicatorWidth + defaults.scrollIndicatorGap;
  const int cellWidth = (areaWidth - scrollRoom - (COLUMNS - 1) * GRID_GAP) / COLUMNS;
  thumbH = std::min(areaHeight / ROWS - 2 * RING_ROOM, (cellWidth - 2 * RING_ROOM) * 5 / 3);
  thumbH -= thumbH % 5;
  thumbW = thumbH * 3 / 5;

  if (WiFi.status() == WL_CONNECTED) {
    onWifiConnected();
    return;
  }
  state = State::Wifi;
  WiFi.mode(WIFI_STA);
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             finish();
                           } else {
                             onWifiConnected();
                           }
                         });
}

void WallpaperFinderActivity::onExit() {
  popup.dismiss();
  if (Storage.exists(FINDER_DIR)) Storage.removeDir(FINDER_DIR);
  UiListActivity::onExit();
  // Same as the other WiFi screens: restart to drop the WiFi/TLS heap
  // fragmentation, landing on the desktop.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

const char* WallpaperFinderActivity::headerTitle() const { return tr(STR_WP_ONLINE); }

bool WallpaperFinderActivity::preventAutoSleep() {
  // The blocking work happens inside one loop() call, so the inactivity timer
  // last saw a key press before it: keep it reset briefly after the work ends.
  return state == State::Working || millis() - workEndedMs < 2000;
}

void WallpaperFinderActivity::onWifiConnected() {
  // loop() does the work, after this screen is back on top.
  RenderLock lock(*this);
  state = State::Working;
  status = tr(STR_WP_LOADING);
  findPending = true;
}

void WallpaperFinderActivity::setStatus(const char* message) {
  {
    RenderLock lock(*this);
    state = State::Working;
    status = message;
  }
  requestUpdateAndWait();
}

void WallpaperFinderActivity::showMessage(const char* message) {
  {
    RenderLock lock(*this);
    state = State::Message;
    status = message;
  }
  requestUpdate();
}

std::string WallpaperFinderActivity::thumbPath(const int index) const {
  return std::string(FINDER_DIR) + "/" + std::to_string(index) + ".bmp";
}

int WallpaperFinderActivity::listCount() const {
  if (state != State::Picking) return 0;
  return static_cast<int>(photos.size()) + (hasMoreEntry() ? 1 : 0);
}

bool WallpaperFinderActivity::hasMoreEntry() const { return photos.size() < MAX_PHOTOS; }

WallpaperFinderActivity::Fetch WallpaperFinderActivity::readRandom(Photo& photo, std::string& thumbUrl) {
  photo = {};
  thumbUrl.clear();
  std::string body;
  body.reserve(2048);
  const bool fetched = HttpDownloader::fetchUrl(RANDOM_URL, [&body](const uint8_t* data, const size_t len) {
    if (body.size() + len > MAX_REPLY_BYTES) return false;
    body.append(reinterpret_cast<const char*>(data), len);
    return true;
  });
  if (!fetched) {
    LOG_ERR("WPF", "Random request failed (HTTP %d)", HttpDownloader::lastStatus());
    return Fetch::Failed;
  }

  JsonDocument filter;
  JsonObject keep = filter["wallpaper"].to<JsonObject>();
  keep["id"] = true;
  keep["title"] = true;
  keep["is_nsfw"] = true;
  keep["width"] = true;
  keep["height"] = true;
  keep["metadata"]["file_size"] = true;
  keep["urls"]["thumbnail"] = true;
  JsonDocument doc;
  const DeserializationError error = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  if (error) {
    LOG_ERR("WPF", "Random reply: %s", error.c_str());
    return Fetch::Failed;
  }
  JsonObjectConst wallpaper = doc["wallpaper"];
  const char* id = wallpaper["id"] | "";
  // Fetched as given, but only from readme.club and only plain printable ASCII.
  const char* thumb = wallpaper["urls"]["thumbnail"] | "";
  const bool thumbOk =
      (strncmp(thumb, "https://api.readme.club/", 24) == 0 || strncmp(thumb, "https://www.readme.club/", 24) == 0) &&
      strlen(thumb) <= MAX_URL && std::none_of(thumb, thumb + strlen(thumb), [](const char c) {
        return static_cast<uint8_t>(c) <= 0x20 || static_cast<uint8_t>(c) >= 0x7F || c == '"' || c == '#';
      });
  // A missing flag counts as adult content.
  if ((wallpaper["is_nsfw"] | true) || (wallpaper["width"] | 0) != SCREEN_W || (wallpaper["height"] | 0) != SCREEN_H ||
      (wallpaper["metadata"]["file_size"] | 0u) > MAX_FILE_BYTES || !isUuid(id) || !thumbOk) {
    return Fetch::Skip;
  }
  photo.id = id;
  photo.title = wallpaper["title"] | "";
  if (photo.title.size() > MAX_TITLE) {
    // Cut on a UTF-8 character boundary.
    size_t cut = MAX_TITLE;
    while (cut > 0 && (static_cast<uint8_t>(photo.title[cut]) & 0xC0) == 0x80) cut--;
    photo.title.resize(cut);
  }
  thumbUrl = thumb;
  return Fetch::Ok;
}

void WallpaperFinderActivity::findPhotos() {
  const size_t start = photos.size();
  setStatus(tr(STR_WP_LOADING));
  if (start == 0 && Storage.exists(FINDER_DIR)) Storage.removeDir(FINDER_DIR);
  const bool ready = Storage.exists(FINDER_DIR) || Storage.mkdir(FINDER_DIR);
  const size_t want = std::min(start + BATCH, MAX_PHOTOS);
  const std::string download = std::string(FINDER_DIR) + "/download.jpg";
  const unsigned long startMs = millis();
  bool answered = false;
  int failuresInARow = 0;
  size_t shown = 0;
  for (int attempt = 0; ready && attempt < MAX_ATTEMPTS && photos.size() < want; attempt++) {
    if (WiFi.status() != WL_CONNECTED || !enoughHeapForTls() || millis() - startMs > MAX_BATCH_MS) break;
    const size_t next = photos.size() - start + 1;
    if (next != shown) {
      shown = next;
      {
        RenderLock lock(*this);
        snprintf(statusBuf, sizeof(statusBuf), tr(STR_WP_DOWNLOADING), static_cast<int>(next),
                 static_cast<int>(want - start));
      }
      setStatus(statusBuf);
    }
    // The thumb is a 300x500 progressive JPEG, which decodes at 1/8 size:
    // soft, but enough to pick from.
    Photo photo;
    std::string thumb;
    Fetch fetch = readRandom(photo, thumb);
    if (fetch == Fetch::Ok) {
      const std::string& id = photo.id;
      if (std::any_of(photos.begin(), photos.end(), [&id](const Photo& p) { return p.id == id; })) {
        fetch = Fetch::Skip;
      } else if (!downloadCapped(thumb, download, MAX_THUMB_BYTES)) {
        LOG_ERR("WPF", "Thumb failed (HTTP %d)", HttpDownloader::lastStatus());
        fetch = Fetch::Failed;
      }
    }
    if (fetch == Fetch::Failed) {
      // Rate limited or server trouble: stop asking. Three failures in a row:
      // the link is likely down.
      const int http = HttpDownloader::lastStatus();
      if (http == 429 || http >= 500 || ++failuresInARow >= 3) break;
      continue;
    }
    failuresInARow = 0;
    answered = true;
    if (fetch == Fetch::Skip ||
        !Txt::convertCoverImageToBmp(download, thumbPath(static_cast<int>(photos.size())), thumbH)) {
      continue;
    }
    RenderLock lock(*this);
    photos.push_back(std::move(photo));
  }
  Storage.remove(download.c_str());

  RenderLock lock(*this);
  if (photos.size() == start) {
    // After "More", dismissing the message shows the grid again.
    returnToGrid = start > 0;
    state = State::Message;
    status = answered ? tr(STR_WP_NONE) : tr(STR_WP_FAILED);
    return;
  }
  state = State::Picking;
  status = nullptr;
  nav.selected = static_cast<int>(start);
  drawnTop = -1;
}

void WallpaperFinderActivity::activateIndex(const int index) {
  if (state != State::Picking || index < 0) return;
  if (index == static_cast<int>(photos.size()) && hasMoreEntry()) {
    app.clearTapFlash();
    onWifiConnected();
    requestUpdate();
    return;
  }
  if (index >= static_cast<int>(photos.size())) return;
  app.clearTapFlash();
  const char* options[] = {tr(STR_WP_SET_DESKTOP), tr(STR_WP_ADD_SLEEP)};
  const char* title = photos[index].title.empty() ? tr(STR_WP_ONLINE) : photos[index].title.c_str();
  popup.show(tr(STR_W98_WALLPAPER), title, options, 2, 0, [this, index](const int choice) {
    if (choice == 0 || choice == 1) saveChoice(index, choice == 0);
  });
  requestUpdate();
}

void WallpaperFinderActivity::saveChoice(const int index, const bool asDesktop) {
  const Photo photo = photos[index];
  setStatus(tr(STR_WP_SAVING));
  const char* dir = asDesktop ? win98::WALLPAPER_DIR : SLEEP_DIR;
  const std::string dest = savePathFor(dir, photo.title, photo.id);
  const std::string download = std::string(FINDER_DIR) + "/full.download";
  const std::string converted = std::string(FINDER_DIR) + "/full.bmp";

  // The API asks apps to download through this URL; it redirects to the file.
  bool ok = WiFi.status() == WL_CONNECTED && enoughHeapForTls() &&
            downloadCapped(downloadUrl(photo.id), download, MAX_FILE_BYTES) && makeBmp(download, converted);
  Storage.remove(download.c_str());
  if (ok) {
    Storage.mkdir(dir);
    ok = Storage.replaceFile(converted.c_str(), dest.c_str());
  }
  workEndedMs = millis();
  if (!ok) {
    LOG_ERR("WPF", "Could not save %s (HTTP %d)", dest.c_str(), HttpDownloader::lastStatus());
    Storage.remove(converted.c_str());
    returnToGrid = true;
    showMessage(tr(STR_WP_SAVE_FAILED));
    return;
  }
  // Drops copies made from an older file of the same name.
  sleepImageChanged(dest.c_str());
  LOG_INF("WPF", "Saved %s", dest.c_str());

  if (asDesktop) {
    strncpy(SETTINGS.desktopWallpaper, dest.c_str(), sizeof(SETTINGS.desktopWallpaper) - 1);
    SETTINGS.desktopWallpaper[sizeof(SETTINGS.desktopWallpaper) - 1] = '\0';
    SETTINGS.saveToFile();
    finish();
    return;
  }
  returnToGrid = true;
  showMessage(tr(STR_WP_SAVED_SLEEP));
}

bool WallpaperFinderActivity::handleCustomInput() {
  return popup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void WallpaperFinderActivity::loop() {
  if (findPending) {
    findPending = false;
    findPhotos();
    workEndedMs = millis();
    requestUpdate();
    return;
  }
  if (state == State::Picking) {
    UiListActivity::loop();
    return;
  }
  if (state != State::Message) return;
  int x = 0;
  int y = 0;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
      mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
    if (!returnToGrid) {
      finish();
      return;
    }
    {
      RenderLock lock(*this);
      returnToGrid = false;
      state = State::Picking;
      status = nullptr;
      drawnTop = -1;
    }
    requestUpdate();
  }
}

void WallpaperFinderActivity::render(RenderLock&& lock) {
  if (state == State::Picking) {
    if (popup.processRender(renderer, mappedInput)) return;
    UiListActivity::render(std::move(lock));
    return;
  }
  if (state == State::Wifi) return;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_WP_ONLINE));
  if (status) {
    const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
    const Rect bounds{metrics.contentSidePadding, (pageHeight - lineHeight * 2) / 2,
                      pageWidth - metrics.contentSidePadding * 2, lineHeight * 3};
    UITheme::drawCenteredWrappedText(renderer, bounds, UI_10_FONT_ID, status, 3, true, EpdFontFamily::REGULAR,
                                     UITheme::TextVerticalAlignment::TOP);
  }
  if (state == State::Message) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  renderer.displayBuffer();
}

void WallpaperFinderActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int count = listCount();
  if (count == 0 || thumbH < 20) return;
  const fui::Rect area{
      static_cast<int16_t>(safe.x + metrics.contentSidePadding),
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing),
      static_cast<int16_t>(safe.width - 2 * metrics.contentSidePadding),
      static_cast<int16_t>(safe.height - metrics.topPadding - metrics.headerHeight - 2 * metrics.verticalSpacing)};

  fui::CoverGridProps grid;
  grid.columns = COLUMNS;
  grid.gap = GRID_GAP;
  grid.rowGap = 0;
  labelText = screen.theme().smallText;
  labelText.align = fui::TextAlign::Center;
  labelText.maxLines = 1;
  grid.rowHeight = static_cast<int16_t>(area.height / ROWS);
  grid.coverSize = {static_cast<int16_t>(thumbW), static_cast<int16_t>(thumbH)};
  grid.cellInset = fui::Insets{RING_ROOM, 0, 0, 0};
  grid.labelGap = 0;
  grid.labelHeight = 0;
  grid.selectionIndicator = fui::CoverGridSelectionIndicator::CoverFrame;
  grid.selectedCoverFrameGap = RING_GAP;
  grid.selectedCoverFrameWidth = RING_WIDTH;
  grid.cellStyles.explicitlySet = true;
  grid.cellStyles.normal.background = fui::Paint::solid(fui::Color::White);
  grid.cellStyles.normal.foreground = fui::Paint::solid(fui::Color::Black);
  grid.cellStyles.selected = grid.cellStyles.normal;
  grid.cellStyles.selected.border = fui::Paint::solid(fui::Color::Black);
  grid.cellStyles.focused = grid.cellStyles.selected;
  grid.cellStyles.active = grid.cellStyles.selected;

  // Whole pages, as in the wallpaper picker: ListNav keeps the linear
  // selection, and the viewport snaps to the page that holds it.
  const int prevTop = nav.top;
  fui::ListProps navProps;
  nav.syncToProps(fui::Rect{0, 0, 1, static_cast<int16_t>(PAGE_ITEMS)}, 1, 0, count, navProps);
  const int selected = navProps.selectedIndex;
  const int totalRows = (count + COLUMNS - 1) / COLUMNS;
  const int lastTop = std::max(0, totalRows - ROWS) * COLUMNS;
  int top = navProps.topIndex;
  if (nav.followPending) {
    const bool onPage = selected >= prevTop && selected < prevTop + PAGE_ITEMS && prevTop % COLUMNS == 0;
    top = onPage ? prevTop
                 : fui::coverGridTopIndexFor(static_cast<uint16_t>(selected), static_cast<uint16_t>(count), COLUMNS,
                                             static_cast<uint16_t>(PAGE_ITEMS));
  } else {
    top = (top + COLUMNS - 1) / COLUMNS * COLUMNS;
  }
  top = std::min(top, lastTop);
  nav.top = top;
  // Dithered pictures ghost through a fast refresh; clean once per new page,
  // and when the grid replaces a status page (drawnTop is then -1).
  if (top != drawnTop) renderer.promoteNextRefresh(HalDisplay::HALF_REFRESH);
  drawnTop = top;
  nav.drawnCount = count;
  nav.onListRendered(static_cast<uint16_t>(top), PAGE_ITEMS, true);

  grid.count = static_cast<uint16_t>(count);
  grid.topIndex = static_cast<uint16_t>(top);
  grid.selectedIndex = static_cast<int16_t>(selected);
  grid.action = ACTION_ROW;
  grid.inputMask = fui::InputTouch;
  grid.itemProvider = [](const uint16_t index, void*) { return fui::coverGridItem(nullptr, index); };
  grid.coverPainterUserData = this;
  grid.coverPainter = [](fui::DrawTarget& target, const fui::Rect rect, const fui::CoverGridItem&, const uint16_t index,
                         void* user) {
    auto* self = static_cast<WallpaperFinderActivity*>(user);
    if (index >= self->photos.size()) {
      // "More", named in a box in the middle, like "Online" in the picker.
      target.fill(rect, fui::Paint::solid(fui::Color::White));
      const int lineHeight = target.lineHeight(self->labelText.font);
      const fui::Rect box{rect.x, static_cast<int16_t>(rect.y + (rect.height - lineHeight) / 2 - 4), rect.width,
                          static_cast<int16_t>(lineHeight + 8)};
      target.stroke(box, fui::Paint::solid(fui::Color::Black), 1, 0);
      target.text(box.inset(fui::Insets{4, 4, 4, 4}), tr(STR_WP_MORE), self->labelText);
      target.stroke(rect, fui::Paint::solid(fui::Color::Black), 1, 0);
      return true;
    }
    HalFile file;
    bool drawn = false;
    if (Storage.openFileForRead("WPF", self->thumbPath(index), file)) {
      Bitmap bmp(file);
      drawn = bmp.parseHeaders() == BmpReaderError::Ok &&
              GUI.drawCoverThumbFill(self->renderer, bmp, Rect{rect.x, rect.y, rect.width, rect.height});
      file.close();
    }
    if (!drawn) target.fill(rect, fui::Paint::dither(fui::Color::LightGray));
    target.stroke(rect, fui::Paint::solid(fui::Color::Black), 1, 0);
    return true;
  };
  fui::coverGrid(screen.frame(), area, grid);
}

#endif  // BOARD_HAS_PSRAM
