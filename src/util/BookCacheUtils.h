#pragma once

#include <string>

// Clears the reading cache for a book file if its extension is recognised
// (EPUB, XTC, or TXT). Does nothing for other file types.
void clearBookCache(const std::string& path);

// Call after the file at `path` is replaced or removed. If it is a custom sleep
// image (/sleep.bmp, or a file in /sleep or /.sleep), removes its converted
// copies in /.crosspoint so the next sleep converts it again. Other images keep theirs.
// Desktop-only wallpapers (/wallpapers) have no such copies, but the desktop's
// saved frame is dropped for them too.
void sleepImageChanged(const char* path);

// "/.crosspoint/sleep_<path hash>_": every converted copy of the sleep image at `path` starts with it.
std::string sleepImageCachePrefix(const std::string& path);

// Removes the converted copies of the sleep image at `path`; with `dropOldFormat`,
// also copies named before per-image names existed.
void removeSleepImageCaches(const std::string& path, bool dropOldFormat);

// Returns true if the directory name matches a book cache entry.
bool isBookCacheDirectoryName(const char* name);

// Delete a local book and its local clipping state after the file is removed.
bool removeBookFile(const std::string& path);
