add_executable(AppleBooksJsonParserTest
  AppleBooksJsonParserTest.cpp
  ${REPO_ROOT}/lib/JsonParser/AppleBooksJsonParser.cpp
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/src/StreamingJsonParser.cpp
)

target_include_directories(AppleBooksJsonParserTest PRIVATE
  ${REPO_ROOT}/lib/JsonParser
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/include
)

target_link_libraries(AppleBooksJsonParserTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(AppleBooksJsonParserTest)
