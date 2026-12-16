/************************************************************************
 *
 *  WinMDV - Markdown Renderer
 *
 *  FILE:      document.cpp
 *
 *  PURPOSE:   Reads a Markdown file and renders it to RTF with MD4C.
 *
 *             MD4C is a streaming parser: it calls back on every block and
 *             span as it walks the text, and the Renderer below writes RTF
 *             directly from those callbacks. There is no intermediate HTML
 *             or DOM, which is most of why a large file opens in a few ms.
 *
 *             Raw HTML is switched off in the parser, so <script> and the
 *             like are shown as text, never interpreted.
 *
 *  Update:    2026.11 Created for WinMDV
 *
 ************************************************************************/

#include "document.h"
#include "emoji.h"
#include "highlight.h"

#include <windows.h>
#include <md4c.h>
extern "C" {
#include <entity.h>
}
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace winmdv {

// ===================== Text encoding =======================

std::wstring FromUtf8(std::string_view text) {
  if (text.empty()) return {};
  if (text.size() > INT_MAX) throw std::runtime_error("Text is too large.");
  const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
    static_cast<int>(text.size()), nullptr, 0);
  if (!count) throw std::runtime_error("This file is not valid UTF-8.");
  std::wstring result(count, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
    static_cast<int>(text.size()), result.data(), count);
  return result;
}

std::string ToUtf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
    static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  if (!count) throw std::runtime_error("Invalid Unicode text.");
  std::string result(count, '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
    static_cast<int>(text.size()), result.data(), count, nullptr, nullptr);
  return result;
}

// ===================== File reading =======================

namespace {

bool IsUtf8(std::string_view bytes) {
  // A null output buffer makes Windows validate without allocating the
  // UTF-16 copy, which MD4C does not need.
  return bytes.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
    static_cast<int>(bytes.size()), nullptr, 0) != 0;
}

// Byte count of an unfinished UTF-8 sequence at the end of the text, or 0.
size_t IncompleteTail(std::string_view bytes) {
  for (size_t length = 1; length <= 3 && length <= bytes.size(); ++length) {
    const auto ch = static_cast<unsigned char>(bytes[bytes.size() - length]);
    if ((ch & 0xc0) == 0x80) continue;                  // continuation byte
    const size_t needed = ch >= 0xf0 ? 4 : ch >= 0xe0 ? 3 : ch >= 0xc0 ? 2 : 1;
    return needed > length ? length : 0;
  }
  return 0;
}

} // namespace

std::string ReadMarkdown(const std::filesystem::path& path, Encoding& encoding) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("Cannot open this file.");
  input.seekg(0, std::ios::end);
  const auto size = input.tellg();
  if (size < 0 || size > 64 * 1024 * 1024) throw std::runtime_error("File exceeds the 64 MB reader limit.");
  input.seekg(0);
  std::string bytes(static_cast<size_t>(size), '\0');
  input.read(bytes.data(), size);
  // Fewer bytes than the size we just measured: the file is being rewritten.
  if (input.gcount() != size) throw std::runtime_error("The file changed while it was being read.");
  if (bytes.starts_with("\xef\xbb\xbf")) bytes.erase(0, 3);
  // Windows tools such as PowerShell 5 still write UTF-16 by default.
  if (bytes.starts_with("\xff\xfe") || bytes.starts_with("\xfe\xff")) {
    if (bytes.size() % 2) throw std::runtime_error("Truncated UTF-16 file.");
    const bool littleEndian = bytes.starts_with("\xff\xfe");
    std::wstring text;
    for (size_t i = 2; i < bytes.size(); i += 2) {
      const auto a = static_cast<unsigned char>(bytes[i]);
      const auto b = static_cast<unsigned char>(bytes[i + 1]);
      text.push_back(static_cast<wchar_t>(littleEndian ? a | (b << 8) : (a << 8) | b));
    }
    auto result = ToUtf8(text);
    encoding = Encoding::Utf16;
    return result;
  }
  if (IsUtf8(bytes)) {
    encoding = Encoding::Utf8;
    return bytes;
  }
  // A UTF-8 file caught mid-write by another program can only be broken at
  // the very end. Report that so the reader keeps its last good copy,
  // instead of showing the half file decoded as the wrong encoding. Only a
  // file already read as UTF-8 counts: a complete ANSI file can end in a
  // byte such as 0xE9 (é) that looks like the start of a UTF-8 character.
  const auto tail = IncompleteTail(bytes);
  const bool partial = tail && IsUtf8(std::string_view(bytes).substr(0, bytes.size() - tail));
  if (partial && encoding == Encoding::Utf8) throw std::runtime_error("This file ends inside a UTF-8 character.");
  // Otherwise assume an older file saved in the Windows ANSI code page
  // (e.g. Notepad before Windows 10 1903). When the system code page is
  // itself UTF-8 (the "Beta: Use Unicode UTF-8" option), Windows-1252 is the
  // most likely legacy encoding. No MB_ERR_INVALID_CHARS here: a stray byte
  // becomes a default character rather than refusing the whole file.
  const UINT codePage = GetACP() == CP_UTF8 ? 1252 : GetACP();
  const int count = MultiByteToWideChar(codePage, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
  if (!count) throw std::runtime_error("Cannot decode this file.");
  std::wstring text(count, L'\0');
  MultiByteToWideChar(codePage, 0, bytes.data(), static_cast<int>(bytes.size()), text.data(), count);
  auto result = ToUtf8(text);
  encoding = Encoding::Ansi;
  return result;
}

