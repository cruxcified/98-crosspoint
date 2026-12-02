#include "CoverPickerActivity.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <GoogleBooksJsonParser.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <OpenLibraryJsonParser.h>
#include <Txt.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>

#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "util/PluginHttp.h"

namespace fui = freeink::ui;

namespace {
constexpr char CACHE_DIR[] = "/.crosspoint";
constexpr char PICKER_DIR[] = "/.crosspoint/cover_picker";
// Three search hits are enough: the first is the book, its work's covers add
// the variety, and the others cover a first hit without covers. "editions"
// adds each hit's best edition in the "lang" language: its cover is often
// the English one when the work's own cover is not.
constexpr char OPEN_LIBRARY_SEARCH_URL[] =
    "https://openlibrary.org/search.json?fields=key,cover_i,editions,editions.cover_i&lang=en&limit=3";
// Keyless; "fields" keeps the answer to the thumbnail links. English editions
// only, since the grid has room for few covers.
constexpr char GOOGLE_BOOKS_SEARCH_URL[] =
    "https://www.googleapis.com/books/v1/volumes?printType=books&langRestrict=en&maxResults=10"
    "&fields=items(volumeInfo/imageLinks/thumbnail)&q=";
constexpr int GRID_GAP = 12;
constexpr int RING_GAP = 3;
constexpr int RING_WIDTH = 3;
constexpr int RING_ROOM = RING_GAP + RING_WIDTH;
// Same wait as WifiSelectionActivity's auto-connect gives a saved network.
constexpr unsigned long JOIN_TIMEOUT_MS = 7000;

// The connecting page's picture, in the desktop's monospace pixel font.
constexpr const char* LINK_ART[] = {
    R"(+-------+             +-------+)",
    R"(| [===] |   ((( )))   | [ ? ] |)",
    R"(| READER| ~~~~~~~~~~> | COVERS|)",
    R"(+-------+             +-------+)",
};

std::string mediumPath(const int index) { return std::string(PICKER_DIR) + "/" + std::to_string(index) + ".jpg"; }

void appendText(char* buf, const size_t size, const char* text) {
  const size_t used = strlen(buf);
  if (used + 1 < size) snprintf(buf + used, size - used, "%s", text);
}

// Appends "step: HTTP 503", "step: no answer" or "step" (httpStatus -1).
void appendStep(char* buf, const size_t size, const char* step, const int httpStatus) {
  const size_t used = strlen(buf);
  if (used + 1 >= size) return;
  if (httpStatus > 0) {
    snprintf(buf + used, size - used, "%s: HTTP %d", step, httpStatus);
  } else if (httpStatus == 0) {
    snprintf(buf + used, size - used, "%s: no answer", step);
  } else {
    snprintf(buf + used, size - used, "%s", step);
  }
}
}  // namespace

CoverPickerActivity::CoverPickerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                                         const bool restartOnExit)
    : UiListActivity("CoverPicker", renderer, mappedInput),
      bookPath(std::move(bookPath)),
      restartOnExit(restartOnExit) {}

void CoverPickerActivity::onEnter() {
  UiListActivity::onEnter();
  Epub(bookPath, CACHE_DIR).loadMetadata(title, author);
  if (title.empty()) title = FsHelpers::getFileNameWithoutExtension(bookPath);
  coverHeight = computeCoverHeight();

  startWifi();
}

void CoverPickerActivity::startWifi() {
  // CoverFinder keeps WiFi on between books.
  if (WiFi.status() == WL_CONNECTED) {
    // loop() starts the search: onEnter must not block.
    RenderLock lock(*this);
    state = State::Working;
    status = tr(STR_COVER_SEARCHING);
    searchPending = true;
    return;
  }
  {
    // SD card reads share the bus with the render task's fonts.
    RenderLock lock(*this);
    WIFI_STORE.loadFromFile();
  }
  const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
  std::optional<WifiCredential> cred;
  if (!lastSsid.empty()) cred = WIFI_STORE.findCredential(lastSsid);
  if (!cred) {
    // No last network; the WiFi list tries every saved one.
    openWifiList(WIFI_STORE.getCredentialCount() != 0);
    return;
  }
  {
    RenderLock lock(*this);
    state = State::Connecting;
    joiningSsid = cred->ssid;
    joinStartedMs = millis();
  }
  requestUpdate();
  WifiSelectionActivity::beginStationJoin(cred->ssid, cred->password);
}

