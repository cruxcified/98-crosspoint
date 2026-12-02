#pragma once

#include <StreamingJsonParser.h>

#include <cstddef>

// Collects Google Books volume ids from a books/v1/volumes search as it
// streams in. Only volumes with a cover count: the id is read from each
// "thumbnail" link (".../books/content?id=<id>&..."), which Google lists only
// when it has a cover image. Fixed-size storage; ids past MAX_VOLUMES,
// repeated ids and ids that do not look like volume ids are dropped.
class GoogleBooksJsonParser {
 public:
  static constexpr size_t MAX_VOLUMES = 6;
  // Volume ids are 12 characters ("zyTCAlFPjgYC"); room to spare.
  static constexpr size_t MAX_ID = 24;

  GoogleBooksJsonParser();

  GoogleBooksJsonParser(const GoogleBooksJsonParser&) = delete;
  GoogleBooksJsonParser& operator=(const GoogleBooksJsonParser&) = delete;

  void beginResponse();
  void feed(const char* data, size_t len);
  bool hasError() const { return parser.hasError(); }

  size_t volumeCount() const { return count; }
  const char* volumeAt(size_t index) const { return index < count ? ids[index] : ""; }

 private:
  static void sOnKey(void* ctx, const char* key, size_t len);
  static void sOnString(void* ctx, const char* value, size_t len);
  static void sOnOther(void* ctx);
  static void sOnBool(void* ctx, bool value);
  static void sOnNumber(void* ctx, const char* value, size_t len);

  void addFromLink(const char* link, size_t len);

  StreamingJsonParser parser;
  bool thumbnailKey = false;
  char ids[MAX_VOLUMES][MAX_ID] = {};
  size_t count = 0;
};
