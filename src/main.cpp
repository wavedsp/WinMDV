/************************************************************************
 *
 *  WinMDV - MD File Viewer for Windows
 *
 *  FILE:      main.cpp
 *
 *  PURPOSE:   The application window: tabs, toolbar, contents sidebar,
 *             find bar and status line around a read-only RichEdit reader.
 *
 *             Everything is plain Win32. The reader is the RichEdit control
 *             that ships with Windows (Msftedit.dll), fed the RTF made by
 *             document.cpp, so start-up costs one DLL load and no runtime.
 *             The tab strip, toolbar and status line are painted by hand
 *             into one back buffer, which is why there are no button
 *             controls: hits[] records what was drawn where.
 *
 *             Settings and the open-tab session live in
 *             %USERPROFILE%\.winmdv\settings.ini, as WPlayer and WVista keep
 *             theirs in %USERPROFILE%. A second launch hands its files to the
 *             running window and exits.
 *
 *  Update:    2026.11 Created for WinMDV
 *
 ************************************************************************/

#include "document.h"
#include "resource.h"
#include "version.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <richedit.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>

namespace {

using Clock = std::chrono::steady_clock;

// MarkText's Ayu themes. `title` is the H1 orange, used for the About title.
struct Palette {
  winmdv::Theme theme;
  const wchar_t* name;
  bool dark;
  COLORREF background;             // reader page
  COLORREF sidebar;                // tab strip, contents, status line
  COLORREF surface;                // active tab, buttons, find box
  COLORREF foreground;
  COLORREF muted;
  COLORREF accent;
  COLORREF title;
};

constexpr Palette AyuDark{winmdv::Theme::AyuDark, L"Ayu Dark", true,
  RGB(10, 14, 20), RGB(7, 10, 14), RGB(19, 23, 33), RGB(179, 177, 173),
  RGB(98, 106, 115), RGB(57, 186, 230), RGB(255, 143, 64)};
constexpr Palette AyuLight{winmdv::Theme::AyuLight, L"Ayu Light", false,
  RGB(250, 250, 250), RGB(245, 245, 245), RGB(231, 232, 233), RGB(87, 95, 102),
  RGB(134, 140, 145), RGB(57, 158, 230), RGB(250, 141, 62)};

// The tab strip shows every open file, ten to a row in at most two rows, so
// nothing is ever scrolled out of sight. Opening more is refused with a warning.
constexpr size_t MaxTabs = 20;
constexpr size_t TabsPerRow = 10;
constexpr int TabRowHeight = 38;   // 96 dpi pixels
// The sidebar lists at most this many headings. Each tree item is a native
// allocation and a text measurement, so a generated file with a million
// headings would otherwise stall the window.
constexpr size_t MaxContents = 2000;

// The active file is polled once a second. A time and size check is one
// metadata call and needs no watcher thread.
constexpr UINT RefreshTimer = 1;
// Tables are laid out to the text width, so a width change means a fresh
// render. The timer waits for a drag or resize to settle before doing it.
constexpr UINT ReflowTimer = 2;
constexpr UINT SmokeTimer = 3;
constexpr UINT ScrollMessage = WM_APP + 1;   // sync the sidebar after RichEdit has scrolled
constexpr UINT OpenMessage = WM_APP + 2;     // open files handed over by a second launch
constexpr UINT WarnMessage = WM_APP + 3;     // report refused files once the window is up

// Toolbar and keyboard commands
constexpr int OpenCommand = 100;
constexpr int FindCommand = 101;
constexpr int EditCommand = 102;
constexpr int ReloadCommand = 103;
constexpr int TocCommand = 104;
constexpr int FindNextCommand = 105;
constexpr int FindPreviousCommand = 106;
constexpr int HideFindCommand = 107;
constexpr int AboutCommand = 108;
constexpr int ThemeCommand = 109;

struct Options {
  std::filesystem::path profile;   // --profile <dir>, keeps tests away from the real settings
  std::filesystem::path report;    // --report <file>, where --smoke-test writes its result
  std::vector<std::filesystem::path> paths;
  bool smoke = false;              // --smoke-test, a self-check that leaves settings untouched
};

struct Tab {
  std::filesystem::path path;
  std::string source;              // kept so a width change re-renders without re-reading
  winmdv::Document document;
  winmdv::Encoding encoding = winmdv::Encoding::Unknown;   // as last read successfully
  // Last good read, or before the first good read, the last failed attempt,
  // so a file that cannot be read is retried only after it changes.
  std::filesystem::file_time_type modified{};
  uintmax_t size = 0;
  POINT scroll{};                  // reading position the user wants
  // A reload can show a shorter document that cannot scroll as far as
  // `scroll`, e.g. a file caught while being rewritten. While the reader
  // stays at the clamped position the wanted one is kept, so the finished
  // file comes back at the old place.
  bool clamped = false;
  long clampedAt = 0;
  std::set<std::wstring> collapsed;   // slugs of folded sidebar entries
  bool loaded = false;             // restored tabs load only when first shown
  int renderWidth = 0;             // twips the document was laid out for, 0 to force a render
};

// A clickable area of the hand-painted chrome.
struct Hit {
  RECT rect;
  int command;                     // a toolbar command, or -1 select tab, -2 close tab
  int tab = -1;
};

// ===================== Helpers =======================

struct Stream {
  const std::string& bytes;
  size_t offset = 0;
};

// EM_STREAMIN pulls the RTF through this callback in chunks.
DWORD CALLBACK StreamIn(DWORD_PTR cookie, LPBYTE buffer, LONG count, LONG* read) {
  auto& input = *reinterpret_cast<Stream*>(cookie);
  const auto remaining = input.bytes.size() - input.offset;
  const auto length = std::min(remaining, static_cast<size_t>(count));
  memcpy(buffer, input.bytes.data() + input.offset, length);
  input.offset += length;
  *read = static_cast<LONG>(length);
  return 0;
}

std::wstring WindowText(HWND window) {
  const int length = GetWindowTextLengthW(window);
  std::wstring text(static_cast<size_t>(length) + 1, L'\0');
  const int copied = GetWindowTextW(window, text.data(), length + 1);
  text.resize(copied);
  return text;
}

// The text exactly as RichEdit holds it, table cell marks included, so that
// character positions agree with EM_EXSETSEL. 1200 is the UTF-16 code page.
std::wstring RichText(HWND view) {
  GETTEXTLENGTHEX length{GTL_NUMCHARS | GTL_PRECISE, 1200};
  const auto count = SendMessageW(view, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&length), 0);
  std::wstring text(static_cast<size_t>(count) + 2, L'\0');
  GETTEXTEX get{static_cast<DWORD>(text.size() * sizeof(wchar_t)), GT_DEFAULT, 1200, nullptr, nullptr};
  const auto copied = SendMessageW(view, EM_GETTEXTEX, reinterpret_cast<WPARAM>(&get),
    reinterpret_cast<LPARAM>(text.data()));
  text.resize(static_cast<size_t>(copied));
  return text;
}

void Fill(HDC dc, RECT rect, COLORREF color) {
  const HBRUSH brush = CreateSolidBrush(color);
  FillRect(dc, &rect, brush);
  DeleteObject(brush);
}

// ===================== Settings file =======================

std::filesystem::path KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR folder = nullptr;
  const HRESULT result = SHGetKnownFolderPath(id, 0, nullptr, &folder);
  if (FAILED(result)) throw std::runtime_error("Cannot locate the user profile directory.");
  std::filesystem::path path(folder);
  CoTaskMemFree(folder);
  return path;
}

// GetPrivateProfileString only reads Unicode when the file starts with a UTF-16 BOM,
// so the file is created here with one rather than left to WritePrivateProfileString,
// which would make an ANSI file and lose non-Latin file names.
void CreateDefaultSettings(const std::filesystem::path& path) {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (!error && size > 0) return;
  const std::wstring defaults = L"[WinMDV]\r\nCount=0\r\nActive=-1\r\nSidebarWidth=280\r\nTocVisible=1\r\nTheme=dark\r\n";
  std::ofstream output(path, std::ios::binary);
  output.write("\xff\xfe", 2);
  output.write(reinterpret_cast<const char*>(defaults.data()),
    static_cast<std::streamsize>(defaults.size() * sizeof(wchar_t)));
}

// Settings live in %USERPROFILE%\.winmdv, like WPlayer and WVista.
std::filesystem::path ProfilePath(const Options& options) {
  const auto directory = options.profile.empty()
    ? KnownFolder(FOLDERID_Profile) / L".winmdv"
    : std::filesystem::absolute(options.profile);
  std::filesystem::create_directories(directory);
  const auto state = directory / L"settings.ini";
  CreateDefaultSettings(state);
  return state;
}

// ===================== Application =======================

class App {
public:
  Options options;
  std::filesystem::path state;     // settings.ini
  std::vector<Tab> tabs;
  HWND window = nullptr;
  HWND reader = nullptr;           // read-only RichEdit
  HWND tree = nullptr;             // contents sidebar
  HWND splitter = nullptr;
  HWND search = nullptr;
  HWND tips = nullptr;             // tooltips with the full path of each tab
  HFONT font = nullptr;
  HFONT smallFont = nullptr;
  const Palette* colors = &AyuDark;
  HBRUSH editBrush = nullptr;
  HBRUSH dialogBrush = nullptr;
  std::vector<Hit> hits;           // rebuilt on every paint
  std::vector<HTREEITEM> treeItems;   // the first headings, up to MaxContents
  std::vector<std::wstring> refused;  // files not opened because MaxTabs were open
  std::vector<std::wstring> incoming; // paths from a second launch, opened by OpenMessage
  std::wstring tipText;            // must outlive the TTN_GETDISPINFO reply
  size_t tipCount = 0;             // tools registered with `tips`, one per tab
  int layoutRows = 1;              // tab rows the current layout was made for
  int minimumTabWidth = 0;         // physical pixels, measured in CreateFonts
  int active = -1;
  int sidebarWidth = 280;          // as chosen by the user, 96 dpi pixels
  int actualSidebar = 280;         // as laid out, physical pixels
  UINT dpi = 96;
  bool tocVisible = true;
  bool findVisible = false;
  bool dragging = false;
  // Guards against our own tree changes being taken for user clicks, which
  // would otherwise jump the document while the sidebar is rebuilt or synced.
  bool rebuildingTree = false;
  bool synchronizingTree = false;
  // The heading last chosen in the sidebar, and where the reader was left.
  struct Jump {
    int tab = -1;
    size_t heading = 0;
    LONG scroll = -1;
  } jumped;
  // A tab pressed with the left button; it becomes a drag once the mouse
  // moves past the system drag distance.
  int pressedTab = -1;
  POINT pressedAt{};
  bool draggingTab = false;
  std::wstring status;
  Clock::time_point started;
  double startupMs = 0;            // launch to first frame on screen
  int smokeResult = 0;

