#include "CoverPickerActivity.h"

#include <AppleBooksJsonParser.h>
#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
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
#include <iterator>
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
// only.
constexpr char GOOGLE_BOOKS_SEARCH_URL[] =
    "https://www.googleapis.com/books/v1/volumes?printType=books&langRestrict=en&maxResults=10"
    "&fields=items(volumeInfo/imageLinks/thumbnail)&q=";
// Keyless iTunes Search in the US store (mostly English editions). The
// answer carries each book's description too (~2 KB a book), streamed past.
constexpr char APPLE_BOOKS_SEARCH_URL[] =
    "https://itunes.apple.com/search?media=ebook&entity=ebook&country=US&limit=10&term=";
// Any isN-ssl host serves every artwork path.
constexpr char APPLE_ART_URL[] = "https://is1-ssl.mzstatic.com/image/thumb/";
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
  // Room for the page indicator, drawn when there is more than one page.
  const fui::CoverGridProps grid;
  const int scrollRoom = grid.scrollIndicatorWidth + grid.scrollIndicatorGap;
  const int cellWidth = (areaWidth - scrollRoom - (COLUMNS - 1) * GRID_GAP) / COLUMNS;
  return std::min(areaHeight / ROWS - 3 * RING_ROOM, (cellWidth - 2 * RING_ROOM) * 3 / 2) & ~7;
}

