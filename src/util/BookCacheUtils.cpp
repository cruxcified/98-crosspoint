#include "BookCacheUtils.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Xtc.h>
#include <strings.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>

#include "ClippingStore.h"
#include "components/Win98Wallpaper.h"

bool isBookCacheDirectoryName(const char* name) {
  if (!name) {
    return false;
  }

  constexpr char EPUB_PREFIX[] = "epub_";
  constexpr char TXT_PREFIX[] = "txt_";
  constexpr char XTC_PREFIX[] = "xtc_";

  return strncmp(name, EPUB_PREFIX, std::size(EPUB_PREFIX) - 1) == 0 ||
         strncmp(name, TXT_PREFIX, std::size(TXT_PREFIX) - 1) == 0 ||
         strncmp(name, XTC_PREFIX, std::size(XTC_PREFIX) - 1) == 0;
}

void clearBookCache(const std::string& path) {
  if (FsHelpers::hasReflowableBookExtension(path)) {
    Epub(path, "/.crosspoint").clearCache();
  } else if (FsHelpers::hasXtcExtension(path)) {
    Xtc(path, "/.crosspoint").clearCache();
  } else {
    return;
  }
  LOG_DBG("BookCache", "Done checking metadata cache for: %s", path.c_str());
}

namespace {
const char* skipExtraLeadingSlashes(const char* path) {
  while (path[0] == '/' && path[1] == '/') ++path;
  return path;
}
}  // namespace

std::string sleepImageCachePrefix(const std::string& path) {
  // FAT names are case-insensitive, so "/Sleep/A.bmp" and "/sleep/a.bmp" share a prefix.
  std::string key = skipExtraLeadingSlashes(path.c_str());
  std::transform(key.begin(), key.end(), key.begin(),
                 [](const unsigned char c) { return static_cast<char>(tolower(c)); });
  return "/.crosspoint/sleep_" + std::to_string(std::hash<std::string>{}(key)) + "_";
}

void removeSleepImageCaches(const std::string& path, const bool dropOldFormat) {
  auto dir = Storage.open("/.crosspoint");
  if (!dir || !dir.isDirectory()) return;
  constexpr size_t DIR_LEN = 13;  // "/.crosspoint/"
  const std::string prefix = sleepImageCachePrefix(path).substr(DIR_LEN);
  char cachePath[64] = "/.crosspoint/";
  char* const name = cachePath + DIR_LEN;
  for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    name[0] = '\0';
    entry.getName(name, sizeof(cachePath) - DIR_LEN);
    entry.close();
    // Only sleep_<key>.bmp: sleep_frame.bin must stay. A name without a second '_'
    // is from before per-image names.
    const size_t len = strlen(name);
    if (len <= 4 || strncmp(name, "sleep_", 6) != 0 || strcmp(name + len - 4, ".bmp") != 0) continue;
    if (strncmp(name, prefix.c_str(), prefix.size()) == 0 || (dropOldFormat && strchr(name + 6, '_') == nullptr)) {
      Storage.remove(cachePath);
    }
  }
}

void sleepImageChanged(const char* path) {
  path = skipExtraLeadingSlashes(path);
  // FAT names are case-insensitive.
  const size_t wallpaperDirLen = strlen(win98::WALLPAPER_DIR);
  if (strncasecmp(path, win98::WALLPAPER_DIR, wallpaperDirLen) == 0 && path[wallpaperDirLen] == '/') {
    win98::forgetSavedWallpaper();
    return;
  }
  if (strcasecmp(path, "/sleep.bmp") != 0 && strncasecmp(path, "/sleep/", 7) != 0 &&
      strncasecmp(path, "/.sleep/", 8) != 0) {
    return;
  }
  removeSleepImageCaches(path, true);
  win98::forgetSavedWallpaper();
}

bool removeBookFile(const std::string& path) {
  if (!Storage.remove(path.c_str())) return false;
  sleepImageChanged(path.c_str());
  clearBookCache(path);
  // A cover picked with Find Cover lives outside the cache.
  if (FsHelpers::hasReflowableBookExtension(path)) {
    const std::string customCover = Epub(path, "/.crosspoint").getCustomCoverPath();
    if (Storage.exists(customCover.c_str())) Storage.remove(customCover.c_str());
  }
  return ClippingStore::deleteForFilePath(path, "epub");
}
