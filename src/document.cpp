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
#include <stdexcept>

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

struct List {
  unsigned next;    // number of the next ordered item
  bool ordered;
};

// Receives the MD4C callbacks and writes RTF and the matching plain text side
// by side. The plain text lets the window map headings and links to RichEdit
// character positions without asking RichEdit to parse anything back.
class Renderer {
public:
  Document document;
  int width;                    // text width, twips
  bool paragraph = false;
  bool code = false;
  bool cell = false;
  bool tableHeader = false;
  unsigned columns = 0;
  unsigned quoteDepth = 0;
  std::vector<List> lists;
  std::wstring prefix;          // bullet or number waiting for the item's first paragraph
  std::vector<size_t> openLinks;
  std::map<std::wstring, unsigned> slugs;   // every slug handed out, with its repeat count
  // RichEdit drops the last cell's tab from each table row, so its text runs
  // one character behind ours per row. Counting them predicts where each
  // heading and link really lands.
  long droppedTabs = 0;
  // Headings cannot nest and nothing else is added to `headings` while one is
  // open, so the pointer stays valid until LeaveBlock clears it.
  Heading* heading = nullptr;

  // Colour table, 1 based as RTF numbers it. The palettes are MarkText's
  // Ayu Dark and Ayu Light themes:
  //    1 body text      2 page        3 strong        4 link, H2
  //    5 code fill      6 code text   7 H1 orange     8 H3 green
  //    9 H4 blue       10 H5         11 H6           12 quote text
  //   13 rules, borders              14 emphasis
  Renderer(int widthTwips, Theme theme) : width(std::clamp(widthTwips, 2400, 30000)) {
    const char* colors = theme == Theme::AyuLight
      ? "{\\colortbl;\\red87\\green95\\blue102;\\red250\\green250\\blue250;"
        "\\red87\\green95\\blue102;\\red57\\green158\\blue230;"
        "\\red240\\green240\\blue240;\\red87\\green95\\blue102;"
        "\\red250\\green141\\blue62;\\red134\\green179\\blue0;"
        "\\red85\\green180\\blue212;\\red163\\green122\\blue204;"
        "\\red240\\green113\\blue113;\\red152\\green157\\blue161;"
        "\\red219\\green219\\blue219;\\red230\\green186\\blue126;}"
      : "{\\colortbl;\\red179\\green177\\blue173;\\red10\\green14\\blue20;"
        "\\red230\\green225\\blue207;\\red57\\green186\\blue230;"
        "\\red19\\green23\\blue33;\\red191\\green189\\blue182;"
        "\\red255\\green143\\blue64;\\red194\\green217\\blue76;"
        "\\red89\\green194\\blue255;\\red242\\green150\\blue104;"
        "\\red240\\green113\\blue120;\\red98\\green106\\blue115;"
        "\\red38\\green49\\blue60;\\red255\\green180\\blue84;}";
    document.rtf = std::string("{\\rtf1\\ansi\\ansicpg1252\\deff0\\uc1"
      "{\\fonttbl{\\f0 Segoe UI;}{\\f1 Consolas;}}") + colors +
      "\\viewkind4\\deftab400\\paperw" + std::to_string(width) +
      "\\margl0\\margr0\\f0\\fs24\\cf1 ";
  }

  long Position() const { return static_cast<long>(document.text.size()); }
  long NativePosition() const { return Position() - droppedTabs; }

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
    document.rtf += "\\pard\\plain\\f0\\fs24\\cf1\\sa150\\sl340\\slmult0";
    const int indent = static_cast<int>(lists.size()) * 320 + static_cast<int>(quoteDepth) * 280;
    if (indent) document.rtf += "\\li" + std::to_string(indent);
    if (quoteDepth) document.rtf += "\\cf12\\brdrl\\brdrs\\brdrw18\\brdrcf13\\brsp100";
    // Hanging indent, so a wrapped list item lines up after its bullet.
    if (!prefix.empty()) document.rtf += "\\fi-240\\tx" + std::to_string(indent);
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

