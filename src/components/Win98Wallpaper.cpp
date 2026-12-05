#include "Win98Wallpaper.h"

#include <Bitmap.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>

namespace win98 {

namespace {

// Source size limits: bound the row buffers (at most 20 KB for a 32-bit BMP)
// and keep the 16.16 scale arithmetic inside 32 bits.
constexpr int MAX_SOURCE_WIDTH = 4096;
constexpr int MAX_SOURCE_HEIGHT = 8192;

// The desktop-only folder, then where the Custom sleep screen finds its
// images (see SleepActivity). The desktop-only folder comes first so that
// MAX_WALLPAPERS never leaves out a wallpaper saved by the Online screen.
constexpr char ROOT_SLEEP_BMP[] = "/sleep.bmp";
constexpr const char* WALLPAPER_DIRS[] = {WALLPAPER_DIR, "/sleep", "/.sleep"};

// The last finished wallpaper frame, in framebuffer format. One frame
// (48 KB on the X4 Pro) in PSRAM while a wallpaper is set, so desktop redraws
// and returns skip the SD read and dither. Touched only by the render task,
// except releaseWallpaper() from onEnter before the first render.
struct Cache {
  std::string key;
  HalMemory::PsramBuffer frame;
  size_t size = 0;
};
Cache cache;

// The finished frame on the card, so a wake (a full restart, which empties
// PSRAM) copies 48 KB instead of reading and dithering the BMP again.
// Layout: magic, key length, key, frame size, frame.
// Changing a sleep image or a /wallpapers file deletes it
// (forgetSavedWallpaper), since file dates are not reliable keys. Change the magic when the dither output changes.
constexpr char SAVED_FRAME_FILE[] = "/.crosspoint/wallpaper_frame.bin";
constexpr uint32_t SAVED_FRAME_MAGIC = 0x57393857;  // "W98W"
// The key is the wallpaper path (at most 159 bytes) plus size, date and screen size.
constexpr uint32_t MAX_KEY_LENGTH = 200;

bool loadSavedFrame(const GfxRenderer& r, const std::string& key) {
  if (key.size() > MAX_KEY_LENGTH) return false;
  HalFile file;
  if (!Storage.openFileForRead("W98", SAVED_FRAME_FILE, file)) return false;
  const auto readExact = [&file](void* buf, const size_t count) {
    return file.read(buf, count) == static_cast<int>(count);
  };
  uint32_t magic = 0;
  uint32_t keyLength = 0;
  char savedKey[MAX_KEY_LENGTH];
  uint32_t frameSize = 0;
  const size_t size = r.getBufferSize();
  if (!readExact(&magic, sizeof(magic)) || magic != SAVED_FRAME_MAGIC || !readExact(&keyLength, sizeof(keyLength)) ||
      keyLength != key.size() || !readExact(savedKey, keyLength) ||
      key.compare(0, keyLength, savedKey, keyLength) != 0 || !readExact(&frameSize, sizeof(frameSize)) ||
      frameSize != size) {
    return false;
  }
  // A short read leaves a partial frame; drawWallpaper then clears it and dithers the BMP.
  return readExact(r.getFrameBuffer(), size);
}

void saveFrame(const GfxRenderer& r, const std::string& key) {
  if (key.size() > MAX_KEY_LENGTH) return;
  HalFile file;
  if (!Storage.openFileForWrite("W98", SAVED_FRAME_FILE, file)) return;
  const uint32_t keyLength = key.size();
  const uint32_t frameSize = r.getBufferSize();
  bool ok = file.write(&SAVED_FRAME_MAGIC, sizeof(SAVED_FRAME_MAGIC)) == sizeof(SAVED_FRAME_MAGIC) &&
            file.write(&keyLength, sizeof(keyLength)) == sizeof(keyLength) &&
            file.write(key.data(), keyLength) == keyLength &&
            file.write(&frameSize, sizeof(frameSize)) == sizeof(frameSize) &&
            file.write(r.getFrameBuffer(), frameSize) == frameSize;
  file.close();
  if (!ok) {
    LOG_ERR("W98", "Cannot save wallpaper frame");
    Storage.remove(SAVED_FRAME_FILE);
  }
}

void keepFrame(const GfxRenderer& r, const std::string& key) {
  const size_t size = r.getBufferSize();
  if (!cache.frame || cache.size != size) {
    cache.frame = HalMemory::allocatePsram(size);
    cache.size = cache.frame ? size : 0;
    if (!cache.frame) {
      cache.key.clear();
      return;
    }
  }
  memcpy(cache.frame.get(), r.getFrameBuffer(), size);
  cache.key = key;
}

// Scales the bitmap to cover a w x h box (nearest pixel, centred crop) and
// Floyd-Steinberg dithers it to black and white, calling plot(x, y) for each
// black pixel. Reads only the source rows the box samples.
template <typename Plot>
bool ditherCover(const Bitmap& bmp, const int w, const int h, Plot&& plot) {
  const int bw = bmp.getWidth();
  const int bh = bmp.getHeight();
  if (w <= 0 || h <= 0 || bw <= 0 || bh <= 0 || bw > MAX_SOURCE_WIDTH || bh > MAX_SOURCE_HEIGHT) return false;

  auto rows = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(bw + bmp.getRowBytes()));
  auto errors = makeUniqueNoThrow<int16_t[]>(static_cast<size_t>(2 * (w + 2)));
  if (!rows || !errors) {
    LOG_ERR("W98", "OOM: wallpaper row buffers");
    return false;
  }
  uint8_t* gray = rows.get();
  uint8_t* raw = rows.get() + bw;
  int16_t* cur = errors.get();
  int16_t* next = errors.get() + w + 2;
  std::fill(cur, cur + w + 2, 0);

