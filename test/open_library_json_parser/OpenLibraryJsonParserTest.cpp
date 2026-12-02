#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "lib/JsonParser/OpenLibraryJsonParser.h"

namespace {

const char* kSearch = R"({
  "numFound": 3, "start": 0, "numFoundExact": true,
  "docs": [
    {"key": "/works/OL27482W", "cover_i": 14627509, "first_publish_year": 1937},
    {"key": "/works/OL1W", "first_publish_year": 2001},
    {"key": "/works/OL2W", "cover_i": 555, "first_publish_year": 1999},
    {"key": "/works/OL3W", "cover_i": 14627509}
  ],
  "num_found": 3, "q": "", "offset": null
})";

// Shape of search.json with fields=key,cover_i,editions,editions.cover_i.
const char* kSearchWithEditions = R"({
  "numFound": 193, "start": 0, "numFoundExact": true,
  "docs": [
    {"cover_i": 252882, "key": "/works/OL20867W",
     "editions": {"numFound": 328, "start": 0, "numFoundExact": true, "docs": [{"cover_i": 15221776}]}},
    {"key": "/works/OL25411286W", "editions": {"numFound": 24, "start": 0, "docs": [{}]}},
    {"cover_i": 13995808, "key": "/works/OL30272167W",
     "editions": {"numFound": 15, "start": 0, "docs": [{"cover_i": 13995808}]}}
  ],
  "num_found": 193, "q": "", "offset": null
})";

// Shape of works/<id>.json.
const char* kWork = R"({
  "title": "Middlemarch", "key": "/works/OL20867W",
  "authors": [{"author": {"key": "/authors/OL4327048A"}, "type": {"key": "/type/author_role"}}],
  "description": {"type": "/type/text", "value": "A study of provincial life."},
  "covers": [252882, 8406786, -1, 111, 222],
  "subject_places": ["England"],
  "links": [{"title": "Wikipedia", "url": "https://en.wikipedia.org/wiki/Middlemarch", "type": {"key": "/type/link"}}],
  "latest_revision": 40, "revision": 40
})";

void feedInChunks(OpenLibraryJsonParser& parser, const char* json, size_t chunk) {
  const size_t len = strlen(json);
  for (size_t i = 0; i < len; i += chunk) parser.feed(json + i, std::min(chunk, len - i));
}

TEST(OpenLibraryJsonParser, SearchCollectsCoverIdsAndFirstWork) {
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  feedInChunks(parser, kSearch, 7);
  ASSERT_FALSE(parser.hasError());
  EXPECT_STREQ(parser.workKey(), "/works/OL27482W");
  ASSERT_EQ(parser.coverCount(), 2u);
  EXPECT_EQ(parser.coverAt(0), 14627509u);
  EXPECT_EQ(parser.coverAt(1), 555u);
}

TEST(OpenLibraryJsonParser, SearchCountsTheFirstHitsCovers) {
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  feedInChunks(parser, kSearchWithEditions, 5);
  ASSERT_FALSE(parser.hasError());
  EXPECT_STREQ(parser.workKey(), "/works/OL20867W");
  ASSERT_EQ(parser.coverCount(), 3u);
  EXPECT_EQ(parser.coverAt(0), 252882u);
  EXPECT_EQ(parser.coverAt(1), 15221776u);
  EXPECT_EQ(parser.coverAt(2), 13995808u);
  EXPECT_EQ(parser.firstHitCoverCount(), 2u);
}

TEST(OpenLibraryJsonParser, WorkTakesEveryCover) {
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  feedInChunks(parser, kWork, 13);
  ASSERT_FALSE(parser.hasError());
  ASSERT_EQ(parser.coverCount(), 4u);
  EXPECT_EQ(parser.coverAt(0), 252882u);
  EXPECT_EQ(parser.coverAt(1), 8406786u);
  EXPECT_EQ(parser.coverAt(2), 111u);
  EXPECT_EQ(parser.coverAt(3), 222u);
  EXPECT_STREQ(parser.workKey(), "/works/OL20867W");
}

TEST(OpenLibraryJsonParser, WorkAfterSearchAddsWithoutDuplicates) {
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  feedInChunks(parser, kSearchWithEditions, 64);
  parser.beginResponse();
  feedInChunks(parser, kWork, 64);
  ASSERT_EQ(parser.coverCount(), 6u);
  EXPECT_EQ(parser.coverAt(2), 13995808u);
  EXPECT_EQ(parser.coverAt(3), 8406786u);
  EXPECT_EQ(parser.coverAt(5), 222u);
  // The work's nested objects must not move the first hit's count.
  EXPECT_EQ(parser.firstHitCoverCount(), 2u);
}

TEST(OpenLibraryJsonParser, FirstHitWithoutCovers) {
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  const char* json = R"({"docs":[{"key":"/works/OL1W"},{"key":"/works/OL2W","cover_i":555}]})";
  parser.feed(json, strlen(json));
  ASSERT_EQ(parser.coverCount(), 1u);
  EXPECT_EQ(parser.firstHitCoverCount(), 0u);
}

TEST(OpenLibraryJsonParser, StopsAtCapacity) {
  std::string json = R"({"docs":[)";
  for (int i = 1; i <= 30; i++) {
    if (i > 1) json += ",";
    json += R"({"cover_i":)" + std::to_string(i * 10) + "}";
  }
  json += "]}";
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  parser.feed(json.data(), json.size());
  ASSERT_EQ(parser.coverCount(), OpenLibraryJsonParser::MAX_COVERS);
  EXPECT_EQ(parser.coverAt(0), 10u);
  EXPECT_EQ(parser.coverAt(OpenLibraryJsonParser::MAX_COVERS - 1), OpenLibraryJsonParser::MAX_COVERS * 10u);
  EXPECT_EQ(parser.workKey()[0], '\0');
}

TEST(OpenLibraryJsonParser, NoResults) {
  OpenLibraryJsonParser parser;
  parser.beginResponse();
  const char* json = R"({"numFound":0,"start":0,"docs":[]})";
  parser.feed(json, strlen(json));
  EXPECT_FALSE(parser.hasError());
  EXPECT_EQ(parser.coverCount(), 0u);
}

}  // namespace
