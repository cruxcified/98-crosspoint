#pragma once

#include <AppleBooksJsonParser.h>
#include <GoogleBooksJsonParser.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "activities/UiListActivity.h"

// Find Cover: looks the book up on Open Library, Google Books and Apple Books
// over WiFi, shows the covers six to a page, and saves the chosen one as the
// book's custom cover (Epub::getCustomCoverPath). Every cover and thumb of the
// book is then made again from it. Each source may fail on its own; the others
// still fill the grid.
//
// Covers download a page at a time: the first page after the search, each
// further page when the selection first reaches it.
//
// WiFi: joins the last saved network behind its own CoverFinder-style page,
// falling back to the WiFi list when there is none or it fails. With
// restartOnExit (Find Cover from My Books) it restarts the device when done;
// CoverFinder passes false and restarts once when it closes.
//
// Memory: the cover images and thumbs live on the SD card
// (/.crosspoint/cover_picker) and are painted from there. The activity holds
// the candidate ids and Apple artwork paths (~2 KB); one JSON parser (2.2-3.5
// KB) lives while a search answer streams in (one source at a time).
class CoverPickerActivity final : public UiListActivity {
 public:
  CoverPickerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                      bool restartOnExit = true);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  bool preventAutoSleep() override;

 private:
  static constexpr int COLUMNS = 3;
  static constexpr int ROWS = 2;
  static constexpr int PAGE = COLUMNS * ROWS;
  // Ids collected per search (four pages).
  static constexpr int MAX_POOL = PAGE * 4;

  enum class State : uint8_t { Wifi, Connecting, Working, Picking, Message };
  enum class Source : uint8_t { OpenLibrary, GoogleBooks, AppleBooks };
  static constexpr int SOURCE_COUNT = 3;
  // A Google Books volume id; a decimal Open Library id or an appleArt index fits too.
  static constexpr size_t MAX_ID = GoogleBooksJsonParser::MAX_ID;
  struct Candidate {
    Source source;
    // Open Library cover id (decimal), Google Books volume id, or the index
    // of the Apple Books artwork path in appleArt.
    char id[MAX_ID];
  };
  // Why a source's search failed: the step and its HTTP status (0 = no
  // answer, -1 = not an HTTP step). No step: it answered.
  struct Failure {
    const char* step;
    int status;
  };

  int listCount() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  const char* headerTitle() const override;

  // Joins the last saved network, or opens the WiFi list.
  void startWifi();
  void openWifiList(bool autoConnect);
  void renderConnecting();
  void onWifiConnected();
  // Search, then download the first page; ends in Picking or Message.
  void findCandidates();
  // Asks the sources marked in trySource; false when every one tried failed.
  bool search(const std::string& title, const std::string& author, const bool* trySource);
  // Each source's ids, in the order search() merges them; false (and its
  // Failure) when the source gave no usable answer.
  bool searchOpenLibrary(const std::string& title, const std::string& author, uint32_t* ids, size_t& topCount,
                         size_t& searchCount, size_t& total);
  bool searchGoogleBooks(const std::string& query, char (*ids)[MAX_ID], size_t& count);
  bool searchAppleBooks(const std::string& query, size_t& count);
  void addCandidate(Source source, const char* id);
  static const char* sourceName(Source source);
  // Downloads candidates and makes their thumbs until keptCount reaches
  // target or the pool runs out; Message when nothing was ever kept.
  void loadCovers(int target);
  // Grid (~200 px wide) or saved (~500-600 px) image of a candidate.
  std::string coverUrl(const Candidate& candidate, bool large) const;
  void saveChoice(int index);
  void showMessage(const char* message);
  // STR_COVER_FAILED plus the step that failed and its HTTP status, so a
  // failure on the device can be told apart without a serial log.
  void showFailure(const char* step, int httpStatus);
  // The same for every source whose search failed.
  void showSearchFailure();
  void setStatus(const char* message);
  // Cover height that fits ROWS x COLUMNS on this screen (thumbs are made at it).
  int computeCoverHeight() const;
  std::string thumbPath(int index) const;
  void removePickerFiles() const;

  std::string bookPath;
  const bool restartOnExit;
  // Network being joined on the Connecting page.
  std::string joiningSsid;
  unsigned long joinStartedMs = 0;
  // WiFi was already up: loop() starts the search.
  bool searchPending = false;
  std::string title;
  std::string author;
  State state = State::Wifi;
  // Points at the i18n table or statusBuf; read by the render task.
  const char* status = nullptr;
  char statusBuf[160] = {};
  // The search's candidates; downloaded ones are moved to the front.
  Candidate candidates[MAX_POOL] = {};
  int poolCount = 0;
  // First candidate not tried yet.
  int nextCandidate = 0;
  // Candidates with a thumb on the SD card: candidates[0, keptCount).
  int keptCount = 0;
  // Byte size of each kept cover's image, to spot a repeat under another id.
  size_t keptBytes[MAX_POOL] = {};
  // Downloads in a row that got no answer, per source.
  uint8_t noAnswerInARow[SOURCE_COUNT] = {};
  char appleArt[AppleBooksJsonParser::MAX_BOOKS][AppleBooksJsonParser::MAX_KEY] = {};
  Failure failures[SOURCE_COUNT] = {};
  int coverHeight = 0;
  unsigned long workEndedMs = 0;
};
