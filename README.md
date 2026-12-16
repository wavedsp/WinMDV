# WinMDV 1.0.0

WinMDV — MD File Viewer for Windows — is a fast, read-only Markdown reader
written in plain Win32 C++20. It parses Markdown with MD4C, turns it straight
into RTF and shows it in the RichEdit control that ships with Windows
(Msftedit.dll), so it starts quickly, needs no runtime and stays small. Linux
and macOS ports are [xmdv](../xmdv) and [macmdv](../macmdv).

## Features

- CommonMark plus the GitHub extensions enabled in MD4C: tables, task lists,
  strikethrough and permissive autolinks (URL, www and e-mail)
- Headings, emphasis, inline code, fenced and indented code blocks, nested
  block quotes, bullet, numbered and task lists, horizontal rules, and tables
  with a header row, column alignment and grid lines
- Raw HTML is switched off in the parser, so `<script>` and other markup are
  shown as text and nothing in a document can run
- Local pictures are drawn inline (`.png .jpg .jpeg .jpe .jfif .gif .bmp .dib
  .webp .tif .tiff .ico .heic .heif`, through the Windows Imaging Component;
  GIFs show their first frame). Pictures follow the text size, never grow past
  the reading width, are shrunk above 2000 pixels, and open in their default
  application when clicked. Remote pictures are never downloaded, and remote,
  missing, unreadable or over-32 MB pictures stay `[Image: …]` links
- YAML front matter (a leading `---` … `---` block) is shown as a
  highlighted YAML block instead of a rule and a heading, and stays out of the
  contents sidebar
- Syntax highlighting for fenced code blocks in C, C++, C#, Java, Kotlin,
  JavaScript, TypeScript, JSON, Python, PowerShell, shell, batch, Rust, Go,
  Swift, SQL/KQL, YAML, INI/TOML, XML/HTML, CSS, CMake, Lua, Ruby, PHP and
  diff (common aliases such as `c++`, `ps1`, `sh` or `yml` work too); other
  languages are shown plain
- GitHub emoji shortcodes (`:rocket:`, `:tada:`, `:white_check_mark:` …,
  about 570 names) in text; inline code and code blocks are left alone
- Print (Ctrl+P or the toolbar): always in Ayu Light at normal size,
  whatever the screen shows, with ¾-inch margins and the file name and page
  number in the footer; choose "Microsoft Print to PDF" to save a PDF
- Contents sidebar listing up to 2000 headings as a collapsible tree; clicking
  a heading scrolls to it, the current section follows the reading position,
  and the sidebar can be resized (mouse, or Left / Right / Home / End on the
  divider) or hidden
- Links: `#slug` anchors scroll inside the document (slugs are numbered the
  way GitHub numbers repeated titles), relative `.md`, `.markdown` and `.txt`
  links open in a new tab, `http`, `https` and `mailto` links open in the
  default browser or mail program; anything else (executables, other URL
  schemes) is ignored
- Up to 20 documents in tabs, at most two rows of 10; each tab shows the file
  name with the full path as a tooltip, tabs can be dragged to reorder them,
  and middle-click closes one. Opening more files than fit shows a warning
  that lists the refused files
- Right-click a tab for its menu: Copy File Name, Copy Full Path (to the
  clipboard; the status line confirms), Show in Folder (Explorer with the
  file selected), Reload and Close
- Automatic reload when an open file changes on disk, keeping the reading
  position; a file caught mid-write keeps its last good copy until it can be
  read again
- Encodings: UTF-8 with or without BOM, UTF-16 LE/BE with BOM, otherwise the
  Windows ANSI code page (Windows-1252 when the system code page is UTF-8);
  files over 64 MB are refused
- Ayu Dark and Ayu Light themes with the MarkText palettes, switched with the
  toolbar button or Ctrl+T
- Find bar (Ctrl+F, F3 / Shift+F3)
- One text size, 50 % to 250 % in 10 % steps, for body text, headings, code,
  tables and the contents sidebar: drag the slider at the right of the status
  bar, click its small or large "A", or use Ctrl+Plus / Minus, Ctrl+wheel or
  the wheel over the slider; click the percentage or press Ctrl+0 for 100 %.
  The reading position is kept when the size changes
- Edit externally (Ctrl+E) opens the file in Notepad (the tabbed Windows 11
  Notepad, otherwise classic Notepad) at the line being read: the caret goes
  there and the line is shown at the same height as in WinMDV (moved the way
  Notepad's own Go To does, so its scrolling carries on smoothly from
  there), also in Notepad's formatted Markdown view and
  when the file is already open in another Notepad tab. Without Notepad the
  program set to edit or open .md (then .txt) files is used, with a line
  argument for VS Code, Notepad++ and Sublime Text; if none starts, Windows
  "Open with" is shown, and a failure is reported instead of ignored
- Tabs, toolbar buttons, the find bar and the text size controls light up
  under the mouse; Edit externally, Reload and Print are muted while no file
  is open
- **Help** (F1) opens a scrollable guide to reading, the toolbar, the tab menu,
  the text size and every shortcut key, in the current theme; **About** shows
  the version
- Drag and drop files onto the window
- Single instance: launching `WinMDV.exe file.md` while WinMDV runs opens the
  file in the existing window (the 20-tab warning applies there too)
- Open tabs, active tab, reading positions, folded contents entries, window
  position and size, sidebar width, contents visibility, theme and text size
  are remembered between runs

## Requirements

- Windows 10 or 11, x64
- Visual Studio 2022 with the "Desktop development with C++" workload (MSVC
  x64 tools and the bundled CMake), or CMake 3.24 or newer on the `PATH`