  App(Options initialOptions, Clock::time_point start)
    : options(std::move(initialOptions)), state(ProfilePath(options)), started(start) {}

  ~App() {
    if (font) DeleteObject(font);
    if (smallFont) DeleteObject(smallFont);
    if (editBrush) DeleteObject(editBrush);
    if (dialogBrush) DeleteObject(dialogBrush);
  }

  // 96 dpi design pixels to physical pixels for the window's monitor.
  int Px(int value) const { return MulDiv(value, static_cast<int>(dpi), 96); }

  int TabRows() const { return tabs.size() > TabsPerRow ? 2 : 1; }

  // Height of the tab strip; the toolbar and everything below start here.
  int StripHeight() const { return Px(TabRowHeight) * TabRows(); }

  Tab* Current() {
    return active >= 0 && active < static_cast<int>(tabs.size()) ? &tabs[active] : nullptr;
  }

  // ===================== Session =======================

  std::wstring ReadSetting(const std::wstring& key, const std::wstring& fallback = L"") const {
    std::wstring value(32768, L'\0');   // long enough for any path
    const DWORD count = GetPrivateProfileStringW(L"WinMDV", key.c_str(), fallback.c_str(),
      value.data(), static_cast<DWORD>(value.size()), state.c_str());
    value.resize(count);
    return value;
  }

  int ReadNumber(const wchar_t* key, int fallback) const {
    return static_cast<int>(GetPrivateProfileIntW(L"WinMDV", key, fallback, state.c_str()));
  }

  void Save() {
    // A smoke test opens and resizes things on purpose; it must not leave
    // that behind as the user's session.
    if (options.smoke) return;
    CaptureScroll();
    // The user may have deleted the file while we ran; recreate it with the
    // BOM before WritePrivateProfileString makes an ANSI one.
    CreateDefaultSettings(state);
    const auto write = [&](const std::wstring& key, const std::wstring& value) {
      WritePrivateProfileStringW(L"WinMDV", key.c_str(), value.c_str(), state.c_str());
    };
    write(L"Count", std::to_wstring(tabs.size()));
    write(L"Active", std::to_wstring(active));
    write(L"SidebarWidth", std::to_wstring(sidebarWidth));
    write(L"TocVisible", tocVisible ? L"1" : L"0");
    write(L"Theme", colors->dark ? L"dark" : L"light");
    for (size_t i = 0; i < tabs.size(); ++i) {
      const auto suffix = std::to_wstring(i);
      write(L"File" + suffix, tabs[i].path.wstring());
      write(L"Scroll" + suffix, std::to_wstring(tabs[i].scroll.y));
      // Folded sections are stored by slug, so they survive edits that move
      // headings around. Slugs never contain a tab.
      std::wstring collapsed;
      for (const auto& slug : tabs[i].collapsed) collapsed += slug + L"\t";
      write(L"Collapsed" + suffix, collapsed);
    }
    WINDOWPLACEMENT placement{sizeof(placement)};
    GetWindowPlacement(window, &placement);
    // The normal position, so a maximised window comes back to its old size
    // when it is restored down.
    const auto& rect = placement.rcNormalPosition;
    write(L"Left", std::to_wstring(rect.left));
    write(L"Top", std::to_wstring(rect.top));
    write(L"Width", std::to_wstring(rect.right - rect.left));
    write(L"Height", std::to_wstring(rect.bottom - rect.top));
    write(L"Maximized", IsZoomed(window) ? L"1" : L"0");
  }

  // Files that have been moved or deleted since the last session are dropped
  // quietly. Tabs are only listed here; each loads when first shown.
  void Restore() {
    sidebarWidth = std::clamp(ReadNumber(L"SidebarWidth", 280), 180, 600);
    tocVisible = ReadNumber(L"TocVisible", 1) != 0;
    colors = ReadSetting(L"Theme") == L"light" ? &AyuLight : &AyuDark;
    if (options.smoke) return;
    // Older versions allowed 100 tabs; files beyond MaxTabs are reported.
    const int count = std::clamp(ReadNumber(L"Count", 0), 0, 100);
    const int savedActive = ReadNumber(L"Active", 0);
    int restoredActive = 0;
    for (int i = 0; i < count; ++i) {
      const auto suffix = std::to_wstring(i);
      // Indices shift as missing files are dropped. If the active file is
      // itself gone, the next surviving tab takes its place.
      if (i == savedActive) restoredActive = static_cast<int>(tabs.size());
      const auto path = ReadSetting(L"File" + suffix);
      std::error_code error;
      const bool exists = std::filesystem::is_regular_file(path, error);
      if (!exists) continue;
      if (tabs.size() >= MaxTabs) {
        refused.push_back(path);
        continue;
      }
      Tab tab;
      tab.path = path;
      tab.scroll.y = std::max(0, ReadNumber((L"Scroll" + suffix).c_str(), 0));
      std::wistringstream collapsed(ReadSetting(L"Collapsed" + suffix));
      std::wstring slug;
      while (std::getline(collapsed, slug, L'\t')) {
        if (!slug.empty()) tab.collapsed.insert(slug);
      }
      tabs.push_back(std::move(tab));
    }
    if (!tabs.empty()) active = std::clamp(restoredActive, 0, static_cast<int>(tabs.size()) - 1);
  }

  // ===================== Window set-up =======================