  // Source pixels per box pixel, 16.16 fixed point; cover = the smaller step.
  const uint32_t step = std::min((static_cast<uint32_t>(bw) << 16) / w, (static_cast<uint32_t>(bh) << 16) / h);
  const uint32_t offX = ((static_cast<uint32_t>(bw) << 16) - step * w) / 2;
  const uint32_t offY = ((static_cast<uint32_t>(bh) << 16) - step * h) / 2;

  int loadedRow = -1;
  for (int y = 0; y < h; ++y) {
    const int srcY = std::min(bh - 1, static_cast<int>((offY + step * y) >> 16));
    if (srcY != loadedRow) {
      if (bmp.readRowGray(srcY, gray, raw) != BmpReaderError::Ok) return false;
      loadedRow = srcY;
    }
    std::fill(next, next + w + 2, 0);
    for (int x = 0; x < w; ++x) {
      const int srcX = std::min(bw - 1, static_cast<int>((offX + step * x) >> 16));
      const int value = gray[srcX] + cur[x + 1];
      const bool black = value < 128;
      const int error = value - (black ? 0 : 255);
      if (black) plot(x, y);
      cur[x + 2] = static_cast<int16_t>(cur[x + 2] + error * 7 / 16);
      next[x] = static_cast<int16_t>(next[x] + error * 3 / 16);
      next[x + 1] = static_cast<int16_t>(next[x + 1] + error * 5 / 16);
      next[x + 2] = static_cast<int16_t>(next[x + 2] + error / 16);
    }
    std::swap(cur, next);
  }
  return true;
}

bool ditherToScreen(const GfxRenderer& r, const Bitmap& bmp) {
  r.clearScreen();
  return ditherCover(bmp, r.getScreenWidth(), r.getScreenHeight(),
                     [&r](const int x, const int y) { r.drawPixel(x, y, true); });
}

}  // namespace

bool wallpaperSupported() { return HalMemory::getPsramHeap().largestBlockBytes > 0; }

std::string wallpaperKey(const GfxRenderer& r, const char* path) {
  if (path == nullptr || path[0] == '\0' || !wallpaperSupported()) return {};
  HalFile file;
  if (!Storage.openFileForRead("W98", path, file)) return {};
  // The desktop is always portrait, so the screen size covers orientation.
  std::string key = path;
  key += '|' + std::to_string(file.size()) + '|' + std::to_string(file.modificationTime()) + '|' +
         std::to_string(r.getScreenWidth()) + 'x' + std::to_string(r.getScreenHeight());
  return key;
}

bool drawWallpaper(const GfxRenderer& r, const char* path, const std::string& key) {
  if (key.empty()) return false;
  if (cache.frame && cache.key == key && cache.size == r.getBufferSize()) {
    memcpy(r.getFrameBuffer(), cache.frame.get(), cache.size);
    return true;
  }
  if (loadSavedFrame(r, key)) {
    keepFrame(r, key);
    return true;
  }

  HalFile file;
  bool ok = Storage.openFileForRead("W98", path, file);
  if (ok) {
    Bitmap bmp(file);
    ok = bmp.parseHeaders() == BmpReaderError::Ok && ditherToScreen(r, bmp);
  }
  if (!ok) {
    LOG_ERR("W98", "Cannot draw wallpaper %s", path);
    r.clearScreen();
    return false;
  }
  keepFrame(r, key);
  saveFrame(r, key);
  return true;
}

void forgetSavedWallpaper() {
  if (Storage.exists(SAVED_FRAME_FILE)) Storage.remove(SAVED_FRAME_FILE);
}

void releaseWallpaper() {
  cache.frame.reset();
  cache.size = 0;
  cache.key.clear();
}

bool ditherWallpaperThumb(const char* path, const int w, const int h, uint8_t* bits) {
  const size_t stride = (static_cast<size_t>(w) + 7) / 8;
  memset(bits, 0, stride * h);
  HalFile file;
  if (!Storage.openFileForRead("W98", path, file)) return false;
  Bitmap bmp(file);
  if (bmp.parseHeaders() != BmpReaderError::Ok) return false;
  return ditherCover(bmp, w, h, [bits, stride](const int x, const int y) {
    bits[y * stride + (x >> 3)] |= static_cast<uint8_t>(0x80 >> (x & 7));
  });
}

std::vector<std::string> listWallpapers(const size_t limit, const size_t maxPathLen) {
  std::vector<std::string> paths;
  paths.reserve(limit);
  if (Storage.exists(ROOT_SLEEP_BMP)) paths.emplace_back(ROOT_SLEEP_BMP);
  char name[256];
  for (const char* dirPath : WALLPAPER_DIRS) {
    auto dir = Storage.open(dirPath);
    if (!dir || !dir.isDirectory()) continue;
    const size_t prefix = strlen(dirPath) + 1;
    for (auto entry = dir.openNextFile(); entry && paths.size() < limit; entry = dir.openNextFile()) {
      if (entry.isDirectory()) continue;
      entry.getName(name, sizeof(name));
      if (name[0] == '\0' || name[0] == '.' || !FsHelpers::hasBmpExtension(name)) continue;
      if (prefix + strlen(name) >= maxPathLen) continue;  // would not fit in the setting
      paths.emplace_back(std::string(dirPath) + '/' + name);
    }
  }
  std::sort(paths.begin(), paths.end());
  return paths;
}

}  // namespace win98
