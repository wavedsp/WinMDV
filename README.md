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
- Images are not drawn inline; they appear as `[Image: …]` links that open
  the picture (`.png .jpg .jpeg .gif .webp`) in its default application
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
- Automatic reload when an open file changes on disk, keeping the reading
  position; a file caught mid-write keeps its last good copy until it can be
  read again
- Encodings: UTF-8 with or without BOM, UTF-16 LE/BE with BOM, otherwise the
  Windows ANSI code page (Windows-1252 when the system code page is UTF-8);
  files over 64 MB are refused
- Ayu Dark and Ayu Light themes with the MarkText palettes, switched with the
  toolbar button or Ctrl+T
- Find bar (Ctrl+F, F3 / Shift+F3), zoom from 50 % to 250 % (Ctrl+Plus /
  Minus / 0)
- Edit externally (Ctrl+E) opens the file with its "edit" verb, or Notepad
  when there is none
- Drag and drop files onto the window
- Single instance: launching `WinMDV.exe file.md` while WinMDV runs opens the
  file in the existing window (the 20-tab warning applies there too)
- Open tabs, active tab, reading positions, folded contents entries, window
  position and size, sidebar width, contents visibility and theme are
  remembered between runs

## Requirements

- Windows 10 or 11, x64
- Visual Studio 2022 with the "Desktop development with C++" workload (MSVC
  x64 tools and the bundled CMake), or CMake 3.24 or newer on the `PATH`
- Network access on first configure: CMake fetches MD4C at a pinned commit and
  verifies its SHA-256

## Build

```powershell
.\build.ps1          # Release build, writes bin\WinMDV.exe
.\build.ps1 -Test    # also runs the ctest suite (Markdown rendering tests)
.\build.ps1 -OutputDirectory D:\apps\WinMDV
```

`build.ps1` finds Visual Studio with `vswhere`, configures CMake into `out\`
and copies `LICENSE.txt` and `THIRD_PARTY_NOTICES.md` next to the executable.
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
| Ctrl+R, F5 | Reload |
| Ctrl+T | Switch between Ayu Dark and Ayu Light |
| Ctrl+Plus / Ctrl+Minus / Ctrl+0 | Zoom in / out / reset |
| F6 | Move focus between contents and document |
| F1 | About WinMDV |
| Esc | Close the find bar |

## Settings

Settings live in `%USERPROFILE%\.winmdv\settings.ini` (or the `--profile`
folder). The file is created when it is missing and rewritten whenever tabs,
the theme, the window or the sidebar change.

## Supported files

The Open dialog lists `*.md`, `*.markdown`, `*.mdown` and `*.txt` (plus All
files). Dropped files and command-line arguments are opened whatever their
extension and read as Markdown text. Relative links inside a document open in
a new tab only when they end in `.md`, `.markdown` or `.txt`.

## Limits

- 20 open documents (two rows of 10 tabs)
- 2000 entries in the contents sidebar
- 64 MB per file

## License

MIT, see [LICENSE](LICENSE). Third-party components and credits (MD4C) are
listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).