  void CreateFonts() {
    if (font) DeleteObject(font);
    if (smallFont) DeleteObject(smallFont);
    font = CreateFontW(-Px(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
      DEFAULT_PITCH, L"Segoe UI");
    smallFont = CreateFontW(-Px(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
      DEFAULT_PITCH, L"Segoe UI");
    SendMessageW(tree, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    SendMessageW(search, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    // The narrowest tab still shows five characters of the name and the
    // ellipsis, plus the left inset and the close box.
    const HDC dc = GetDC(window);
    const auto old = SelectObject(dc, font);
    SIZE extent{};
    GetTextExtentPoint32W(dc, L"abcde...", 8, &extent);
    SelectObject(dc, old);
    ReleaseDC(window, dc);
    minimumTabWidth = extent.cx + Px(10 + 27 + 4);
  }

  // Toolbar buttons in order; widths in 96 dpi pixels.
  struct Button { int command; int width; };
  static constexpr Button Buttons[] = {
    {OpenCommand, 68}, {FindCommand, 68}, {EditCommand, 123}, {ReloadCommand, 68},
    {TocCommand, 94}, {ThemeCommand, 94}, {AboutCommand, 68}
  };

  // The narrowest client area that keeps every toolbar button and, with
  // ten tabs to a row, a readable part of each file name.
  int MinimumClientWidth() const {
    int toolbar = Px(10);
    for (const auto& button : Buttons) toolbar += Px(button.width + 7);
    const int columns = std::min(static_cast<int>(tabs.size()), static_cast<int>(TabsPerRow));
    const int strip = Px(16) + columns * (minimumTabWidth + Px(2));
    return std::max(toolbar + Px(3), strip);
  }

  // The same, as an outer window size, for WM_GETMINMAXINFO.
  SIZE MinimumWindowSize() const {
    RECT rect{0, 0, MinimumClientWidth(), Px(420)};
    AdjustWindowRectExForDpi(&rect, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_ACCEPTFILES, dpi);
    return {rect.right - rect.left, rect.bottom - rect.top};
  }

  // Opening more tabs raises the minimum; widen a window that is now too
  // narrow rather than squeeze the names. A maximized window keeps the
  // monitor's width, and a monitor narrower than the minimum still wins.
  void EnsureMinimumWidth() {
    if (!window || IsIconic(window) || IsZoomed(window)) return;
    RECT rect{};
    GetWindowRect(window, &rect);
    const int needed = MinimumWindowSize().cx;
    if (rect.right - rect.left >= needed) return;
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
    const int width = std::min(needed, static_cast<int>(monitor.rcWork.right - monitor.rcWork.left));
    const int left = std::max(static_cast<int>(monitor.rcWork.left),
      std::min(static_cast<int>(rect.left), static_cast<int>(monitor.rcWork.right) - width));
    SetWindowPos(window, nullptr, left, rect.top, width, rect.bottom - rect.top, SWP_NOZORDER | SWP_NOACTIVATE);
  }

  void Initialize() {
    dpi = GetDpiForWindow(window);
    Restore();
    reader = CreateWindowExW(0, MSFTEDIT_CLASS, L"",
      WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_NOHIDESEL,
      0, 0, 0, 0, window, reinterpret_cast<HMENU>(1), nullptr, nullptr);
    tree = CreateWindowExW(0, WC_TREEVIEWW, L"Table of contents",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_LINESATROOT |
      TVS_SHOWSELALWAYS | TVS_NOHSCROLL | TVS_INFOTIP,
      0, 0, 0, 0, window, reinterpret_cast<HMENU>(2), nullptr, nullptr);
    splitter = CreateWindowExW(0, L"STATIC", L"Resize table of contents",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | SS_NOTIFY,
      0, 0, 0, 0, window, reinterpret_cast<HMENU>(3), nullptr, nullptr);
    search = CreateWindowExW(0, L"EDIT", L"",
      WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
      0, 0, 0, 0, window, reinterpret_cast<HMENU>(4), nullptr, nullptr);
    if (!reader || !tree || !splitter || !search) throw std::runtime_error("Cannot create native controls.");
    tips = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, window, nullptr, nullptr, nullptr);
    SendMessageW(tree, CCM_SETUNICODEFORMAT, TRUE, 0);
    TreeView_SetIndent(tree, Px(14));
    TreeView_SetItemHeight(tree, Px(29));
    ApplyTheme();
    SendMessageW(reader, EM_EXLIMITTEXT, 0, 128 * 1024 * 1024);   // characters; the default is 32K
    SendMessageW(reader, EM_SETUNDOLIMIT, 0, 0);                   // read-only, no undo memory
    // Lets code block and table fills run to the right edge, not stop at the text.
    SendMessageW(reader, EM_SETEDITSTYLE, SES_EXTENDBACKCOLOR, SES_EXTENDBACKCOLOR);
    SendMessageW(reader, EM_SETEVENTMASK, 0, ENM_LINK | ENM_SCROLL);
    SendMessageW(search, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Find in document"));
    SetWindowSubclass(reader, ReaderProcedure, 1, reinterpret_cast<DWORD_PTR>(this));
    SetWindowSubclass(splitter, SplitterProcedure, 1, reinterpret_cast<DWORD_PTR>(this));
    CreateFonts();
    DragAcceptFiles(window, TRUE);
    for (const auto& path : options.paths) AddPath(path);
    Layout();
    if (Current()) LoadCurrent();
    else Welcome();
    SetTimer(window, RefreshTimer, 1000, nullptr);
    if (options.smoke) SetTimer(window, SmokeTimer, 450, nullptr);
    // Shown once the window is on screen, not over an invisible owner.
    PostMessageW(window, WarnMessage, 0, 0);
  }

  // Colours for the chosen palette. The painted chrome picks them up on its
  // next paint; documents are re-rendered by the caller.
  void ApplyTheme() {
    const BOOL dark = colors->dark;
    DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const wchar_t* visualStyle = colors->dark ? L"DarkMode_Explorer" : L"Explorer";
    SetWindowTheme(tree, visualStyle, nullptr);
    SetWindowTheme(reader, visualStyle, nullptr);
    TreeView_SetBkColor(tree, colors->sidebar);
    TreeView_SetTextColor(tree, colors->foreground);
    TreeView_SetLineColor(tree, colors->muted);
    SendMessageW(reader, EM_SETBKGNDCOLOR, 0, colors->background);
    if (editBrush) DeleteObject(editBrush);
    if (dialogBrush) DeleteObject(dialogBrush);
    editBrush = CreateSolidBrush(colors->surface);
    dialogBrush = CreateSolidBrush(colors->background);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
  }

  void ToggleTheme() {
    CaptureScroll();
    colors = colors->dark ? &AyuLight : &AyuDark;
    ApplyTheme();
    // The RTF carries its own colour table, so every document is rendered
    // again: the visible one now, the others when next shown.
    for (auto& tab : tabs) tab.renderWidth = 0;
    if (Current()) LoadCurrent();
    else Welcome();
    Save();
  }

  // ===================== Layout =======================

  RECT Client() const {
    RECT rect{};
    GetClientRect(window, &rect);
    return rect;
  }

  // Top to bottom: tab strip of one or two 38 pixel rows, toolbar 40,
  // optional find bar 36, then the sidebar and reader, then the status
  // line 25 (96 dpi pixels).
  void Layout() {
    const auto rect = Client();
    layoutRows = TabRows();
    const int strip = StripHeight();
    const int top = strip + Px(40 + (findVisible ? 36 : 0));
    const int bottom = std::max(top, static_cast<int>(rect.bottom) - Px(25));
    // Whatever the saved width, leave the reader at least 320 pixels.
    const int maximum = std::max(Px(180), static_cast<int>(rect.right) - Px(320));
    actualSidebar = tocVisible ? std::min(Px(sidebarWidth), maximum) : 0;
    ShowWindow(tree, tocVisible ? SW_SHOW : SW_HIDE);
    ShowWindow(splitter, tocVisible ? SW_SHOW : SW_HIDE);
    ShowWindow(search, findVisible ? SW_SHOW : SW_HIDE);
    MoveWindow(tree, 0, top + Px(32), actualSidebar, std::max(0, bottom - top - Px(32)), TRUE);
    MoveWindow(splitter, actualSidebar - Px(4), top, Px(8), bottom - top, TRUE);
    const int left = actualSidebar + (tocVisible ? Px(4) : 0);
    // Keep vertical padding outside RichEdit so table scroll blits cannot draw into it.
    const int padding = Px(18);
    MoveWindow(reader, left, top + padding, std::max(0, static_cast<int>(rect.right) - left),
      std::max(0, bottom - top - 2 * padding), TRUE);
    MoveWindow(search, Px(12), strip + Px(44), std::max(1, static_cast<int>(rect.right) - Px(235)), Px(26), TRUE);
    // Horizontal padding goes inside, through EM_SETRECT, so the scroll bar
    // stays at the window edge.
    RECT text{};
    GetClientRect(reader, &text);
    text.left += Px(28);
    text.right -= Px(28);
    SendMessageW(reader, EM_SETRECT, 0, reinterpret_cast<LPARAM>(&text));
    // Measuring every label on each mouse move makes the drag lag; they are
    // refitted once when the divider is released.
    if (!dragging) UpdateTreeLabels();
    InvalidateRect(window, nullptr, FALSE);
  }

  // Lays the window out again when a tab added or closed changes the number
  // of tab rows, and widens it if the tabs no longer fit.
  void SyncTabRows() {
    EnsureMinimumWidth();
    if (TabRows() != layoutRows) Layout();
  }

  // The width tables are laid out to, in twips: the reader less its 28 pixel
  // insets and some room for the scroll bar.
  int TextWidthTwips() const {
    RECT rect{};
    GetClientRect(reader, &rect);
    return std::max(2400, MulDiv(std::max(0L, rect.right - Px(64)), 1440, static_cast<int>(dpi)));
  }

  // ===================== Tabs =======================

  // Records the reading position and the sidebar folding of the current tab
  // before it is hidden, reloaded or saved.
  void CaptureScroll() {
    if (auto* tab = Current()) {
      POINT position{};
      SendMessageW(reader, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&position));
      // Still parked where a shorter reload clamped it: keep the wanted place.
      const bool parked = tab->clamped && position.y == tab->clampedAt;
      if (!parked) {
        tab->scroll = position;
        tab->clamped = false;
      }
      const auto shown = std::min(treeItems.size(), tab->document.headings.size());
      for (size_t i = 0; i < shown; ++i) {
        const auto child = TreeView_GetChild(tree, treeItems[i]);
        if (!child) continue;
        const auto expanded = TreeView_GetItemState(tree, treeItems[i], TVIS_EXPANDED);
        const auto& slug = tab->document.headings[i].slug;
        if (expanded & TVIS_EXPANDED) tab->collapsed.erase(slug);
        else tab->collapsed.insert(slug);
      }
    }
  }

  // Selects the file's tab, adding one if needed. The path is made canonical
  // and compared without case, so the same file reached through a relative
  // link, a short name or different capitals never gets a second tab.
  // With MaxTabs open, a new file is listed in `refused` instead; the caller
  // reports the batch with WarnRefused.
  void AddPath(const std::filesystem::path& input) {
    std::error_code error;
    const auto path = std::filesystem::weakly_canonical(std::filesystem::absolute(input), error);
    if (error || !std::filesystem::is_regular_file(path, error)) {
      status = L"File not found: " + input.wstring();
      return;
    }
    const auto found = std::find_if(tabs.begin(), tabs.end(), [&](const Tab& tab) {
      return _wcsicmp(tab.path.c_str(), path.c_str()) == 0;
    });
    if (found != tabs.end()) active = static_cast<int>(found - tabs.begin());
    else if (tabs.size() >= MaxTabs) refused.push_back(path.wstring());
    else {
      Tab tab;
      tab.path = path;
      tabs.push_back(std::move(tab));
      active = static_cast<int>(tabs.size()) - 1;
    }
  }

  void OpenPath(const std::filesystem::path& path) {
    CaptureScroll();
    AddPath(path);
    LoadCurrent();
    Save();
    WarnRefused();
  }

  // Files handed over by a second launch through WM_COPYDATA.
  void OpenIncoming() {
    if (incoming.empty()) return;
    CaptureScroll();
    auto paths = std::move(incoming);
    incoming.clear();
    for (const auto& path : paths) AddPath(path);
    if (Current()) LoadCurrent();
    else Welcome();
    Save();
    WarnRefused();
  }

  // One message for everything a batch could not open. The smoke test runs
  // unattended, so it only notes the count in the status line.
  void WarnRefused() {
    if (refused.empty()) return;
    std::wstring message = L"WinMDV can keep up to " + std::to_wstring(MaxTabs) +
      L" files open. Close a tab, then open again:\n\n";
    for (size_t i = 0; i < refused.size() && i < 10; ++i) {
      message += std::filesystem::path(refused[i]).filename().wstring() + L"\n";
    }
    if (refused.size() > 10) message += L"... and " + std::to_wstring(refused.size() - 10) + L" more\n";
    status = std::to_wstring(refused.size()) + L" file(s) not opened: tab limit reached";
    refused.clear();
    InvalidateRect(window, nullptr, FALSE);
    if (options.smoke) return;
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window);
    MessageBoxW(window, message.c_str(), L"WinMDV", MB_OK | MB_ICONWARNING);
  }

  void SwitchTab(int index) {
    if (tabs.empty()) return;
    CaptureScroll();
    active = std::clamp(index, 0, static_cast<int>(tabs.size()) - 1);
    LoadCurrent();
    Save();
  }

  void CloseTab(int index) {
    if (index < 0 || index >= static_cast<int>(tabs.size())) return;
    CaptureScroll();
    tabs.erase(tabs.begin() + index);
    jumped = {};
    if (index < active) --active;
    active = tabs.empty() ? -1 : std::clamp(active, 0, static_cast<int>(tabs.size()) - 1);
    if (Current()) LoadCurrent();
    else Welcome();
    Save();
  }

  // Tabs are all one width, ten to a row, shrinking to fit the window.
  int TabWidth() const {
    const int perRow = std::min(static_cast<int>(tabs.size()), static_cast<int>(TabsPerRow));
    if (!perRow) return 0;
    RECT client{};
    GetClientRect(window, &client);
    return std::min(Px(190), (static_cast<int>(client.right) - Px(16)) / perRow - Px(2));
  }

  // The tab slot nearest to `point`, so a drag past either end of a row, or
  // out of the strip, still lands on the first or last tab.
  int TabAt(POINT point) const {
    const int count = static_cast<int>(tabs.size());
    if (!count) return -1;
    const int row = std::clamp(static_cast<int>(point.y) / Px(TabRowHeight), 0, TabRows() - 1);
    const int column = std::clamp((static_cast<int>(point.x) - Px(8)) / (TabWidth() + Px(2)), 0,
      static_cast<int>(TabsPerRow) - 1);
    return std::min(row * static_cast<int>(TabsPerRow) + column, count - 1);
  }

  // Moves a tab to another slot; the tabs between shift over by one. The
  // active file stays active wherever it ends up.
  void MoveTab(int from, int to) {
    const int count = static_cast<int>(tabs.size());
    if (from < 0 || to < 0 || from >= count || to >= count || from == to) return;
    if (from < to) std::rotate(tabs.begin() + from, tabs.begin() + from + 1, tabs.begin() + to + 1);
    else std::rotate(tabs.begin() + to, tabs.begin() + from, tabs.begin() + from + 1);
    if (active == from) active = to;
    else if (from < active && active <= to) --active;
    else if (to <= active && active < from) ++active;
    jumped = {};
    InvalidateRect(window, nullptr, FALSE);
  }

  // ===================== Document display =======================

  void Welcome() {
    SyncTabRows();
    SetWindowTextW(window, L"WinMDV");
    SetWindowTextW(reader, L"WinMDV\r\rMD File Viewer for Windows\r\r"
      L"Open Markdown files with Ctrl+O, or drop files into this window.\r\r"
      L"Ctrl+F  Find     Ctrl+Tab  Switch tabs     Ctrl+W  Close tab\r"
      L"Drag a tab to move it\r"
      L"Ctrl+B  Toggle contents     Ctrl+E  Edit externally\r"
      L"Ctrl+T  Switch between Ayu Dark and Ayu Light\r"
      L"F1  About WinMDV\r"
      L"Ctrl+Plus / Minus  Zoom     Ctrl+0  Reset zoom\r\r"
      L"Your tabs and reading positions are saved in %USERPROFILE%\\.winmdv\\settings.ini.");
    CHARFORMAT2W format{};
    format.cbSize = sizeof(format);
    format.dwMask = CFM_COLOR | CFM_FACE | CFM_SIZE;
    format.crTextColor = colors->foreground;
    format.yHeight = 260;
    wcscpy_s(format.szFaceName, L"Segoe UI");
    SendMessageW(reader, EM_SETCHARFORMAT, SCF_ALL, reinterpret_cast<LPARAM>(&format));
    TreeView_DeleteAllItems(tree);
    treeItems.clear();
    status = L"Read-only  |  " + std::wstring(colors->name) + L"  |  Ctrl+O to open";
    InvalidateRect(window, nullptr, FALSE);
  }

  void StreamDocument(Tab& tab) {
    Stream input{tab.document.rtf};
    EDITSTREAM stream{reinterpret_cast<DWORD_PTR>(&input), 0, StreamIn};
    SendMessageW(reader, WM_SETREDRAW, FALSE, 0);
    SendMessageW(reader, EM_STREAMIN, SF_RTF, reinterpret_cast<LPARAM>(&stream));
    if (stream.dwError) throw std::runtime_error("Native Markdown rendering failed.");
    // The renderer predicts where RichEdit puts each heading and link. The
    // prediction is checked against RichEdit's actual text, and only when it
    // misses is a small window around it searched, carrying the difference
    // forward. Each lookup is bounded, so a document with many headings or
    // links maps in linear time.
    const auto text = RichText(reader);
    constexpr long Window = 2048;
    const auto locate = [&](long predicted, long drift, const std::wstring& label) -> long {
      const long size = static_cast<long>(text.size());
      const long expected = std::clamp(predicted + drift, 0L, size);
      if (label.empty() || text.compare(static_cast<size_t>(expected), label.size(), label) == 0) return expected;
      const auto from = static_cast<size_t>(std::max(0L, expected - Window));
      const auto to = static_cast<size_t>(std::min(size, expected + Window + static_cast<long>(label.size())));
      long best = -1;
      for (auto at = text.find(label, from); at != std::wstring::npos && at + label.size() <= to;
        at = text.find(label, at + 1)) {
        const long candidate = static_cast<long>(at);
        if (best < 0 || std::abs(candidate - expected) < std::abs(best - expected)) best = candidate;
        if (candidate >= expected) break;
      }
      return best;
    };
    long drift = 0;
    for (auto& heading : tab.document.headings) {
      const long found = locate(heading.sourcePosition, drift, heading.title);
      // Not found (a title with a line break, say): the prediction is still
      // the best place to jump to.
      if (found < 0) heading.position = std::clamp(heading.sourcePosition + drift, 0L, static_cast<long>(text.size()));
      else {
        heading.position = found;
        drift = found - heading.sourcePosition;
      }
    }
    // Links are marked with CFE_LINK rather than written as RTF HYPERLINK
    // fields, so RichEdit never launches anything on its own. Every click
    // arrives as EN_LINK and goes through the checks in OpenLink.
    drift = 0;
    for (auto& link : tab.document.links) {
      const long found = locate(link.sourceStart, drift, link.label);
      if (found < 0) {
        link.start = link.end = -1;   // never matches a click
        continue;
      }
      drift = found - link.sourceStart;
      link.start = found;
      link.end = found + static_cast<long>(link.label.size());
      CHARRANGE range{link.start, link.end};
      SendMessageW(reader, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&range));
      CHARFORMAT2W format{};
      format.cbSize = sizeof(format);
      format.dwMask = CFM_LINK;
      format.dwEffects = CFE_LINK;
      SendMessageW(reader, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&format));
    }
    CHARRANGE start{0, 0};
    SendMessageW(reader, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&start));
    SendMessageW(reader, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&tab.scroll));
    POINT reached{};
    SendMessageW(reader, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&reached));
    tab.clamped = reached.y < tab.scroll.y;
    tab.clampedAt = reached.y;
    SendMessageW(reader, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(reader, nullptr, TRUE);
  }

  // Shows the current tab, reading the file only when it is new or has
  // changed on disk, and re-rendering when the reader width has changed.
  void LoadCurrent(bool reload = false) {
    auto* tab = Current();
    if (!tab) return;
    SyncTabRows();
    SetWindowTextW(window, (tab->path.filename().wstring() + L" - WinMDV").c_str());
    try {
      if (tab->loaded && !reload) {
        std::error_code error;
        const auto modified = std::filesystem::last_write_time(tab->path, error);
        if (!error) {
          const auto size = std::filesystem::file_size(tab->path, error);
          if (!error) reload = modified != tab->modified || size != tab->size;
        }
      }
      if (reload || !tab->loaded) {
        // Stamp before reading so a write during the read is detected on the next check.
        const auto modified = std::filesystem::last_write_time(tab->path);
        const auto size = std::filesystem::file_size(tab->path);
        if (!tab->loaded) {
          tab->modified = modified;
          tab->size = size;
        }
        auto encoding = tab->encoding;
        auto source = winmdv::ReadMarkdown(tab->path, encoding);
        // Changed while we read: a mix of old and new bytes. Keep what is on
        // screen; the next poll sees the new stamp and reads it again.
        std::error_code error;
        const auto modifiedAfter = std::filesystem::last_write_time(tab->path, error);
        const auto sizeAfter = error ? size : std::filesystem::file_size(tab->path, error);
        if (error || modifiedAfter != modified || sizeAfter != size)
          throw std::runtime_error("The file changed while it was being read.");
        auto document = winmdv::RenderMarkdown(source, TextWidthTwips(), colors->theme);
        tab->source = std::move(source);
        tab->document = std::move(document);
        tab->encoding = encoding;
        tab->modified = modified;
        tab->size = size;
        tab->loaded = true;
        tab->renderWidth = TextWidthTwips();
      } else if (tab->renderWidth != TextWidthTwips()) {
        tab->document = winmdv::RenderMarkdown(tab->source, TextWidthTwips(), colors->theme);
        tab->renderWidth = TextWidthTwips();
      }
      if (GetFocus() != search && GetFocus() != splitter) SetFocus(reader);
      StreamDocument(*tab);
      RebuildTree();
      status = tab->path.wstring() + L"  |  " + std::to_wstring(tab->document.headings.size()) + L" headings";
      if (tab->document.headings.size() > MaxContents)
        status += L" (contents lists the first " + std::to_wstring(MaxContents) + L")";
    } catch (const std::exception& error) {
      SendMessageW(reader, WM_SETREDRAW, TRUE, 0);
      status = winmdv::FromUtf8(error.what()) + L" " + tab->path.wstring();
      // A file caught half written by another program fails to read. Keep
      // the last good copy on screen; the next poll picks up the finished one.
      if (tab->loaded) {
        StreamDocument(*tab);
        RebuildTree();
      } else {
        SetWindowTextW(reader, status.c_str());
        TreeView_DeleteAllItems(tree);
        treeItems.clear();
      }
    }
    InvalidateRect(window, nullptr, FALSE);
  }

  // ===================== Contents sidebar =======================

  // The tree view has no horizontal scroll (TVS_NOHSCROLL) and would cut a
  // long title off at the edge mid-letter. Titles are fitted here instead,
  // ending in an ellipsis; the full title is the item's tooltip.
  // `level` is the tree depth, which sets the indent.
  std::wstring FitLabel(const std::wstring& label, unsigned level) const {
    const HDC dc = GetDC(tree);
    const HGDIOBJ old = SelectObject(dc, font);
    const int available = std::max(Px(24), actualSidebar - Px(42 + static_cast<int>(level) * 14));
    const auto fits = [&](const std::wstring& value) {
      SIZE size{};
      GetTextExtentPoint32W(dc, value.c_str(), static_cast<int>(value.size()), &size);
      return size.cx <= available;
    };
    auto result = label;
    if (!fits(result)) {
      // Binary search for the longest prefix that fits with the ellipsis.
      size_t low = 0;
      size_t high = label.size();
      while (low < high) {
        const auto middle = (low + high + 1) / 2;
        if (fits(label.substr(0, middle) + L"\u2026")) low = middle;
        else high = middle - 1;
      }
      // Never cut between the halves of a surrogate pair.
      if (low && low < label.size() && label[low - 1] >= 0xd800 && label[low - 1] <= 0xdbff) --low;
      result = label.substr(0, low) + L"\u2026";
    }
    SelectObject(dc, old);
    ReleaseDC(tree, dc);
    return result;
  }

  void RebuildTree() {
    rebuildingTree = true;
    SendMessageW(tree, WM_SETREDRAW, FALSE, 0);
    TreeView_DeleteAllItems(tree);
    treeItems.clear();
    auto* tab = Current();
    if (tab) {
      // Parent stack by heading level. A skipped level (H1 then H3) simply
      // nests one deeper.
      std::vector<std::pair<unsigned, HTREEITEM>> parents;
      const auto shown = std::min(tab->document.headings.size(), MaxContents);
      for (size_t i = 0; i < shown; ++i) {
        const auto& heading = tab->document.headings[i];
        while (!parents.empty() && parents.back().first >= heading.level) parents.pop_back();
        auto label = FitLabel(heading.title, static_cast<unsigned>(parents.size()));
        TVINSERTSTRUCTW insert{};
        insert.hParent = parents.empty() ? TVI_ROOT : parents.back().second;
        insert.hInsertAfter = TVI_LAST;
        insert.item.mask = TVIF_TEXT | TVIF_PARAM;
        insert.item.pszText = label.data();
        insert.item.lParam = static_cast<LPARAM>(i);
        const auto item = TreeView_InsertItem(tree, &insert);
        treeItems.push_back(item);
        parents.emplace_back(heading.level, item);
      }
      for (size_t i = 0; i < treeItems.size(); ++i) {
        if (!tab->collapsed.contains(tab->document.headings[i].slug)) TreeView_Expand(tree, treeItems[i], TVE_EXPAND);
      }
    }
    SendMessageW(tree, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(tree, nullptr, TRUE);
    rebuildingTree = false;
  }

  // Re-fits the existing labels after a sidebar resize, without rebuilding
  // the tree and losing its folding and selection.
  void UpdateTreeLabels() {
    const auto* tab = Current();
    if (!tab || treeItems.size() > tab->document.headings.size()) return;
    for (size_t i = 0; i < treeItems.size(); ++i) {
      unsigned depth = 0;
      for (auto parent = TreeView_GetParent(tree, treeItems[i]); parent; parent = TreeView_GetParent(tree, parent)) ++depth;
      auto text = FitLabel(tab->document.headings[i].title, depth);
      TVITEMW item{};
      item.mask = TVIF_TEXT;
      item.hItem = treeItems[i];
      item.pszText = text.data();
      TreeView_SetItem(tree, &item);
    }
  }

  // Scrolls `position` to just below the top of the reader, with a little
  // context above it. Done by scroll position rather than EM_SCROLLCARET, so
  // it works while the find box keeps the keyboard focus.
  void RevealPosition(long position) {
    POINT point{};
    SendMessageW(reader, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&point), position);
    RECT text{};
    SendMessageW(reader, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&text));
    POINT scroll{};
    SendMessageW(reader, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&scroll));
    scroll.y = std::max(0L, scroll.y + point.y - text.top - Px(24));
    SendMessageW(reader, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&scroll));
    PostMessageW(window, ScrollMessage, 0, 0);
  }

  void JumpToHeading(size_t index) {
    auto* tab = Current();
    if (!tab || index >= tab->document.headings.size()) return;
    SetFocus(reader);
    const long position = tab->document.headings[index].position;
    CHARRANGE range{position, position};
    SendMessageW(reader, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&range));
    RevealPosition(position);
    POINT scroll{};
    SendMessageW(reader, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&scroll));
    jumped = {active, index, scroll.y};
  }

  // Highlights the heading of the section at the top of the reader. If that
  // heading is inside a folded branch, the visible ancestor is selected.
  // A heading chosen in the sidebar stays selected until the reader moves:
  // near the end of a document it cannot reach the top, so by position the
  // previous section would still be the one showing there.
  void FollowScroll() {
    const auto* tab = Current();
    if (!tab || tab->document.headings.empty()) return;
    POINT scroll{};
    SendMessageW(reader, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&scroll));
    const bool stillAtJump = jumped.tab == active && jumped.scroll == scroll.y &&
      jumped.heading < tab->document.headings.size();
    size_t current = 0;
    if (stillAtJump) current = jumped.heading;
    else {
      jumped = {};
      // Measured the way RevealPosition places a heading, so a heading it has
      // just revealed counts as the one at the top.
      const int line = Px(24) + Px(4);
      for (size_t i = 0; i < tab->document.headings.size(); ++i) {
        POINT point{};
        SendMessageW(reader, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&point), tab->document.headings[i].position);
        if (point.y > line) break;
        current = i;
      }
    }
    if (current >= treeItems.size()) return;
    auto item = treeItems[current];
    for (auto parent = TreeView_GetParent(tree, item); parent; parent = TreeView_GetParent(tree, parent)) {
      const UINT stateValue = TreeView_GetItemState(tree, parent, TVIS_EXPANDED);
      if (!(stateValue & TVIS_EXPANDED)) item = parent;
    }
    synchronizingTree = true;
    TreeView_SelectItem(tree, item);
    synchronizingTree = false;
  }

  // `physicalWidth` is in screen pixels; the stored width is kept at 96 dpi
  // so it means the same thing on every monitor.
  void ResizeSidebar(int physicalWidth) {
    sidebarWidth = std::clamp(MulDiv(physicalWidth, 96, static_cast<int>(dpi)), 180, 600);
    Layout();
    SetTimer(window, ReflowTimer, 200, nullptr);
  }

  // ===================== File watching and find =======================

  // Only the visible tab is checked. Hidden tabs are checked when shown.
  // A tab that has never loaded (the file was locked, say) is retried once
  // its time or size moves on from the failed attempt.
  void CheckFiles() {
    auto* tab = Current();
    if (!tab) return;
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(tab->path, error);
    if (error) return;
    const auto size = std::filesystem::file_size(tab->path, error);
    if (!error && (modified != tab->modified || size != tab->size)) {
      CaptureScroll();
      LoadCurrent(tab->loaded);
    }
  }

  // Searches from the current selection and wraps round once. `restart`
  // searches from the top, used while the user is still typing the query.
  void Find(bool backwards, bool restart = false) {
    const auto query = WindowText(search);
    if (query.empty()) return;
    CHARRANGE selection{};
    SendMessageW(reader, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&selection));
    FINDTEXTEXW find{};
    find.lpstrText = query.c_str();
    find.chrg.cpMin = restart ? 0 : (backwards ? selection.cpMin : selection.cpMax);
    find.chrg.cpMax = backwards ? 0 : -1;
    const WPARAM flags = backwards ? 0 : FR_DOWN;
    auto result = SendMessageW(reader, EM_FINDTEXTEXW, flags, reinterpret_cast<LPARAM>(&find));
    if (result < 0 && !restart) {
      find.chrg.cpMin = backwards ? GetWindowTextLengthW(reader) : 0;
      result = SendMessageW(reader, EM_FINDTEXTEXW, flags, reinterpret_cast<LPARAM>(&find));
    }
    if (result >= 0) {
      SendMessageW(reader, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&find.chrgText));
      RevealPosition(find.chrgText.cpMin);
      status = L"Found: " + query;
    } else status = L"No match: " + query;
    InvalidateRect(window, nullptr, FALSE);
  }

  // ===================== Commands =======================

  void OpenDialog() {
    std::vector<wchar_t> buffer(65536, L'\0');   // room for a large multiple selection
    OPENFILENAMEW dialog{sizeof(dialog)};
    dialog.hwndOwner = window;
    dialog.lpstrFilter = L"Markdown files\0*.md;*.markdown;*.mdown;*.txt\0All files\0*.*\0";
    dialog.lpstrFile = buffer.data();
    dialog.nMaxFile = static_cast<DWORD>(buffer.size());
    dialog.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    const BOOL chosen = GetOpenFileNameW(&dialog);
    if (!chosen) return;
    const std::filesystem::path first(buffer.data());
    // One file comes back as a full path. Several come back as the folder,
    // then each name, every one null terminated, with an extra null at the end.
    const wchar_t* next = buffer.data() + first.wstring().size() + 1;
    CaptureScroll();
    if (!*next) AddPath(first);
    else {
      while (*next) {
        AddPath(first / next);
        next += wcslen(next) + 1;
      }
    }
    LoadCurrent();
    Save();
    WarnRefused();
  }

  void ExternalEdit() {
    const auto* tab = Current();
    if (!tab) return;
    const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"edit", tab->path.c_str(),
      nullptr, tab->path.parent_path().c_str(), SW_SHOWNORMAL));
    // Most machines have no "edit" verb for .md, so fall back to Notepad.
    if (result <= 32) {
      const auto arguments = L"\"" + tab->path.wstring() + L"\"";
      ShellExecuteW(window, L"open", L"notepad.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
    }
  }

  // A document can come from anywhere, so a link is never handed to the shell
  // blindly. Only web and mail links go out to the browser. Anything else
  // must be a path relative to the document (or a drive path): Markdown
  // opens in a tab, a picture opens in the default viewer, and everything
  // else, executables and other URL schemes included, is ignored.
  void OpenLink(const std::wstring& target) {
    const auto* tab = Current();
    if (!tab || target.empty()) return;
    if (target[0] == L'#') {
      for (size_t i = 0; i < tab->document.headings.size(); ++i) {
        if (tab->document.headings[i].slug == winmdv::DecodeUrl(std::wstring_view(target).substr(1))) {
          JumpToHeading(i);
          return;
        }
      }
      return;
    }
    auto lower = target;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t ch) {
      return static_cast<wchar_t>(towlower(ch));
    });
    if (lower.starts_with(L"https://") || lower.starts_with(L"http://") || lower.starts_with(L"mailto:")) {
      ShellExecuteW(window, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      return;
    }
    const auto fragment = target.find(L'#');
    const auto file = winmdv::DecodeUrl(std::wstring_view(target).substr(0, fragment));
    const auto colon = file.find(L':');
    // A colon anywhere but after a drive letter means a URL scheme.
    if (colon != std::wstring::npos && colon != 1) return;
    const auto path = (tab->path.parent_path() / file).lexically_normal();
    auto extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t ch) {
      return static_cast<wchar_t>(towlower(ch));
    });
    if (extension == L".md" || extension == L".markdown" || extension == L".txt") {
      CaptureScroll();
      AddPath(path);
      // Refused at the tab limit: the fragment belongs to the other file,
      // so it must not jump within this one.
      const bool opened = refused.empty();
      LoadCurrent();
      Save();
      WarnRefused();
      if (opened && fragment != std::wstring::npos) OpenLink(target.substr(fragment));
    } else if (extension == L".png" || extension == L".jpg" || extension == L".jpeg" ||
      extension == L".gif" || extension == L".webp") {
      ShellExecuteW(window, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
  }

  static INT_PTR CALLBACK AboutProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
      app = reinterpret_cast<App*>(lParam);
      SetWindowLongPtrW(dialog, DWLP_USER, lParam);
      BOOL dark = app->colors->dark;
      DwmSetWindowAttribute(dialog, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
      SetDlgItemTextW(dialog, IDC_VERSION_TEXT, L"Version " WINMDV_VERSION_WSTRING);
      SendDlgItemMessageW(dialog, IDC_APP_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(app->font), TRUE);
      SetWindowTheme(GetDlgItem(dialog, IDOK), app->colors->dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
      RECT owner{};
      RECT bounds{};
      GetWindowRect(app->window, &owner);
      GetWindowRect(dialog, &bounds);
      SetWindowPos(dialog, nullptr, owner.left + (owner.right - owner.left - bounds.right + bounds.left) / 2,
        owner.top + (owner.bottom - owner.top - bounds.bottom + bounds.top) / 2,
        0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
      return TRUE;
    }
    if (!app) return FALSE;
    switch (message) {
      case WM_CTLCOLORDLG: return reinterpret_cast<INT_PTR>(app->dialogBrush);
      case WM_CTLCOLORSTATIC: {
        const HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkColor(dc, app->colors->background);
        // The title in the H1 orange, as WinSap's About shows its name in colour.
        SetTextColor(dc, GetDlgCtrlID(reinterpret_cast<HWND>(lParam)) == IDC_APP_TITLE ? app->colors->title : app->colors->foreground);
        return reinterpret_cast<INT_PTR>(app->dialogBrush);
      }
      case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
          EndDialog(dialog, LOWORD(wParam));
          return TRUE;
        }
        break;
      case WM_CLOSE: EndDialog(dialog, IDCANCEL); return TRUE;
      default: break;
    }
    return FALSE;
  }

  void Command(int command) {
    switch (command) {
      case OpenCommand: OpenDialog(); break;
      case FindCommand:
        findVisible = true;
        Layout();
        SetFocus(search);
        SendMessageW(search, EM_SETSEL, 0, -1);
        break;
      case HideFindCommand: findVisible = false; Layout(); SetFocus(reader); break;
      case FindNextCommand: Find(false); break;
      case FindPreviousCommand: Find(true); break;
      case EditCommand: ExternalEdit(); break;
      case AboutCommand: {
        const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_ABOUTBOX),
          window, AboutProcedure, reinterpret_cast<LPARAM>(this));
        if (result == -1) throw std::runtime_error("Cannot open the About dialog.");
        break;
      }
      case ReloadCommand: CaptureScroll(); LoadCurrent(true); break;
      case TocCommand:
        tocVisible = !tocVisible;
        Layout();
        SetTimer(window, ReflowTimer, 200, nullptr);
        Save();
        break;
      case ThemeCommand: ToggleTheme(); break;
      default: break;
    }
  }

  // Called from the message loop before dispatch, so the shortcuts work
  // whichever child window has the focus. Returns true when the key was used.
  bool Key(MSG& message) {
    if (message.message != WM_KEYDOWN) return false;
    const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const auto key = message.wParam;
    if (control) {
      if (key == 'O') Command(OpenCommand);
      else if (key == 'F') Command(FindCommand);
      else if (key == 'E') Command(EditCommand);
      else if (key == 'R') Command(ReloadCommand);
      else if (key == 'B') Command(TocCommand);
      else if (key == 'T') Command(ThemeCommand);
      else if (key == 'W') CloseTab(active);
      else if (key == VK_TAB && !tabs.empty()) SwitchTab((active + (shift ? -1 : 1) + static_cast<int>(tabs.size())) % static_cast<int>(tabs.size()));
      else if (key >= '1' && key <= '9') SwitchTab(static_cast<int>(key - '1'));
      else if (key == VK_OEM_PLUS || key == VK_ADD || key == VK_OEM_MINUS || key == VK_SUBTRACT || key == '0') {
        int numerator = 0;
        int denominator = 0;
        SendMessageW(reader, EM_GETZOOM, reinterpret_cast<WPARAM>(&numerator), reinterpret_cast<LPARAM>(&denominator));
        if (!numerator || !denominator) { numerator = 100; denominator = 100; }
        int percent = MulDiv(numerator, 100, denominator);
        percent += (key == VK_OEM_MINUS || key == VK_SUBTRACT) ? -10 : 10;
        if (key == '0') percent = 100;
        SendMessageW(reader, EM_SETZOOM, std::clamp(percent, 50, 250), 100);   // percent of normal
      } else return false;
      return true;
    }
    if (key == VK_F3) { Find(shift); return true; }
    if (key == VK_F1) { Command(AboutCommand); return true; }
    if (key == VK_F5) { Command(ReloadCommand); return true; }
    if (findVisible && key == VK_ESCAPE) { Command(HideFindCommand); return true; }
    if (message.hwnd == search && key == VK_RETURN) { Find(shift); return true; }
    if (key == VK_F6) {
      SetFocus(GetFocus() == tree ? reader : tree);
      return true;
    }
    return false;
  }

  // ===================== Painting =======================

  void Text(HDC dc, const std::wstring& text, RECT rect, COLORREF color, UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS) const {
    SetTextColor(dc, color);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &rect, flags | DT_NOPREFIX);
  }

  // One tooltip tool per tab, its id the tab index plus one, kept in step
  // with the painted rectangles. The text is fetched on demand through
  // TTN_GETDISPINFO, so a tab that moves never shows a stale name.
  void UpdateTips(const std::vector<RECT>& rects) {
    for (size_t i = 0; i < rects.size(); ++i) {
      TTTOOLINFOW tool{};
      tool.cbSize = sizeof(tool);
      tool.hwnd = window;
      tool.uId = i + 1;
      tool.rect = rects[i];
      if (i < tipCount) SendMessageW(tips, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&tool));
      else {
        tool.uFlags = TTF_SUBCLASS;
        tool.lpszText = LPSTR_TEXTCALLBACKW;
        SendMessageW(tips, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
      }
    }
    for (size_t i = rects.size(); i < tipCount; ++i) {
      TTTOOLINFOW tool{};
      tool.cbSize = sizeof(tool);
      tool.hwnd = window;
      tool.uId = i + 1;
      SendMessageW(tips, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }
    tipCount = rects.size();
  }

  // Paints the tab strip, toolbar, find bar labels, sidebar heading and status
  // line into a back buffer and copies it out in one go, so nothing flickers.
  // The child windows paint themselves.
  void Paint() {
    PAINTSTRUCT paint{};
    const HDC target = BeginPaint(window, &paint);
    const auto client = Client();
    const HDC dc = CreateCompatibleDC(target);
    const HBITMAP bitmap = CreateCompatibleBitmap(target, std::max(1L, client.right), std::max(1L, client.bottom));
    const auto oldBitmap = SelectObject(dc, bitmap);
    const auto oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    const int strip = StripHeight();
    Fill(dc, client, colors->background);
    Fill(dc, {0, 0, client.right, strip}, colors->sidebar);
    hits.clear();
    // Ten tabs a row, all the same width, shrinking to fit the window, so
    // every open file always has a tab on screen. The full path is in the
    // tooltip when the name is cut short.
    const int count = static_cast<int>(tabs.size());
    const int width = TabWidth();
    const int close = std::min(Px(27), width / 3);
    std::vector<RECT> tipRects;
    for (int i = 0; i < count; ++i) {
      const int x = Px(8) + (i % static_cast<int>(TabsPerRow)) * (width + Px(2));
      const int y = (i / static_cast<int>(TabsPerRow)) * Px(TabRowHeight);
      const RECT rect{x, y + Px(3), x + width, y + Px(TabRowHeight)};
      Fill(dc, rect, i == active ? colors->surface : colors->sidebar);
      Text(dc, tabs[i].path.filename().wstring(), {x + Px(10), y + Px(3), x + width - close, y + Px(37)},
        i == active ? colors->foreground : colors->muted);
      if (i == active) Fill(dc, {x, y + Px(36), x + width, y + Px(TabRowHeight)}, colors->accent);
      Text(dc, L"\u00d7", {x + width - close, y + Px(3), x + width - Px(2), y + Px(37)}, colors->muted, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
      hits.push_back({{x + width - close, y + Px(3), x + width, y + Px(TabRowHeight)}, -2, i});
      hits.push_back({rect, -1, i});
      tipRects.push_back(rect);
    }
    UpdateTips(tipRects);
    if (tabs.empty()) Text(dc, L"WinMDV", {Px(14), 0, Px(180), strip}, colors->foreground);
    int x = Px(10);
    for (const auto& button : Buttons) {
      const auto command = button.command;
      const wchar_t* label = command == OpenCommand ? L"Open" : command == FindCommand ? L"Find" :
        command == EditCommand ? L"Edit externally" : command == ReloadCommand ? L"Reload" :
        command == TocCommand ? L"Contents" : command == ThemeCommand ? colors->name : L"About";
      const int buttonWidth = Px(button.width);
      RECT rect{x, strip + Px(5), x + buttonWidth, strip + Px(35)};
      Fill(dc, rect, colors->surface);
      Text(dc, label, rect, command == TocCommand && tocVisible ? colors->accent : colors->foreground,
        DT_CENTER | DT_SINGLELINE | DT_VCENTER);
      hits.push_back({rect, command});
      x += buttonWidth + Px(7);
    }
    if (findVisible) {
      const int right = static_cast<int>(client.right);
      Text(dc, L"Previous", {right - Px(215), strip + Px(42), right - Px(130), strip + Px(74)}, colors->foreground);
      Text(dc, L"Next", {right - Px(125), strip + Px(42), right - Px(65), strip + Px(74)}, colors->foreground);
      Text(dc, L"Close", {right - Px(60), strip + Px(42), right - Px(8), strip + Px(74)}, colors->muted);
      hits.push_back({{right - Px(220), strip + Px(42), right - Px(130), strip + Px(76)}, FindPreviousCommand});
      hits.push_back({{right - Px(130), strip + Px(42), right - Px(65), strip + Px(76)}, FindNextCommand});
      hits.push_back({{right - Px(65), strip + Px(42), right - Px(5), strip + Px(76)}, HideFindCommand});
    }
    const int top = strip + Px(40 + (findVisible ? 36 : 0));
    const int bottom = static_cast<int>(client.bottom) - Px(25);
    if (tocVisible) {
      Fill(dc, {0, top, actualSidebar, bottom}, colors->sidebar);
      SelectObject(dc, smallFont);
      Text(dc, L"CONTENTS", {Px(14), top, actualSidebar - Px(14), top + Px(32)}, colors->muted);
    }
    SelectObject(dc, smallFont);
    Fill(dc, {0, bottom, client.right, client.bottom}, colors->sidebar);
    Text(dc, status, {Px(12), bottom, client.right - Px(12), client.bottom}, colors->muted);
    BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(dc);
    EndPaint(window, &paint);
  }

  // ===================== Notifications =======================

  void Notify(NMHDR* header) {
    if (header->hwndFrom == tips && header->code == TTN_GETDISPINFOW) {
      auto* info = reinterpret_cast<NMTTDISPINFOW*>(header);
      const auto index = static_cast<size_t>(header->idFrom) - 1;
      tipText = index < tabs.size() ? tabs[index].path.wstring() : std::wstring{};
      info->lpszText = tipText.data();
      info->hinst = nullptr;
      return;
    }
    if (header->hwndFrom == tree && !rebuildingTree) {
      if ((header->code == TVN_SELCHANGEDW || header->code == TVN_SELCHANGEDA) && !synchronizingTree) {
        const auto* change = reinterpret_cast<NMTREEVIEWW*>(header);
        JumpToHeading(static_cast<size_t>(change->itemNew.lParam));
      } else if (header->code == TVN_ITEMEXPANDEDW || header->code == TVN_ITEMEXPANDEDA) {
        const auto* change = reinterpret_cast<NMTREEVIEWW*>(header);
        auto* tab = Current();
        const auto index = static_cast<size_t>(change->itemNew.lParam);
        if (tab && index < tab->document.headings.size()) {
          const auto& slug = tab->document.headings[index].slug;
          if (change->action == TVE_COLLAPSE) tab->collapsed.insert(slug);
          else tab->collapsed.erase(slug);
        }
      } else if (header->code == TVN_GETINFOTIPW) {
        auto* tip = reinterpret_cast<NMTVGETINFOTIPW*>(header);
        const auto* tab = Current();
        const auto index = static_cast<size_t>(tip->lParam);
        if (tab && index < tab->document.headings.size()) {
          wcsncpy_s(tip->pszText, tip->cchTextMax, tab->document.headings[index].title.c_str(), _TRUNCATE);
        }
      }
    } else if (header->hwndFrom == reader && header->code == EN_LINK) {
      const auto* link = reinterpret_cast<ENLINK*>(header);
      if (link->msg != WM_LBUTTONUP) return;
      const auto* tab = Current();
      if (!tab) return;
      for (const auto& item : tab->document.links) {
        if (link->chrg.cpMin >= item.start && link->chrg.cpMin < item.end) {
          // Copied first: opening a link can add a tab, which moves `tabs`
          // and would leave `item` dangling.
          const auto target = item.target;
          OpenLink(target);
          break;
        }
      }
    }
  }

  // ===================== Smoke test =======================

  // WinMDV.exe --smoke-test --report result.txt <file.md>
  // Checks heading positions, tab de-duplication, sidebar resizing, contents
  // navigation and search against a real document, writes PASS or FAIL with
  // the start-up time, and closes.
  void Smoke() {
    KillTimer(window, SmokeTimer);
    std::ostringstream report;
    try {
      auto* tab = Current();
      if (!tab || !tab->loaded) throw std::runtime_error("No document loaded.");
      const auto text = RichText(reader);
      for (const auto& heading : tab->document.headings) {
        const auto at = static_cast<size_t>(heading.position);
        if (text.substr(at, heading.title.size()) != heading.title) throw std::runtime_error("Incorrect heading navigation position.");
      }
      const auto initialCount = tabs.size();
      const auto path = tab->path;
      OpenPath(path);
      if (tabs.size() != initialCount) throw std::runtime_error("Duplicate file tab.");
      const int oldWidth = sidebarWidth;
      ResizeSidebar(Px(380));
      if (sidebarWidth != 380) throw std::runtime_error("Sidebar resizing failed.");
      ResizeSidebar(Px(oldWidth));
      if (!tab->document.headings.empty()) {
        JumpToHeading(tab->document.headings.size() - 1);
        CHARRANGE range{};
        SendMessageW(reader, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&range));
        if (range.cpMin != tab->document.headings.back().position) throw std::runtime_error("TOC jump failed.");
        SetWindowTextW(search, tab->document.headings.front().title.c_str());
        Find(false, true);
        SendMessageW(reader, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&range));
        if (range.cpMin != tab->document.headings.front().position) throw std::runtime_error("Search failed.");
      }
      report << "PASS\nheadings=" << tab->document.headings.size()
        << "\ncharacters=" << text.size() << "\nstartup_ms=" << startupMs
        << "\nsidebar_resize=pass\ntoc_navigation=pass\nsearch=pass\nduplicate_tabs=pass\n";
      POINT top{};
      SendMessageW(reader, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&top));
    } catch (const std::exception& error) {
      report << "FAIL\n" << error.what() << "\n";
      smokeResult = 1;
    }
    if (!options.report.empty()) {
      std::ofstream output(options.report, std::ios::binary);
      output << report.str();
    }
    if (!options.report.empty()) PostMessageW(window, WM_CLOSE, 0, 0);
  }

  // ===================== Subclass procedures =======================

  // Scrolling comes from the wheel, the scroll bar and the keyboard. The
  // sidebar is synced after any of them; posting lets RichEdit finish first.
  static LRESULT CALLBACK ReaderProcedure(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR, DWORD_PTR data) {
    auto& app = *reinterpret_cast<App*>(data);
    const auto result = DefSubclassProc(control, message, wParam, lParam);
    if (message == WM_MOUSEWHEEL || message == WM_VSCROLL || message == WM_KEYUP) {
      PostMessageW(app.window, ScrollMessage, 0, 0);
    }
    return result;
  }

  // The divider between the sidebar and the reader. It lights up only while
  // dragged or focused, and can be moved with the arrow keys, Home and End.
  static LRESULT CALLBACK SplitterProcedure(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR, DWORD_PTR data) {
    auto& app = *reinterpret_cast<App*>(data);
    switch (message) {
      case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_SIZEWE)); return TRUE;
      case WM_LBUTTONDOWN:
        app.dragging = true;
        SetCapture(control);
        InvalidateRect(control, nullptr, FALSE);
        return 0;
      case WM_MOUSEMOVE:
        if (app.dragging) {
          POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          MapWindowPoints(control, app.window, &point, 1);
          app.ResizeSidebar(point.x);
        }
        return 0;
      case WM_LBUTTONUP:
        app.dragging = false;
        ReleaseCapture();
        InvalidateRect(control, nullptr, FALSE);
        app.Save();
        return 0;
      // Capture can be taken away (Alt+Tab, a dialog) without a button-up.
      case WM_CAPTURECHANGED:
        app.dragging = false;
        InvalidateRect(control, nullptr, FALSE);
        return 0;
      case WM_SETFOCUS:
      case WM_KILLFOCUS:
        InvalidateRect(control, nullptr, FALSE);
        break;
      case WM_GETDLGCODE: return DLGC_WANTARROWS;
      case WM_KEYDOWN:
        if (wParam == VK_LEFT) app.ResizeSidebar(app.Px(app.sidebarWidth - 10));
        else if (wParam == VK_RIGHT) app.ResizeSidebar(app.Px(app.sidebarWidth + 10));
        else if (wParam == VK_HOME) app.ResizeSidebar(app.Px(180));
        else if (wParam == VK_END) app.ResizeSidebar(app.Px(600));
        else break;
        app.Save();
        return 0;
      case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(control, &paint);
        RECT rect{};
        GetClientRect(control, &rect);
        Fill(dc, rect, app.dragging || GetFocus() == control ? app.colors->accent : app.colors->surface);
        EndPaint(control, &paint);
        return 0;
      }
      default: break;
    }
    return DefSubclassProc(control, message, wParam, lParam);
  }

  // ===================== Window procedure =======================

  static LRESULT CALLBACK Procedure(HWND handle, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(handle, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
      app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
      app->window = handle;
      SetWindowLongPtrW(handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (!app) return DefWindowProcW(handle, message, wParam, lParam);
    try {
      switch (message) {
        case WM_CREATE: app->Initialize(); return 0;
        case WM_PAINT: app->Paint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_SIZE:
          if (app->reader) {
            const int previousWidth = app->TextWidthTwips();
            app->Layout();
            if (wParam != SIZE_MINIMIZED && previousWidth != app->TextWidthTwips()) SetTimer(handle, ReflowTimer, 250, nullptr);
          }
          return 0;
        case WM_GETMINMAXINFO: {
          auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
          const auto minimum = app->MinimumWindowSize();
          info->ptMinTrackSize = {minimum.cx, minimum.cy};
          return 0;
        }
        case WM_DPICHANGED: {
          // Moved to a monitor with a different scale. Windows suggests the
          // new rectangle; WM_SIZE then lays everything out at the new dpi.
          app->dpi = HIWORD(wParam);
          app->CreateFonts();
          const auto* rect = reinterpret_cast<RECT*>(lParam);
          SetWindowPos(handle, nullptr, rect->left, rect->top, rect->right - rect->left,
            rect->bottom - rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
          return 0;
        }
        case WM_TIMER:
          if (wParam == RefreshTimer) app->CheckFiles();
          else if (wParam == ReflowTimer) {
            KillTimer(handle, ReflowTimer);
            if (app->Current()) { app->CaptureScroll(); app->LoadCurrent(); }
          } else if (wParam == SmokeTimer) app->Smoke();
          return 0;
        case ScrollMessage: app->FollowScroll(); return 0;
        case OpenMessage: app->OpenIncoming(); return 0;
        case WarnMessage: app->WarnRefused(); return 0;
        case WM_NOTIFY: app->Notify(reinterpret_cast<NMHDR*>(lParam)); return 0;
        case WM_NOTIFYFORMAT: return NFR_UNICODE;
        case WM_COMMAND:
          if (reinterpret_cast<HWND>(lParam) == app->search && HIWORD(wParam) == EN_CHANGE) app->Find(false, true);
          else if (!lParam) app->Command(LOWORD(wParam));
          return 0;
        case WM_CTLCOLOREDIT: {
          const HDC dc = reinterpret_cast<HDC>(wParam);
          SetTextColor(dc, app->colors->foreground);
          SetBkColor(dc, app->colors->surface);
          return reinterpret_cast<LRESULT>(app->editBrush);
        }
        case WM_LBUTTONDOWN: {
          const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          // The close button's hit comes first, so a press on it is not a drag.
          const auto hit = std::find_if(app->hits.begin(), app->hits.end(),
            [&](const Hit& candidate) { return PtInRect(&candidate.rect, point); });
          if (hit != app->hits.end() && hit->command == -1) {
            app->pressedTab = hit->tab;
            app->pressedAt = point;
            SetCapture(handle);
          }
          return 0;
        }
        case WM_MOUSEMOVE: {
          if (app->pressedTab < 0 || !(wParam & MK_LBUTTON)) return 0;
          const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          if (!app->draggingTab) {
            app->draggingTab = std::abs(point.x - app->pressedAt.x) > GetSystemMetrics(SM_CXDRAG) ||
              std::abs(point.y - app->pressedAt.y) > GetSystemMetrics(SM_CYDRAG);
          }
          if (!app->draggingTab) return 0;
          const int target = app->TabAt(point);
          app->MoveTab(app->pressedTab, target);
          if (target >= 0) app->pressedTab = target;
          return 0;
        }
        case WM_CAPTURECHANGED:
          app->pressedTab = -1;
          app->draggingTab = false;
          return 0;
        case WM_LBUTTONUP: {
          const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          const bool dropped = app->draggingTab;
          if (app->pressedTab >= 0) ReleaseCapture();
          // A drag only reorders; the tab under the mouse is not selected.
          if (dropped) {
            app->Save();
            return 0;
          }
          for (const auto& hit : app->hits) {
            if (!PtInRect(&hit.rect, point)) continue;
            // Copied first: the command may repaint, and painting rebuilds hits.
            const auto chosen = hit;
            if (chosen.command == -2) app->CloseTab(chosen.tab);
            else if (chosen.command == -1) app->SwitchTab(chosen.tab);
            else app->Command(chosen.command);
            break;
          }
          return 0;
        }
        case WM_MBUTTONUP: {
          const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          for (const auto& hit : app->hits) {
            if (hit.tab >= 0 && PtInRect(&hit.rect, point)) { app->CloseTab(hit.tab); break; }
          }
          return 0;
        }
        case WM_DROPFILES: {
          const auto drop = reinterpret_cast<HDROP>(wParam);
          const UINT count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
          app->CaptureScroll();
          for (UINT i = 0; i < count; ++i) {
            std::wstring path(static_cast<size_t>(DragQueryFileW(drop, i, nullptr, 0)) + 1, L'\0');
            DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size()));
            path.pop_back();
            app->AddPath(path);
          }
          DragFinish(drop);
          app->LoadCurrent();
          app->Save();
          app->WarnRefused();
          return 0;
        }
        // Paths from a second WinMDV launch, one per line. The data comes
        // from another process, so its size and termination are checked
        // first. The files are opened after the reply, from OpenMessage, so
        // the sender is not held up by a slow file or the tab-limit warning.
        case WM_COPYDATA: {
          const auto* data = reinterpret_cast<COPYDATASTRUCT*>(lParam);
          if (data->dwData != 1 || data->cbData < 2 || data->cbData > 1024 * 1024 || data->cbData % 2) return FALSE;
          const auto* buffer = static_cast<const wchar_t*>(data->lpData);
          const size_t count = data->cbData / sizeof(wchar_t);
          if (!buffer || buffer[count - 1] != L'\0') return FALSE;
          std::wistringstream paths(std::wstring(buffer, count - 1));
          std::wstring path;
          while (std::getline(paths, path)) {
            if (!path.empty()) app->incoming.emplace_back(path);
          }
          PostMessageW(handle, OpenMessage, 0, 0);
          ShowWindow(handle, IsIconic(handle) ? SW_RESTORE : SW_SHOW);
          SetForegroundWindow(handle);
          return TRUE;
        }
        case WM_CLOSE: app->Save(); DestroyWindow(handle); return 0;
        case WM_DESTROY: PostQuitMessage(app->smokeResult); return 0;
        default: break;
      }
    } catch (const std::exception& error) {
      MessageBoxW(handle, winmdv::FromUtf8(error.what()).c_str(), L"WinMDV", MB_OK | MB_ICONERROR);
      if (message == WM_CREATE) return -1;
    }
    return DefWindowProcW(handle, message, wParam, lParam);
  }
};

