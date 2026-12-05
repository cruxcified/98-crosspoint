add_executable(GoogleBooksJsonParserTest
  GoogleBooksJsonParserTest.cpp
  ${REPO_ROOT}/lib/JsonParser/GoogleBooksJsonParser.cpp
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/src/StreamingJsonParser.cpp
)

target_include_directories(GoogleBooksJsonParserTest PRIVATE
  ${REPO_ROOT}/lib/JsonParser
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/include
)

target_link_libraries(GoogleBooksJsonParserTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(GoogleBooksJsonParserTest)
