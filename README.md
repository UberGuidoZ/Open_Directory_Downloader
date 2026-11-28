# Open Directory Downloader (ODDL)

## About

- Version: 2.1.4
- Author: UberGuidoZ
- Website: https://github.com/UberGuidoZ

A small native Windows app written in plain C (Win32 + WinINet, no other dependencies). It crawls web "open directory" listings, like the auto-generated index pages from Apache, nginx, IIS and lighttpd, lists every file it finds, and downloads the files you tick while keeping the folder structure.

## Using it

1. Paste a directory URL, e.g. `http://example.com/pub/files/`, and press **Scan** (or Enter). You can also **drag a link** from your browser (or a `.url` shortcut) onto the window, or pick a **recent URL** from the URL box's dropdown (the last 15 are remembered).
2. Choose your options:
   - **Recursive / Max depth**: whether to go into subfolders, and how many levels deep (0 = only this folder).
   - **File types**: e.g. `mp4;mkv;zip`, `.iso`, or wildcards like `ubuntu-*.iso`. Leave it empty for all files.
   - **Skip existing**: skips files that are already on disk with the same size.
   - **Exclude**: leaves files and folders out of the scan, e.g. `*sample*; *.nfo; extras/`. Patterns ending in `/` are folders; a pattern containing `/` is matched against the path (`Season 1/*.srt`).
   - **Size** min / max: unchecks files outside the range, e.g. `10M` to `2G` (a plain number means MB). Files of unknown size are left alone.
   - **Keep server dates** (on by default): finished files get the date they have on the server instead of the download time.
   - **Mirror (update changed)**: on a re-run, files whose size and date already match are skipped *without even connecting*, and files that changed on the server are downloaded again. Use it to keep a local copy up to date.
   - **Speed limit**: caps the *total* download speed across all parallel downloads, in KB/s or MB/s. Leave it empty for no limit. You can change it while a download is running, and the title bar shows the live overall speed.
   - **Parallel**: how many files download at the same time, from 1 to 16 (default 3). Each one shows its own progress and speed, and the progress bar shows the total.
   When the scan finishes, the app asks the server for each file's size (light HEAD requests, several at a time) and fills in the Size column. You can tick and untick files while this runs. **Stop** skips it, and **Download checked** stops it and starts downloading straight away.
3. Untick anything you don't want, then press **Download checked**. Two shortcuts help with this:
   - **Select type ▾** opens a menu of categories: Pictures, Videos, Audio, Documents, Archives, Disc images, Programs, Subtitles and Other. Each one shows how many files it has, and has a submenu to **Check only these**, **Add to checked** or **Uncheck these**. The menu also has **Invert checks**.
   - **Uncheck junk** unticks clutter such as web pages (`*.html`, `*.php`, `*.css`, `*.js`), `thumbs.db`, `desktop.ini`, `.DS_Store`, `._*` files, temp files, shortcuts and checksum files.
4. **Stop** can be pressed at any time. Partial downloads are kept as `*.part` files and pick up where they left off next time (using HTTP Range requests).

Other things:
- The list shows **File, Size, Modified and Status**. Click a column heading to sort (again to reverse); names sort naturally, so `file2` comes before `file10`. Type in **Search** to show only matching files. Select all / none, Select type and Uncheck junk act on the files shown; Download always takes every checked file. The list is "virtual", so even 100,000+ files stay quick.
- **Batch:** put several URLs in the URL box, separated by spaces (or drop a `.txt` file with one URL per line). They're scanned one after another into one list, and each site is saved in its own subfolder, e.g. `Downloads\OpenDir\example.com\pub\files\...`. Saved logins are used for each site.
- **Right-click** a file in the list: *Open file*, *Show in folder*, *Open URL in browser*, *Copy URL(s)*, and *Check / Uncheck* the highlighted files. **Double-click** a downloaded file to open it (programs and scripts ask before running).
- **Automatic retries:** connection drops, timeouts and server errors (HTTP 5xx, 408, 429) are retried twice per file, after 3 s and 10 s, resuming from the partial file. If files still fail, a **Retry failed** button appears next to Download. (`--retries N` sets this on the command line.)
- **Taskbar progress:** the taskbar button shows download progress (and turns red if files failed). If ODDL isn't the active window when a download finishes, a Windows notification appears; click it to bring ODDL back.
- **Login…** (next to Scan) is for sites that ask for a user name and password (HTTP Basic auth). Logins are kept for each site and loaded automatically when you enter that site's URL; the button shows **Login ✓** when one applies.
  - The login is only ever sent to that exact site (same scheme, host and port), never to other hosts or links.
  - **Remember password** stores it in `oddl.ini` encrypted with Windows DPAPI, so only your Windows account on this PC can decrypt it. Copying the INI to another PC or account won't reveal it; you'll just be asked to enter it again. The user name is saved in plain text.
  - **Clear login** forgets the login for that site, including the saved copy.
  - A URL like `http://user:pass@host/dir/` also works: the login is taken out of the URL and used for that scan.
  - Over plain `http://`, Basic auth is not encrypted in transit; prefer `https://` when the site offers it.