- Network access on first build: `get-dependencies.ps1` downloads MD4C at the
  commit pinned in `native-dependencies.json` and verifies its SHA-256

## Build

```powershell
.\build.ps1          # Release build, writes bin\WinMDV.exe and bin\WinMDV.wlx64
.\build.ps1 -Test    # also runs the ctest suite (Markdown rendering tests)
.\build.ps1 -OutputDirectory D:\apps\WinMDV
```

`build.ps1` first runs `get-dependencies.ps1`, which unpacks MD4C into the
git-ignored `native\md4c` folder. The archive is taken, in order, from the
`artifacts\downloads` cache, from the folder named by the `WAVEDSP_DEPS_MIRROR`
environment variable, or from the pinned URL, always checked against the pinned
SHA-256. If the pinned archive has disappeared upstream, the newest MD4C tag is
used instead with a warning, and the choice is recorded in
`artifacts\downloads\resolved-dependencies.json` so later builds reuse it; pin
it in `native-dependencies.json` once it is tested. If nothing can be
downloaded, the build stops with an error saying which file to restore.

`build.ps1` then finds Visual Studio with `vswhere`, configures CMake into `out\`
and copies `LICENSE.txt` and `THIRD_PARTY_NOTICES.md` next to the executable.
A direct CMake configure compiles `native\md4c` when it exists, otherwise CMake
downloads the pinned archive itself.
The same build with CMake directly:

```powershell
cmake -S . -B out -G "Visual Studio 17 2022" -A x64
cmake --build out --config Release
ctest --test-dir out -C Release --output-on-failure
```

`test\ui_test.ps1` drives the built `bin\WinMDV.exe` through its UI (themes,
tabs, find, reload, single instance, session restore, tab limit) with a
throw-away profile; `tools\generate-icon.ps1` rebuilds `src\winmdv.ico` from
`src\winmdv.svg`.

## Command line

```text
WinMDV.exe [options] [file ...]
  --profile <dir>   keep settings.ini in <dir> instead of the default
  --smoke-test      load the files, report and exit; settings are not changed
  --report <file>   write the smoke-test report to <file>
```

## Keyboard shortcuts

| Keys | Action |
| --- | --- |
| Ctrl+O | Open files |
| Ctrl+W | Close tab |
| Ctrl+Tab / Ctrl+Shift+Tab | Next / previous tab |
| Ctrl+1 … Ctrl+9 | Go to tab 1 … 9 |
| Ctrl+F, F3, Shift+F3 | Find, find next, find previous |
| Ctrl+B | Show or hide the contents |
| Ctrl+E | Edit externally |
| Ctrl+P | Print (Microsoft Print to PDF makes a PDF) |
| Ctrl+R, F5 | Reload |
| Ctrl+T | Switch between Ayu Dark and Ayu Light |
| Ctrl+Plus / Ctrl+Minus / Ctrl+0 | Larger / smaller / normal text size |
| Ctrl+wheel | Larger / smaller text size |
| F6 | Move focus between contents and document |
| F1 | Help Topics |
| Esc | Close the find bar |

## Settings

Settings live in `%USERPROFILE%\.winmdv\settings.ini` (or the `--profile`
folder). The file is created when it is missing and rewritten whenever tabs,
the theme, the text size (`TextScale`, in percent), the window or the sidebar
change.

## Supported files

The Open dialog lists `*.md`, `*.markdown`, `*.mdown` and `*.txt` (plus All
files). Dropped files and command-line arguments are opened whatever their
extension and read as Markdown text. Relative links inside a document open in
a new tab only when they end in `.md`, `.markdown` or `.txt`.

## Limits

- 20 open documents (two rows of 10 tabs)
- 2000 entries in the contents sidebar
- 64 MB per file
- 32 MB per picture file; pictures above 2000 pixels are shrunk

## Total Commander Lister plugin

Every build also writes `WinMDV.wlx64`, a 64-bit Lister plugin for Total
Commander made from the same reader code, and `WinMDV_wlx.zip`, the plugin
packed with `pluginst.inf` for automatic installation. It shows one document
per Lister window: there are no tabs, find bar, printing or external editing.
It does show the same rendering, pictures, themes and contents sidebar.

To install it, open `WinMDV_wlx.zip` in Total Commander (Enter or Ctrl+PgDn)
and accept the install prompt, or open Configuration > Options > Plugins >
Lister plugins (WLX), choose Add and pick `WinMDV.wlx64`. Press F3 on a
`.md`, `.markdown`, `.mdown`, `.mkd`, `.mkdn` or `.mdwn` file. Other files are
shown only with Lister's "Show as" choice for plugins. Replace a loaded plugin
only while Total Commander is closed.

| Keys | Action |
| --- | --- |
| Ctrl+B | Show or hide the contents |
| Ctrl+T | Switch between Ayu Dark and Ayu Light |
| Ctrl+Plus / Ctrl+Minus / Ctrl+0, Ctrl+wheel | Text size |
| F6 | Move focus between contents and document |
| Alt+Left, mouse back button | Back, after following a Markdown link |
| F7, F3 (Lister) | Find, find next |

The right-click menu has Copy, Select all, Back and the same settings. All
other keys, such as Esc, N, P and the Lister menu keys, go to Lister.
Clicking a link to another Markdown file opens it in the same window. Web and
mail links open in the browser, and pictures open in the default viewer. The
document reloads when the file changes on disk.

The plugin keeps `TextScale`, `SidebarWidth`, `TocVisible` and `Theme`
(`auto`, `dark` or `light`) in the `[WinMDV]` section of Total Commander's
`lsplugin.ini`. With `auto`, the theme follows Total Commander's dark mode.

## License

MIT, see [LICENSE](LICENSE). Third-party components and credits (MD4C) are
listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).