// ===================== Links and anchors =======================

std::wstring DecodeUrl(std::wstring_view text) {
  if (text.find(L'%') == std::wstring_view::npos) return std::wstring(text);
  const auto hex = [](char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
  };
  // Escapes are decoded as UTF-8 bytes, so %C3%A9 becomes one character.
  const auto bytes = ToUtf8(text);
  std::string decoded;
  for (size_t i = 0; i < bytes.size(); ++i) {
    const int high = i + 2 < bytes.size() && bytes[i] == '%' ? hex(bytes[i + 1]) : -1;
    const int low = high >= 0 ? hex(bytes[i + 2]) : -1;
    if (low >= 0) {
      decoded += static_cast<char>(high * 16 + low);
      i += 2;
    } else decoded += bytes[i];
  }
  const bool valid = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, decoded.data(),
    static_cast<int>(decoded.size()), nullptr, 0) != 0;
  return valid ? FromUtf8(decoded) : std::wstring(text);
}

// Follows the GitHub rule so links written for GitHub, MarkText or VS Code
// land on the same heading: lower case, spaces to '-', punctuation dropped
// except '-' and '_'.
std::wstring Slug(std::wstring_view text) {
  std::wstring result;
  for (const wchar_t ch : text) {
    if (ch == L' ' || ch == L'\t') result += L'-';
    else if (!iswpunct(ch) || ch == L'-' || ch == L'_') result += static_cast<wchar_t>(towlower(ch));
  }
  return result;
}