- **Settings are remembered** between runs: URL, Save to folder, every option on the options row, and the window's size and position. They're stored in `%APPDATA%\OpenDirDownloader\oddl.ini`. For a **portable** setup (e.g. on a USB stick), put an `oddl.ini` file next to `oddl.exe` (copy your existing one from `%APPDATA%\OpenDirDownloader`, or create an empty one) and the app will use that instead. The folder must be writable, and saved passwords only work on the PC and account that saved them. The About box shows which file is in use. Settings from older versions (`odl.ini`) are carried over automatically.
- **About** (left of Recursive, or the window's title-bar menu) opens a window with tabs: **About** (version, author, website, settings location), **How to use**, **Command line** (the full option list) and **More** (login, log, portable mode, shortcuts). **F1** opens it on How to use. The text can be selected and copied.
- The title bar shows how many files are checked and their total size, e.g. `39 of 41 checked · 23.4 MB`. It updates as you tick and untick.
- When a download starts, the app checks free space on the destination drive. It counts only what still needs downloading: files that will be skipped don't count, and partial files only count their missing part. If the drive is too small, it warns you before starting. The space needed and available is also written to the log.
- Each file in the list shows the icon Windows uses for that file type.
- The **Log ▾** button (bottom right) can save the log to a text file, copy it or clear it. It can also export the URLs of all files, or only the checked ones, as a plain text list that `wget -i`, `aria2c -i` or JDownloader can read.
- **Ctrl+C** in the list copies the URLs of the highlighted rows.
- **Ctrl+A** in the list highlights every row.

## Command line and scripting

ODDL can run without a window, which is handy for scripts and scheduled tasks. There are two exes, built from the same code:

| Exe | Use it for |
|---|---|
| `oddlc.exe` | **Scripts and the command prompt.** It's a console program: the prompt waits for it, output can be redirected, and exit codes work. Ctrl+C stops it cleanly. |
| `oddl.exe` | The window. `oddl.exe URL` opens the window with the URL filled in; with any other options it runs headless too, but the command prompt doesn't wait for it, so prefer `oddlc.exe` (or `start /wait oddl.exe ...`). |

Headless runs do the same steps as the window: **scan → look up sizes → select → check free space → download**. They use built-in defaults plus your switches rather than the window's saved settings, so a script behaves the same every time. Saved logins are still used.

```
oddlc URL [URL...] [options]

What to get:
  -r, --recursive            go into subfolders (default)
      --no-recursive         only the given folder
  -d, --depth N              max subfolder depth, 0-100 (default 5)
  -t, --types LIST           file types, e.g. "mp4;mkv;*.iso" (default: all)
  -c, --category LIST        pictures,videos,audio,documents,archives,discimages,
                             programs,subtitles,other (short forms: pics,movies,music,docs,isos,subs...)
  -j, --no-junk              skip junk (web pages, thumbs.db, desktop.ini, temp files...)
  -x, --exclude LIST         leave out matching files and folders, e.g. "*sample*;*.nfo;extras/"
      --min-size SIZE        only files at least this big, e.g. 10M (plain number = MB)
      --max-size SIZE        only files at most this big, e.g. 2G

Where and how:
  -o, --output DIR           save to this folder (default: Downloads\OpenDir)
  -p, --parallel N           files at a time, 1-16 (default 3)
  -l, --limit SPEED          total speed cap, e.g. 500K, 2M, 1.5MB/s
      --overwrite            re-download files that already exist
      --retries N            retries per file after network/server errors, 0-10 (default 2)
      --no-sizes             don't look up sizes first (skips the free space check)
      --force                download even if free space looks too low
      --mirror               only fetch new or changed files (by size and date)
      --no-dates             don't give files the server's dates

Several sites:
  -i, --input FILE           read URLs from FILE, one per line (# for comments)
                             With more than one URL, each site gets its own subfolder.

Login (HTTP Basic auth; a login saved in the window is used automatically):
  -u, --user NAME            user name
      --password PASS        password (visible to other programs; prefer the ODDL_PASSWORD
                             environment variable, or let oddlc ask for it)

Output:
      --list                 only list the files (size<TAB>path<TAB>URL), no download
      --export FILE          also save the selected URLs to FILE (for wget -i, aria2c -i...)
      --log FILE             append the log to FILE
  -q, --quiet                print errors only
  -v, --verbose              print every file as it finishes
  -h, --help                 show help          --version   show the version
      --gui                  open the window with these options filled in instead
```

Progress and log lines go to **stderr**; `--list` output goes to **stdout**, so it can be piped or redirected on its own.

**Exit codes:**<br>
`0` OK<br>
`1` some files failed<br>
`2` bad options or setup problem<br>
`3` nothing to download (no files found, none matched, or the site couldn't be read)<br>
`4` not enough disk space<br>
`5` stopped with Ctrl+C (partial files are kept and resume next time).

**Examples**
```bat
:: Mirror only videos and subtitles, 4 at a time, capped at 2 MB/s
oddlc https://example.com/pub/ -o D:\Mirror -c videos,subs -j -p 4 -l 2M

:: See what's there without downloading anything
oddlc https://example.com/pub/ -c pictures --list > files.tsv

:: Password-protected folder, password from an environment variable
set ODDL_PASSWORD=secret
oddlc https://example.com/private/ -u alice -o D:\Private

:: Nightly scheduled task: keep a mirror up to date, quiet, with a log file
oddlc https://example.com/pub/ -o D:\Mirror -j --mirror -q --log D:\Mirror\oddl.log
if errorlevel 1 echo Something went wrong, see the log

:: Several sites from a list, skipping samples and anything under 50 MB
oddlc -i sites.txt -o D:\Mirror -x "*sample*" --min-size 50M
```

## How it works

- The crawler only follows links that sit *below* the starting folder, so it never wanders up to parent folders or onto other sites.
- Exported URL lists are saved without a BOM, so `wget -i` / `aria2c -i` read the first line correctly.
- It ignores sort links like `?C=N;O=D` and doesn't visit the same URL twice.
- A link that ends in `/` is treated as a folder. Anything else is treated as a file.
- Local file names are made safe for Windows:
  - `.` and `..` path parts are dropped, so a malicious listing can't write files outside your chosen folder.
  - Characters that aren't allowed in file names, like `:` and `?`, are replaced with `_`.
  - Reserved names (`CON`, `NUL`, `COM1`, …) get a `_` prefix.
  - Paths longer than 260 characters are supported.
- Downloads run on background worker threads, so the window stays responsive. The workers take files from one shared queue, so a big file never holds up the small ones behind it. Windows normally allows only a few connections to the same server at once; the app raises that limit for itself.

## Building

**MinGW-w64 / MSYS2 (on Windows):** builds both `oddl.exe` and `oddlc.exe`
```
make
```
**Cross-compiling from Linux:**
```
make PREFIX=x86_64-w64-mingw32-
```
**Visual Studio:** open the "x64 Native Tools Command Prompt" and run:
```
build.bat
```

| File | Purpose |
|---|---|
| `oddl.c` | The whole application (builds both `oddl.exe` and `oddlc.exe`) |
| `app.rc`, `app.manifest` | Program icon and version info; turn on modern visual styles, DPI awareness and long-path support |
| `app.ico`, `make_icon.py` | The program icon, and the Python/Pillow script that draws it |
| `Makefile`, `build.bat` | Build scripts |

Requires Windows 7 or later. It uses the system's proxy settings (WinINet).

## Limitations

- Only `http://` and `https://` are supported; FTP isn't.
- Login supports HTTP Basic auth (the usual kind for password-protected folders), not Digest/NTLM or web login forms.
- Some unusual listings link to folders *without* a trailing `/`. Those links are treated as files, so they download the HTML page itself.
- Listings that are built by JavaScript (some "fancy index" themes, cloud-drive share pages) can't be read, because there are no `<a href>` links in the raw HTML.
- Mirror mode never deletes local files that have disappeared from the server.
- A partial `.part` file is resumed as-is; if the file changed on the server in between, delete the `.part` to start that file over.

## TO DO

- Dark mode
- Deleting files that were removed from the server (mirror mode)
- Code signing for the EXE

## Disclaimer and caveats

Please only download content you're allowed to access, and be gentle with other people's servers. Some servers block or throttle clients that open lots of connections, so 2 to 4 at a time is a polite default.
