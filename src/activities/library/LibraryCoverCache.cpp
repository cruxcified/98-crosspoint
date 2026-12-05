#include "LibraryCoverCache.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "components/UITheme.h"

namespace {
// Below this largest free block, generation is skipped for this visit: an
// out-of-memory failure must not be recorded as "this book has no cover".
constexpr size_t MIN_GENERATE_HEAP = 48 * 1024;
}  // namespace

void LibraryCoverCache::setCoverHeight(const int height) {
  if (height == coverHeight) return;
  release();
  coverHeight = height;
}

void LibraryCoverCache::release() {
  for (auto& slot : slots) {
    slot.book.clear();
    slot.book.shrink_to_fit();
    slot.thumb.clear();
    slot.thumb.shrink_to_fit();
#ifdef BOARD_HAS_PSRAM
    forgetKept(slot);
#endif
    slot.state = State::Empty;
    slot.lastFrame = 0;
  }
}

LibraryCoverCache::Slot* LibraryCoverCache::slotFor(const std::string& book) {
  int oldest = 0;
  for (int i = 0; i < SLOTS; i++) {
    if (slots[i].state != State::Empty && slots[i].book == book) return &slots[i];
    if (slots[i].lastFrame < slots[oldest].lastFrame) oldest = i;
  }
  // Every slot belongs to a cover of this frame: draw a placeholder rather
  // than steal one.
  Slot& slot = slots[oldest];
  if (slot.state != State::Empty && slot.lastFrame == frame) return nullptr;
  slot.book = book;
#ifdef BOARD_HAS_PSRAM
  forgetKept(slot);
#endif
  std::string marker;
  if (!thumbPaths(book, slot.thumb, marker) || Storage.exists(marker.c_str())) {
    slot.state = State::NoCover;
  } else {
    slot.state = Storage.exists(slot.thumb.c_str()) ? State::Ready : State::Queued;
  }
  return &slot;
}

bool LibraryCoverCache::paint(const GfxRenderer& renderer, const Rect rect, const std::string& book) {
  if (book.empty() || coverHeight <= 0) return false;
  Slot* slot = slotFor(book);
  if (!slot) return false;
  slot->lastFrame = frame;
  if (slot->state != State::Ready) return false;
#ifdef BOARD_HAS_PSRAM
  if (slot->bits || (!slot->keepFailed && keepThumb(*slot))) {
    paintKept(renderer, *slot, rect);
    return true;
  }
  slot->keepFailed = true;
#endif
  HalFile file;
  if (!Storage.openFileForRead("LIB", slot->thumb, file)) return false;
  Bitmap bmp(file);
  bool drawn = false;
  if (bmp.parseHeaders() == BmpReaderError::Ok && bmp.getWidth() > 0 && bmp.getHeight() > 0) {
    drawn = GUI.drawCoverThumbFill(renderer, bmp, rect);
  }
  file.close();
  // A thumb that cannot be read keeps its placeholder for this visit.
  if (!drawn) slot->state = State::NoCover;
  return drawn;
}

#ifdef BOARD_HAS_PSRAM
void LibraryCoverCache::forgetKept(Slot& slot) {
  slot.bits.reset();
  slot.keepFailed = false;
}

bool LibraryCoverCache::keepThumb(Slot& slot) {
  HalFile file;
  if (!Storage.openFileForRead("LIB", slot.thumb, file)) return false;
  Bitmap bmp(file);
  if (bmp.parseHeaders() != BmpReaderError::Ok || !bmp.is1Bit()) return false;
  const int w = bmp.getWidth();
  const int h = bmp.getHeight();
  const size_t stride = (static_cast<size_t>(w) + 7) / 8;
  if (w <= 0 || h <= 0 || w > UINT16_MAX || stride * h > MAX_THUMB_BYTES) return false;

  auto bits = HalMemory::allocatePsram(stride * h);
  if (!bits) return false;
  // readNextRow() gives 2 bits per pixel; 3 is white, anything else black.
  const size_t outBytes = (static_cast<size_t>(w) + 3) / 4;
  auto rows = makeUniqueNoThrow<uint8_t[]>(outBytes + static_cast<size_t>(bmp.getRowBytes()));
  if (!rows) return false;
  uint8_t* out = rows.get();
  uint8_t* raw = rows.get() + outBytes;
  memset(bits.get(), 0, stride * h);
  for (int bmpY = 0; bmpY < h; bmpY++) {
    if (bmp.readNextRow(out, raw) != BmpReaderError::Ok) return false;
    uint8_t* line = bits.get() + stride * (bmp.isTopDown() ? bmpY : h - 1 - bmpY);
    for (int x = 0; x < w; x++) {
      if (((out[x >> 2] >> (6 - 2 * (x & 3))) & 0x3) != 3) line[x >> 3] |= static_cast<uint8_t>(0x80 >> (x & 7));
    }
  }
  slot.bits = std::move(bits);
  slot.bitsWidth = static_cast<uint16_t>(w);
  slot.bitsHeight = static_cast<uint16_t>(h);
  return true;
}