// ===================== Command line =======================

Options ParseOptions() {
  int count = 0;
  LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
  Options options;
  for (int i = 1; i < count; ++i) {
    const std::wstring value(arguments[i]);
    if (value == L"--profile" && i + 1 < count) options.profile = arguments[++i];
    else if (value == L"--report" && i + 1 < count) options.report = arguments[++i];
    else if (value == L"--smoke-test") options.smoke = true;
    else options.paths.emplace_back(value);
  }
  LocalFree(arguments);
  return options;
}

} // namespace

// ===================== Entry point =======================

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
  const auto started = Clock::now();
  const HRESULT com = OleInitialize(nullptr);
  const HMODULE richEdit = LoadLibraryW(L"Msftedit.dll");
  if (!richEdit) return 1;
  INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_TREEVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
  InitCommonControlsEx(&controls);
  int result = 1;
  HANDLE instanceLock = nullptr;
  try {
    App app(ParseOptions(), started);
    // Single instance per settings file. The mutex and the class name carry
    // a hash of the settings path, so a test run with --profile never hands
    // its files to the copy the user has open. The mutex, not the window,
    // decides: two launches at once (a multi-file Explorer open) cannot both
    // miss the window and end up as two copies writing one settings file.
    std::wstring lowered = app.state.wstring();
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    const auto profileHash = std::to_wstring(std::hash<std::wstring>{}(lowered));
    const auto className = L"WinMDV.Window." + profileHash;
    if (!app.options.smoke) {
      instanceLock = CreateMutexW(nullptr, FALSE, (L"Local\\WinMDV." + profileHash).c_str());
      const bool first = instanceLock && GetLastError() != ERROR_ALREADY_EXISTS;
      if (!first) {
        // The first copy may still be starting up; give it a few seconds to
        // create its window.
        HWND existing = nullptr;
        for (int attempt = 0; attempt < 50 && !existing; ++attempt) {
          existing = FindWindowW(className.c_str(), nullptr);
          if (!existing) Sleep(100);
        }
        std::wstring paths;
        for (const auto& path : app.options.paths) paths += std::filesystem::absolute(path).wstring() + L"\n";
        COPYDATASTRUCT copy{1, static_cast<DWORD>((paths.size() + 1) * sizeof(wchar_t)), paths.data()};
        DWORD_PTR received = 0;
        const auto sent = existing ? SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&copy),
          SMTO_ABORTIFHUNG, 5000, &received) : 0;
        if (!sent || !received)
          MessageBoxW(nullptr, L"WinMDV is already running but is not responding.", L"WinMDV", MB_OK | MB_ICONWARNING);
        if (instanceLock) CloseHandle(instanceLock);
        FreeLibrary(richEdit);
        if (SUCCEEDED(com)) OleUninitialize();
        return 0;
      }
    }
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = App::Procedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    const auto largeIcon = LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_WINMDV), LIM_LARGE, &windowClass.hIcon);
    const auto smallIcon = LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_WINMDV), LIM_SMALL, &windowClass.hIconSm);
    if (FAILED(largeIcon) || FAILED(smallIcon)) throw std::runtime_error("Cannot load the WinMDV application icon.");
    windowClass.lpszClassName = className.c_str();
    RegisterClassExW(&windowClass);
    const int left = app.ReadNumber(L"Left", 80);
    const int top = app.ReadNumber(L"Top", 80);
    const int width = std::clamp(app.ReadNumber(L"Width", 1280), 640, 5000);
    const int height = std::clamp(app.ReadNumber(L"Height", 850), 420, 4000);
    const HWND window = CreateWindowExW(WS_EX_ACCEPTFILES, className.c_str(), L"WinMDV",
      WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, width, height,
      nullptr, nullptr, instance, &app);
    if (!window) throw std::runtime_error("Cannot create the application window.");
    const bool maximized = !app.options.smoke && app.ReadNumber(L"Maximized", 0);
    // The saved rectangle is the restored size, so a maximized window still
    // comes back to it when restored. The saved monitor may have been
    // unplugged since; then Windows' own placement stands.
    RECT rect{left, top, left + std::max(width, static_cast<int>(app.MinimumWindowSize().cx)), top + height};
    WINDOWPLACEMENT placement{sizeof(placement)};
    if (MonitorFromRect(&rect, MONITOR_DEFAULTTONULL) && GetWindowPlacement(window, &placement)) {
      placement.rcNormalPosition = rect;
      placement.showCmd = maximized ? SW_SHOWMAXIMIZED : show;
      SetWindowPlacement(window, &placement);
    } else ShowWindow(window, maximized ? SW_SHOWMAXIMIZED : show);
    if (auto* tab = app.Current()) {
      SetFocus(app.reader);
      SendMessageW(app.reader, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&tab->scroll));
    }
    UpdateWindow(window);
    UpdateWindow(app.reader);
    // Wait for the compositor, so startupMs is the time to a frame on screen.
    DwmFlush();
    app.startupMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    MSG message{};
    while (true) {
      const BOOL next = GetMessageW(&message, nullptr, 0, 0);
      if (next <= 0) { result = next == 0 ? static_cast<int>(message.wParam) : 1; break; }
      const bool handled = app.Key(message);
      if (handled) continue;
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  } catch (const std::exception& error) {
    MessageBoxW(nullptr, winmdv::FromUtf8(error.what()).c_str(), L"WinMDV", MB_OK | MB_ICONERROR);
  }
  FreeLibrary(richEdit);
  if (instanceLock) CloseHandle(instanceLock);
  if (SUCCEEDED(com)) OleUninitialize();
  return result;
}
