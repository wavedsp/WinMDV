/************************************************************************
 *
 *  WinMDV - Markdown Document Model
 *
 *  FILE:      document.h
 *
 *  PURPOSE:   Turns a Markdown file into the RTF stream that the RichEdit
 *             reader displays, plus the headings and links the window needs
 *             for the contents sidebar and link clicks.
 *
 *             This part has no window dependency, so it is built as a static
 *             library and unit tested on its own.
 *
 *  Update:    2026.11 Created for WinMDV
 *
 ************************************************************************/

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace winmdv {

// The two MarkText palettes WinMDV offers.
enum class Theme { AyuDark, AyuLight };

// How a file's bytes were decoded, remembered between reloads.
enum class Encoding { Unknown, Utf8, Utf16, Ansi };

// Positions are UTF-16 character offsets into the reader text.
struct Heading {
  std::wstring title;
  std::wstring slug;          // GitHub style anchor, unique within the document
  unsigned level = 1;         // 1 to 6
  long position = 0;          // where RichEdit actually placed the heading
  long sourcePosition = 0;    // where RichEdit is expected to place it; the
                              // reader checks this before searching nearby
};

struct Link {
  std::wstring target;        // href or image src exactly as written, entities decoded
  long start = 0;             // in the reader, -1 when it could not be found
  long end = 0;
  std::wstring label;         // visible text, used to confirm the link's place in RichEdit
  long sourceStart = 0;       // expected start, as Heading::sourcePosition
};

struct Document {
  std::string rtf;
  std::wstring text;          // plain text as rendered; RichEdit's copy has one
                              // tab fewer per table row
  std::vector<Heading> headings;
  std::vector<Link> links;
};

// Both conversions throw on invalid input rather than substituting U+FFFD,
// so a damaged file is reported instead of silently shown wrong.
std::wstring FromUtf8(std::string_view text);
std::string ToUtf8(std::wstring_view text);

// Returns UTF-8. Accepts UTF-8 with or without a BOM and UTF-16 with a BOM;
// anything else is decoded with the Windows ANSI code page.
// `encoding` is in and out: pass what the last good read found (Unknown on
// first load), and it is updated to what this read found. A file known to
// be UTF-8 that now ends mid-character is a write still in progress and
// throws; on first load the same bytes are taken as ANSI, since a complete
// ANSI file can end in what looks like a UTF-8 lead byte.
// Also throws for files over 64 MB and for short reads.
std::string ReadMarkdown(const std::filesystem::path& path, Encoding& encoding);

std::wstring Slug(std::wstring_view text);

// Decodes %XX escapes in a link target. Returns the text unchanged when the
// decoded bytes are not valid UTF-8, so a stray '%' still finds its file.
std::wstring DecodeUrl(std::wstring_view text);

// `widthTwips` is the reader text width; tables are laid out to fill it.
Document RenderMarkdown(std::string_view markdown, int widthTwips = 12000, Theme theme = Theme::AyuDark);

} // namespace winmdv