void CoverPickerActivity::openWifiList(const bool autoConnect) {
  {
    RenderLock lock(*this);
    state = State::Wifi;
  }
  WiFi.mode(WIFI_STA);
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput, autoConnect),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             finish();
                           } else {
                             onWifiConnected();
                           }
                         });
}

void CoverPickerActivity::onExit() {
  removePickerFiles();
  UiListActivity::onExit();
  // Same as the other WiFi screens: restart to drop the WiFi/TLS heap
  // fragmentation, landing back on the library.
  if (restartOnExit && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestartToLibrary();
  }
}

const char* CoverPickerActivity::headerTitle() const { return tr(STR_FIND_COVER); }

int CoverPickerActivity::computeCoverHeight() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int areaWidth = safe.width - 2 * metrics.contentSidePadding;
  const int areaHeight = safe.height - metrics.topPadding - metrics.headerHeight - 2 * metrics.verticalSpacing;
  const int cellWidth = (areaWidth - (COLUMNS - 1) * GRID_GAP) / COLUMNS;
  return std::min(areaHeight / ROWS - 3 * RING_ROOM, (cellWidth - 2 * RING_ROOM) * 3 / 2) & ~7;
}

std::string CoverPickerActivity::thumbPath(const int index) const {
  return std::string(PICKER_DIR) + "/" + std::to_string(index) + ".bmp";
}

void CoverPickerActivity::removePickerFiles() const {
  if (Storage.exists(PICKER_DIR)) Storage.removeDir(PICKER_DIR);
}

void CoverPickerActivity::setStatus(const char* message) {
  {
    RenderLock lock(*this);
    state = State::Working;
    status = message;
  }
  requestUpdateAndWait();
}

void CoverPickerActivity::showMessage(const char* message) {
  {
    RenderLock lock(*this);
    state = State::Message;
    status = message;
  }
  requestUpdate();
}

void CoverPickerActivity::showFailure(const char* step, const int httpStatus, const char* step2,
                                      const int httpStatus2) {
  LOG_ERR("COV", "Failed at %s (HTTP %d)", step, httpStatus);
  {
    RenderLock lock(*this);
    snprintf(statusBuf, sizeof(statusBuf), "%s (", tr(STR_COVER_FAILED));
    appendStep(statusBuf, sizeof(statusBuf), step, httpStatus);
    if (step2) {
      LOG_ERR("COV", "Also failed at %s (HTTP %d)", step2, httpStatus2);
      appendText(statusBuf, sizeof(statusBuf), ", ");
      appendStep(statusBuf, sizeof(statusBuf), step2, httpStatus2);
    }
    appendText(statusBuf, sizeof(statusBuf), ")");
    state = State::Message;
    status = statusBuf;
  }
  requestUpdate();
}

bool CoverPickerActivity::preventAutoSleep() {
  // The blocking work happens inside one loop() call, so the inactivity timer
  // last saw a key press before it: keep it reset briefly after the work ends.
  return state == State::Working || millis() - workEndedMs < 2000;
}

void CoverPickerActivity::onWifiConnected() {
  findCandidates();
  workEndedMs = millis();
  if (state == State::Picking) {
    nav.selected = 0;
    requestUpdate();
  }
}

std::string CoverPickerActivity::coverUrl(const Candidate& candidate, const bool large) {
  if (candidate.source == Source::GoogleBooks) {
    // zoom=1 is the ~128 px thumbnail; fife asks for a wider copy, which
    // Google has for publisher-supplied covers (else a PNG placeholder, which
    // fails the JPEG decode so the thumbnail is kept).
    return std::string("https://books.google.com/books/content?id=") + candidate.id +
           "&printsec=frontcover&img=1&zoom=1" + (large ? "&fife=w600" : "") + "&source=gbs_api";
  }
  return std::string("https://covers.openlibrary.org/b/id/") + candidate.id + (large ? "-L.jpg" : "-M.jpg");
}

void CoverPickerActivity::addCandidate(const Source source, const char* id) {
  if (candidateCount >= MAX_POOL || id[0] == '\0' || strlen(id) >= MAX_ID) return;
  Candidate& candidate = candidates[candidateCount++];
  candidate.source = source;
  strcpy(candidate.id, id);
}