namespace {

// ===================== Entities and attributes =======================

// Out of range values and lone surrogates become U+FFFD, as CommonMark asks.
std::wstring Codepoint(unsigned value) {
  if (!value || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) value = 0xfffd;
  if (value <= 0xffff) return std::wstring(1, static_cast<wchar_t>(value));
  value -= 0x10000;
  return {static_cast<wchar_t>(0xd800 + (value >> 10)), static_cast<wchar_t>(0xdc00 + (value & 1023))};
}

std::wstring DecodeEntity(std::string_view entity) {
  if (entity.size() > 3 && entity[1] == '#') {
    const bool hex = entity[2] == 'x' || entity[2] == 'X';
    unsigned value = 0;
    for (size_t i = hex ? 3 : 2; i + 1 < entity.size(); ++i) {
      const char ch = entity[i];
      unsigned digit = 99;   // anything >= 16 means not a digit
      if (ch >= '0' && ch <= '9') digit = ch - '0';
      if (hex && ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10;
      if (hex && ch >= 'A' && ch <= 'F') digit = ch - 'A' + 10;
      const unsigned base = hex ? 16 : 10;
      if (digit >= base || value > (0x10ffff - digit) / base) return L"\ufffd";
      value = value * base + digit;
    }
    return Codepoint(value);
  }
  const ENTITY* found = entity_lookup(entity.data(), entity.size());
  if (!found) return FromUtf8(entity);
  return Codepoint(found->codepoints[0]) +
    (found->codepoints[1] ? Codepoint(found->codepoints[1]) : L"");
}

// MD4C hands attributes (href, src) over as runs of plain text and entities.
std::wstring Attribute(const MD_ATTRIBUTE& attribute) {
  std::wstring result;
  if (!attribute.size) return result;
  for (unsigned i = 0; attribute.substr_offsets[i] < attribute.size; ++i) {
    const auto start = attribute.substr_offsets[i];
    const auto end = attribute.substr_offsets[i + 1];
    const std::string_view text(attribute.text + start, end - start);
    result += attribute.substr_types[i] == MD_TEXT_ENTITY ? DecodeEntity(text) : FromUtf8(text);
  }
  return result;
}

// ===================== Renderer =======================

// The reader's faces, as the RTF font table numbers them.
enum class Face { Text, Code, Strong };

// Advance width of `ch` in `face`, in units of 1/2200 em, for laying tables
// out. RichEdit has no automatic column widths, so the renderer measures the
// cells itself with the same fonts RichEdit draws them in.
int Advance(wchar_t ch, Face face) {
  struct Fonts {
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT fonts[3]{};
    std::vector<int16_t> widths[3];
    std::mutex lock;
    Fonts() {
      const wchar_t* names[] = {L"Segoe UI", L"Consolas", L"Segoe UI Semibold"};
      for (int i = 0; i < 3; ++i) {
        fonts[i] = CreateFontW(-2200, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
          OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, names[i]);
        widths[i].assign(0x10000, -1);
      }
    }
    ~Fonts() {
      for (const auto font : fonts) if (font) DeleteObject(font);
      if (dc) DeleteDC(dc);
    }
  };
  static Fonts fonts;
  // East Asian text falls back to a font where it is a full em wide, and an
  // emoji is about an em for its two surrogates.
  if (ch >= 0xd800 && ch <= 0xdfff) return 1100;
  if ((ch >= 0x1100 && ch <= 0x115f) || (ch >= 0x2e80 && ch <= 0xa4cf) || (ch >= 0xac00 && ch <= 0xd7a3) ||
    (ch >= 0xf900 && ch <= 0xfaff) || (ch >= 0xff00 && ch <= 0xff60)) return 2200;
  const auto index = static_cast<int>(face);
  std::lock_guard guard(fonts.lock);
  auto& width = fonts.widths[index][ch];
  if (width < 0) {
    INT measured = 1100;
    if (!fonts.dc || !fonts.fonts[index] || !SelectObject(fonts.dc, fonts.fonts[index]) ||
      !GetCharWidth32W(fonts.dc, ch, ch, &measured)) measured = 1100;
    width = static_cast<int16_t>(std::clamp(measured, 0, 8800));
  }
  return width;
}

struct List {
  unsigned next;    // number of the next ordered item
  bool ordered;
};

// The widest a column's content wants to be, and the narrowest it can be
// without breaking a word, both in twips.
struct ColumnSize {
  double widest = 0;
  double longestWord = 0;
};

// Receives the MD4C callbacks and writes RTF and the matching plain text side
// by side. The plain text lets the window map headings and links to RichEdit
// character positions without asking RichEdit to parse anything back.
class Renderer {
public:
  Document document;
  int width;                    // text width, twips
  int scale;                    // text size, percent of normal
  const PictureSource& pictures;
  bool paragraph = false;
  bool code = false;
  bool cell = false;
  bool tableHeader = false;
  bool hideText = false;        // inside an image drawn as a picture: its alt text is not shown
  unsigned columns = 0;
  unsigned quoteDepth = 0;
  unsigned strongDepth = 0;
  unsigned codeDepth = 0;       // open inline code spans
  // The table being written: its rows go out with a placeholder where the
  // cell definitions belong, filled in once every cell has been measured.
  size_t tableStart = 0;
  std::vector<bool> rowHeaders;
  std::vector<ColumnSize> columnSizes;
  unsigned cellIndex = 0;
  double lineWidth = 0;         // the current cell's line, twips
  double wordWidth = 0;
  double cellWord = 0;          // its longest word so far
  static constexpr char RowPlaceholder = '\x01';
  std::wstring pending;         // ordinary text not yet written, so a :shortcode: split
                                // across MD4C callbacks is still seen whole
  std::wstring codeText;        // the current code block, coloured when it ends
  std::wstring codeLanguage;
  std::vector<List> lists;
  std::wstring prefix;          // bullet or number waiting for the item's first paragraph
  std::vector<size_t> openLinks;
  enum class Image { Link, Picture, Silent };
  std::vector<Image> images;    // open image spans, innermost last
  std::map<std::wstring, unsigned> slugs;   // every slug handed out, with its repeat count
  // Headings cannot nest and nothing else is added to `headings` while one is
  // open, so the pointer stays valid until LeaveBlock clears it.
  Heading* heading = nullptr;
  std::string_view source;      // the whole Markdown, for SourceMark offsets

  // Notes that reader text from here on comes from `text` in the source.
  // Pointers MD4C makes up itself (line breaks, entities it decoded) are not
  // in the source and are skipped.
  void Mark(long position, const char* text) {
    if (text < source.data() || text >= source.data() + source.size()) return;
    const auto offset = static_cast<size_t>(text - source.data());
    auto& marks = document.sources;
    if (!marks.empty()) {
      position = std::max(position, marks.back().position);
      if (offset <= marks.back().offset) return;
      if (position == marks.back().position) { marks.back().offset = offset; return; }
    }
    marks.push_back({position, offset});
  }
  // Colour table, 1 based as RTF numbers it. The palettes are MarkText's
  // Ayu Dark and Ayu Light themes:
  //    1 body text      2 page        3 strong        4 link, H2
  //    5 code fill      6 code text   7 H1 orange     8 H3 green
  //    9 H4 blue       10 H5         11 H6           12 quote text
  //   13 rules, borders              14 emphasis
  // and for code: 15 keyword  16 string  17 comment  18 number
  //               19 function 20 type
  Renderer(int widthTwips, Theme theme, int scalePercent, const PictureSource& source)
    : width(std::clamp(widthTwips, 2400, 30000)), scale(std::clamp(scalePercent, MinTextScale, MaxTextScale)),
      pictures(source) {
    const char* colors = theme == Theme::AyuLight
      ? "{\\colortbl;\\red87\\green95\\blue102;\\red250\\green250\\blue250;"
        "\\red87\\green95\\blue102;\\red57\\green158\\blue230;"
        "\\red240\\green240\\blue240;\\red87\\green95\\blue102;"
        "\\red250\\green141\\blue62;\\red134\\green179\\blue0;"
        "\\red85\\green180\\blue212;\\red163\\green122\\blue204;"
        "\\red240\\green113\\blue113;\\red152\\green157\\blue161;"
        "\\red219\\green219\\blue219;\\red230\\green186\\blue126;"
        "\\red250\\green141\\blue62;\\red118\\green160\\blue0;\\red135\\green140\\blue145;"
        "\\red163\\green122\\blue204;\\red219\\green140\\blue40;\\red57\\green158\\blue230;}"
      : "{\\colortbl;\\red179\\green177\\blue173;\\red10\\green14\\blue20;"
        "\\red230\\green225\\blue207;\\red57\\green186\\blue230;"
        "\\red19\\green23\\blue33;\\red191\\green189\\blue182;"
        "\\red255\\green143\\blue64;\\red194\\green217\\blue76;"
        "\\red89\\green194\\blue255;\\red242\\green150\\blue104;"
        "\\red240\\green113\\blue120;\\red98\\green106\\blue115;"
        "\\red38\\green49\\blue60;\\red255\\green180\\blue84;"
        "\\red255\\green143\\blue64;\\red170\\green217\\blue76;\\red125\\green133\\blue143;"
        "\\red210\\green166\\blue255;\\red255\\green180\\blue84;\\red89\\green194\\blue255;}";
    document.rtf = std::string("{\\rtf1\\ansi\\ansicpg1252\\deff0\\uc1"
      "{\\fonttbl{\\f0 Segoe UI;}{\\f1 Consolas;}{\\f2 Segoe UI Semibold;}}") + colors +
      "\\viewkind4" + Scaled("deftab", 400) + "\\paperw" + std::to_string(width) +
      "\\margl0\\margr0\\f0" + Scaled("fs", 24) + "\\cf1 ";
  }

  // An RTF control word with a size at 100 % (half points for \fs, twips
  // otherwise), scaled to the chosen text size. Widths that follow the
  // window, and border weights, are not scaled.
  std::string Scaled(const char* word, int value) const {
    return std::string("\\") + word + std::to_string((value * scale + 50) / 100);
  }

  long Position() const { return static_cast<long>(document.text.size()); }

  // Strong text, table headers and headings use the semibold face rather
  // than bold, which is heavy at reading sizes.
  static constexpr const char* Strong = "\\f2";

  // Half points of inline code: a step below the text around it, since
  // Consolas runs larger than Segoe UI at the same size.
  int CodeSize() const { return cell ? 20 : 22; }

  // Adds a written character to the current table cell's measurements.
  void MeasureCell(wchar_t ch) {
    if (ch == L'\v') {
      lineWidth = wordWidth = 0;
      return;
    }
    const auto face = codeDepth ? Face::Code : strongDepth || tableHeader ? Face::Strong : Face::Text;
    const int size = codeDepth ? CodeSize() : 22;
    const double advance = Advance(ch, face) * static_cast<double>(size) * scale / (220.0 * 100);
    lineWidth += advance;
    // RichEdit wraps at spaces and after hyphens.
    if (ch == L' ' || ch == L'\t') wordWidth = 0;
    else {
      wordWidth += advance;
      cellWord = std::max(cellWord, wordWidth);
      if (ch == L'-') wordWidth = 0;
    }
    if (cellIndex < columnSizes.size()) {
      auto& column = columnSizes[cellIndex];
      column.widest = std::max(column.widest, lineWidth);
      column.longestWord = std::max(column.longestWord, cellWord);
    }
  }

  // Column widths for the table just measured, in twips: each column gets
  // what its longest word needs, and the room left over goes to the columns
  // in proportion to how much more they want, as browsers lay tables out.
  // A table whose content fits is only as wide as it needs to be. When even
  // the longest words don't fit, short columns keep theirs and only the
  // columns with the longest words are cut to a common width, breaking
  // their words, rather than squeezing every column alike.
  std::vector<long> ColumnWidths() const {
    const double available = width - 100.0;
    constexpr double padding = 260;     // \trgaph on both sides, borders and some slack
    const double floor = 400, ceiling = available / 2;
    std::vector<double> narrowest, widest;
    double totalNarrowest = 0, totalWidest = 0;
    for (const auto& column : columnSizes) {
      const double low = std::clamp(column.longestWord + padding, floor, std::max(floor, ceiling));
      narrowest.push_back(low);
      totalNarrowest += low;
    }
    if (totalNarrowest > available) {
      auto sorted = narrowest;
      std::sort(sorted.begin(), sorted.end());
      double rest = available, cap = 0;
      for (size_t i = 0; i < sorted.size(); ++i) {
        const auto left = static_cast<double>(sorted.size() - i);
        if (sorted[i] * left > rest) {
          cap = rest / left;
          break;
        }
        rest -= sorted[i];
      }
      totalNarrowest = 0;
      for (auto& low : narrowest) totalNarrowest += low = std::min(low, cap);
    }
    for (size_t i = 0; i < columnSizes.size(); ++i) {
      widest.push_back(std::max(columnSizes[i].widest + padding, narrowest[i]));
      totalWidest += widest.back();
    }
    std::vector<long> result;
    for (size_t i = 0; i < columnSizes.size(); ++i) {
      double size = widest[i];
      if (totalWidest > available) {
        size = totalNarrowest >= available
          ? available * narrowest[i] / totalNarrowest
          : narrowest[i] + (widest[i] - narrowest[i]) * (available - totalNarrowest) / (totalWidest - totalNarrowest);
      }
      result.push_back(static_cast<long>(size));
    }
    return result;
  }

  // Puts each row's cell definitions in place of its placeholder.
  void FinishTable() {
    const auto widths = ColumnWidths();
    std::string definitions[2];
    for (int header = 0; header < 2; ++header) {
      long edge = 0;
      for (const auto size : widths) {
        edge += size;
        definitions[header] += "\\clbrdrt\\brdrs\\brdrw10\\brdrcf13"
          "\\clbrdrl\\brdrs\\brdrw10\\brdrcf13"
          "\\clbrdrb\\brdrs\\brdrw10\\brdrcf13"
          "\\clbrdrr\\brdrs\\brdrw10\\brdrcf13\\clcbpat" +
          std::to_string(header ? 5 : 2) + "\\cellx" + std::to_string(edge);
      }
    }
    std::string table;
    table.reserve(document.rtf.size() - tableStart + rowHeaders.size() * definitions[0].size());
    size_t row = 0;
    for (size_t at = tableStart; at < document.rtf.size(); ++at) {
      const char ch = document.rtf[at];
      if (ch != RowPlaceholder) table += ch;
      else table += definitions[row < rowHeaders.size() && rowHeaders[row++] ? 1 : 0];
    }
    document.rtf.replace(tableStart, std::string::npos, table);
  }

  void EndParagraph() {
    if (!paragraph) return;
    document.rtf += "\\par\n";
    document.text += L'\r';
    paragraph = false;
  }

  void StartParagraph(const std::string& style = {}) {
    EndParagraph();
    // \sa space after and \sl line spacing are twips; 340 is about 1.4 lines
    // of 12 pt text.
    document.rtf += "\\pard\\plain\\f0" + Scaled("fs", 24) + "\\cf1" + Scaled("sa", 150) + Scaled("sl", 340) + "\\slmult0";
    const int indent = static_cast<int>(lists.size()) * 320 + static_cast<int>(quoteDepth) * 280;
    if (indent) document.rtf += Scaled("li", indent);
    if (quoteDepth) document.rtf += "\\cf12\\brdrl\\brdrs\\brdrw18\\brdrcf13" + Scaled("brsp", 100);
    // Hanging indent, so a wrapped list item lines up after its bullet.
    if (!prefix.empty()) document.rtf += Scaled("fi", -240) + Scaled("tx", indent);
    document.rtf += style + " ";
    paragraph = true;
    if (!prefix.empty()) {
      const auto marker = std::move(prefix);
      prefix.clear();
      Write(marker);
    }
  }

  void Write(std::wstring_view text) {
    if (!paragraph && !cell) StartParagraph();
    for (const wchar_t ch : text) {
      if (heading) heading->title += ch == L'\n' ? L' ' : ch;
      if (ch == L'\r') continue;
      if (cell) MeasureCell(ch == L'\n' ? L'\v' : ch);
      // \v is RichEdit's soft line break, a new line inside the same paragraph.
      if (ch == L'\n' || ch == L'\v') {
        document.rtf += "\\line ";
        document.text += L'\v';
      } else if (ch == L'\t') {
        document.rtf += "\\tab ";
        document.text += ch;
      } else {
        if (ch == L'\\' || ch == L'{' || ch == L'}') document.rtf += '\\';
        if (ch >= 32 && ch < 127) document.rtf += static_cast<char>(ch);
        // RTF takes \u as a signed 16 bit value, and "?" is the fallback a
        // non-Unicode reader would show. Surrogate pairs go out as two \u.
        else document.rtf += "\\u" + std::to_string(static_cast<int16_t>(ch)) + "?";
        document.text += ch;
      }
    }
  }

  void Flush() {
    if (pending.empty()) return;
    const auto text = ReplaceEmoji(pending);
    pending.clear();
    Write(text);
  }

  std::string CodeStyle() const {
    return "\\f1" + Scaled("fs", 22) + "\\cf6\\cbpat5" + Scaled("sb", 100) + Scaled("sa", 160) +
      Scaled("sl", 300) + Scaled("li", 180) + Scaled("ri", 180);
  }

  // Writes a code block's text in its language's colours. The characters are
  // exactly those of the plain block, so positions are not affected.
  void WriteCode(std::wstring_view language, std::wstring_view text) {
    // Colour table entry by Token; 0 keeps the block's own colour.
    static constexpr int colors[] = {0, 15, 16, 17, 18, 19, 20, 16, 11};
    size_t at = 0;
    for (const auto& span : Highlight(language, text)) {
      const auto piece = text.substr(at, span.length);
      at += span.length;
      const int color = colors[static_cast<int>(span.token)];
      if (!color) {
        Write(piece);
        continue;
      }
      document.rtf += "{\\cf" + std::to_string(color) + " ";
      Write(piece);
      document.rtf += "}";
    }
  }

  void CodeBlock(std::wstring_view language, std::wstring_view text) {
    StartParagraph(CodeStyle());
    WriteCode(language, text);
    EndParagraph();
  }

  // Draws an image where its alt text would be. A picture follows the text
  // size like everything else (100 % shows one image pixel per 96 dpi
  // pixel), but is never wider than the column it sits in. RichEdit holds it
  // as one object character, U+FFFC.
  bool EmbedPicture(const std::wstring& target) {
    if (!pictures) return false;
    const Picture* picture = pictures(target);
    if (!picture || !picture->width || !picture->height || picture->hex.empty()) return false;
    const long long indent = static_cast<long long>(lists.size()) * 320 + static_cast<long long>(quoteDepth) * 280;
    long long room = cell ? (width - 100) / std::max(columns, 1u) - 200 : width - indent * scale / 100;
    room = std::max(room, 300LL);
    long long goalWidth = picture->width * 15LL * scale / 100;
    long long goalHeight = picture->height * 15LL * scale / 100;
    if (goalWidth > room) {
      goalHeight = goalHeight * room / goalWidth;
      goalWidth = room;
    }
    if (cell && cellIndex < columnSizes.size()) {
      // A picture is one unbreakable word.
      lineWidth += static_cast<double>(goalWidth);
      wordWidth += static_cast<double>(goalWidth);
      cellWord = std::max(cellWord, wordWidth);
      auto& column = columnSizes[cellIndex];
      column.widest = std::max(column.widest, lineWidth);
      column.longestWord = std::max(column.longestWord, cellWord);
    }
    document.rtf += std::string("{\\pict") + (picture->jpeg ? "\\jpegblip" : "\\pngblip") +
      "\\picw" + std::to_string(picture->width) + "\\pich" + std::to_string(picture->height) +
      "\\picwgoal" + std::to_string(std::max(goalWidth, 15LL)) + "\\pichgoal" + std::to_string(std::max(goalHeight, 15LL)) +
      "\n" + picture->hex + "}";
    document.text += L'\uFFFC';
    return true;
  }

  void EnterBlock(MD_BLOCKTYPE type, void* detail) {
    Flush();
    switch (type) {
      case MD_BLOCK_QUOTE: EndParagraph(); ++quoteDepth; break;
      case MD_BLOCK_UL: lists.push_back({1, false}); break;
      case MD_BLOCK_OL: lists.push_back({static_cast<MD_BLOCK_OL_DETAIL*>(detail)->start, true}); break;
      case MD_BLOCK_LI: {
        EndParagraph();
        const auto* item = static_cast<MD_BLOCK_LI_DETAIL*>(detail);
        if (item->is_task) prefix = item->task_mark == ' ' ? L"\u2610\t" : L"\u2611\t";
        else if (!lists.empty() && lists.back().ordered) prefix = std::to_wstring(lists.back().next++) + L".\t";
        else prefix = L"\u2022\t";
        break;
      }
      case MD_BLOCK_P: StartParagraph(); break;
      case MD_BLOCK_H: {
        const auto level = static_cast<MD_BLOCK_H_DETAIL*>(detail)->level;
        const int sizes[] = {44, 38, 34, 30, 28, 26};   // half points, H1 to H6
        const int colors[] = {7, 4, 8, 9, 10, 11};      // colour table entries
        StartParagraph(Scaled("sb", 260) + Scaled("sa", 160) + "\\keepn" + Strong + Scaled("fs", sizes[level - 1]) +
          "\\cf" + std::to_string(colors[level - 1]));
        document.headings.push_back({{}, {}, level, Position(), Position()});
        heading = &document.headings.back();
        break;
      }
      case MD_BLOCK_CODE:
        StartParagraph(CodeStyle());
        code = true;
        codeText.clear();
        codeLanguage = Attribute(static_cast<MD_BLOCK_CODE_DETAIL*>(detail)->lang);
        break;
      case MD_BLOCK_HR:
        StartParagraph("\\cf13");
        Write(L"\u2014\u2014\u2014\u2014\u2014\u2014\u2014\u2014\u2014\u2014");
        EndParagraph();
        break;
      case MD_BLOCK_TABLE:
        EndParagraph();
        columns = static_cast<MD_BLOCK_TABLE_DETAIL*>(detail)->col_count;
        tableStart = document.rtf.size();
        rowHeaders.clear();
        columnSizes.assign(columns, {});
        break;
      case MD_BLOCK_TR:
        // The cell definitions take the placeholder's place when the table
        // ends (FinishTable). 100 twips are kept back for the cell gaps.
        // RichEdit stores a row as U+FFF9 CR, each cell ended by U+0007,
        // U+FFFB CR.
        document.rtf += std::string("\\trowd\\trgaph100\\trleft0") + RowPlaceholder;
        document.text += L"\uFFF9\r";
        rowHeaders.push_back(tableHeader);
        cellIndex = 0;
        break;
      case MD_BLOCK_THEAD: tableHeader = true; break;
      case MD_BLOCK_TH:
      case MD_BLOCK_TD: {
        cell = true;
        lineWidth = wordWidth = cellWord = 0;
        document.rtf += "{\\pard\\intbl\\f0" + Scaled("fs", 22) + "\\cf1" + Scaled("sa", 80) + Scaled("sb", 80) +
          Scaled("sl", 300) + " ";
        if (type == MD_BLOCK_TH) document.rtf += std::string(Strong) + "\\cf3 ";
        const auto align = static_cast<MD_BLOCK_TD_DETAIL*>(detail)->align;
        if (align == MD_ALIGN_CENTER) document.rtf += "\\qc ";
        if (align == MD_ALIGN_RIGHT) document.rtf += "\\qr ";
        break;
      }
      default: break;
    }
  }

  void LeaveBlock(MD_BLOCKTYPE type) {
    Flush();
    switch (type) {
      case MD_BLOCK_H: {
        // Repeated titles get -1, -2 and so on, as GitHub numbers them. A
        // number that collides with a real title ("A", "A-1", "A") moves on
        // to the next free one, so every anchor is unique.
        const auto base = Slug(heading->title);
        auto slug = base;
        if (slugs.contains(slug)) {
          auto& repeat = slugs[base];
          do slug = base + L"-" + std::to_wstring(++repeat);
          while (slugs.contains(slug));
        }
        slugs.emplace(slug, 0);
        heading->slug = slug;
        heading = nullptr;
        EndParagraph();
        break;
      }
      case MD_BLOCK_P:
      case MD_BLOCK_LI: EndParagraph(); prefix.clear(); break;
      case MD_BLOCK_CODE:
        WriteCode(codeLanguage, codeText);
        codeText.clear();
        EndParagraph();
        code = false;
        break;
      case MD_BLOCK_QUOTE: EndParagraph(); --quoteDepth; break;
      case MD_BLOCK_UL:
      case MD_BLOCK_OL: EndParagraph(); lists.pop_back(); break;
      case MD_BLOCK_THEAD: tableHeader = false; break;
      case MD_BLOCK_TH:
      case MD_BLOCK_TD:
        document.rtf += "\\cell}";
        document.text += L'\a';
        cell = false;
        ++cellIndex;
        break;
      case MD_BLOCK_TR:
        document.rtf += "\\row\n";
        document.text += L"\uFFFB\r";
        break;
      case MD_BLOCK_TABLE:
        FinishTable();
        document.rtf += "\\pard\\par ";
        document.text += L'\r';
        break;
      default: break;
    }
  }

  void EnterSpan(MD_SPANTYPE type, void* detail) {
    Flush();
    if (!paragraph && !cell) StartParagraph();
    document.rtf += "{";
    switch (type) {
      case MD_SPAN_EM: document.rtf += "\\i\\cf14 "; break;
      case MD_SPAN_STRONG: ++strongDepth; document.rtf += std::string(Strong) + "\\cf3 "; break;
      case MD_SPAN_DEL: document.rtf += "\\strike "; break;
      case MD_SPAN_CODE: ++codeDepth; document.rtf += "\\f1" + Scaled("fs", CodeSize()) + "\\cf6\\highlight5 "; break;
      case MD_SPAN_A: {
        const auto& href = static_cast<MD_SPAN_A_DETAIL*>(detail)->href;
        openLinks.push_back(document.links.size());
        document.links.push_back({Attribute(href), Position(), 0, {}});
        document.rtf += "\\ul\\cf4 ";
        break;
      }
      case MD_SPAN_IMG: {
        // An image inside the alt text of a picture is not shown at all.
        if (hideText) {
          images.push_back(Image::Silent);
          break;
        }
        // A picture the source can supply is drawn inline; anything else
        // (a remote URL, a missing file) becomes a link labelled with the
        // alt text that opens the picture in the default viewer. Either
        // way the image is a link, so clicking a picture opens it too.
        const auto target = Attribute(static_cast<MD_SPAN_IMG_DETAIL*>(detail)->src);
        openLinks.push_back(document.links.size());
        document.links.push_back({target, Position(), 0, {}});
        if (EmbedPicture(target)) {
          images.push_back(Image::Picture);
          hideText = true;
          break;
        }
        images.push_back(Image::Link);
        document.rtf += "\\ul\\cf4 ";
        Write(L"[Image: ");
        break;
      }
      default: break;
    }
  }

  void LeaveSpan(MD_SPANTYPE type) {
    Flush();
    if (type == MD_SPAN_STRONG && strongDepth) --strongDepth;
    if (type == MD_SPAN_CODE && codeDepth) --codeDepth;
    if (type == MD_SPAN_IMG) {
      const auto image = images.back();
      images.pop_back();
      if (image == Image::Silent) {
        document.rtf += "}";
        return;
      }
      if (image == Image::Picture) hideText = false;
      else Write(L"]");
    }
    if (type == MD_SPAN_A || type == MD_SPAN_IMG) {
      auto& link = document.links[openLinks.back()];
      link.end = Position();
      link.label = document.text.substr(link.start, link.end - link.start);
      link.sourceStart = link.start;
      openLinks.pop_back();
    }
    document.rtf += "}";
  }
};

// YAML front matter: "---" alone on the first line, closed by a "---" or
// "..." line. Returns the offset where the Markdown body starts, 0 when
// there is no front matter; `yaml` gets the lines in between.
size_t FrontMatter(std::string_view markdown, std::string_view& yaml) {
  const auto lineEnd = [&](size_t from) {
    const auto end = markdown.find('\n', from);
    return end == std::string_view::npos ? markdown.size() : end;
  };
  const auto line = [&](size_t from, size_t to) {
    auto text = markdown.substr(from, to - from);
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
  };
  const auto first = lineEnd(0);
  if (line(0, first) != "---") return 0;
  for (size_t at = first + 1; at < markdown.size();) {
    const auto end = lineEnd(at);
    const auto text = line(at, end);
    if (text == "---" || text == "...") {
      yaml = markdown.substr(first + 1, at - first - 1);
      return std::min(end + 1, markdown.size());
    }
    at = end + 1;
  }
  return 0;
}

}

// ===================== Public entry =======================

size_t SourceOffset(const Document& document, std::string_view markdown, long position) {
  const auto& marks = document.sources;
  const auto after = std::upper_bound(marks.begin(), marks.end(), position,
    [](long value, const SourceMark& mark) { return value < mark.position; });
  if (after == marks.begin()) return 0;
  const auto& mark = *std::prev(after);
  // Walks on through the run, one reader character per source character,
  // but never past the end of its line: markup and entities can make the
  // two differ, and the line is what matters most.
  size_t offset = std::min(mark.offset, markdown.size());
  for (long left = position - mark.position; left > 0 && offset < markdown.size(); ) {
    const auto byte = static_cast<unsigned char>(markdown[offset]);
    if (byte == '\r' || byte == '\n') break;
    size_t length = 1;
    while (offset + length < markdown.size() && (static_cast<unsigned char>(markdown[offset + length]) & 0xc0) == 0x80) ++length;
    left -= byte >= 0xf0 ? 2 : 1;
    offset += length;
  }
  return offset;
}

SourcePlace LocateSource(std::string_view markdown, size_t offset) {
  SourcePlace place;
  offset = std::min(offset, markdown.size());
  for (size_t i = 0; i < offset; ++i) {
    const auto byte = static_cast<unsigned char>(markdown[i]);
    if (byte == '\r' || byte == '\n') {
      const bool pair = byte == '\r' && i + 1 < markdown.size() && markdown[i + 1] == '\n';
      if (pair && i + 1 < offset) ++i;
      else if (pair) break;         // the offset is between CR and LF; stay on this line
      place.richEditOffset += 1;
      place.editOffset += pair ? 2 : 1;
      ++place.line;
      place.column = 1;
      continue;
    }
    if ((byte & 0xc0) == 0x80) continue;           // UTF-8 continuation byte
    const long units = byte >= 0xf0 ? 2 : 1;        // beyond the BMP: a surrogate pair
    place.richEditOffset += units;
    place.editOffset += units;
    place.column += static_cast<size_t>(units);
  }
  return place;
}

Document RenderMarkdown(std::string_view markdown, int widthTwips, Theme theme, int scalePercent,
  const PictureSource& pictures) {
  if (markdown.size() > std::numeric_limits<MD_SIZE>::max()) throw std::runtime_error("Markdown is too large.");
  Renderer renderer(widthTwips, theme, scalePercent, pictures);
  renderer.source = markdown;
  // Front matter is metadata for static site generators and note apps, not
  // part of the text; it is shown as a YAML block, as MarkText does, rather
  // than read as a rule and a heading.
  std::string_view yaml;
  if (const auto body = FrontMatter(markdown, yaml)) {
    if (!yaml.empty()) {
      renderer.Mark(renderer.Position(), yaml.data());
      renderer.CodeBlock(L"yaml", FromUtf8(yaml));
    }
    markdown.remove_prefix(body);
  }
  MD_PARSER parser{};
  parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
    MD_FLAG_PERMISSIVEAUTOLINKS | MD_FLAG_NOHTML;   // GitHub flavour, minus raw HTML
  parser.enter_block = [](MD_BLOCKTYPE type, void* detail, void* context) {
    static_cast<Renderer*>(context)->EnterBlock(type, detail); return 0;
  };
  parser.leave_block = [](MD_BLOCKTYPE type, void*, void* context) {
    static_cast<Renderer*>(context)->LeaveBlock(type); return 0;
  };
  parser.enter_span = [](MD_SPANTYPE type, void* detail, void* context) {
    static_cast<Renderer*>(context)->EnterSpan(type, detail); return 0;
  };
  parser.leave_span = [](MD_SPANTYPE type, void*, void* context) {
    static_cast<Renderer*>(context)->LeaveSpan(type); return 0;
  };
  parser.text = [](MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* context) {
    auto& output = *static_cast<Renderer*>(context);
    if (output.hideText) return 0;
    if (output.code) {
      output.Mark(output.Position() + static_cast<long>(output.codeText.size()), text);
      output.codeText += type == MD_TEXT_NULLCHAR ? std::wstring(L"\ufffd") : FromUtf8({text, size});
      return 0;
    }
    if (type == MD_TEXT_NORMAL) {
      output.Mark(output.Position() + static_cast<long>(output.pending.size()), text);
      output.pending += FromUtf8({text, size});
      return 0;
    }
    output.Flush();
    output.Mark(output.Position(), text);
    if (type == MD_TEXT_SOFTBR) output.Write(L" ");
    else if (type == MD_TEXT_BR) output.Write(L"\v");
    else if (type == MD_TEXT_NULLCHAR) output.Write(L"\ufffd");
    else if (type == MD_TEXT_ENTITY) output.Write(DecodeEntity({text, size}));
    else output.Write(FromUtf8({text, size}));
    return 0;
  };
  const int result = md_parse(markdown.data(), static_cast<MD_SIZE>(markdown.size()), &parser, &renderer);
  if (result) {
    throw std::runtime_error("Markdown parsing failed.");
  }
  renderer.Flush();
  renderer.EndParagraph();
  renderer.document.rtf += "}";
  return std::move(renderer.document);
}

} // namespace winmdv
