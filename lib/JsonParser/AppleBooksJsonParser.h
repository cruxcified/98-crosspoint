#pragma once

#include <StreamingJsonParser.h>

#include <cstddef>

// Collects Apple Books cover artwork from an iTunes Search (media=ebook)
// answer as it streams in. Each "artworkUrl100" link
// (https://is1-ssl.mzstatic.com/image/thumb/<key>/100x100bb.jpg) is kept as
// its <key>, which serves the image at any size. Fixed-size storage; keys past
// MAX_BOOKS, repeated keys and keys that do not look like a URL path are
// dropped.
class AppleBooksJsonParser {
 public:
  static constexpr size_t MAX_BOOKS = 8;
  // Keys seen run 50-130 characters ("Publication126/v4/09/ff/8e/<uuid>/<file>.jpg").
  static constexpr size_t MAX_KEY = 160;

  AppleBooksJsonParser();

  AppleBooksJsonParser(const AppleBooksJsonParser&) = delete;
  AppleBooksJsonParser& operator=(const AppleBooksJsonParser&) = delete;

  void beginResponse();
  void feed(const char* data, size_t len);
  bool hasError() const { return parser.hasError(); }

  size_t artworkCount() const { return count; }
  const char* artworkAt(size_t index) const { return index < count ? keys[index] : ""; }

 private:
  static void sOnKey(void* ctx, const char* key, size_t len);
  static void sOnString(void* ctx, const char* value, size_t len);
  static void sOnNumber(void* ctx, const char* value, size_t len);
  static void sOnBool(void* ctx, bool value);
  static void sOnOther(void* ctx);

  void addFromLink(const char* link, size_t len);

  StreamingJsonParser parser;
  bool artworkKey = false;
  char keys[MAX_BOOKS][MAX_KEY] = {};
  size_t count = 0;
};