bool CoverPickerActivity::searchOpenLibrary(const std::string& bookTitle, const std::string& bookAuthor, uint32_t* ids,
                                            size_t& topCount, size_t& searchCount, size_t& total) {
  // ~2.2 KB (mostly the JSON token buffer), freed when the search ends.
  openLibraryFailStep = nullptr;
  openLibraryFailStatus = 0;
  topCount = searchCount = total = 0;
  auto parser = makeUniqueNoThrow<OpenLibraryJsonParser>();
  if (!parser) {
    openLibraryFailStep = "memory";
    openLibraryFailStatus = -1;
    return false;
  }
  auto fetch = [&parser](const std::string& url) {
    parser->beginResponse();
    const bool ok = HttpDownloader::fetchUrl(url, [&parser](const uint8_t* data, const size_t len) {
      parser->feed(reinterpret_cast<const char*>(data), len);
      return !parser->hasError();
    });
    if (!ok) LOG_ERR("COV", "Request failed (HTTP %d): %s", HttpDownloader::lastStatus(), url.c_str());
    return ok;
  };

  std::string url = std::string(OPEN_LIBRARY_SEARCH_URL) + "&title=" + pluginhttp::urlEncodeQuery(bookTitle);
  if (!bookAuthor.empty()) url += "&author=" + pluginhttp::urlEncodeQuery(bookAuthor);
  bool ok = fetch(url);
  // Open Library is often slow or busy (no answer, 429, 5xx); one retry.
  const int firstStatus = HttpDownloader::lastStatus();
  if (!ok && !parser->hasError() && (firstStatus == 0 || firstStatus == 429 || firstStatus >= 500)) {
    delay(2000);
    ok = fetch(url);
  }
  if (!ok) {
    openLibraryFailStep = parser->hasError() ? "Open Library reply" : "Open Library";
    openLibraryFailStatus = HttpDownloader::lastStatus();
    return false;
  }
  topCount = parser->firstHitCoverCount();
  searchCount = parser->coverCount();
  // The work's other covers. Without them the search covers still count.
  if (parser->workKey()[0] != '\0') fetch(std::string("https://openlibrary.org") + parser->workKey() + ".json");
  total = parser->coverCount();
  for (size_t i = 0; i < total; i++) ids[i] = parser->coverAt(i);
  return true;
}

bool CoverPickerActivity::searchGoogleBooks(const std::string& bookTitle, const std::string& bookAuthor,
                                            char (*ids)[MAX_ID], size_t& count) {
  static_assert(MAX_ID >= GoogleBooksJsonParser::MAX_ID, "Candidate ids must fit Google volume ids");
  // ~2.2 KB like the Open Library parser; freed when the search ends.
  googleFailStep = nullptr;
  googleFailStatus = 0;
  count = 0;
  auto parser = makeUniqueNoThrow<GoogleBooksJsonParser>();
  if (!parser) {
    googleFailStep = "memory";
    googleFailStatus = -1;
    return false;
  }
  // Plain words rank better than intitle:/inauthor: when the book's metadata
  // adds a subtitle or writes the author as "Last, First".
  std::string query = bookTitle;
  if (!bookAuthor.empty()) query += " " + bookAuthor;
  const std::string url = std::string(GOOGLE_BOOKS_SEARCH_URL) + pluginhttp::urlEncodeQuery(query);
  parser->beginResponse();
  const bool ok = HttpDownloader::fetchUrl(url, [&parser](const uint8_t* data, const size_t len) {
    parser->feed(reinterpret_cast<const char*>(data), len);
    return !parser->hasError();
  });
  if (!ok) {
    LOG_ERR("COV", "Request failed (HTTP %d): %s", HttpDownloader::lastStatus(), url.c_str());
    googleFailStep = parser->hasError() ? "Google Books reply" : "Google Books";
    googleFailStatus = HttpDownloader::lastStatus();
    return false;
  }
  count = parser->volumeCount();
  for (size_t i = 0; i < count; i++) strcpy(ids[i], parser->volumeAt(i));
  return true;
}