int CoverPickerActivity::listCount() const {
  // One page of covers not downloaded yet counts too, so the selection can
  // page on to it (and a wrap from the first cover loads only that page).
  return state == State::Picking ? keptCount + std::min(poolCount - nextCandidate, PAGE) : 0;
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

void CoverPickerActivity::showFailure(const char* step, const int httpStatus) {
  LOG_ERR("COV", "Failed at %s (HTTP %d)", step, httpStatus);
  {
    RenderLock lock(*this);
    snprintf(statusBuf, sizeof(statusBuf), "%s (", tr(STR_COVER_FAILED));
    appendStep(statusBuf, sizeof(statusBuf), step, httpStatus);
    appendText(statusBuf, sizeof(statusBuf), ")");
    state = State::Message;
    status = statusBuf;
  }
  requestUpdate();
}

void CoverPickerActivity::showSearchFailure() {
  {
    RenderLock lock(*this);
    snprintf(statusBuf, sizeof(statusBuf), "%s (", tr(STR_COVER_FAILED));
    bool first = true;
    for (const Failure& failure : failures) {
      if (!failure.step) continue;
      LOG_ERR("COV", "Failed at %s (HTTP %d)", failure.step, failure.status);
      if (!first) appendText(statusBuf, sizeof(statusBuf), ", ");
      appendStep(statusBuf, sizeof(statusBuf), failure.step, failure.status);
      first = false;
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

std::string CoverPickerActivity::coverUrl(const Candidate& candidate, const bool large) const {
  switch (candidate.source) {
    case Source::GoogleBooks:
      // zoom=1 is the ~128 px thumbnail; fife asks for a wider copy, which
      // Google has for publisher-supplied covers (else a PNG placeholder,
      // which fails the JPEG decode so the thumbnail is kept).
      return std::string("https://books.google.com/books/content?id=") + candidate.id +
             "&printsec=frontcover&img=1&zoom=1" + (large ? "&fife=w600" : "") + "&source=gbs_api";
    case Source::AppleBooks: {
      // "bb" fits the image in the box, keeping its shape.
      const int slot = atoi(candidate.id);
      if (slot < 0 || slot >= static_cast<int>(AppleBooksJsonParser::MAX_BOOKS)) return "";
      return std::string(APPLE_ART_URL) + appleArt[slot] + (large ? "/600x900bb.jpg" : "/200x300bb.jpg");
    }
    case Source::OpenLibrary:
      break;
  }
  return std::string("https://covers.openlibrary.org/b/id/") + candidate.id + (large ? "-L.jpg" : "-M.jpg");
}

const char* CoverPickerActivity::sourceName(const Source source) {
  switch (source) {
    case Source::OpenLibrary:
      return "Open Library";
    case Source::GoogleBooks:
      return "Google Books";
    case Source::AppleBooks:
      return "Apple Books";
  }
  return "";
}

void CoverPickerActivity::addCandidate(const Source source, const char* id) {
  if (poolCount >= MAX_POOL || id[0] == '\0' || strlen(id) >= MAX_ID) return;
  Candidate& candidate = candidates[poolCount++];
  candidate.source = source;
  strcpy(candidate.id, id);
}

bool CoverPickerActivity::searchOpenLibrary(const std::string& bookTitle, const std::string& bookAuthor, uint32_t* ids,
                                            size_t& topCount, size_t& searchCount, size_t& total) {
  // ~2.2 KB (mostly the JSON token buffer), freed when the search ends.
  Failure& failure = failures[static_cast<int>(Source::OpenLibrary)];
  failure = {};
  topCount = searchCount = total = 0;
  auto parser = makeUniqueNoThrow<OpenLibraryJsonParser>();
  if (!parser) {
    failure = {"memory", -1};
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
    failure = {parser->hasError() ? "Open Library reply" : "Open Library", HttpDownloader::lastStatus()};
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

bool CoverPickerActivity::searchGoogleBooks(const std::string& query, char (*ids)[MAX_ID], size_t& count) {
  // ~2.2 KB like the Open Library parser; freed when the search ends.
  Failure& failure = failures[static_cast<int>(Source::GoogleBooks)];
  failure = {};
  count = 0;
  auto parser = makeUniqueNoThrow<GoogleBooksJsonParser>();
  if (!parser) {
    failure = {"memory", -1};
    return false;
  }
  const std::string url = std::string(GOOGLE_BOOKS_SEARCH_URL) + pluginhttp::urlEncodeQuery(query);
  parser->beginResponse();
  const bool ok = HttpDownloader::fetchUrl(url, [&parser](const uint8_t* data, const size_t len) {
    parser->feed(reinterpret_cast<const char*>(data), len);
    return !parser->hasError();
  });
  if (!ok) {
    LOG_ERR("COV", "Request failed (HTTP %d): %s", HttpDownloader::lastStatus(), url.c_str());
    failure = {parser->hasError() ? "Google Books reply" : "Google Books", HttpDownloader::lastStatus()};
    return false;
  }
  count = parser->volumeCount();
  for (size_t i = 0; i < count; i++) strcpy(ids[i], parser->volumeAt(i));
  return true;
}

bool CoverPickerActivity::searchAppleBooks(const std::string& query, size_t& count) {
  // ~3.4 KB (token buffer and eight artwork paths); freed when the search ends.
  Failure& failure = failures[static_cast<int>(Source::AppleBooks)];
  failure = {};
  count = 0;
  auto parser = makeUniqueNoThrow<AppleBooksJsonParser>();
  if (!parser) {
    failure = {"memory", -1};
    return false;
  }
  const std::string url = std::string(APPLE_BOOKS_SEARCH_URL) + pluginhttp::urlEncodeQuery(query);
  parser->beginResponse();
  const bool ok = HttpDownloader::fetchUrl(url, [&parser](const uint8_t* data, const size_t len) {
    parser->feed(reinterpret_cast<const char*>(data), len);
    return !parser->hasError();
  });
  if (!ok) {
    LOG_ERR("COV", "Request failed (HTTP %d): %s", HttpDownloader::lastStatus(), url.c_str());
    failure = {parser->hasError() ? "Apple Books reply" : "Apple Books", HttpDownloader::lastStatus()};
    return false;
  }
  count = parser->artworkCount();
  for (size_t i = 0; i < count; i++) strcpy(appleArt[i], parser->artworkAt(i));
  return true;
}

bool CoverPickerActivity::search(const std::string& bookTitle, const std::string& bookAuthor, const bool* trySource) {
  poolCount = 0;
  uint32_t openLibraryIds[OpenLibraryJsonParser::MAX_COVERS];
  size_t topCount = 0;
  size_t searchCount = 0;
  size_t openLibraryCount = 0;
  const bool openLibraryOk =
      trySource[static_cast<int>(Source::OpenLibrary)] &&
      searchOpenLibrary(bookTitle, bookAuthor, openLibraryIds, topCount, searchCount, openLibraryCount);
  // Plain words rank better than intitle:/inauthor: when the book's metadata
  // adds a subtitle or writes the author as "Last, First".
  std::string query = bookTitle;
  if (!bookAuthor.empty()) query += " " + bookAuthor;
  char googleIds[GoogleBooksJsonParser::MAX_VOLUMES][MAX_ID];
  size_t googleCount = 0;
  const bool googleOk =
      trySource[static_cast<int>(Source::GoogleBooks)] && searchGoogleBooks(query, googleIds, googleCount);
  size_t appleCount = 0;
  const bool appleOk = trySource[static_cast<int>(Source::AppleBooks)] && searchAppleBooks(query, appleCount);
  if (!openLibraryOk && !googleOk && !appleOk) return false;

  char number[12];
  auto takeOpenLibrary = [&](const size_t i) {
    snprintf(number, sizeof(number), "%u", static_cast<unsigned>(openLibraryIds[i]));
    addCandidate(Source::OpenLibrary, number);
  };
  // The top hit's covers (its own, its English edition's) first; then the
  // sources in turn; then Open Library's other hits.
  for (size_t i = 0; i < topCount; i++) takeOpenLibrary(i);
  size_t google = 0;
  size_t apple = 0;
  size_t work = searchCount;
  while (google < googleCount || apple < appleCount || work < openLibraryCount) {
    if (google < googleCount) addCandidate(Source::GoogleBooks, googleIds[google++]);
    if (apple < appleCount) {
      snprintf(number, sizeof(number), "%u", static_cast<unsigned>(apple++));
      addCandidate(Source::AppleBooks, number);
    }
    if (work < openLibraryCount) takeOpenLibrary(work++);
  }
  for (size_t i = topCount; i < searchCount; i++) takeOpenLibrary(i);
  LOG_DBG("COV", "Found %d covers (Open Library %u, Google Books %u, Apple Books %u) for \"%s\"", poolCount,
          static_cast<unsigned>(openLibraryCount), static_cast<unsigned>(googleCount),
          static_cast<unsigned>(appleCount), bookTitle.c_str());
  return true;
}

void CoverPickerActivity::findCandidates() {
  setStatus(tr(STR_COVER_SEARCHING));
  removePickerFiles();
  poolCount = nextCandidate = keptCount = 0;
  std::fill(std::begin(noAnswerInARow), std::end(noAnswerInARow), 0);
  if (WiFi.status() != WL_CONNECTED) {
    showFailure("WiFi", -1);
    return;
  }
  if (!Storage.mkdir(PICKER_DIR)) {
    showFailure("SD card", -1);
    return;
  }

  bool trySource[SOURCE_COUNT] = {true, true, true};
  bool searched = search(title, author, trySource);
  // Author names in book metadata ("Tolkien, J. R. R.") do not always match.
  // Only the sources that answered are asked again: a failed one would fail
  // the same way, after another wait. One left out keeps its Failure.
  if (searched && poolCount == 0 && !author.empty()) {
    for (int i = 0; i < SOURCE_COUNT; i++) trySource[i] = failures[i].step == nullptr;
    searched = search(title, "", trySource);
  }
  if (!searched) {
    showSearchFailure();
    return;
  }
  if (poolCount == 0) {
    // A failed source may still have the book.
    bool anyFailed = false;
    for (const Failure& failure : failures) anyFailed = anyFailed || failure.step != nullptr;
    if (anyFailed) {
      showSearchFailure();
    } else {
      showMessage(tr(STR_COVER_NOT_FOUND));
    }
    return;
  }
  loadCovers(PAGE);
}

void CoverPickerActivity::loadCovers(const int target) {
  const int wanted = std::min(target, keptCount + (poolCount - nextCandidate));
  bool anyDownloaded = false;
  int downloadStatus = 0;
  // Which part of a failed download broke, shown with the error (no serial log on the device).
  char downloadStep[64] = "cover download";
  const std::string download = std::string(PICKER_DIR) + "/download.jpg";
  {
    // Before nextCandidate moves: a render that starts now shows the status,
    // not the grid (listCount() is 0 outside Picking).
    RenderLock lock(*this);
    state = State::Working;
    snprintf(statusBuf, sizeof(statusBuf), tr(STR_COVER_DOWNLOADING), keptCount + 1, wanted,
             sourceName(candidates[std::min(nextCandidate, poolCount - 1)].source));
    status = statusBuf;
  }
  while (keptCount < target && nextCandidate < poolCount) {
    const int i = nextCandidate++;
    const auto source = static_cast<int>(candidates[i].source);
    // No answer twice (server down): the rest of that source would fail the same way.
    if (noAnswerInARow[source] >= 2) continue;
    {
      RenderLock lock(*this);
      // The source shows on the device which one answered.
      snprintf(statusBuf, sizeof(statusBuf), tr(STR_COVER_DOWNLOADING), keptCount + 1, wanted,
               sourceName(candidates[i].source));
    }
    setStatus(statusBuf);
    const auto result = HttpDownloader::downloadToFile(coverUrl(candidates[i], false), download);
    if (result != HttpDownloader::OK) {
      downloadStatus = HttpDownloader::lastStatus();
      // Open Library answers with a redirect to archive.org, which serves the image.
      const char* where = result == HttpDownloader::FILE_ERROR          ? "SD write"
                          : candidates[i].source == Source::GoogleBooks ? "books.google.com"
                          : candidates[i].source == Source::AppleBooks  ? "mzstatic.com"
                          : HttpDownloader::lastAnswerRedirected()      ? "archive.org"
                                                                        : "covers.openlibrary.org";
      snprintf(downloadStep, sizeof(downloadStep), "cover download at %s, %u KB block", where,
               static_cast<unsigned>(ESP.getMaxAllocHeap() / 1024));
      LOG_ERR("COV", "Cover %s failed: %s (HTTP %d)", candidates[i].id, downloadStep, downloadStatus);
      if (downloadStatus == 0) {
        // Every source would fail the same way: offer no more pages.
        if (WiFi.status() != WL_CONNECTED) {
          nextCandidate = poolCount;
          break;
        }
        noAnswerInARow[source]++;
      }
      continue;
    }
    noAnswerInARow[source] = 0;
    anyDownloaded = true;
    size_t bytes = 0;
    HalFile file;
    if (Storage.openFileForRead("COV", download, file)) {
      bytes = file.fileSize();
      file.close();
    }
    // Open Library files some images under more than one id; a download of
    // the same byte size as a kept Open Library cover is taken as such a copy.
    bool repeat = false;
    if (bytes > 0 && candidates[i].source == Source::OpenLibrary) {
      for (int k = 0; k < keptCount && !repeat; k++) {
        repeat = candidates[k].source == Source::OpenLibrary && keptBytes[k] == bytes;
      }
    }
    if (repeat) {
      LOG_DBG("COV", "Cover %s repeats a kept one (%u bytes)", candidates[i].id, static_cast<unsigned>(bytes));
      continue;
    }
    const std::string medium = mediumPath(keptCount);
    if (!Storage.rename(download.c_str(), medium.c_str())) continue;
    if (!Txt::convertCoverImageToBmp(medium, thumbPath(keptCount), coverHeight)) {
      Storage.remove(medium.c_str());
      continue;
    }
    keptBytes[keptCount] = bytes;
    // keptCount <= i: the kept ones move to the front.
    candidates[keptCount++] = candidates[i];
  }
  workEndedMs = millis();

  if (keptCount == 0) {
    // Downloaded but none decoded: the image, not the network.
    showFailure(anyDownloaded ? "image" : downloadStep, anyDownloaded ? -1 : downloadStatus);
    return;
  }
  {
    RenderLock lock(*this);
    state = State::Picking;
    status = nullptr;
    // A page that came up empty: back to the last cover.
    if (nav.selected >= listCount()) nav.selected = keptCount - 1;
  }
  requestUpdate();
}

void CoverPickerActivity::activateIndex(const int index) {
  if (state != State::Picking || index < 0 || index >= keptCount) return;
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
    // The selection reached a page not downloaded yet (listCount() is 0 once
    // a save or Back has left Picking).
    const int pageEnd = (nav.selected / PAGE + 1) * PAGE;
    if (keptCount < pageEnd && keptCount < listCount()) loadCovers(pageEnd);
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

  // ListNav keeps one linear selection; the viewport snaps to whole pages
  // (as in CoverFinder).
  fui::ListProps navProps;
  nav.syncToProps(fui::Rect{0, 0, 1, static_cast<int16_t>(PAGE)}, 1, 0, count, navProps);
  const int selected = navProps.selectedIndex;
  const int top = selected / PAGE * PAGE;
  nav.top = top;
  nav.drawnCount = count;
  nav.onListRendered(static_cast<uint16_t>(top), PAGE, true);

  grid.count = static_cast<uint16_t>(count);
  grid.topIndex = static_cast<uint16_t>(top);
  grid.selectedIndex = static_cast<int16_t>(selected);
  grid.action = ACTION_ROW;
  grid.inputMask = fui::InputTouch;
  grid.itemProvider = [](const uint16_t index, void*) { return fui::coverGridItem(nullptr, index); };
  grid.coverPainterUserData = this;
  grid.coverPainter = [](fui::DrawTarget& target, const fui::Rect rect, const fui::CoverGridItem&, const uint16_t index,
                         void* user) {
    auto* self = static_cast<CoverPickerActivity*>(user);
    HalFile file;
    bool drawn = false;
    // A cover not downloaded yet stays a gray box until loop() fetches its page.
    if (index < self->keptCount && Storage.openFileForRead("COV", self->thumbPath(index), file)) {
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
