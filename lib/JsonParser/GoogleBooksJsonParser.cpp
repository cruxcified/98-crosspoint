#include "GoogleBooksJsonParser.h"

#include <cstring>

namespace {
bool isIdChar(const char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}
}  // namespace

GoogleBooksJsonParser::GoogleBooksJsonParser()
    : parser(JsonCallbacks{this, sOnKey, sOnString, sOnNumber, sOnBool, sOnOther, sOnOther, sOnOther, sOnOther,
                           sOnOther}) {}

void GoogleBooksJsonParser::beginResponse() {
  parser.reset();
  thumbnailKey = false;
}

void GoogleBooksJsonParser::feed(const char* data, const size_t len) { parser.feed(data, len); }

void GoogleBooksJsonParser::addFromLink(const char* link, const size_t len) {
  // The "id" query parameter: after '?' or '&', up to the next '&'.
  const char* end = link + len;
  const char* id = nullptr;
  for (const char* p = link; p + 3 < end; p++) {
    if ((*p == '?' || *p == '&') && p[1] == 'i' && p[2] == 'd' && p[3] == '=') {
      id = p + 4;
      break;
    }
  }
  if (!id) return;
  size_t idLen = 0;
  while (id + idLen < end && id[idLen] != '&') {
    if (!isIdChar(id[idLen])) return;
    idLen++;
  }
  if (idLen == 0 || idLen >= MAX_ID) return;
  for (size_t i = 0; i < count; i++) {
    if (strlen(ids[i]) == idLen && memcmp(ids[i], id, idLen) == 0) return;
  }
  if (count == MAX_VOLUMES) return;
  memcpy(ids[count], id, idLen);
  ids[count][idLen] = '\0';
  count++;
}

void GoogleBooksJsonParser::sOnKey(void* ctx, const char* key, const size_t len) {
  auto* self = static_cast<GoogleBooksJsonParser*>(ctx);
  self->thumbnailKey = len == 9 && memcmp(key, "thumbnail", 9) == 0;
}

void GoogleBooksJsonParser::sOnString(void* ctx, const char* value, const size_t len) {
  auto* self = static_cast<GoogleBooksJsonParser*>(ctx);
  if (self->thumbnailKey) self->addFromLink(value, len);
  self->thumbnailKey = false;
}

void GoogleBooksJsonParser::sOnNumber(void* ctx, const char*, size_t) { sOnOther(ctx); }

void GoogleBooksJsonParser::sOnBool(void* ctx, bool) { sOnOther(ctx); }

void GoogleBooksJsonParser::sOnOther(void* ctx) { static_cast<GoogleBooksJsonParser*>(ctx)->thumbnailKey = false; }