bool CoverPickerActivity::search(const std::string& bookTitle, const std::string& bookAuthor, const bool tryOpenLibrary,
                                 const bool tryGoogle) {
  candidateCount = 0;
  uint32_t openLibraryIds[OpenLibraryJsonParser::MAX_COVERS];
  size_t topCount = 0;
  size_t searchCount = 0;
  size_t openLibraryCount = 0;
  const bool openLibraryOk = tryOpenLibrary && searchOpenLibrary(bookTitle, bookAuthor, openLibraryIds, topCount,
                                                                 searchCount, openLibraryCount);
  char googleIds[GoogleBooksJsonParser::MAX_VOLUMES][MAX_ID];
  size_t googleCount = 0;
  const bool googleOk = tryGoogle && searchGoogleBooks(bookTitle, bookAuthor, googleIds, googleCount);
  if (!openLibraryOk && !googleOk) return false;

  char number[12];
  auto takeOpenLibrary = [&](const size_t i) {
    snprintf(number, sizeof(number), "%u", static_cast<unsigned>(openLibraryIds[i]));
    addCandidate(Source::OpenLibrary, number);
  };
  // The top hit's covers (its own, its English edition's) first; then Google
  // Books and the work's other covers in turn; then the other hits.
  for (size_t i = 0; i < topCount; i++) takeOpenLibrary(i);
  size_t google = 0;
  size_t work = searchCount;
  while (google < googleCount || work < openLibraryCount) {
    if (google < googleCount) addCandidate(Source::GoogleBooks, googleIds[google++]);
    if (work < openLibraryCount) takeOpenLibrary(work++);
  }
  for (size_t i = topCount; i < searchCount; i++) takeOpenLibrary(i);
  LOG_DBG("COV", "Found %d covers (Open Library %u, Google Books %u) for \"%s\"", candidateCount,
          static_cast<unsigned>(openLibraryCount), static_cast<unsigned>(googleCount), bookTitle.c_str());
  return true;
}

void CoverPickerActivity::findCandidates() {
  setStatus(tr(STR_COVER_SEARCHING));
  removePickerFiles();
  if (WiFi.status() != WL_CONNECTED) {
    showFailure("WiFi", -1);
    return;
  }
  if (!Storage.mkdir(PICKER_DIR)) {
    showFailure("SD card", -1);
    return;
  }

  bool searched = search(title, author, true, true);
  // Author names in book metadata ("Tolkien, J. R. R.") do not always match.
  // Only the sources that answered are asked again: a failed one would fail
  // the same way, after another wait.
  if (searched && candidateCount == 0 && !author.empty()) {
    const bool openLibraryAnswered = openLibraryFailStep == nullptr;
    const bool googleAnswered = googleFailStep == nullptr;
    // A source left out keeps its earlier failure for the message below.
    searched = search(title, "", openLibraryAnswered, googleAnswered);
  }
  if (!searched) {
    showFailure(openLibraryFailStep ? openLibraryFailStep : "Open Library", openLibraryFailStatus,
                googleFailStep ? googleFailStep : "Google Books", googleFailStatus);
    return;
  }
  if (candidateCount == 0) {
    // One source found nothing; a failed one may still have the book.
    if (openLibraryFailStep) {
      showFailure(openLibraryFailStep, openLibraryFailStatus);
    } else if (googleFailStep) {
      showFailure(googleFailStep, googleFailStatus);
    } else {
      showMessage(tr(STR_COVER_NOT_FOUND));
    }
    return;
  }

  // Download candidates until the grid is full; drop the ones that fail.
  const int found = candidateCount;
  const int wanted = std::min(found, MAX_CANDIDATES);
  int kept = 0;
  bool anyDownloaded = false;
  int downloadStatus = 0;
  // Which part of a failed download broke, shown with the error (no serial log on the device).
  char downloadStep[64] = "cover download";
  // Per source: one host can be down (or refuse our TLS) while the other works.
  int noAnswerInARow[2] = {};
  // Open Library files some images under more than one id; a download of the
  // same byte size as a kept cover is taken as such a copy.
  size_t keptBytes[MAX_CANDIDATES] = {};
  const std::string download = std::string(PICKER_DIR) + "/download.jpg";
  for (int i = 0; i < found && kept < MAX_CANDIDATES; i++) {
    const bool google = candidates[i].source == Source::GoogleBooks;
    int& noAnswer = noAnswerInARow[google ? 1 : 0];
    // No answer twice (WiFi lost, server down): the rest would fail the same way.
    if (noAnswer >= 2) continue;
    {
      RenderLock lock(*this);
      // The source shows on the device which one answered.
      snprintf(statusBuf, sizeof(statusBuf), tr(STR_COVER_DOWNLOADING), kept + 1, wanted,
               google ? "Google Books" : "Open Library");
    }
    setStatus(statusBuf);
    const auto result = HttpDownloader::downloadToFile(coverUrl(candidates[i], false), download);
    if (result != HttpDownloader::OK) {
      downloadStatus = HttpDownloader::lastStatus();
      // Open Library answers with a redirect to archive.org, which serves the image.
      const char* where = result == HttpDownloader::FILE_ERROR     ? "SD write"
                          : google                                 ? "books.google.com"
                          : HttpDownloader::lastAnswerRedirected() ? "archive.org"
                                                                   : "covers.openlibrary.org";
      snprintf(downloadStep, sizeof(downloadStep), "cover download at %s, %u KB block", where,
               static_cast<unsigned>(ESP.getMaxAllocHeap() / 1024));
      LOG_ERR("COV", "Cover %s failed: %s (HTTP %d)", candidates[i].id, downloadStep, downloadStatus);
      if (downloadStatus == 0) {
        // Both hosts would fail the same way.
        if (WiFi.status() != WL_CONNECTED) break;
        noAnswer++;
      }
      continue;
    }
    noAnswer = 0;
    anyDownloaded = true;
    size_t bytes = 0;
    HalFile file;
    if (Storage.openFileForRead("COV", download, file)) {
      bytes = file.fileSize();
      file.close();
    }
    if (bytes > 0 && std::find(keptBytes, keptBytes + kept, bytes) != keptBytes + kept) {
      LOG_DBG("COV", "Cover %s repeats a kept one (%u bytes)", candidates[i].id, static_cast<unsigned>(bytes));
      continue;
    }
    const std::string medium = mediumPath(kept);
    if (!Storage.rename(download.c_str(), medium.c_str())) continue;
    if (!Txt::convertCoverImageToBmp(medium, thumbPath(kept), coverHeight)) {
      Storage.remove(medium.c_str());
      continue;
    }
    keptBytes[kept] = bytes;
    candidates[kept++] = candidates[i];
  }

  if (kept == 0) {
    candidateCount = 0;
    // Downloaded but none decoded: the image, not the network.
    showFailure(anyDownloaded ? "image" : downloadStep, anyDownloaded ? -1 : downloadStatus);
    return;
  }
  RenderLock lock(*this);
  candidateCount = kept;
  state = State::Picking;
  status = nullptr;
}

