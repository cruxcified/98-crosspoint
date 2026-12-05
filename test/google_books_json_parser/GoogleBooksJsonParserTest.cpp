#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "lib/JsonParser/GoogleBooksJsonParser.h"

namespace {

// Shape of books/v1/volumes with fields=items(volumeInfo/imageLinks/thumbnail).
const char* kVolumes = R"({
  "items": [
    {"volumeInfo": {"imageLinks": {"thumbnail":
      "http://books.google.com/books/content?id=zyTCAlFPjgYC&printsec=frontcover&img=1&zoom=1&edge=curl&source=gbs_api"}}},
    {"volumeInfo": {}},
    {"volumeInfo": {"imageLinks": {"thumbnail":
      "http://books.google.com/books/content?id=Pc3Z-AAA_MAJ&printsec=frontcover&img=1&zoom=1&source=gbs_api"}}},
    {"volumeInfo": {"imageLinks": {"thumbnail":
      "http://books.google.com/books/content?id=zyTCAlFPjgYC&printsec=frontcover&img=1&zoom=1"}}},
    {"volumeInfo": {"imageLinks": {"thumbnail": "http://books.google.com/books/content?printsec=frontcover&id=ab%22cd"}}},
    {"volumeInfo": {"imageLinks": {"smallThumbnail": "http://books.google.com/books/content?id=NOTTHIS0000&img=1"}}},
    {"volumeInfo": {"imageLinks": {"thumbnail": "http://books.google.com/books/content?printsec=frontcover&id=LAST12345678"}}}
  ]
})";

void feedInChunks(GoogleBooksJsonParser& parser, const char* json, size_t chunk) {
  const size_t len = strlen(json);
  for (size_t i = 0; i < len; i += chunk) parser.feed(json + i, std::min(chunk, len - i));
}

TEST(GoogleBooksJsonParser, CollectsIdsOfVolumesWithThumbnails) {
  GoogleBooksJsonParser parser;
  parser.beginResponse();
  feedInChunks(parser, kVolumes, 7);
  ASSERT_FALSE(parser.hasError());
  ASSERT_EQ(parser.volumeCount(), 3u);
  EXPECT_STREQ(parser.volumeAt(0), "zyTCAlFPjgYC");
  EXPECT_STREQ(parser.volumeAt(1), "Pc3Z-AAA_MAJ");
  EXPECT_STREQ(parser.volumeAt(2), "LAST12345678");
  EXPECT_STREQ(parser.volumeAt(3), "");
}

TEST(GoogleBooksJsonParser, StopsAtCapacity) {
  std::string json = R"({"items":[)";
  for (int i = 0; i < 10; i++) {
    if (i > 0) json += ",";
    json += R"({"volumeInfo":{"imageLinks":{"thumbnail":"http://x/books/content?id=VOL)" + std::to_string(i) +
            R"(&img=1"}}})";
  }
  json += "]}";
  GoogleBooksJsonParser parser;
  parser.beginResponse();
  parser.feed(json.data(), json.size());
  ASSERT_EQ(parser.volumeCount(), GoogleBooksJsonParser::MAX_VOLUMES);
  EXPECT_STREQ(parser.volumeAt(0), "VOL0");
  EXPECT_STREQ(parser.volumeAt(GoogleBooksJsonParser::MAX_VOLUMES - 1), "VOL7");
}

TEST(GoogleBooksJsonParser, RejectsOverlongIds) {
  const std::string longId(GoogleBooksJsonParser::MAX_ID, 'a');
  const std::string json =
      R"({"items":[{"volumeInfo":{"imageLinks":{"thumbnail":"http://x/c?id=)" + longId + R"("}}}]})";
  GoogleBooksJsonParser parser;
  parser.beginResponse();
  parser.feed(json.data(), json.size());
  EXPECT_EQ(parser.volumeCount(), 0u);
}

TEST(GoogleBooksJsonParser, NoResultsOrError) {
  GoogleBooksJsonParser parser;
  parser.beginResponse();
  const char* empty = "{}";
  parser.feed(empty, strlen(empty));
  EXPECT_FALSE(parser.hasError());
  EXPECT_EQ(parser.volumeCount(), 0u);

  parser.beginResponse();
  const char* quota = R"({"error":{"code":429,"message":"Quota exceeded","errors":[{"reason":"rateLimitExceeded"}]}})";
  parser.feed(quota, strlen(quota));
  EXPECT_FALSE(parser.hasError());
  EXPECT_EQ(parser.volumeCount(), 0u);
}

}  // namespace