  void EnterBlock(MD_BLOCKTYPE type, void* detail) {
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
        StartParagraph("\\sb260\\sa160\\keepn\\b\\fs" + std::to_string(sizes[level - 1]) +
          "\\cf" + std::to_string(colors[level - 1]));
        document.headings.push_back({{}, {}, level, NativePosition(), NativePosition()});
        heading = &document.headings.back();
        break;
      }
      case MD_BLOCK_CODE:
        StartParagraph("\\f1\\fs22\\cf6\\cbpat5\\sb100\\sa160\\sl300\\li180\\ri180");
        code = true;
        break;
      case MD_BLOCK_HR:
        StartParagraph("\\cf13");
        Write(L"\u2014\u2014\u2014\u2014\u2014\u2014\u2014\u2014\u2014\u2014");
        EndParagraph();
        break;
      case MD_BLOCK_TABLE:
        EndParagraph();
        columns = static_cast<MD_BLOCK_TABLE_DETAIL*>(detail)->col_count;
        break;
      case MD_BLOCK_TR:
        // RichEdit has no automatic column widths, so columns share the text
        // width equally. 100 twips are kept back for the cell gaps.
        document.rtf += "\\trowd\\trgaph100\\trleft0";
        for (unsigned i = 0; i < columns; ++i) {
          document.rtf += "\\clbrdrt\\brdrs\\brdrw10\\brdrcf13"
            "\\clbrdrl\\brdrs\\brdrw10\\brdrcf13"
            "\\clbrdrb\\brdrs\\brdrw10\\brdrcf13"
            "\\clbrdrr\\brdrs\\brdrw10\\brdrcf13\\clcbpat" +
            std::to_string(tableHeader ? 5 : 2) + "\\cellx" +
            std::to_string(static_cast<unsigned>(width - 100) * (i + 1) / columns);
        }
        break;
      case MD_BLOCK_THEAD: tableHeader = true; break;
      case MD_BLOCK_TH:
      case MD_BLOCK_TD: {
        cell = true;
        document.rtf += "{\\pard\\intbl\\f0\\fs22\\cf1\\sa80\\sb80\\sl300 ";
        if (type == MD_BLOCK_TH) document.rtf += "\\b\\cf3 ";
        const auto align = static_cast<MD_BLOCK_TD_DETAIL*>(detail)->align;
        if (align == MD_ALIGN_CENTER) document.rtf += "\\qc ";
        if (align == MD_ALIGN_RIGHT) document.rtf += "\\qr ";
        break;
      }
      default: break;
    }
  }

  void LeaveBlock(MD_BLOCKTYPE type) {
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
      case MD_BLOCK_CODE: EndParagraph(); code = false; break;
      case MD_BLOCK_QUOTE: EndParagraph(); --quoteDepth; break;
      case MD_BLOCK_UL:
      case MD_BLOCK_OL: EndParagraph(); lists.pop_back(); break;
      case MD_BLOCK_THEAD: tableHeader = false; break;
      case MD_BLOCK_TH:
      case MD_BLOCK_TD:
        document.rtf += "\\cell}";
        document.text += L'\t';
        cell = false;
        break;
      case MD_BLOCK_TR:
        document.rtf += "\\row\n";
        document.text += L'\r';
        if (columns) ++droppedTabs;
        break;
      case MD_BLOCK_TABLE:
        document.rtf += "\\pard\\par ";
        document.text += L'\r';
        break;
      default: break;
    }
  }

  void EnterSpan(MD_SPANTYPE type, void* detail) {
    if (!paragraph && !cell) StartParagraph();
    document.rtf += "{";
    switch (type) {
      case MD_SPAN_EM: document.rtf += "\\i\\cf14 "; break;
      case MD_SPAN_STRONG: document.rtf += "\\b\\cf3 "; break;
      case MD_SPAN_DEL: document.rtf += "\\strike "; break;
      case MD_SPAN_CODE: document.rtf += "\\f1\\fs22\\cf6\\highlight5 "; break;
      case MD_SPAN_A: {
        const auto& href = static_cast<MD_SPAN_A_DETAIL*>(detail)->href;
        openLinks.push_back(document.links.size());
        document.links.push_back({Attribute(href), Position(), 0, {}});
        document.rtf += "\\ul\\cf4 ";
        break;
      }
      case MD_SPAN_IMG: {
        // Images are not drawn inline; the label is a link that opens the
        // picture in the default viewer. This keeps loading text-only fast.
        const auto& src = static_cast<MD_SPAN_IMG_DETAIL*>(detail)->src;
        openLinks.push_back(document.links.size());
        document.links.push_back({Attribute(src), Position(), 0, {}});
        document.rtf += "\\ul\\cf4 ";
        Write(L"[Image: ");
        break;
      }
      default: break;
    }
  }

  void LeaveSpan(MD_SPANTYPE type) {
    if (type == MD_SPAN_IMG) Write(L"]");
    if (type == MD_SPAN_A || type == MD_SPAN_IMG) {
      auto& link = document.links[openLinks.back()];
      link.end = Position();
      link.label = document.text.substr(link.start, link.end - link.start);
      // A link never spans a table row, so the whole label shifts alike.
      link.sourceStart = link.start - droppedTabs;
      link.start = link.sourceStart;
      link.end -= droppedTabs;
      openLinks.pop_back();
    }
    document.rtf += "}";
  }
};

}

// ===================== Public entry =======================

Document RenderMarkdown(std::string_view markdown, int widthTwips, Theme theme) {
  if (markdown.size() > std::numeric_limits<MD_SIZE>::max()) throw std::runtime_error("Markdown is too large.");
  Renderer renderer(widthTwips, theme);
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
  renderer.EndParagraph();
  renderer.document.rtf += "}";
  return std::move(renderer.document);
}

} // namespace winmdv