void CoverPickerActivity::activateIndex(const int index) {
  if (state != State::Picking || index < 0 || index >= candidateCount) return;
  app.clearTapFlash();
  saveChoice(index);
}

void CoverPickerActivity::saveChoice(const int index) {
  setStatus(tr(STR_COVER_SAVING));
  const Epub epub(bookPath, CACHE_DIR);

  // The large cover looks better full screen (sleep screen); the medium one
  // already decoded once, so it is the fallback.
  const std::string large = std::string(PICKER_DIR) + "/large.jpg";
  const std::string check = std::string(PICKER_DIR) + "/check.bmp";
  std::string source = mediumPath(index);
  if (WiFi.status() == WL_CONNECTED &&
      HttpDownloader::downloadToFile(coverUrl(candidates[index], true), large) == HttpDownloader::OK &&
      Txt::convertCoverImageToBmp(large, check, coverHeight)) {
    source = large;
  }

  const std::string dest = epub.getCustomCoverPath();
  Storage.mkdir(FsHelpers::extractFolderPath(dest).c_str());
  if (!Storage.replaceFile(source.c_str(), dest.c_str())) {
    LOG_ERR("COV", "Could not save cover to %s", dest.c_str());
    // replaceFile removes the old cover first; drop images made from it.
    if (!Storage.exists(dest.c_str())) epub.clearCoverImages();
    workEndedMs = millis();
    showMessage(tr(STR_COVER_SAVE_FAILED));
    return;
  }
  epub.clearCoverImages();

  // The home screen only regenerates covers of recents that list a thumb.
  for (const auto& book : RECENT_BOOKS.getBooks()) {
    if (book.path != bookPath) continue;
    const std::string bookTitle = book.title;
    const std::string bookAuthor = book.author;
    RECENT_BOOKS.updateBook(bookPath, bookTitle, bookAuthor, epub.getThumbBmpPath());
    break;
  }
  LOG_INF("COV", "Saved cover %s for %s", candidates[index].id, bookPath.c_str());
  finish();
}