void LibraryCoverCache::paintKept(const GfxRenderer& renderer, const Slot& slot, const Rect rect) {
  const int w = slot.bitsWidth;
  const int h = slot.bitsHeight;
  const size_t stride = (static_cast<size_t>(w) + 7) / 8;
  const int x = rect.x + (rect.width - w) / 2;
  const int y = rect.y + (rect.height - h) / 2;
  // Same clip as drawCoverThumbFill: the art never spills out of its slot.
  const auto clip = renderer.getClipRect();
  const int left = std::max(rect.x, clip[0]);
  const int top = std::max(rect.y, clip[1]);
  renderer.setClipRect(left, top, std::max(0, std::min(rect.x + rect.width, clip[0] + clip[2]) - left),
                       std::max(0, std::min(rect.y + rect.height, clip[1] + clip[3]) - top));
  for (int row = 0; row < h; row++) {
    const uint8_t* line = slot.bits.get() + stride * row;
    for (size_t b = 0; b < stride; b++) {
      if (line[b] == 0) continue;
      for (int bit = 0; bit < 8; bit++) {
        if (line[b] & (0x80 >> bit)) renderer.drawPixel(x + static_cast<int>(b) * 8 + bit, y + row, true);
      }
    }
  }
  renderer.preserveImagePolarity(x, y, w, h);
  renderer.setClipRect(clip[0], clip[1], clip[2], clip[3]);
}
#endif

bool LibraryCoverCache::hasWork() const {
  return std::any_of(std::begin(slots), std::end(slots),
                     [this](const Slot& slot) { return slot.state == State::Queued && slot.lastFrame == frame; });
}

bool LibraryCoverCache::thumbPaths(const std::string& book, std::string& thumb, std::string& marker) const {
  // Constructors only derive cache paths; parsing happens in generateThumb().
  // ".nocover" replaced ".none" when large JPEG covers became decodable, so
  // books marked before that are tried again.
  const std::string suffix = "/thumb_" + std::to_string(coverHeight) + ".nocover";
  if (FsHelpers::hasReflowableBookExtension(book)) {
    auto epub = makeUniqueNoThrow<Epub>(book, "/.crosspoint");
    if (!epub) return false;
    thumb = epub->getThumbBmpPath(coverHeight);
    marker = epub->getCachePath() + suffix;
    return true;
  }
  if (FsHelpers::hasXtcExtension(book)) {
    auto xtc = makeUniqueNoThrow<Xtc>(book, "/.crosspoint");
    if (!xtc) return false;
    thumb = xtc->getThumbBmpPath(coverHeight);
    marker = xtc->getCachePath() + suffix;
    return true;
  }
  return false;
}

LibraryCoverCache::Generated LibraryCoverCache::generateThumb(const std::string& book) const {
  if (HalMemory::getInternalHeap().largestBlockBytes < MIN_GENERATE_HEAP) return Generated::Retry;
  // One parser at a time, on the heap: they exceed the task stack budget.
  if (FsHelpers::hasReflowableBookExtension(book)) {
    auto epub = makeUniqueNoThrow<Epub>(book, "/.crosspoint");
    if (!epub) return Generated::Retry;
    if (epub->generateThumbBmpFromSource(coverHeight)) return Generated::Done;
    // With enough heap, a failure here is the book: no cover, or one we
    // cannot read. The marker needs the cache folder.
    epub->setupCacheDir();
    return Generated::NoCover;
  }
  if (FsHelpers::hasXtcExtension(book)) {
    // The XTC cover is its first page, so a failure is memory or I/O.
    auto xtc = makeUniqueNoThrow<Xtc>(book, "/.crosspoint");
    if (xtc && xtc->load() && xtc->generateThumbBmp(coverHeight)) return Generated::Done;
    return Generated::Retry;
  }
  return Generated::NoCover;
}

bool LibraryCoverCache::loadNext() {
  Slot* const next = std::find_if(std::begin(slots), std::end(slots), [this](const Slot& slot) {
    return slot.state == State::Queued && slot.lastFrame == frame;
  });
  if (next == std::end(slots)) return false;
  // Placeholder stays for this visit unless the thumb is made.
  next->state = State::NoCover;
  const Generated result = generateThumb(next->book);
  if (result == Generated::Done) {
    next->state = State::Ready;
    return true;
  }
  if (result == Generated::NoCover) {
    // Remember the miss on the card, so coverless books are not parsed
    // again on every visit. "Delete Book Cache" clears it with the rest.
    std::string thumb;
    std::string marker;
    HalFile file;
    if (thumbPaths(next->book, thumb, marker) && Storage.openFileForWrite("LIB", marker, file)) file.close();
  }
  return false;
}
