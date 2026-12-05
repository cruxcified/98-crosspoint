#include "AppleBooksJsonParser.h"

#include <cstring>

namespace {
constexpr char THUMB_PATH[] = "/image/thumb/";
constexpr size_t THUMB_PATH_LEN = sizeof(THUMB_PATH) - 1;

// Characters of an already-encoded URL path; the key goes into a URL as is.
bool isPathChar(const char c) { return c > 0x20 && c < 0x7F && c != '?' && c != '#' && c != '"' && c != '\\'; }
}  // namespace

AppleBooksJsonParser::AppleBooksJsonParser()
    : parser(JsonCallbacks{this, sOnKey, sOnString, sOnNumber, sOnBool, sOnOther, sOnOther, sOnOther, sOnOther,
                           sOnOther}) {}

void AppleBooksJsonParser::beginResponse() {
  parser.reset();
  artworkKey = false;
}

void AppleBooksJsonParser::feed(const char* data, const size_t len) { parser.feed(data, len); }

void AppleBooksJsonParser::addFromLink(const char* link, const size_t len) {
  // The key runs from after "/image/thumb/" to the last '/', before the size.
  const char* end = link + len;
  const char* key = nullptr;
  for (const char* p = link; p + THUMB_PATH_LEN <= end; p++) {
    if (memcmp(p, THUMB_PATH, THUMB_PATH_LEN) == 0) {
      key = p + THUMB_PATH_LEN;
      break;
    }
  }
  if (!key) return;
  const char* keyEnd = end;
  while (keyEnd > key && keyEnd[-1] != '/') keyEnd--;
  if (keyEnd == key) return;
  keyEnd--;  // the '/' before the size
  const size_t keyLen = static_cast<size_t>(keyEnd - key);
  if (keyLen == 0 || keyLen >= MAX_KEY) return;
  for (size_t i = 0; i < keyLen; i++) {
    if (!isPathChar(key[i])) return;
  }
  for (size_t i = 0; i < count; i++) {
    if (strlen(keys[i]) == keyLen && memcmp(keys[i], key, keyLen) == 0) return;
  }
  if (count == MAX_BOOKS) return;
  memcpy(keys[count], key, keyLen);
  keys[count][keyLen] = '\0';
  count++;
}

void AppleBooksJsonParser::sOnKey(void* ctx, const char* key, const size_t len) {
  auto* self = static_cast<AppleBooksJsonParser*>(ctx);
  self->artworkKey = len == 13 && memcmp(key, "artworkUrl100", 13) == 0;
}

void AppleBooksJsonParser::sOnString(void* ctx, const char* value, const size_t len) {
  auto* self = static_cast<AppleBooksJsonParser*>(ctx);
  if (self->artworkKey) self->addFromLink(value, len);
  self->artworkKey = false;
}

void AppleBooksJsonParser::sOnNumber(void* ctx, const char*, size_t) { sOnOther(ctx); }

void AppleBooksJsonParser::sOnBool(void* ctx, bool) { sOnOther(ctx); }

void AppleBooksJsonParser::sOnOther(void* ctx) { static_cast<AppleBooksJsonParser*>(ctx)->artworkKey = false; }