void CoverPickerActivity::loop() {
  if (searchPending) {
    searchPending = false;
    onWifiConnected();
    return;
  }
  if (state == State::Connecting) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      WiFi.disconnect();
      finish();
      return;
    }
    const wl_status_t wifi = WiFi.status();
    if (wifi == WL_CONNECTED) {
      WifiSelectionActivity::onStationJoined(renderer);
      onWifiConnected();
      return;
    }
    if (wifi == WL_CONNECT_FAILED || wifi == WL_NO_SSID_AVAIL || millis() - joinStartedMs > JOIN_TIMEOUT_MS) {
      LOG_ERR("COV", "Could not join %s (status %d)", joiningSsid.c_str(), static_cast<int>(wifi));
      WiFi.disconnect();
      // The list scans and tries the other saved networks in reach.
      openWifiList(true);
    }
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
    finish();
  }
}

void CoverPickerActivity::render(RenderLock&& lock) {
  if (state == State::Picking) {
    UiListActivity::render(std::move(lock));
    return;
  }
  if (state == State::Connecting) {
    renderConnecting();
    return;
  }
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_FIND_COVER));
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

void CoverPickerActivity::renderConnecting() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int artLine = renderer.getLineHeight(DESKTOP_FONT_ID);
  const int textLine = renderer.getLineHeight(UI_10_FONT_ID);
  constexpr int artLines = sizeof(LINK_ART) / sizeof(LINK_ART[0]);
  int y = (renderer.getScreenHeight() - artLines * artLine - 3 * textLine) / 2;

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_COVER_FINDER));
  // Every art line has the same length, so centering keeps the columns lined up.
  for (const char* line : LINK_ART) {
    renderer.drawCenteredText(DESKTOP_FONT_ID, y, line);
    y += artLine;
  }
  y += textLine * 2;
  if (joiningSsid.empty()) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_CONNECTING));
  } else {
    char line[96];
    snprintf(line, sizeof(line), tr(STR_COVER_CONNECTING), joiningSsid.c_str());
    const std::string shown = renderer.truncatedText(UI_10_FONT_ID, line, pageWidth - 2 * metrics.contentSidePadding);
    renderer.drawCenteredText(UI_10_FONT_ID, y, shown.c_str());
  }
  const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}

void CoverPickerActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int count = listCount();
  if (count == 0 || coverHeight < 24) return;

  const fui::Rect area{
      static_cast<int16_t>(safe.x + metrics.contentSidePadding),
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing),
      static_cast<int16_t>(safe.width - 2 * metrics.contentSidePadding),
      static_cast<int16_t>(safe.height - metrics.topPadding - metrics.headerHeight - 2 * metrics.verticalSpacing)};

  fui::CoverGridProps grid;
  grid.columns = COLUMNS;
  grid.gap = GRID_GAP;
  grid.rowGap = 0;
  grid.rowHeight = static_cast<int16_t>(area.height / ROWS);
  grid.coverSize = {static_cast<int16_t>(coverHeight * 2 / 3), static_cast<int16_t>(coverHeight)};
  grid.cellInset = fui::Insets{RING_ROOM, 0, 0, 0};
  grid.labelHeight = 0;
  grid.scrollIndicator = false;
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

  // One page: ListNav keeps the linear selection that buttons step through.
  fui::ListProps navProps;
  nav.syncToProps(fui::Rect{0, 0, 1, static_cast<int16_t>(MAX_CANDIDATES)}, 1, 0, count, navProps);
  nav.top = 0;
  nav.drawnCount = count;
  nav.onListRendered(0, MAX_CANDIDATES, true);

  grid.count = static_cast<uint16_t>(count);
  grid.topIndex = 0;
  grid.selectedIndex = static_cast<int16_t>(navProps.selectedIndex);
  grid.action = ACTION_ROW;
  grid.inputMask = fui::InputTouch;
  grid.itemProvider = [](const uint16_t index, void*) { return fui::coverGridItem(nullptr, index); };
  grid.coverPainterUserData = this;
  grid.coverPainter = [](fui::DrawTarget& target, const fui::Rect rect, const fui::CoverGridItem&, const uint16_t index,
                         void* user) {
    auto* self = static_cast<CoverPickerActivity*>(user);
    HalFile file;
    bool drawn = false;
    if (Storage.openFileForRead("COV", self->thumbPath(index), file)) {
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
