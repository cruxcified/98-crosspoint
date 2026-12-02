#pragma once

#include <GoogleBooksJsonParser.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "activities/UiListActivity.h"

// Find Cover: looks the book up on Open Library and Google Books over WiFi,
// shows up to six covers, and saves the chosen one as the book's custom cover
// (Epub::getCustomCoverPath). Every cover and thumb of the book is then made
// again from it. Either source may fail on its own; the other still fills the
// grid.
//
// WiFi: joins the last saved network behind its own CoverFinder-style page,
// falling back to the WiFi list when there is none or it fails. With
// restartOnExit (Find Cover from My Books) it restarts the device when done;
// CoverFinder passes false and restarts once when it closes.
//
// Memory: the candidate thumbs live on the SD card (/.crosspoint/cover_picker)
// and are painted from there; RAM holds six ids and one JSON parser (~2.2 KB)
// while a response streams in (one source at a time).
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
  static constexpr int MAX_CANDIDATES = COLUMNS * ROWS;
  // Ids collected per search: spares fill the grid when a download fails or
  // repeats a kept cover.
  static constexpr int MAX_POOL = MAX_CANDIDATES * 2;

  enum class State : uint8_t { Wifi, Connecting, Working, Picking, Message };
  enum class Source : uint8_t { OpenLibrary, GoogleBooks };
  // A Google Books volume id; a decimal Open Library id fits too.
  static constexpr size_t MAX_ID = GoogleBooksJsonParser::MAX_ID;
  struct Candidate {
    Source source;
    // Open Library cover id (decimal) or Google Books volume id.
    char id[MAX_ID];
  };

  int listCount() const override { return state == State::Picking ? candidateCount : 0; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  const char* headerTitle() const override;

  // Joins the last saved network, or opens the WiFi list.
  void startWifi();
  void openWifiList(bool autoConnect);
  void renderConnecting();
  void onWifiConnected();
  // Search, then download and convert the candidates; ends in Picking or Message.
  void findCandidates();
  // Asks the sources marked to try; false when every one tried failed.
  bool search(const std::string& title, const std::string& author, bool tryOpenLibrary, bool tryGoogle);
  // Each source's ids, in the order search() merges them; false (and the
  // failed step) when the source gave no usable answer.
  bool searchOpenLibrary(const std::string& title, const std::string& author, uint32_t* ids, size_t& topCount,
                         size_t& searchCount, size_t& total);
  bool searchGoogleBooks(const std::string& title, const std::string& author, char (*ids)[MAX_ID], size_t& count);
  void addCandidate(Source source, const char* id);
  // Grid ("M", ~180 px wide) or saved ("L", ~500-600 px) image of a candidate.
  static std::string coverUrl(const Candidate& candidate, bool large);
  void saveChoice(int index);
  void showMessage(const char* message);
  // STR_COVER_FAILED plus the step that failed and its HTTP status, so a
  // failure on the device can be told apart without a serial log. A second
  // step is shown after the first (both searches failed).
  void showFailure(const char* step, int httpStatus, const char* step2 = nullptr, int httpStatus2 = -1);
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
  char statusBuf[128] = {};
  // Up to MAX_POOL while searching; the first MAX_CANDIDATES kept ones after.
  Candidate candidates[MAX_POOL] = {};
  int candidateCount = 0;
  // Set by each source's search when it fails: the step and its HTTP status
  // (0 = no answer, -1 = not an HTTP step).
  const char* openLibraryFailStep = nullptr;
  int openLibraryFailStatus = 0;
  const char* googleFailStep = nullptr;
  int googleFailStatus = 0;
  int coverHeight = 0;
  unsigned long workEndedMs = 0;
};
