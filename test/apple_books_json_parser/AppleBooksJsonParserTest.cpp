#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "lib/JsonParser/AppleBooksJsonParser.h"

namespace {

// Shape of itunes.apple.com/search?media=ebook (fields trimmed).
std::string searchAnswer() {
  const std::string longDescription(3000, 'x');
  return R"({"resultCount":4,"results":[
    {"kind":"ebook","artworkUrl60":"https://is1-ssl.mzstatic.com/image/thumb/Publication113/v4/c9/0a/13/c90a1346-c64c-c73e-1b5a-9b5e2ea6584e/PD_Dracula-Adj.jpg/60x60bb.jpg",
     "artworkUrl100":"https://is1-ssl.mzstatic.com/image/thumb/Publication113/v4/c9/0a/13/c90a1346-c64c-c73e-1b5a-9b5e2ea6584e/PD_Dracula-Adj.jpg/100x100bb.jpg",
     "description":")" +
         longDescription + R"(", "price":0.00, "trackName":"Dracula"},
    {"kind":"ebook","artworkUrl100":"https://is1-ssl.mzstatic.com/image/thumb/Publication/a8/79/58/mzi.xkluralh.jpg/100x100bb.jpg",
     "averageUserRating":4.5},
    {"kind":"ebook","artworkUrl100":"https://is4-ssl.mzstatic.com/image/thumb/Publication113/v4/c9/0a/13/c90a1346-c64c-c73e-1b5a-9b5e2ea6584e/PD_Dracula-Adj.jpg/100x100bb.jpg"},
    {"kind":"ebook","artworkUrl100":"https://is1-ssl.mzstatic.com/image/thumb/Publication/a8/bad key.jpg/100x100bb.jpg"},
    {"kind":"ebook","artworkUrl100":"https://example.com/cover.jpg"},
    {"kind":"ebook","trackName":"artworkUrl100","artworkUrl100":null}
  ]})";
}

void feedInChunks(AppleBooksJsonParser& parser, const std::string& json, size_t chunk) {
  for (size_t i = 0; i < json.size(); i += chunk) parser.feed(json.data() + i, std::min(chunk, json.size() - i));
}

TEST(AppleBooksJsonParser, CollectsArtworkKeys) {
  AppleBooksJsonParser parser;
  parser.beginResponse();
  feedInChunks(parser, searchAnswer(), 7);
  ASSERT_FALSE(parser.hasError());
  ASSERT_EQ(parser.artworkCount(), 2u);
  EXPECT_STREQ(parser.artworkAt(0),
               "Publication113/v4/c9/0a/13/c90a1346-c64c-c73e-1b5a-9b5e2ea6584e/PD_Dracula-Adj.jpg");
  EXPECT_STREQ(parser.artworkAt(1), "Publication/a8/79/58/mzi.xkluralh.jpg");
  EXPECT_STREQ(parser.artworkAt(2), "");
}

TEST(AppleBooksJsonParser, StopsAtCapacityAndRejectsOverlongKeys) {
  std::string json = R"({"results":[)";
  for (int i = 0; i < 12; i++) {
    json += R"({"artworkUrl100":"https://is1-ssl.mzstatic.com/image/thumb/P/)" + std::to_string(i) +
            R"(.jpg/100x100bb.jpg"},)";
  }
  json += R"({"artworkUrl100":"https://is1-ssl.mzstatic.com/image/thumb/)" +
          std::string(AppleBooksJsonParser::MAX_KEY, 'a') + R"(/100x100bb.jpg"}]})";
  AppleBooksJsonParser parser;
  parser.beginResponse();
  parser.feed(json.data(), json.size());
  ASSERT_FALSE(parser.hasError());
  ASSERT_EQ(parser.artworkCount(), AppleBooksJsonParser::MAX_BOOKS);
  EXPECT_STREQ(parser.artworkAt(0), "P/0.jpg");
  EXPECT_STREQ(parser.artworkAt(AppleBooksJsonParser::MAX_BOOKS - 1), "P/7.jpg");
}

TEST(AppleBooksJsonParser, NoResults) {
  AppleBooksJsonParser parser;
  parser.beginResponse();
  const char* json = R"({"resultCount":0,"results":[]})";
  parser.feed(json, strlen(json));
  EXPECT_FALSE(parser.hasError());
  EXPECT_EQ(parser.artworkCount(), 0u);
}

}  // namespace
