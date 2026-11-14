/************************************************************************
 *
 *  WinMDV - Inline Pictures
 *
 *  FILE:      pictures.h
 *
 *  PURPOSE:   Loads the local pictures a document shows inline. Each file
 *             is decoded once with the Windows Imaging Component (any
 *             format Windows can open: PNG, JPEG, GIF, BMP, TIFF, ICO, and
 *             WebP or HEIF where their codecs are installed), shrunk when
 *             huge, and kept ready for the RTF until it changes on disk.
 *
 *             Remote pictures are never fetched: a viewer that downloads
 *             whatever a document names would leak what is being read, and
 *             would wait on the network. They stay links.
 *
 *  Update:    2026.11 Created for WinMDV
 *
 ************************************************************************/

#pragma once

#include "document.h"

#include <filesystem>
#include <map>
#include <string>

namespace winmdv {

class PictureCache {
public:
  // `target` is the image path as the document wrote it, relative to
  // `folder`. Returns nullptr for URLs, missing files and files that do not
  // decode. The pointer is valid until the next call.
  const Picture* Find(const std::filesystem::path& folder, const std::wstring& target);

private:
  struct Entry {
    std::filesystem::file_time_type modified;
    uintmax_t size = 0;
    bool valid = false;
    Picture picture;
  };
  std::map<std::wstring, Entry> entries;
  size_t bytes = 0;
};

} // namespace winmdv
