/*
 * Open Directory Downloader (ODDL)
 * A small native Win32 GUI app (plain C) that scans web "open directory"
 * listings (Apache/nginx/IIS/lighttpd style index pages), lists the files it
 * finds, and downloads the ones you tick, preserving the folder structure.
 *
 * Features
 *   - Recursive crawl with depth limit, never leaves the starting folder
 *   - File-type filter (e.g. "mp4;mkv;*.iso;sample*")
 *   - Resumes interrupted downloads (.part files + HTTP Range)
 *   - Skips files that already exist with the same size
 *   - Safe local file names (no path traversal, reserved names handled,
 *     long paths supported)
 *
 * Build (MinGW):  see Makefile      Build (MSVC):  see build.bat
 * Requires Windows 7 or later.
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <ole2.h>
#include <richedit.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <wininet.h>
#include <commdlg.h>
#include <wincrypt.h>
#include <process.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef _MSC_VER
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

#define APP_TITLE   L"Open Directory Downloader"
#define APP_VERSION L"2.1.4"          /* keep in sync with app.rc */
#define APP_AUTHOR  L"UberGuidoZ"
#define APP_WEBSITE L"https://github.com/UberGuidoZ"
#define USER_AGENT  L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) ODDL/" APP_VERSION
#define URL_MAX     4096
#define PAGE_LIMIT  (32u * 1024u * 1024u)   /* max size of one listing page */
#define DL_BUFSZ    (256 * 1024)
#define NET_TIMEOUT 20000                   /* ms */

#define OPEN_FLAGS (INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | \
                    INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_UI |       \
                    INTERNET_FLAG_KEEP_CONNECTION)

/* Messages posted from worker threads to the UI thread. */
enum {
    WM_APP_FOUND = WM_APP + 1, /* lParam = FileItem*                 */
    WM_APP_LOG,                /* lParam = WCHAR* (malloc'd)         */
    WM_APP_STATUS,             /* wParam = row, lParam = WCHAR*      */
    WM_APP_SIZE,               /* wParam = file, lParam = FileInfoMsg* */
    WM_APP_PROGRESS,           /* wParam = 0..1000                   */
    WM_APP_DONE,
    WM_APP_TRAY,               /* notification-area icon events */
    WM_APP_URLPICKED           /* a recent URL was picked from the dropdown */
};

enum {
    IDC_URL = 100, IDC_SCAN, IDC_STOP, IDC_DEST, IDC_BROWSE, IDC_RECURSIVE,
    IDC_DEPTH, IDC_FILTER, IDC_SKIP, IDC_LIST, IDC_SELALL, IDC_SELNONE,
    IDC_CLEAR, IDC_DOWNLOAD, IDC_OPENDIR, IDC_PROGRESS, IDC_LOG,
    IDC_LBL_URL, IDC_LBL_DEST, IDC_LBL_DEPTH, IDC_LBL_FILTER,
    IDC_SELTYPE, IDC_JUNK, IDC_PARALLEL, IDC_PARSPIN, IDC_LBL_PAR, IDC_LOGMENU, IDC_ABOUT, IDC_RATE, IDC_RATEUNIT, IDC_LBL_RATE, IDC_LOGIN, IDC_RETRY,
    IDC_EXCLUDE, IDC_LBL_EXCL, IDC_MINSIZE, IDC_MAXSIZE, IDC_LBL_SIZE, IDC_LBL_TO,
    IDC_KEEPDATES, IDC_MIRROR, IDC_SEARCH, IDC_LBL_SEARCH
};

/* Popup-menu command ids for "Select type". */
#define IDM_LOG_SAVE        1990
#define IDM_LOG_COPY        1991
#define IDM_LOG_CLEAR       1992
#define IDM_EXPORT_ALL      1993
#define IDM_EXPORT_CHECKED  1994
#define IDM_RECENT_CLEAR    1995
#define IDM_CTX_OPENFILE    1980     /* file list right-click menu */
#define IDM_CTX_SHOWFOLDER  1981
#define IDM_CTX_OPENURL     1982
#define IDM_CTX_COPY        1983
#define IDM_CTX_CHECK       1984
#define IDM_CTX_UNCHECK     1985
#define IDM_INVERT    1999
#define IDM_CAT_BASE  2000      /* + category * 4 + action */
enum { CAT_ONLY = 0, CAT_ADD, CAT_REMOVE };

enum { DL_FAILED = 0, DL_OK, DL_SKIPPED, DL_STOPPED, DL_RETRY /* failed, but worth another try */ };
static volatile LONG g_retries = 2;     /* automatic retries per file (network errors, 5xx) */

#define SIZE_NOT_ASKED (-2)
#define SIZE_UNKNOWN   (-1)
enum { FS_NONE = 0, FS_DONE, FS_FAILED, FS_SKIPPED };   /* result of the last download attempt */
typedef struct {
    WCHAR    *url, *rel;
    LONGLONG  size;
    ULONGLONG mtime;          /* server "Last-Modified" as FILETIME ticks, 0 = unknown */
    int       state;          /* FS_* */
    int       icon;           /* system image list index */
    BOOL      checked;
    WCHAR     status[80];     /* Status column text */
} FileItem;

typedef struct {
    HWND  hwnd;
    WCHAR url[URL_MAX];
    WCHAR filter[512];
    WCHAR exclude[512];        /* patterns of files/folders to leave out */
    WCHAR prefix[512];         /* batch: site folder put in front of each path */
    int   maxDepth;
} ScanJob;

typedef struct { int row; const WCHAR *url; const WCHAR *rel; LONGLONG size; ULONGLONG mtime; } DlItem;

#define MAX_PARALLEL 16

typedef struct {
    HWND    hwnd;
    DlItem *items;
    int     n;
    WCHAR   dest[MAX_PATH * 2];
    int     skipExisting;
    int     keepDates;                    /* give finished files the server's date */
    int     mirror;                       /* only fetch new or changed files */
    int     parallel;                     /* number of simultaneous downloads */
    /* shared by the worker threads */
    HINTERNET net;
    WCHAR  *base;
    volatile LONG next;                   /* index of the next item to take */
    volatile LONG completed, ok, skipped, failed;
    volatile LONG slotPm[MAX_PARALLEL];   /* progress of each worker's file, 0..1000 */
} DlJob;

typedef struct { DlJob *job; int slot; } DlWorker;

/* ---- globals (UI thread only, except g_cancel) ------------------------- */
static HWND g_hUrl, g_hScan, g_hStop, g_hDest, g_hBrowse, g_hRecursive,
            g_hDepth, g_hFilter, g_hSkip, g_hList, g_hSelAll, g_hSelNone,
            g_hClear, g_hDownload, g_hOpenDir, g_hProgress, g_hLog,
            g_hLblUrl, g_hLblDest, g_hLblDepth, g_hLblFilter,
            g_hSelType, g_hJunk, g_hParallel, g_hParSpin, g_hLblPar, g_hLogMenu, g_hAbout, g_hRate, g_hRateUnit, g_hLblRate, g_hLogin, g_hRetry,
            g_hExclude, g_hLblExcl, g_hMinSize, g_hMaxSize, g_hLblSize, g_hLblTo,
            g_hKeepDates, g_hMirror, g_hSearch, g_hLblSearch;
static BOOL g_showRetry;   /* "Retry failed" button visible */
static HFONT g_font, g_fontBold;
static HIMAGELIST g_sysImg;   /* Windows' shared small-icon list */
static HICON g_appIcon;       /* large program icon (for the About box) */
#define IDM_SYS_ABOUT 0x0110    /* "About" in the window's system menu */
static int   g_dpi = 96;
static volatile LONG g_cancel;
static HANDLE g_thread;
static int   g_busy;              /* 0 idle, 1 scanning, 2 downloading, 3 getting sizes */
static int   g_progress;          /* last progress value, 0..1000 */
static volatile LONG g_lastOk, g_lastSkipped, g_lastFailed;   /* results of the last download run */

/* ---- speed limit (shared by all download threads) ------------------------ */
static volatile LONGLONG g_rateLimit;   /* bytes per second, 0 = unlimited */
static volatile LONGLONG g_dlBytes;     /* bytes received in this download run */
static CRITICAL_SECTION g_rateLock;
static double    g_bucket;              /* token bucket: bytes we may still receive */
static ULONGLONG g_bucketTime;
static ULONGLONG g_rateT;               /* title-bar speed sampling */
static LONGLONG  g_rateB;
static double    g_rateShown;

static void reset_rate_state(void)
{
    EnterCriticalSection(&g_rateLock);
    g_bucket = 0;
    g_bucketTime = GetTickCount64();
    LeaveCriticalSection(&g_rateLock);
    InterlockedExchange64(&g_dlBytes, 0);
    g_rateT = GetTickCount64();
    g_rateB = 0;
    g_rateShown = 0;
}

/* Called after receiving `bytes`. Sleeps as needed so the total speed of all
   threads stays under g_rateLimit. Picks up limit changes immediately. */
static void throttle(DWORD bytes)
{
    InterlockedExchangeAdd64(&g_dlBytes, bytes);
    LONGLONG lim = g_rateLimit;
    if (lim <= 0) return;
    EnterCriticalSection(&g_rateLock);
    ULONGLONG now = GetTickCount64();
    g_bucket += (double)(now - g_bucketTime) * (double)lim / 1000.0;
    if (g_bucket > lim / 4.0) g_bucket = lim / 4.0;   /* allow at most a 1/4 s burst */
    g_bucketTime = now;
    g_bucket -= bytes;
    double wait = g_bucket < 0 ? -g_bucket * 1000.0 / (double)lim : 0;
    LeaveCriticalSection(&g_rateLock);
    while (wait > 0 && !g_cancel && g_rateLimit > 0) {
        DWORD d = wait > 100 ? 100 : (DWORD)wait + 1;
        Sleep(d);
        wait -= d;
        if (g_rateLimit != lim) break;   /* limit changed: re-evaluate on next chunk */
    }
}

/* Smaller reads when limited give smoother speed. */
static DWORD read_chunk(void)
{
    LONGLONG lim = g_rateLimit;
    if (lim <= 0) return DL_BUFSZ;
    LONGLONG c = lim / 8;
    if (c < 4096) c = 4096;
    if (c > DL_BUFSZ) c = DL_BUFSZ;
    return (DWORD)c;
}
static BOOL  g_downloadAfterSizing; /* Download pressed while sizes were being fetched */
static FileItem *g_files;
static int   g_nfiles, g_capfiles;
/* The list view is "virtual": it shows g_view (file indexes, filtered by the
   search box and sorted by the clicked column); g_rowOf maps back. */
static int  *g_view, *g_rowOf;
static int   g_nview;
static int   g_sortCol = -1;            /* -1 = scan order */
static BOOL  g_sortDesc;
static WCHAR g_search[256];

/* ======================================================================== */
/*  Small helpers                                                           */
/* ======================================================================== */
static int S(int v) { return MulDiv(v, g_dpi, 96); }
static void load_settings(void);

/* ---- login (HTTP Basic auth) --------------------------------------------- */
/* The login the user entered, and the site ("scheme://host[:port]") it's for. */
static WCHAR g_credOrigin[512], g_credUser[256], g_credPass[256];
static BOOL  g_credRemember;
/* Prepared on the UI thread before a job starts; read-only while it runs. */
#define MAX_SITES 32
static WCHAR g_authOrigin[MAX_SITES][256];
static WCHAR g_authHeader[MAX_SITES][1100];   /* "Authorization: Basic ...\r\n" */
static int   g_nauth;
static WCHAR g_scanOrigin[512];         /* site of the current file list (the first one in a batch) */
static WCHAR g_siteOrigin[MAX_SITES][256];  /* all sites of the current list */
static int   g_nsites;
static WCHAR **g_queue;                 /* URLs still to scan (batch) */
static int   g_queueN, g_queuePos;
static BOOL  g_multi;                   /* several sites: each gets its own folder */

/* The Authorization header for this URL, or NULL. Only ever sent to the exact
   site the login was entered for, so it can't leak to other hosts. */
static const WCHAR *auth_for(const WCHAR *url)
{
    for (int k = 0; k < g_nauth; k++) {
        size_t n = wcslen(g_authOrigin[k]);
        if (n && !_wcsnicmp(url, g_authOrigin[k], n) && (url[n] == 0 || url[n] == L'/')) return g_authHeader[k];
    }
    return NULL;
}

static WCHAR *wdup(const WCHAR *s)
{
    size_t n = wcslen(s) + 1;
    WCHAR *d = (WCHAR *)malloc(n * sizeof(WCHAR));
    if (d) memcpy(d, s, n * sizeof(WCHAR));
    return d;
}

static WCHAR *wvfmt(const WCHAR *fmt, va_list ap)
{
    WCHAR buf[4096];
    _vsnwprintf(buf, 4095, fmt, ap);
    buf[4095] = 0;
    return wdup(buf);
}

static void free_payload(UINT msg, LPARAM l)
{
    if (!l) return;
    if (msg == WM_APP_FOUND) {
        FileItem *fi = (FileItem *)l;
        free(fi->url); free(fi->rel); free(fi);
    } else if (msg == WM_APP_LOG || msg == WM_APP_STATUS || msg == WM_APP_SIZE) {
        free((void *)l);
    }
}

/* PostMessage can fail if the queue is full (10,000 msgs); back off and retry. */
static void post_retry(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    int tries = 0;
    while (!PostMessageW(h, msg, w, l)) {
        if (++tries > 1000 || !IsWindow(h)) { free_payload(msg, l); return; }
        Sleep(10);
    }
}

static void log_msg(HWND h, const WCHAR *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    WCHAR *s = wvfmt(fmt, ap);
    va_end(ap);
    if (s) post_retry(h, WM_APP_LOG, 0, (LPARAM)s);
}

static void set_status(HWND h, int row, const WCHAR *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    WCHAR *s = wvfmt(fmt, ap);
    va_end(ap);
    if (s) post_retry(h, WM_APP_STATUS, (WPARAM)row, (LPARAM)s);
}

static char *w_to_utf8(const WCHAR *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)malloc(n > 0 ? n : 1);
    if (!s) return NULL;
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    else s[0] = 0;
    return s;
}

/* UTF-8 -> UTF-16, falling back to Windows-1252 for non-UTF-8 bytes. */
static WCHAR *utf8_to_w(const char *s, int len)
{
    UINT cp = CP_UTF8; DWORD fl = MB_ERR_INVALID_CHARS;
    int n = MultiByteToWideChar(cp, fl, s, len, NULL, 0);
    if (n <= 0 && len != 0) { cp = 1252; fl = 0; n = MultiByteToWideChar(cp, fl, s, len, NULL, 0); }
    if (n < 0) n = 0;
    WCHAR *w = (WCHAR *)malloc((size_t)(n + 1) * sizeof(WCHAR));
    if (!w) return NULL;
    if (n > 0) MultiByteToWideChar(cp, fl, s, len, w, n);
    w[n] = 0;
    return w;
}

/* ======================================================================== */
/*  Command line / headless mode: shared state and console output           */
/* ======================================================================== */
typedef struct {
    const WCHAR *url, *output, *types, *user, *password, *exportFile, *logFile;
    const WCHAR *urls[256];        /* all URLs given (url = the first) */
    int      nurls;
    const WCHAR *inputFile, *exclude, *minSize, *maxSize;
    BOOL     mirror, noDates;
    int      recursive;          /* -1 = default */
    int      depth;              /* -1 = default */
    int      parallel;           /* 0 = default */
    int      retries;            /* -1 = default */
    LONGLONG limit;              /* bytes/s, -1 = default (none) */
    BOOL     catSel[16];         /* --category: which categories to keep */
    BOOL     haveCats, noJunk, list, noSizes, force, overwrite, quiet, verbose;
    BOOL     help, version, gui, headless;
} CliOptions;

static CliOptions g_cli;
static BOOL   g_headless;               /* running without a window */
static int    g_exitCode;
static volatile LONG g_interrupted;     /* Ctrl+C pressed */
static HANDLE g_out, g_err;             /* console / redirected output */
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static BOOL   g_errIsConsole, g_progressShown;

static void out_write(HANDLE h, const WCHAR *s)
{
    if (!h || h == INVALID_HANDLE_VALUE || !s[0]) return;
    DWORD mode, w;
    if (GetConsoleMode(h, &mode)) { WriteConsoleW(h, s, (DWORD)wcslen(s), &w, NULL); return; }
    char *u = w_to_utf8(s);                       /* redirected to a file/pipe: UTF-8 */
    if (u) { WriteFile(h, u, (DWORD)strlen(u), &w, NULL); free(u); }
}

static void clear_progress(void)
{
    if (!g_progressShown) return;
    out_write(g_err, L"\r                                                                               \r");
    g_progressShown = FALSE;
}

/* A line for the log file (always) and the console (unless --quiet, or when `force`). */
static void cli_emit(const WCHAR *ts, const WCHAR *text, BOOL force)
{
    if (g_logFile != INVALID_HANDLE_VALUE) {
        char *a = w_to_utf8(ts), *b = w_to_utf8(text);
        DWORD w;
        if (a) { WriteFile(g_logFile, a, (DWORD)strlen(a), &w, NULL); free(a); }
        if (b) { WriteFile(g_logFile, b, (DWORD)strlen(b), &w, NULL); free(b); }
        WriteFile(g_logFile, "\r\n", 2, &w, NULL);
    }
    if (g_headless && (force || !g_cli.quiet)) {
        clear_progress();
        out_write(g_err, ts);
        out_write(g_err, text);
        out_write(g_err, L"\r\n");
    }
}

static void timestamp(WCHAR *ts, size_t cch)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    _snwprintf(ts, cch - 1, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    ts[cch - 1] = 0;
}

static HWND g_hwnd;
/* Error/notice for the user: a message box in the window, a console line when headless. */
static void ui_error(const WCHAR *msg)
{
    if (g_headless) {
        WCHAR ts[32], line[1200];
        timestamp(ts, 32);
        _snwprintf(line, 1199, L"Error: %ls", msg);
        line[1199] = 0;
        cli_emit(ts, line, TRUE);
    } else {
        MessageBoxW(g_hwnd, msg, APP_TITLE, MB_ICONWARNING);
    }
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-encode characters that are not valid in a URL (spaces, non-ASCII,
   quotes...). Existing %XX escapes are left untouched. */
static WCHAR *url_encode_unsafe(const WCHAR *u)
{
    static const char hex[] = "0123456789ABCDEF";
    char *s = w_to_utf8(u);
    if (!s) return NULL;
    size_t n = strlen(s), j = 0;
    char *o = (char *)malloc(n * 3 + 1);
    if (!o) { free(s); return NULL; }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7F || strchr("\"<>\\^`{|}", c)) {
            o[j++] = '%'; o[j++] = hex[c >> 4]; o[j++] = hex[c & 15];
        } else {
            o[j++] = (char)c;
        }
    }
    o[j] = 0;
    WCHAR *w = utf8_to_w(o, -1);
    free(s); free(o);
    return w;
}

/* Decode %XX escapes (UTF-8) for display / local file names. */
static WCHAR *url_decode(const WCHAR *u)
{
    char *s = w_to_utf8(u);
    if (!s) return NULL;
    size_t i = 0, j = 0;
    while (s[i]) {
        int a, b;
        if (s[i] == '%' && (a = hexval((unsigned char)s[i + 1])) >= 0 &&
            (b = hexval((unsigned char)s[i + 2])) >= 0) {
            s[j++] = (char)(a * 16 + b); i += 3;
        } else {
            s[j++] = s[i++];
        }
    }
    s[j] = 0;
    WCHAR *w = utf8_to_w(s, (int)j);
    free(s);
    return w;
}

static int utf8_put(char *w, unsigned long v)
{
    if (v < 0x80)    { w[0] = (char)v; return 1; }
    if (v < 0x800)   { w[0] = (char)(0xC0 | (v >> 6)); w[1] = (char)(0x80 | (v & 0x3F)); return 2; }
    if (v < 0x10000) { w[0] = (char)(0xE0 | (v >> 12)); w[1] = (char)(0x80 | ((v >> 6) & 0x3F));
                       w[2] = (char)(0x80 | (v & 0x3F)); return 3; }
    w[0] = (char)(0xF0 | (v >> 18)); w[1] = (char)(0x80 | ((v >> 12) & 0x3F));
    w[2] = (char)(0x80 | ((v >> 6) & 0x3F)); w[3] = (char)(0x80 | (v & 0x3F)); return 4;
}

/* Decode HTML entities in an attribute value, in place. */
static void html_unescape(char *s)
{
    static const struct { const char *name; char ch; } ents[] = {
        { "&amp;", '&' }, { "&quot;", '"' }, { "&apos;", '\'' },
        { "&lt;", '<' },  { "&gt;", '>' },   { "&nbsp;", ' ' }
    };
    char *r = s, *w = s;
    while (*r) {
        if (*r == '&') {
            if (r[1] == '#') {
                char *e; unsigned long v;
                if (r[2] == 'x' || r[2] == 'X') v = strtoul(r + 3, &e, 16);
                else                            v = strtoul(r + 2, &e, 10);
                if (*e == ';' && v > 0 && v < 0x110000) { w += utf8_put(w, v); r = e + 1; continue; }
            } else {
                int hit = 0;
                for (size_t k = 0; k < sizeof(ents) / sizeof(ents[0]); k++) {
                    size_t l = strlen(ents[k].name);
                    if (!strncmp(r, ents[k].name, l)) { *w++ = ents[k].ch; r += l; hit = 1; break; }
                }
                if (hit) continue;
            }
        }
        *w++ = *r++;
    }
    *w = 0;
}

/* ---- simple string hash set (visited URLs) ------------------------------ */
typedef struct { WCHAR **slot; size_t cap, count; } StrSet;

static size_t hash_w(const WCHAR *s)
{
    unsigned long long h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned long long)*s++; h *= 1099511628211ULL; }
    return (size_t)h;
}

/* Returns 1 if added, 0 if it was already present. */
static int set_add(StrSet *st, const WCHAR *s)
{
    if ((st->count + 1) * 2 > st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 1024;
        WCHAR **ns = (WCHAR **)calloc(ncap, sizeof(*ns));
        if (!ns) return 0;
        for (size_t i = 0; i < st->cap; i++) {
            if (!st->slot[i]) continue;
            size_t j = hash_w(st->slot[i]) & (ncap - 1);
            while (ns[j]) j = (j + 1) & (ncap - 1);
            ns[j] = st->slot[i];
        }
        free(st->slot); st->slot = ns; st->cap = ncap;
    }
    size_t j = hash_w(s) & (st->cap - 1);
    while (st->slot[j]) {
        if (!wcscmp(st->slot[j], s)) return 0;
        j = (j + 1) & (st->cap - 1);
    }
    st->slot[j] = wdup(s);
    st->count++;
    return 1;
}

static void set_free(StrSet *st)
{
    for (size_t i = 0; i < st->cap; i++) free(st->slot[i]);
    free(st->slot);
    memset(st, 0, sizeof(*st));
}

/* ---- file-type filter --------------------------------------------------- */
/* Tokens separated by ; , or space.  "mp4" -> *.mp4, ".mp4" -> *.mp4,
   anything with * or ? is used as a wildcard as-is.  Empty or "*" = all. */
static int match_filter(const WCHAR *name, const WCHAR *filter)
{
    const WCHAR *p = filter;
    int sawToken = 0;
    while (*p) {
        while (*p == L';' || *p == L',' || *p == L' ') p++;
        if (!*p) break;
        WCHAR tok[128]; int n = 0;
        while (*p && *p != L';' && *p != L',' && *p != L' ') { if (n < 120) tok[n++] = *p; p++; }
        tok[n] = 0;
        sawToken = 1;
        WCHAR pat[140];
        if (wcschr(tok, L'*') || wcschr(tok, L'?')) wcscpy(pat, tok);
        else if (tok[0] == L'.') _snwprintf(pat, 139, L"*%ls", tok);
        else                     _snwprintf(pat, 139, L"*.%ls", tok);
        pat[139] = 0;
        if (PathMatchSpecW(name, pat)) return 1;
    }
    return !sawToken;
}

/* ---- local paths ---------------------------------------------------------- */
static void sanitize_segment(WCHAR *s)
{
    static const WCHAR *reserved[] = {
        L"CON", L"PRN", L"AUX", L"NUL",
        L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
        L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"
    };
    for (WCHAR *c = s; *c; c++)
        if (*c < 32 || wcschr(L"<>:\"/\\|?*", *c)) *c = L'_';
    size_t n = wcslen(s);
    if (n && (s[n - 1] == L'.' || s[n - 1] == L' ')) s[n - 1] = L'_';
    size_t bl = wcscspn(s, L".");
    for (size_t k = 0; k < sizeof(reserved) / sizeof(reserved[0]); k++) {
        if (wcslen(reserved[k]) == bl && !_wcsnicmp(s, reserved[k], bl)) {
            memmove(s + 1, s, (n + 1) * sizeof(WCHAR));
            s[0] = L'_';
            break;
        }
    }
}

/* Absolute "\\?\" path for the destination folder (supports > MAX_PATH). */
static WCHAR *long_path(const WCHAR *dir)
{
    WCHAR *full = (WCHAR *)malloc(32768 * sizeof(WCHAR));
    if (!full) return NULL;
    DWORD n = GetFullPathNameW(dir, 32768, full, NULL);
    if (!n || n >= 32768) { free(full); return NULL; }
    while (n > 0 && full[n - 1] == L'\\') full[--n] = 0;
    WCHAR *out = (WCHAR *)malloc((n + 16) * sizeof(WCHAR));
    if (out) {
        if (!wcsncmp(full, L"\\\\?\\", 4))   wcscpy(out, full);
        else if (!wcsncmp(full, L"\\\\", 2)) { wcscpy(out, L"\\\\?\\UNC\\"); wcscat(out, full + 2); }
        else                                 { wcscpy(out, L"\\\\?\\");      wcscat(out, full); }
    }
    free(full);
    return out;
}

/* base + sanitized relative path. "." and ".." segments are dropped so a
   malicious listing can never write outside the destination folder. */
static WCHAR *make_local_path(const WCHAR *base, const WCHAR *rel)
{
    size_t cap = wcslen(base) + 2 * wcslen(rel) + 16;
    WCHAR *out = (WCHAR *)malloc(cap * sizeof(WCHAR));
    if (!out) return NULL;
    wcscpy(out, base);
    size_t o = wcslen(out);
    int segs = 0;
    const WCHAR *p = rel;
    while (*p) {
        while (*p == L'/' || *p == L'\\') p++;
        if (!*p) break;
        const WCHAR *s = p;
        while (*p && *p != L'/' && *p != L'\\') p++;
        size_t len = (size_t)(p - s);
        if ((len == 1 && s[0] == L'.') || (len == 2 && s[0] == L'.' && s[1] == L'.')) continue;
        if (len > 200) len = 200;
        WCHAR seg[210];
        memcpy(seg, s, len * sizeof(WCHAR));
        seg[len] = 0;
        sanitize_segment(seg);
        out[o++] = L'\\';
        wcscpy(out + o, seg);
        o += wcslen(seg);
        segs++;
    }
    out[o] = 0;
    if (!segs) { free(out); return NULL; }
    return out;
}

static void create_parent_dirs(WCHAR *path)
{
    WCHAR *last = wcsrchr(path, L'\\');
    if (!last) return;
    for (WCHAR *p = path + 4; p <= last; p++) {   /* skip "\\?\" */
        if (*p == L'\\') { *p = 0; CreateDirectoryW(path, NULL); *p = L'\\'; }
    }
}

/* ======================================================================== */
/*  Networking                                                              */
/* ======================================================================== */
static HINTERNET open_inet(void)
{
    HINTERNET h = InternetOpenW(USER_AGENT, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (h) {
        DWORD t = NET_TIMEOUT;
        InternetSetOptionW(h, INTERNET_OPTION_CONNECT_TIMEOUT, &t, sizeof(t));
        InternetSetOptionW(h, INTERNET_OPTION_RECEIVE_TIMEOUT, &t, sizeof(t));
        InternetSetOptionW(h, INTERNET_OPTION_SEND_TIMEOUT, &t, sizeof(t));
    }
    return h;
}

static DWORD http_status(HINTERNET h)
{
    DWORD status = 0, sz = sizeof(status);
    HttpQueryInfoW(h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &sz, NULL);
    return status;
}

/* Server's "Last-Modified" date as FILETIME ticks, or 0. */
static ULONGLONG last_modified(HINTERNET h)
{
    SYSTEMTIME st;
    DWORD sz = sizeof(st);
    FILETIME ft;
    if (!HttpQueryInfoW(h, HTTP_QUERY_LAST_MODIFIED | HTTP_QUERY_FLAG_SYSTEMTIME, &st, &sz, NULL)) return 0;
    if (st.wYear < 1980 || !SystemTimeToFileTime(&st, &ft)) return 0;
    return ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

/* Same moment, allowing for FAT's 2-second resolution and rounding. */
static BOOL times_match(ULONGLONG a, ULONGLONG b)
{
    ULONGLONG d = a > b ? a - b : b - a;
    return d <= 2ULL * 10000000ULL;
}

/* Download an HTML listing page into memory. finalUrl receives the URL after
   redirects. Returns NULL on error or if the response isn't HTML. */
static char *fetch_page(HINTERNET net, const WCHAR *url, WCHAR *finalUrl, DWORD finalCch,
                        int *isHtml, DWORD *status, DWORD *err)
{
    *isHtml = 0; *status = 0; *err = 0; finalUrl[0] = 0;
    const WCHAR *auth = auth_for(url);
    HINTERNET h = InternetOpenUrlW(net, url, auth, auth ? (DWORD)-1 : 0, OPEN_FLAGS, 0);
    if (!h) { *err = GetLastError(); return NULL; }
    *status = http_status(h);
    if (*status >= 400) { InternetCloseHandle(h); return NULL; }

    WCHAR ct[256]; DWORD sz = sizeof(ct);
    if (HttpQueryInfoW(h, HTTP_QUERY_CONTENT_TYPE, ct, &sz, NULL)) *isHtml = StrStrIW(ct, L"html") != NULL;
    else *isHtml = 1;

    sz = finalCch * sizeof(WCHAR);
    if (!InternetQueryOptionW(h, INTERNET_OPTION_URL, finalUrl, &sz) || !finalUrl[0]) {
        wcsncpy(finalUrl, url, finalCch - 1);
        finalUrl[finalCch - 1] = 0;
    }
    if (!*isHtml) { InternetCloseHandle(h); return NULL; }

    size_t cap = 65536, n = 0;
    char *buf = (char *)malloc(cap);
    while (buf && !g_cancel) {
        if (cap - n < 16385) {
            if (cap >= PAGE_LIMIT) break;
            char *nb = (char *)realloc(buf, cap * 2);
            if (!nb) break;
            buf = nb; cap *= 2;
        }
        DWORD got = 0;
        if (!InternetReadFile(h, buf + n, 16384, &got)) { *err = GetLastError(); free(buf); buf = NULL; break; }
        if (got == 0) break;
        n += got;
    }
    if (buf) buf[n] = 0;
    InternetCloseHandle(h);
    return buf;
}

/* ======================================================================== */
/*  Scanner                                                                 */
/* ======================================================================== */
static int ascii_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; }

/* Iterate over href values of <a ...> tags. Returns pointer + length. */
static const char *next_anchor_href(const char **pp, size_t *len)
{
    const char *p = *pp;
    while (p && (p = strchr(p, '<')) != NULL) {
        p++;
        if (!((p[0] == 'a' || p[0] == 'A') && ascii_space(p[1]))) continue;
        const char *end = strchr(p, '>');
        if (!end) break;
        for (const char *q = p + 1; q + 4 <= end; q++) {
            if (!ascii_space(q[-1]) || _strnicmp(q, "href", 4) != 0) continue;
            const char *v = q + 4;
            while (v < end && ascii_space(*v)) v++;
            if (v >= end || *v != '=') continue;
            v++;
            while (v < end && ascii_space(*v)) v++;
            char quote = 0;
            if (v < end && (*v == '"' || *v == '\'')) quote = *v++;
            const char *ve = v;
            if (quote) { while (*ve && *ve != quote) ve++; }
            else       { while (ve < end && !ascii_space(*ve)) ve++; }
            *len = (size_t)(ve - v);
            if (ve >= end) { const char *e2 = strchr(ve, '>'); *pp = e2 ? e2 + 1 : ve; }
            else *pp = end + 1;
            return v;
        }
        p = end + 1;
    }
    *pp = NULL;
    return NULL;
}

typedef struct { WCHAR *url; int depth; } QItem;

typedef struct {
    HWND   hw;
    StrSet seen;
    QItem *q;
    size_t qn, qcap, qh;
    WCHAR  root[URL_MAX];
    size_t rootLen;
    int    maxDepth;
    const WCHAR *filter, *exclude, *prefix;
    int    nexcluded;
    int    nfiles, ndirs;
} ScanCtx;

static void q_push(ScanCtx *c, WCHAR *url, int depth)
{
    if (!url) return;
    if (c->qn == c->qcap) {
        size_t nc = c->qcap ? c->qcap * 2 : 64;
        QItem *nq = (QItem *)realloc(c->q, nc * sizeof(QItem));
        if (!nq) { free(url); return; }
        c->q = nq; c->qcap = nc;
    }
    c->q[c->qn].url = url;
    c->q[c->qn].depth = depth;
    c->qn++;
}

/* Root = folder part of the (final) start URL, always ending in '/'. */
static void make_root(const WCHAR *finalUrl, WCHAR *root, size_t cch)
{
    wcsncpy(root, finalUrl, cch - 2);
    root[cch - 2] = 0;
    WCHAR *q = wcspbrk(root, L"?#");
    if (q) *q = 0;
    WCHAR *ss = wcsstr(root, L"://");
    WCHAR *path = ss ? wcschr(ss + 3, L'/') : NULL;
    if (!path) { wcscat(root, L"/"); return; }
    wcsrchr(root, L'/')[1] = 0;
}

/* Exclude list: "*sample*; *.nfo; extras/". Patterns ending in / are for
   folders; a pattern containing / is matched against the path. */
static BOOL match_exclude(const WCHAR *name, const WCHAR *rel, BOOL isDir, const WCHAR *pats)
{
    const WCHAR *p = pats;
    while (p && *p) {
        WCHAR tok[260];
        int n = 0;
        while (*p && *p != L';' && *p != L',') { if (n < 259) tok[n++] = *p; p++; }
        if (*p) p++;
        tok[n] = 0;
        while (n && tok[n - 1] == L' ') tok[--n] = 0;
        WCHAR *t = tok;
        while (*t == L' ') { t++; n--; }
        if (n <= 0) continue;
        for (WCHAR *q = t; *q; q++) if (*q == L'\\') *q = L'/';
        BOOL dirPat = t[n - 1] == L'/';
        if (dirPat) t[--n] = 0;
        if (!n || dirPat != isDir) continue;
        if (PathMatchSpecW(wcschr(t, L'/') ? rel : name, t)) return TRUE;
    }
    return FALSE;
}

static void handle_href(ScanCtx *c, const WCHAR *pageUrl, int depth, WCHAR *h)
{
    while (*h == L' ' || *h == L'\t' || *h == L'\r' || *h == L'\n') h++;
    size_t hl = wcslen(h);
    while (hl && (h[hl - 1] == L' ' || h[hl - 1] == L'\t' || h[hl - 1] == L'\r' || h[hl - 1] == L'\n')) h[--hl] = 0;
    if (!*h || *h == L'#' || *h == L'?' ||
        !_wcsnicmp(h, L"javascript:", 11) || !_wcsnicmp(h, L"mailto:", 7) || !_wcsnicmp(h, L"data:", 5))
        return;
    WCHAR *hash = wcschr(h, L'#');
    if (hash) *hash = 0;
    if (wcschr(h, L'?')) return;            /* sort links, dynamic pages */

    WCHAR comb[URL_MAX];
    DWORD cc = URL_MAX;
    if (!InternetCombineUrlW(pageUrl, h, comb, &cc, ICU_NO_ENCODE)) return;
    WCHAR *abs = url_encode_unsafe(comb);
    if (!abs) return;

    size_t al = wcslen(abs);
    /* Stay inside the starting folder; skip parents and duplicates. */
    if (al <= c->rootLen || _wcsnicmp(abs, c->root, c->rootLen) != 0 || !set_add(&c->seen, abs)) {
        free(abs);
        return;
    }

    if (abs[al - 1] == L'/') {
        if (depth + 1 > c->maxDepth) { free(abs); return; }
        if (c->exclude[0]) {
            WCHAR *drel = url_decode(abs + c->rootLen);
            if (drel) {
                size_t dl = wcslen(drel);
                if (dl && drel[dl - 1] == L'/') drel[--dl] = 0;
                const WCHAR *dn = wcsrchr(drel, L'/');
                BOOL ex = match_exclude(dn ? dn + 1 : drel, drel, TRUE, c->exclude);
                free(drel);
                if (ex) { c->nexcluded++; free(abs); return; }
            }
        }
        q_push(c, wdup(abs), depth + 1);
    } else {
        WCHAR *rel = url_decode(abs + c->rootLen);
        if (rel) {
            const WCHAR *name = wcsrchr(rel, L'/');
            name = name ? name + 1 : rel;
            BOOL excluded = *name && c->exclude[0] && match_exclude(name, rel, FALSE, c->exclude);
            if (excluded) c->nexcluded++;
            if (*name && !excluded && match_filter(name, c->filter)) {
                FileItem *fi = (FileItem *)malloc(sizeof(FileItem));
                if (fi && c->prefix[0]) {                 /* batch: "site/folder/" + path */
                    size_t pl = wcslen(c->prefix), rl = wcslen(rel);
                    WCHAR *r2 = (WCHAR *)malloc((pl + rl + 2) * sizeof(WCHAR));
                    if (r2) { wcscpy(r2, c->prefix); wcscat(r2, L"/"); wcscat(r2, rel); free(rel); rel = r2; }
                }
                if (fi) {
                    fi->url = wdup(abs);
                    fi->rel = rel;
                    fi->size = SIZE_NOT_ASKED;
                    fi->state = FS_NONE;
                    fi->mtime = 0;
                    post_retry(c->hw, WM_APP_FOUND, 0, (LPARAM)fi);
                    c->nfiles++;
                    rel = NULL;
                }
            }
            free(rel);
        }
    }
    free(abs);
}

static unsigned __stdcall scan_thread(void *arg)
{
    ScanJob *job = (ScanJob *)arg;
    HWND hw = job->hwnd;
    ScanCtx *c = (ScanCtx *)calloc(1, sizeof(ScanCtx));
    HINTERNET net = open_inet();
    WCHAR *finalUrl = (WCHAR *)malloc(URL_MAX * sizeof(WCHAR));

    if (!c || !net || !finalUrl) {
        log_msg(hw, L"Could not initialise networking (error %lu).", GetLastError());
        goto done;
    }
    c->hw = hw;
    c->maxDepth = job->maxDepth;
    c->filter = job->filter;
    c->exclude = job->exclude;
    c->prefix = job->prefix;
    q_push(c, wdup(job->url), 0);

    while (c->qh < c->qn && !g_cancel) {
        QItem cur = c->q[c->qh++];
        int isHtml; DWORD status, err;
        char *html = fetch_page(net, cur.url, finalUrl, URL_MAX, &isHtml, &status, &err);

        if (!html) {
            if (g_cancel) { free(cur.url); break; }
            const WCHAR *what = c->root[0] ? L"Skipped" : L"Could not open";
            if (status == 401)      log_msg(hw, L"%ls %ls (HTTP 401 - %ls)", what, cur.url,
                                            auth_for(cur.url) ? L"login failed: check the user name and password"
                                                              : L"this site needs a login: click Login..., then Scan again");
            else if (status >= 400) log_msg(hw, L"%ls %ls (HTTP %lu)", what, cur.url, status);
            else if (!isHtml && !err) log_msg(hw, L"%ls %ls (not an HTML directory listing)", what, cur.url);
            else                     log_msg(hw, L"%ls %ls (network error %lu)", what, cur.url, err);
            free(cur.url);
            continue;
        }
        if (!c->root[0]) {
            make_root(finalUrl, c->root, URL_MAX);
            c->rootLen = wcslen(c->root);
            set_add(&c->seen, c->root);
            log_msg(hw, L"Root folder: %ls", c->root);
        }
        c->ndirs++;
        int before = c->nfiles;

        const char *p = html;
        const char *v;
        size_t vl;
        while (!g_cancel && (v = next_anchor_href(&p, &vl)) != NULL) {
            if (vl == 0 || vl > 3000) continue;
            char *raw = (char *)malloc(vl + 1);
            if (!raw) continue;
            memcpy(raw, v, vl);
            raw[vl] = 0;
            html_unescape(raw);
            WCHAR *h = utf8_to_w(raw, -1);
            free(raw);
            if (h) { handle_href(c, finalUrl, cur.depth, h); free(h); }
        }
        free(html);
        log_msg(hw, L"Listed %ls  (+%d files)", finalUrl, c->nfiles - before);
        free(cur.url);
    }

    if (g_cancel) log_msg(hw, L"Scan stopped. %d files in %d folders so far.", c->nfiles, c->ndirs);
    else if (c->nexcluded) log_msg(hw, L"Scan finished: %d files in %d folders (%d excluded).", c->nfiles, c->ndirs, c->nexcluded);
    else          log_msg(hw, L"Scan finished: %d files in %d folders.", c->nfiles, c->ndirs);

done:
    if (c) {
        for (size_t i = c->qh; i < c->qn; i++) free(c->q[i].url);
        free(c->q);
        set_free(&c->seen);
        free(c);
    }
    free(finalUrl);
    if (net) InternetCloseHandle(net);
    free(job);
    post_retry(hw, WM_APP_DONE, 0, 0);
    return 0;
}

/* ======================================================================== */
/*  Downloader                                                              */
/* ======================================================================== */
#define SIZE_KEEP (-3)                  /* post_info: leave the size as it is */
typedef struct { LONGLONG size; ULONGLONG mtime; } FileInfoMsg;

static void post_info(HWND hw, int row, LONGLONG bytes, ULONGLONG mtime)
{
    FileInfoMsg *p = (FileInfoMsg *)malloc(sizeof(FileInfoMsg));
    if (!p) return;
    p->size = bytes;
    p->mtime = mtime;
    post_retry(hw, WM_APP_SIZE, (WPARAM)row, (LPARAM)p);
}

/* Overall progress = finished files + partial progress of files in flight. */
static void post_overall(DlJob *job)
{
    LONGLONG sum = (LONGLONG)job->completed * 1000;
    for (int s = 0; s < job->parallel; s++) sum += job->slotPm[s];
    LONGLONG pm = job->n ? sum / job->n : 0;
    if (pm > 1000) pm = 1000;
    post_retry(job->hwnd, WM_APP_PROGRESS, (WPARAM)pm, 0);
}

static int download_one(DlJob *job, int slot, const DlItem *it, const WCHAR *path)
{
    HINTERNET net = job->net;
    HWND hw = job->hwnd;
    int skipExisting = job->skipExisting;
    int row = it->row;
    const WCHAR *url = it->url;
    size_t pl = wcslen(path);
    WCHAR *part = (WCHAR *)malloc((pl + 8) * sizeof(WCHAR));
    if (!part) return DL_FAILED;
    wcscpy(part, path);
    wcscat(part, L".part");

    WIN32_FILE_ATTRIBUTE_DATA fad;
    LONGLONG existing = -1, have = 0;
    ULONGLONG localTime = 0;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fad) && !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        existing = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        localTime = ((ULONGLONG)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
    }
    if (GetFileAttributesExW(part, GetFileExInfoStandard, &fad))
        have = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;

    /* Mirror mode: size and date already known from the size check and they match? No need to connect. */
    if (job->mirror && existing >= 0 && have == 0 && it->size >= 0 && it->mtime &&
        existing == it->size && times_match(localTime, it->mtime)) {
        set_status(hw, row, L"Up to date - skipped");
        free(part);
        return DL_SKIPPED;
    }

    int result = DL_FAILED;
    HINTERNET h = NULL;
    HANDLE f = INVALID_HANDLE_VALUE;
    DWORD status = 0, err = 0;

    for (int attempt = 0; attempt < 2; attempt++) {
        WCHAR hdr[1200] = L"";
        const WCHAR *auth = auth_for(url);
        if (auth) wcscpy(hdr, auth);
        if (have > 0) {
            WCHAR num[32];
            _i64tow(have, num, 10);
            wcscat(hdr, L"Range: bytes=");
            wcscat(hdr, num);
            wcscat(hdr, L"-\r\n");
        }
        h = InternetOpenUrlW(net, url, hdr[0] ? hdr : NULL, hdr[0] ? (DWORD)-1 : 0, OPEN_FLAGS, 0);
        if (!h) { err = GetLastError(); break; }
        status = http_status(h);
        if (status == 416 && have > 0) {      /* stale .part: start over */
            InternetCloseHandle(h); h = NULL;
            DeleteFileW(part);
            have = 0;
            continue;
        }
        break;
    }
    if (!h)            { set_status(hw, row, L"Failed (connection error %lu)", err); result = DL_RETRY; goto out; }
    if (status == 401) { set_status(hw, row, L"Failed (HTTP 401 - login required)"); goto out; }
    if (status >= 400) {
        set_status(hw, row, L"Failed (HTTP %lu)", status);
        if (status >= 500 || status == 408 || status == 429) result = DL_RETRY;   /* server trouble: try again */
        goto out;
    }
    if (status != 206) have = 0;               /* server ignored Range */

    LONGLONG clen = -1;
    WCHAR cl[32];
    DWORD sz = sizeof(cl);
    if (HttpQueryInfoW(h, HTTP_QUERY_CONTENT_LENGTH, cl, &sz, NULL)) clen = _wtoi64(cl);
    LONGLONG total = clen >= 0 ? have + clen : -1;
    ULONGLONG mtime = last_modified(h);
    if (total >= 0 || mtime) post_info(hw, row, total >= 0 ? total : SIZE_KEEP, mtime);

    BOOL updating = FALSE;
    if (job->mirror && existing >= 0 && have == 0) {
        if ((total < 0 || total == existing) && (!mtime || times_match(localTime, mtime))) {
            set_status(hw, row, L"Up to date - skipped");
            result = DL_SKIPPED;
            goto out;
        }
        updating = TRUE;                      /* changed on the server: replace it */
    } else if (skipExisting && existing >= 0 && have == 0 && (total < 0 || total == existing)) {
        set_status(hw, row, L"Already exists - skipped");
        result = DL_SKIPPED;
        goto out;
    }

    create_parent_dirs((WCHAR *)part);
    f = CreateFileW(part, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    have > 0 ? OPEN_EXISTING : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        set_status(hw, row, L"Failed (cannot create file, error %lu)", GetLastError());
        goto out;
    }
    if (have > 0) { LARGE_INTEGER z; z.QuadPart = 0; SetFilePointerEx(f, z, NULL, FILE_END); }

    set_status(hw, row, have > 0 ? L"Resuming..." : updating ? L"Updating (changed on server)..." : L"Downloading...");
    char *buf = (char *)malloc(DL_BUFSZ);
    LONGLONG got = 0;
    ULONGLONG start = GetTickCount64(), lastTick = 0;
    DWORD readErr = 0;
    int writeErr = !buf;

    while (buf && !g_cancel) {
        DWORD r = 0, w = 0;
        if (!InternetReadFile(h, buf, read_chunk(), &r)) { readErr = GetLastError(); if (!readErr) readErr = 1; break; }
        if (r == 0) break;
        if (!WriteFile(f, buf, r, &w, NULL) || w != r) { writeErr = 1; break; }
        got += r;
        throttle(r);
        ULONGLONG now = GetTickCount64();
        if (now - lastTick >= 300) {
            lastTick = now;
            LONGLONG done = have + got;
            double secs = (double)(now - start) / 1000.0;
            WCHAR spd[32], dn[32], tt[32];
            StrFormatByteSizeW(secs > 0.2 ? (LONGLONG)((double)got / secs) : 0, spd, 32);
            StrFormatByteSizeW(done, dn, 32);
            int pm = 0;
            if (total > 0) {
                StrFormatByteSizeW(total, tt, 32);
                pm = (int)(done * 1000 / total);
                set_status(hw, row, L"%d%%  %ls of %ls  (%ls/s)", pm / 10, dn, tt, spd);
            } else {
                set_status(hw, row, L"%ls  (%ls/s)", dn, spd);
            }
            InterlockedExchange(&job->slotPm[slot], pm);
            post_overall(job);
        }
    }
    free(buf);
    /* complete? give it the server's date before closing (the rename keeps it) */
    if (!g_cancel && !writeErr && !readErr && (total < 0 || have + got == total) && job->keepDates && mtime) {
        FILETIME ft;
        ft.dwLowDateTime = (DWORD)mtime;
        ft.dwHighDateTime = (DWORD)(mtime >> 32);
        SetFileTime(f, NULL, NULL, &ft);
    }
    CloseHandle(f);

    LONGLONG done = have + got;
    if (g_cancel)                         { set_status(hw, row, L"Stopped (partial file kept)"); result = DL_STOPPED; }
    else if (writeErr)                    set_status(hw, row, L"Failed (disk write error)");
    else if (readErr)                     { set_status(hw, row, L"Failed (network error %lu) - will resume", readErr); result = DL_RETRY; }
    else if (total >= 0 && done != total) { set_status(hw, row, L"Incomplete - will resume next time"); result = DL_RETRY; }
    else if (MoveFileExW(part, path, MOVEFILE_REPLACE_EXISTING)) {
        if (total < 0) post_info(hw, row, done, 0);
        set_status(hw, row, L"Done");
        result = DL_OK;
    } else {
        set_status(hw, row, L"Failed (rename error %lu)", GetLastError());
    }

out:
    if (h) InternetCloseHandle(h);
    free(part);
    return result;
}

/* Worker: keeps taking the next file from the shared queue until none are left. */
static unsigned __stdcall download_worker(void *arg)
{
    DlWorker *w = (DlWorker *)arg;
    DlJob *job = w->job;
    while (!g_cancel) {
        LONG i = InterlockedIncrement(&job->next) - 1;
        if (i >= job->n) break;
        DlItem *it = &job->items[i];
        WCHAR *path = make_local_path(job->base, it->rel);
        int r;
        if (!path) {
            set_status(job->hwnd, it->row, L"Failed (bad file name)");
            r = DL_FAILED;
        } else {
            for (int attempt = 0; ; attempt++) {
                r = download_one(job, w->slot, it, path);   /* resumes from .part */
                if (r != DL_RETRY) break;
                if (attempt >= g_retries || g_cancel) { r = g_cancel ? DL_STOPPED : DL_FAILED; break; }
                static const int waits[] = { 3, 10, 30, 60 };
                int wait = waits[attempt < 3 ? attempt : 3];
                InterlockedExchange(&job->slotPm[w->slot], 0);
                for (int sec = wait; sec > 0 && !g_cancel; sec--) {
                    set_status(job->hwnd, it->row, L"Retrying in %ds (attempt %d of %ld)...", sec, attempt + 2, g_retries + 1);
                    Sleep(1000);
                }
                if (g_cancel) { set_status(job->hwnd, it->row, L"Stopped (partial file kept)"); r = DL_STOPPED; break; }
            }
            free(path);
        }
        if (r == DL_OK)           InterlockedIncrement(&job->ok);
        else if (r == DL_SKIPPED) InterlockedIncrement(&job->skipped);
        else if (r == DL_FAILED) { InterlockedIncrement(&job->failed); log_msg(job->hwnd, L"Failed: %ls", it->url); }
        InterlockedExchange(&job->slotPm[w->slot], 0);
        if (r != DL_STOPPED) InterlockedIncrement(&job->completed);
        post_overall(job);
    }
    return 0;
}

/* Coordinator: sets up the shared session, runs N workers, reports the result. */
static unsigned __stdcall download_thread(void *arg)
{
    DlJob *job = (DlJob *)arg;
    HWND hw = job->hwnd;
    HANDLE th[MAX_PARALLEL];
    DlWorker wk[MAX_PARALLEL];
    int nth = 0;

    /* WinINet limits connections per server (often 2-6); raise it for this process. */
    DWORD conns = MAX_PARALLEL;
    InternetSetOptionW(NULL, INTERNET_OPTION_MAX_CONNS_PER_SERVER, &conns, sizeof(conns));
    InternetSetOptionW(NULL, INTERNET_OPTION_MAX_CONNS_PER_1_0_SERVER, &conns, sizeof(conns));

    job->net = open_inet();
    job->base = long_path(job->dest);
    if (!job->net || !job->base) {
        log_msg(hw, L"Could not initialise download (error %lu).", GetLastError());
        job->failed = job->n;
        goto done;
    }
    if (job->parallel < 1) job->parallel = 1;
    if (job->parallel > MAX_PARALLEL) job->parallel = MAX_PARALLEL;
    if (job->parallel > job->n) job->parallel = job->n;
    log_msg(hw, L"Downloading %d file(s) to %ls  (%d at a time)", job->n, job->dest, job->parallel);
    if (g_rateLimit > 0) {
        WCHAR lim[32];
        StrFormatByteSizeW(g_rateLimit, lim, 32);
        log_msg(hw, L"Speed limit: %ls/s in total (can be changed while downloading)", lim);
    }

    for (int s = 0; s < job->parallel; s++) {
        wk[s].job = job;
        wk[s].slot = s;
        th[nth] = (HANDLE)_beginthreadex(NULL, 0, download_worker, &wk[s], 0, NULL);
        if (th[nth]) nth++;
    }
    if (!nth) {
        log_msg(hw, L"Could not start download threads.");
        goto done;
    }
    WaitForMultipleObjects((DWORD)nth, th, TRUE, INFINITE);
    for (int t = 0; t < nth; t++) CloseHandle(th[t]);

    InterlockedExchange(&g_lastOk, job->ok);
    InterlockedExchange(&g_lastSkipped, job->skipped);
    InterlockedExchange(&g_lastFailed, job->failed);
    log_msg(hw, L"%ls %ld downloaded, %ld skipped, %ld failed%ls.",
            g_cancel ? L"Stopped." : L"Finished.", job->ok, job->skipped, job->failed,
            g_cancel ? L" (run again to resume)" : L"");

done:;
    WPARAM failedCount = (WPARAM)job->failed;
    free(job->base);
    if (job->net) InternetCloseHandle(job->net);
    free(job->items);
    free(job);
    post_retry(hw, WM_APP_DONE, failedCount, 0);   /* wParam = number of failed files */
    return 0;
}

/* ======================================================================== */
/*  File sizes (HEAD requests after a scan)                                 */
/* ======================================================================== */
typedef struct {
    HWND   hwnd;
    int    n, parallel;
    int   *rows;
    const WCHAR **urls;         /* point into g_files; stable while busy */
    HINTERNET net;
    volatile LONG next, done, known;
} SizeJob;

static LONGLONG content_length(HINTERNET h)
{
    WCHAR cl[32];
    DWORD sz = sizeof(cl);
    if (HttpQueryInfoW(h, HTTP_QUERY_CONTENT_LENGTH, cl, &sz, NULL)) return _wtoi64(cl);
    return SIZE_UNKNOWN;
}

/* Asks the server for a file's size without downloading it. Uses HEAD,
   falling back to a GET that is closed straight away. */
/* Asks the server for a file's size and date without downloading it. Uses HEAD,
   falling back to a GET that is closed straight away. */
static LONGLONG remote_info(HINTERNET net, const WCHAR *url, ULONGLONG *mtime)
{
    LONGLONG size = SIZE_UNKNOWN;
    *mtime = 0;
    URL_COMPONENTSW uc;
    WCHAR host[256], path[URL_MAX];
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = URL_MAX;
    if (InternetCrackUrlW(url, 0, 0, &uc)) {
        HINTERNET c = InternetConnectW(net, host, uc.nPort, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
        if (c) {
            DWORD fl = OPEN_FLAGS | (uc.nScheme == INTERNET_SCHEME_HTTPS ? INTERNET_FLAG_SECURE : 0);
            HINTERNET r = HttpOpenRequestW(c, L"HEAD", path, NULL, NULL, NULL, fl, 0);
            if (r) {
                const WCHAR *auth = auth_for(url);
                if (HttpSendRequestW(r, auth, auth ? (DWORD)-1 : 0, NULL, 0) && http_status(r) < 400) {
                    size = content_length(r);
                    *mtime = last_modified(r);
                }
                InternetCloseHandle(r);
            }
            InternetCloseHandle(c);
        }
    }
    if (size < 0 && !g_cancel) {
        const WCHAR *auth = auth_for(url);
        HINTERNET h = InternetOpenUrlW(net, url, auth, auth ? (DWORD)-1 : 0, OPEN_FLAGS, 0);
        if (h) {
            if (http_status(h) < 400) {
                size = content_length(h);
                if (!*mtime) *mtime = last_modified(h);
            }
            InternetCloseHandle(h);
        }
    }
    return size;
}

static unsigned __stdcall size_worker(void *arg)
{
    SizeJob *job = (SizeJob *)arg;
    while (!g_cancel) {
        LONG i = InterlockedIncrement(&job->next) - 1;
        if (i >= job->n) break;
        ULONGLONG mt;
        LONGLONG sz = remote_info(job->net, job->urls[i], &mt);
        if (g_cancel) break;
        if (sz >= 0) InterlockedIncrement(&job->known);
        post_info(job->hwnd, job->rows[i], sz, mt);
        LONG d = InterlockedIncrement(&job->done);
        if ((d & 7) == 0 || d == job->n)
            post_retry(job->hwnd, WM_APP_PROGRESS, (WPARAM)((LONGLONG)d * 1000 / job->n), 0);
    }
    return 0;
}

static unsigned __stdcall size_thread(void *arg)
{
    SizeJob *job = (SizeJob *)arg;
    HWND hw = job->hwnd;
    HANDLE th[MAX_PARALLEL];
    int nth = 0;

    DWORD conns = MAX_PARALLEL;
    InternetSetOptionW(NULL, INTERNET_OPTION_MAX_CONNS_PER_SERVER, &conns, sizeof(conns));
    InternetSetOptionW(NULL, INTERNET_OPTION_MAX_CONNS_PER_1_0_SERVER, &conns, sizeof(conns));
    job->net = open_inet();
    if (job->net) {
        if (job->parallel > job->n) job->parallel = job->n;
        for (int s = 0; s < job->parallel; s++) {
            th[nth] = (HANDLE)_beginthreadex(NULL, 0, size_worker, job, 0, NULL);
            if (th[nth]) nth++;
        }
        if (nth) WaitForMultipleObjects((DWORD)nth, th, TRUE, INFINITE);
        for (int t = 0; t < nth; t++) CloseHandle(th[t]);
        InternetCloseHandle(job->net);
    }
    if (g_cancel) log_msg(hw, L"Stopped getting sizes (%ld of %d done).", job->done, job->n);
    else          log_msg(hw, L"Got sizes for %ld of %d files.", job->known, job->n);
    free(job->rows);
    free((void *)job->urls);
    free(job);
    post_retry(hw, WM_APP_DONE, 0, 0);
    return 0;
}

/* ======================================================================== */
/*  UI                                                                      */
/* ======================================================================== */
static HWND mk(const WCHAR *cls, const WCHAR *text, DWORD style, DWORD ex, int id)
{
    HWND h = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10,
                             g_hwnd, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    return h;
}

static void append_log(const WCHAR *s)
{
    int len = GetWindowTextLengthW(g_hLog);
    if (len > 300000) {
        SendMessageW(g_hLog, EM_SETSEL, 0, 150000);
        SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)L"");
        len = GetWindowTextLengthW(g_hLog);
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    WCHAR ts[32];
    _snwprintf(ts, 31, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    ts[31] = 0;
    SendMessageW(g_hLog, EM_SETSEL, len, len);
    SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)(len ? L"\r\n" : L""));
    SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)ts);
    SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)s);
    SendMessageW(g_hLog, EM_SCROLLCARET, 0, 0);
    cli_emit(ts, s, FALSE);
}

/* "27/11/2026 14:05" in the user's own date format; empty if unknown. */
static void format_mtime(ULONGLONG t, WCHAR *out, int cch)
{
    out[0] = 0;
    if (!t || cch < 2) return;
    FILETIME ft;
    SYSTEMTIME utc, loc;
    ft.dwLowDateTime = (DWORD)t;
    ft.dwHighDateTime = (DWORD)(t >> 32);
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(NULL, &utc, &loc)) return;
    int n = GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &loc, NULL, out, cch);
    if (n > 0 && n < cch - 1) {
        out[n - 1] = L' ';
        GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &loc, NULL, out + n, cch - n);
    }
}

/* ---- virtual list: view building, sorting, row redraws -------------------- */
static int row_file(int row) { return (row >= 0 && row < g_nview) ? g_view[row] : -1; }

static void redraw_file(int idx)
{
    if (g_hList && idx >= 0 && idx < g_nfiles && g_rowOf[idx] >= 0)
        ListView_RedrawItems(g_hList, g_rowOf[idx], g_rowOf[idx]);
}

static BOOL view_match(int idx)
{
    return !g_search[0] || StrStrIW(g_files[idx].rel, g_search) != NULL;
}

static int sort_cmp(const void *a, const void *b)
{
    const FileItem *x = &g_files[*(const int *)a], *y = &g_files[*(const int *)b];
    int r = 0;
    switch (g_sortCol) {
    case 1:   /* size: unknown sizes last */
        r = (x->size < 0) - (y->size < 0);
        if (!r) r = x->size < y->size ? -1 : x->size > y->size;
        break;
    case 2:   /* modified: unknown dates last */
        r = (x->mtime == 0) - (y->mtime == 0);
        if (!r) r = x->mtime < y->mtime ? -1 : x->mtime > y->mtime;
        break;
    case 3:
        r = _wcsicmp(x->status, y->status);
        break;
    }
    if (!r) r = StrCmpLogicalW(x->rel, y->rel);           /* natural order: file2 < file10 */
    if (!r) r = (*(const int *)a > *(const int *)b) - (*(const int *)a < *(const int *)b);
    return (g_sortDesc && g_sortCol >= 0 && r) ? -r : r;
}

static void update_sort_arrows(void)
{
    HWND hdr = ListView_GetHeader(g_hList);
    for (int c = 0; c < 4; c++) {
        HDITEMW hi;
        memset(&hi, 0, sizeof(hi));
        hi.mask = HDI_FORMAT;
        Header_GetItem(hdr, c, &hi);
        hi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (c == g_sortCol) hi.fmt |= g_sortDesc ? HDF_SORTDOWN : HDF_SORTUP;
        Header_SetItem(hdr, c, &hi);
    }
}

/* Rebuilds the shown rows from the search text and sort order. */
static void rebuild_view(void)
{
    int keep = row_file(ListView_GetNextItem(g_hList, -1, LVNI_FOCUSED));
    g_nview = 0;
    for (int i = 0; i < g_nfiles; i++) {
        g_rowOf[i] = -1;
        if (view_match(i)) g_view[g_nview++] = i;
    }
    if (g_sortCol >= 0 && g_nview > 1) qsort(g_view, (size_t)g_nview, sizeof(int), sort_cmp);
    for (int r = 0; r < g_nview; r++) g_rowOf[g_view[r]] = r;
    ListView_SetItemState(g_hList, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_SetItemCountEx(g_hList, g_nview, 0);
    if (keep >= 0 && g_rowOf[keep] >= 0) {
        ListView_SetItemState(g_hList, g_rowOf[keep], LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
        ListView_EnsureVisible(g_hList, g_rowOf[keep], FALSE);
    }
    InvalidateRect(g_hList, NULL, FALSE);
    update_sort_arrows();
}

#define VIEW_TIMER 4
static void schedule_title(void);
static void schedule_view(void) { SetTimer(g_hwnd, VIEW_TIMER, 150, NULL); }

/* Call after changing check marks: repaint the list and the title. */
static void list_changed(void)
{
    if (g_hList) InvalidateRect(g_hList, NULL, FALSE);
    schedule_title();
}

/* Title bar: "39 of 41 checked · 23.4 MB" plus what's going on. */
static void update_title(void)
{
    int checked = 0, unknown = 0, asked = 0;
    LONGLONG bytes = 0;
    for (int i = 0; i < g_nfiles; i++) {
        if (g_files[i].size != SIZE_NOT_ASKED) asked++;
        if (!g_files[i].checked) continue;
        checked++;
        if (g_files[i].size >= 0) bytes += g_files[i].size;
        else unknown++;
    }
    WCHAR sizeText[32], summary[160], title[256];
    StrFormatByteSizeW(bytes, sizeText, 32);
    if (!g_nfiles)                  summary[0] = 0;
    else if (unknown == checked)    _snwprintf(summary, 159, L"%d of %d checked", checked, g_nfiles);
    else if (unknown)               _snwprintf(summary, 159, L"%d of %d checked \x00B7 %ls + %d of unknown size",
                                               checked, g_nfiles, sizeText, unknown);
    else                            _snwprintf(summary, 159, L"%d of %d checked \x00B7 %ls", checked, g_nfiles, sizeText);
    summary[159] = 0;
    if (g_nfiles && g_nview != g_nfiles) {
        size_t l = wcslen(summary);
        _snwprintf(summary + l, 159 - l, L" \x00B7 %d shown", g_nview);
        summary[159] = 0;
    }

    if (g_busy == 1)      _snwprintf(title, 255, L"Scanning... %d files - %ls", g_nfiles, APP_TITLE);
    else if (g_busy == 2) {
        ULONGLONG now = GetTickCount64();
        if (now - g_rateT >= 1000) {
            LONGLONG b = g_dlBytes;
            g_rateShown = (double)(b - g_rateB) * 1000.0 / (double)(now - g_rateT);
            g_rateT = now;
            g_rateB = b;
        }
        WCHAR spd[32];
        StrFormatByteSizeW((LONGLONG)g_rateShown, spd, 32);
        _snwprintf(title, 255, L"Downloading %d%% \x00B7 %ls/s%ls \x00B7 %ls - %ls", g_progress / 10, spd,
                   g_rateLimit > 0 ? L" (limited)" : L"", summary, APP_TITLE);
    }
    else if (g_busy == 3) _snwprintf(title, 255, L"Getting sizes %d/%d \x00B7 %ls - %ls", asked, g_nfiles, summary, APP_TITLE);
    else if (g_nfiles)    _snwprintf(title, 255, L"%ls - %ls", summary, APP_TITLE);
    else                  _snwprintf(title, 255, L"%ls", APP_TITLE);
    title[255] = 0;
    SetWindowTextW(g_hwnd, title);
}

/* Many check changes can arrive at once (Select all...), so recompute once shortly after. */
#define TITLE_TIMER 1
#define RATE_TIMER  2   /* refreshes the speed in the title once a second */
static void schedule_title(void) { SetTimer(g_hwnd, TITLE_TIMER, 80, NULL); }

static void update_ui(void)
{
    BOOL idle = g_busy == 0;
    BOOL listOps = (g_busy == 0 || g_busy == 3) && g_nfiles > 0;   /* checks can change while sizing */
    BOOL rec = SendMessageW(g_hRecursive, BM_GETCHECK, 0, 0) == BST_CHECKED;
    EnableWindow(g_hScan, idle);
    EnableWindow(g_hStop, !idle);
    EnableWindow(g_hUrl, idle);
    EnableWindow(g_hLogin, idle);
    EnableWindow(g_hDest, idle);
    EnableWindow(g_hBrowse, idle);
    EnableWindow(g_hRecursive, idle);
    EnableWindow(g_hDepth, idle && rec);
    EnableWindow(g_hFilter, idle);
    EnableWindow(g_hSkip, idle);
    EnableWindow(g_hParallel, idle);
    EnableWindow(g_hParSpin, idle);
    BOOL mirror = SendMessageW(g_hMirror, BM_GETCHECK, 0, 0) == BST_CHECKED;
    EnableWindow(g_hMirror, idle);
    EnableWindow(g_hKeepDates, idle && !mirror);     /* mirror mode always keeps dates */
    if (mirror) SendMessageW(g_hKeepDates, BM_SETCHECK, BST_CHECKED, 0);
    EnableWindow(g_hSelAll, listOps);
    EnableWindow(g_hSelNone, listOps);
    EnableWindow(g_hSelType, listOps);
    EnableWindow(g_hJunk, listOps);
    EnableWindow(g_hClear, idle && g_nfiles > 0);
    EnableWindow(g_hDownload, listOps);
    EnableWindow(g_hRetry, idle);

    update_title();
}

static void layout(int W, int H)
{
    int m = S(10), rh = S(24), gap = S(6), lw = S(74), bw = S(96), x, y;
    HDWP d = BeginDeferWindowPos(48);
#define MV(h, X, Y, Wd, Ht) if (d) d = DeferWindowPos(d, h, NULL, X, Y, (Wd) < 0 ? 0 : (Wd), Ht, SWP_NOZORDER | SWP_NOACTIVATE)
    y = m;
    MV(g_hLblUrl, m, y + S(4), lw, S(18));
    MV(g_hUrl, m + lw, y, W - 2 * m - lw - 3 * (bw + gap), S(320));   /* height includes the dropdown list */
    MV(g_hLogin, W - m - 3 * bw - 2 * gap, y, bw, rh);
    MV(g_hScan, W - m - 2 * bw - gap, y, bw, rh);
    MV(g_hStop, W - m - bw, y, bw, rh);
    y += rh + gap;
    MV(g_hLblDest, m, y + S(4), lw, S(18));
    MV(g_hDest, m + lw, y, W - 2 * m - lw - 2 * (bw + gap), rh);
    MV(g_hBrowse, W - m - 2 * bw - gap, y, bw, rh);
    MV(g_hOpenDir, W - m - bw, y, bw, rh);
    y += rh + gap;
    MV(g_hAbout, m, y, lw - S(10), rh);
    x = m + lw;
    MV(g_hRecursive, x, y, S(88), rh);      x += S(94);
    MV(g_hLblDepth, x, y + S(4), S(66), S(18)); x += S(68);
    MV(g_hDepth, x, y, S(40), rh);          x += S(54);
    MV(g_hLblFilter, x, y + S(4), S(64), S(18)); x += S(66);
    int fw = W - m - x - S(116) - gap - S(136) - S(216);
    if (fw < S(80)) fw = S(80);
    MV(g_hFilter, x, y, fw, rh);            x += fw + S(14);
    MV(g_hLblPar, x, y + S(4), S(52), S(18)); x += S(54);
    MV(g_hParallel, x, y, S(56), rh);       x += S(56) + S(14);
    MV(g_hLblRate, x, y + S(4), S(70), S(18)); x += S(72);
    MV(g_hRate, x, y, S(60), rh);           x += S(60) + S(4);
    MV(g_hRateUnit, x, y, S(66), S(160));   x += S(66) + S(14);
    MV(g_hSkip, x, y, S(110), rh);
    y += rh + gap;

    /* row 4: Exclude [.....] Size: [min] to [max]  [x] Keep server dates  [x] Mirror   Search: [....] */
    MV(g_hLblExcl, m, y + S(4), lw, S(18));
    x = m + lw;
    int fixed = S(36) + S(60) + S(24) + S(60) + S(14) + S(136) + S(176) + S(62) + S(200) + S(14);
    int ew = W - m - x - fixed;
    if (ew < S(100)) ew = S(100);
    MV(g_hExclude, x, y, ew, rh);           x += ew + S(14);
    MV(g_hLblSize, x, y + S(4), S(34), S(18)); x += S(36);
    MV(g_hMinSize, x, y, S(60), rh);        x += S(60);
    MV(g_hLblTo, x, y + S(4), S(24), S(18)); x += S(24);
    MV(g_hMaxSize, x, y, S(60), rh);        x += S(60) + S(14);
    MV(g_hKeepDates, x, y, S(134), rh);     x += S(136);
    MV(g_hMirror, x, y, S(170), rh);        x += S(176);
    MV(g_hLblSearch, x, y + S(4), S(56), S(18)); x += S(62);
    MV(g_hSearch, x, y, W - m - x, rh);
    y += rh + S(10);

    int logH = S(120);
    int by = H - m - logH - gap - rh;
    MV(g_hList, m, y, W - 2 * m, by - gap - y);
    x = m;
    MV(g_hSelAll, x, by, bw, rh);    x += bw + gap;
    MV(g_hSelNone, x, by, bw, rh);   x += bw + gap;
    MV(g_hSelType, x, by, bw, rh);   x += bw + gap;
    MV(g_hJunk, x, by, bw, rh);      x += bw + gap;
    MV(g_hClear, x, by, bw, rh);     x += bw + gap;
    MV(g_hDownload, x, by, S(150), rh); x += S(150) + 2 * gap;
    if (g_showRetry) { MV(g_hRetry, x, by, S(100), rh); x += S(100) + 2 * gap; }
    MV(g_hProgress, x, by + S(3), W - m - x - S(80) - 2 * gap, rh - S(6));
    MV(g_hLogMenu, W - m - S(80), by, S(80), rh);
    MV(g_hLog, m, H - m - logH, W - 2 * m, logH);
#undef MV
    if (d) EndDeferWindowPos(d);
    SendMessageW(g_hParSpin, UDM_SETBUDDY, (WPARAM)g_hParallel, 0);   /* re-attach arrows */

    int lvw = W - 2 * m - GetSystemMetrics(SM_CXVSCROLL) - S(6);
    int c0 = lvw - S(90) - S(130) - S(240);
    if (c0 < S(160)) c0 = S(160);
    ListView_SetColumnWidth(g_hList, 0, c0);
}

static void relayout(void)
{
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    layout(rc.right, rc.bottom);
}

static void set_retry_visible(BOOL on)
{
    if (g_showRetry == on || !g_hRetry) return;
    g_showRetry = on;
    ShowWindow(g_hRetry, on ? SW_SHOW : SW_HIDE);
    relayout();
}

static void create_controls(void)
{
    g_hLblUrl  = mk(L"STATIC", L"URL:", SS_LEFT, 0, IDC_LBL_URL);
    g_hUrl     = mk(WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL, 0, IDC_URL);
    SendMessageW(g_hUrl, CB_SETITEMHEIGHT, (WPARAM)-1, S(24) - 6);   /* same height as the other boxes */
    g_hLogin   = mk(L"BUTTON", L"Lo&gin...", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_LOGIN);
    g_hScan    = mk(L"BUTTON", L"&Scan", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, IDC_SCAN);
    g_hStop    = mk(L"BUTTON", L"S&top", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_STOP);
    g_hLblDest = mk(L"STATIC", L"Save to:", SS_LEFT, 0, IDC_LBL_DEST);
    g_hDest    = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_DEST);
    g_hBrowse  = mk(L"BUTTON", L"&Browse...", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_BROWSE);
    g_hOpenDir = mk(L"BUTTON", L"&Open folder", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_OPENDIR);
    g_hAbout     = mk(L"BUTTON", L"Abo&ut", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_ABOUT);
    g_hRecursive = mk(L"BUTTON", L"&Recursive", WS_TABSTOP | BS_AUTOCHECKBOX, 0, IDC_RECURSIVE);
    g_hLblDepth  = mk(L"STATIC", L"Max depth:", SS_LEFT, 0, IDC_LBL_DEPTH);
    g_hDepth     = mk(L"EDIT", L"5", WS_TABSTOP | ES_NUMBER | ES_CENTER, WS_EX_CLIENTEDGE, IDC_DEPTH);
    g_hLblFilter = mk(L"STATIC", L"File types:", SS_LEFT, 0, IDC_LBL_FILTER);
    g_hFilter    = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_FILTER);
    g_hLblPar    = mk(L"STATIC", L"Parallel:", SS_LEFT, 0, IDC_LBL_PAR);
    g_hParallel  = mk(L"EDIT", L"3", WS_TABSTOP | ES_NUMBER | ES_CENTER, WS_EX_CLIENTEDGE, IDC_PARALLEL);
    g_hParSpin   = mk(UPDOWN_CLASSW, L"", UDS_SETBUDDYINT | UDS_ALIGNRIGHT | UDS_ARROWKEYS | UDS_NOTHOUSANDS,
                      0, IDC_PARSPIN);
    SendMessageW(g_hParSpin, UDM_SETBUDDY, (WPARAM)g_hParallel, 0);
    SendMessageW(g_hParSpin, UDM_SETRANGE32, 1, MAX_PARALLEL);
    SendMessageW(g_hParSpin, UDM_SETPOS32, 0, 3);
    g_hLblRate   = mk(L"STATIC", L"Speed limit:", SS_LEFT, 0, IDC_LBL_RATE);
    g_hRate      = mk(L"EDIT", L"", WS_TABSTOP | ES_NUMBER | ES_CENTER, WS_EX_CLIENTEDGE, IDC_RATE);
    SendMessageW(g_hRate, EM_SETCUEBANNER, TRUE, (LPARAM)L"none");
    SendMessageW(g_hRate, EM_SETLIMITTEXT, 7, 0);
    g_hRateUnit  = mk(WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, IDC_RATEUNIT);
    SendMessageW(g_hRateUnit, CB_ADDSTRING, 0, (LPARAM)L"KB/s");
    SendMessageW(g_hRateUnit, CB_ADDSTRING, 0, (LPARAM)L"MB/s");
    SendMessageW(g_hRateUnit, CB_SETCURSEL, 0, 0);
    g_hSkip      = mk(L"BUTTON", L"S&kip existing", WS_TABSTOP | BS_AUTOCHECKBOX, 0, IDC_SKIP);

    g_hLblExcl   = mk(L"STATIC", L"Exclude:", SS_LEFT, 0, IDC_LBL_EXCL);
    g_hExclude   = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_EXCLUDE);
    SendMessageW(g_hExclude, EM_SETCUEBANNER, TRUE, (LPARAM)L"e.g. *sample*; *.nfo; extras/");
    g_hLblSize   = mk(L"STATIC", L"Size:", SS_LEFT, 0, IDC_LBL_SIZE);
    g_hMinSize   = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_CENTER, WS_EX_CLIENTEDGE, IDC_MINSIZE);
    SendMessageW(g_hMinSize, EM_SETCUEBANNER, TRUE, (LPARAM)L"min");
    g_hLblTo     = mk(L"STATIC", L"to", SS_CENTER, 0, IDC_LBL_TO);
    g_hMaxSize   = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_CENTER, WS_EX_CLIENTEDGE, IDC_MAXSIZE);
    SendMessageW(g_hMaxSize, EM_SETCUEBANNER, TRUE, (LPARAM)L"max");
    g_hKeepDates = mk(L"BUTTON", L"Keep ser&ver dates", WS_TABSTOP | BS_AUTOCHECKBOX, 0, IDC_KEEPDATES);
    SendMessageW(g_hKeepDates, BM_SETCHECK, BST_CHECKED, 0);
    g_hMirror    = mk(L"BUTTON", L"&Mirror (update changed)", WS_TABSTOP | BS_AUTOCHECKBOX, 0, IDC_MIRROR);
    g_hLblSearch = mk(L"STATIC", L"Searc&h:", SS_RIGHT, 0, IDC_LBL_SEARCH);
    g_hSearch    = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_SEARCH);
    SendMessageW(g_hSearch, EM_SETCUEBANNER, TRUE, (LPARAM)L"filter the list...");

    g_hList = mk(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS | LVS_OWNERDATA,
                    WS_EX_CLIENTEDGE, IDC_LIST);
    {
        SHFILEINFOW sfi;
        memset(&sfi, 0, sizeof(sfi));
        g_sysImg = (HIMAGELIST)SHGetFileInfoW(L"x.txt", FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                                              SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
        if (g_sysImg) ListView_SetImageList(g_hList, g_sysImg, LVSIL_SMALL);
    }
    ListView_SetExtendedListViewStyle(g_hList, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT |
                                               LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    LVCOLUMNW col;
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
    col.fmt = LVCFMT_LEFT;  col.cx = S(420); col.pszText = (LPWSTR)L"File";
    ListView_InsertColumn(g_hList, 0, &col);
    col.fmt = LVCFMT_RIGHT; col.cx = S(90);  col.pszText = (LPWSTR)L"Size";
    ListView_InsertColumn(g_hList, 1, &col);
    col.fmt = LVCFMT_LEFT;  col.cx = S(130); col.pszText = (LPWSTR)L"Modified";
    ListView_InsertColumn(g_hList, 2, &col);
    col.fmt = LVCFMT_LEFT;  col.cx = S(240); col.pszText = (LPWSTR)L"Status";
    ListView_InsertColumn(g_hList, 3, &col);
    ListView_SetCallbackMask(g_hList, LVIS_STATEIMAGEMASK);   /* check marks come from g_files */

    g_hSelAll   = mk(L"BUTTON", L"Select &all", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_SELALL);
    g_hSelNone  = mk(L"BUTTON", L"Select &none", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_SELNONE);
    g_hSelType  = mk(L"BUTTON", L"Select &type \x25BE", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_SELTYPE);
    g_hJunk     = mk(L"BUTTON", L"Uncheck &junk", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_JUNK);
    g_hClear    = mk(L"BUTTON", L"&Clear list", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_CLEAR);
    g_hDownload = mk(L"BUTTON", L"&Download checked", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_DOWNLOAD);
    if (g_fontBold) SendMessageW(g_hDownload, WM_SETFONT, (WPARAM)g_fontBold, TRUE);
    g_hRetry    = mk(L"BUTTON", L"Retr&y failed", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_RETRY);
    ShowWindow(g_hRetry, SW_HIDE);
    g_hLogMenu  = mk(L"BUTTON", L"&Log \x25BE", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_LOGMENU);
    g_hProgress = mk(PROGRESS_CLASSW, L"", PBS_SMOOTH, 0, IDC_PROGRESS);
    SendMessageW(g_hProgress, PBM_SETRANGE32, 0, 1000);
    g_hLog = mk(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP,
                WS_EX_CLIENTEDGE, IDC_LOG);
    SendMessageW(g_hLog, EM_SETLIMITTEXT, 0, 0);

    SendMessageW(g_hUrl, CB_LIMITTEXT, 32000, 0);   /* room for a batch of URLs */
    SendMessageW(g_hUrl, CB_SETCUEBANNER, 0, (LPARAM)L"http://example.com/files/   (or pick a recent one \x25BE)");
    SendMessageW(g_hFilter, EM_SETCUEBANNER, TRUE, (LPARAM)L"all files  (e.g. mp4;mkv;zip)");
    SendMessageW(g_hRecursive, BM_SETCHECK, BST_CHECKED, 0);
    SendMessageW(g_hSkip, BM_SETCHECK, BST_CHECKED, 0);

    WCHAR dl[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", dl, MAX_PATH - 40);
    if (n && n < MAX_PATH - 40) { wcscat(dl, L"\\Downloads\\OpenDir"); SetWindowTextW(g_hDest, dl); }

    if (!g_headless) {
        load_settings();     /* headless runs use defaults + switches, so scripts are predictable */
        append_log(L"Paste the URL of an open directory listing and press Scan.");
    }
}

/* ======================================================================== */
/*  Settings (oddl.ini)                                                     */
/* ======================================================================== */
#define INI_SEC L"Settings"
static WCHAR g_iniPath[MAX_PATH];
static BOOL  g_portable;         /* oddl.ini is next to oddl.exe */

/* Earlier versions used "odl.ini": rename it to "oddl.ini" so settings and
   saved logins carry over. `dir` is the folder, `out` receives the oddl.ini path. */
static BOOL ini_in_dir(const WCHAR *dir, WCHAR *out)
{
    WCHAR oldp[MAX_PATH];
    wcscpy(out, dir);
    wcscpy(oldp, dir);
    if (!PathAppendW(out, L"oddl.ini") || !PathAppendW(oldp, L"odl.ini")) return FALSE;
    if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(oldp) != INVALID_FILE_ATTRIBUTES)
        MoveFileW(oldp, out);
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

/* Portable mode if oddl.ini sits next to oddl.exe, otherwise %APPDATA%\OpenDirDownloader. */
static void init_ini_path(void)
{
    WCHAR dir[MAX_PATH], p[MAX_PATH];
    if (GetModuleFileNameW(NULL, dir, MAX_PATH) && PathRemoveFileSpecW(dir) && ini_in_dir(dir, p)) {
        wcscpy(g_iniPath, p);
        g_portable = TRUE;
        /* A brand-new empty oddl.ini: mark it as UTF-16 so non-English text is saved correctly. */
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(p, GetFileExInfoStandard, &fad) && !fad.nFileSizeLow && !fad.nFileSizeHigh) {
            HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                static const BYTE bom[] = { 0xFF, 0xFE };
                DWORD w;
                WriteFile(f, bom, 2, &w, NULL);
                CloseHandle(f);
            }
        }
        return;
    }
    WCHAR app[MAX_PATH];
    if (SHGetFolderPathW(NULL, CSIDL_APPDATA | CSIDL_FLAG_CREATE, NULL, 0, app) == S_OK &&
        PathAppendW(app, L"OpenDirDownloader")) {
        CreateDirectoryW(app, NULL);
        ini_in_dir(app, p);
        wcscpy(g_iniPath, p);
        return;
    }
    wcscpy(g_iniPath, p);
}

static void ini_put(const WCHAR *key, const WCHAR *val)
{
    /* Create the file as UTF-16 first, so non-English paths/URLs survive. */
    if (GetFileAttributesW(g_iniPath) == INVALID_FILE_ATTRIBUTES) {
        HANDLE f = CreateFileW(g_iniPath, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            static const BYTE bom[] = { 0xFF, 0xFE };
            DWORD w;
            WriteFile(f, bom, 2, &w, NULL);
            CloseHandle(f);
        }
    }
    WCHAR q[URL_MAX + 4];
    _snwprintf(q, URL_MAX + 3, L"\"%ls\"", val);   /* quotes keep leading/trailing spaces */
    q[URL_MAX + 3] = 0;
    WritePrivateProfileStringW(INI_SEC, key, q, g_iniPath);
}

static void ini_put_int(const WCHAR *key, int v)
{
    WCHAR b[16];
    _snwprintf(b, 15, L"%d", v);
    b[15] = 0;
    ini_put(key, b);
}

static BOOL ini_get(const WCHAR *key, WCHAR *buf, DWORD cch)
{
    buf[0] = 0;
    GetPrivateProfileStringW(INI_SEC, key, L"\x01", buf, cch, g_iniPath);
    if (buf[0] == 1) { buf[0] = 0; return FALSE; }   /* key missing */
    return TRUE;
}

static int ini_get_int(const WCHAR *key, int def)
{
    return (int)GetPrivateProfileIntW(INI_SEC, key, def, g_iniPath);
}

static void apply_rate_limit(void)
{
    BOOL ok;
    UINT v = GetDlgItemInt(g_hwnd, IDC_RATE, &ok, FALSE);
    LONGLONG mult = SendMessageW(g_hRateUnit, CB_GETCURSEL, 0, 0) == 1 ? 1024LL * 1024 : 1024LL;
    InterlockedExchange64(&g_rateLimit, ok ? (LONGLONG)v * mult : 0);
}

static void load_settings(void)
{
    WCHAR b[URL_MAX];
    if (ini_get(L"URL", b, URL_MAX))    SetWindowTextW(g_hUrl, b);
    if (ini_get(L"SaveTo", b, URL_MAX) && b[0]) SetWindowTextW(g_hDest, b);
    if (ini_get(L"FileTypes", b, URL_MAX)) SetWindowTextW(g_hFilter, b);
    if (ini_get(L"SpeedLimit", b, URL_MAX)) SetWindowTextW(g_hRate, b);
    if (ini_get(L"Exclude", b, URL_MAX))    SetWindowTextW(g_hExclude, b);
    if (ini_get(L"MinSize", b, URL_MAX))    SetWindowTextW(g_hMinSize, b);
    if (ini_get(L"MaxSize", b, URL_MAX))    SetWindowTextW(g_hMaxSize, b);
    SendMessageW(g_hKeepDates, BM_SETCHECK, ini_get_int(L"KeepDates", 1) ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_hMirror, BM_SETCHECK, ini_get_int(L"Mirror", 0) ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_hRecursive, BM_SETCHECK, ini_get_int(L"Recursive", 1) ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_hSkip, BM_SETCHECK, ini_get_int(L"SkipExisting", 1) ? BST_CHECKED : BST_UNCHECKED, 0);
    int d = ini_get_int(L"MaxDepth", 5);
    if (d < 0 || d > 100) d = 5;
    SetDlgItemInt(g_hwnd, IDC_DEPTH, (UINT)d, FALSE);
    int par = ini_get_int(L"Parallel", 3);
    if (par < 1 || par > MAX_PARALLEL) par = 3;
    SendMessageW(g_hParSpin, UDM_SETPOS32, 0, par);
    SendMessageW(g_hRateUnit, CB_SETCURSEL, ini_get_int(L"SpeedUnit", 0) == 1 ? 1 : 0, 0);
    apply_rate_limit();
}

static void save_settings(void)
{
    if (g_headless) return;   /* never let a script change the window's settings */
    WCHAR b[URL_MAX];
    GetWindowTextW(g_hUrl, b, URL_MAX);    ini_put(L"URL", b);
    GetWindowTextW(g_hDest, b, URL_MAX);   ini_put(L"SaveTo", b);
    GetWindowTextW(g_hFilter, b, URL_MAX); ini_put(L"FileTypes", b);
    GetWindowTextW(g_hRate, b, URL_MAX);   ini_put(L"SpeedLimit", b);
    ini_put_int(L"SpeedUnit", (int)SendMessageW(g_hRateUnit, CB_GETCURSEL, 0, 0));
    GetWindowTextW(g_hExclude, b, URL_MAX); ini_put(L"Exclude", b);
    GetWindowTextW(g_hMinSize, b, URL_MAX); ini_put(L"MinSize", b);
    GetWindowTextW(g_hMaxSize, b, URL_MAX); ini_put(L"MaxSize", b);
    ini_put_int(L"KeepDates", SendMessageW(g_hKeepDates, BM_GETCHECK, 0, 0) == BST_CHECKED);
    ini_put_int(L"Mirror", SendMessageW(g_hMirror, BM_GETCHECK, 0, 0) == BST_CHECKED);
    ini_put_int(L"Recursive", SendMessageW(g_hRecursive, BM_GETCHECK, 0, 0) == BST_CHECKED);
    ini_put_int(L"SkipExisting", SendMessageW(g_hSkip, BM_GETCHECK, 0, 0) == BST_CHECKED);
    BOOL ok;
    UINT d = GetDlgItemInt(g_hwnd, IDC_DEPTH, &ok, FALSE);
    ini_put_int(L"MaxDepth", ok ? (int)d : 5);
    ini_put_int(L"Parallel", (int)SendMessageW(g_hParSpin, UDM_GETPOS32, 0, 0));

    WINDOWPLACEMENT wp;
    wp.length = sizeof(wp);
    if (GetWindowPlacement(g_hwnd, &wp)) {
        RECT r = wp.rcNormalPosition;
        _snwprintf(b, 63, L"%ld,%ld,%ld,%ld,%d", r.left, r.top, r.right, r.bottom, wp.showCmd == SW_SHOWMAXIMIZED);
        b[63] = 0;
        ini_put(L"Window", b);
    }
}

/* Restores the saved window position, if it's still on a connected monitor. */
static BOOL restore_window(HWND hwnd)
{
    WCHAR b[64];
    long l, t, r, btm;
    int maxed = 0;
    if (!ini_get(L"Window", b, 64)) return FALSE;
    WCHAR *p = b, *e;
    l = wcstol(p, &e, 10);   if (*e != L',') return FALSE; p = e + 1;
    t = wcstol(p, &e, 10);   if (*e != L',') return FALSE; p = e + 1;
    r = wcstol(p, &e, 10);   if (*e != L',') return FALSE; p = e + 1;
    btm = wcstol(p, &e, 10);
    if (*e == L',') maxed = (int)wcstol(e + 1, NULL, 10);
    RECT rc = { l, t, r, btm };
    if (r - l < 200 || btm - t < 150 || !MonitorFromRect(&rc, MONITOR_DEFAULTTONULL)) return FALSE;
    WINDOWPLACEMENT wp;
    memset(&wp, 0, sizeof(wp));
    wp.length = sizeof(wp);
    wp.rcNormalPosition = rc;
    wp.showCmd = maxed ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    return SetWindowPlacement(hwnd, &wp);
}

static void clear_list(void)
{
    set_retry_visible(FALSE);
    ListView_SetItemCountEx(g_hList, 0, 0);
    for (int i = 0; i < g_nfiles; i++) { free(g_files[i].url); free(g_files[i].rel); }
    free(g_files); free(g_view); free(g_rowOf);
    g_files = NULL; g_view = g_rowOf = NULL;
    g_nfiles = g_capfiles = g_nview = 0;
    SendMessageW(g_hProgress, PBM_SETPOS, 0, 0);
    InvalidateRect(g_hList, NULL, TRUE);
}

static void set_all_checks(BOOL on)
{
    for (int r = 0; r < g_nview; r++) g_files[g_view[r]].checked = on;   /* the shown files */
    list_changed();
}

/* ---- file categories & junk ------------------------------------------- */
typedef struct { const WCHAR *name; const WCHAR *exts; } FileCat;

static const FileCat g_cats[] = {
    { L"Pictures",    L"jpg;jpeg;jpe;jfif;png;gif;bmp;webp;tif;tiff;heic;heif;avif;jxl;svg;ico;psd;xcf;"
                      L"raw;cr2;cr3;nef;arw;orf;rw2;dng;raf" },
    { L"Videos",      L"mp4;m4v;mkv;avi;mov;wmv;flv;f4v;webm;mpg;mpeg;m2v;ts;m2ts;mts;3gp;vob;ogv;rm;rmvb;divx;asf" },
    { L"Audio",       L"mp3;flac;wav;aac;ogg;oga;opus;m4a;m4b;wma;alac;aif;aiff;ape;wv;mka;mid;midi;dsf;dff" },
    { L"Documents",   L"pdf;doc;docx;xls;xlsx;ppt;pptx;odt;ods;odp;rtf;txt;md;csv;tsv;nfo;"
                      L"epub;mobi;azw;azw3;djvu;cbz;cbr;cb7;chm;xps;tex" },
    { L"Archives",    L"zip;rar;7z;tar;gz;tgz;bz2;tbz2;xz;txz;zst;lz;lzma;cab;arj;lzh;z;001;r00" },
    { L"Disc images", L"iso;img;bin;cue;nrg;mdf;mds;ccd;cdi;chd;vhd;vhdx;vmdk;qcow2;dmg;wim;esd" },
    { L"Programs",    L"exe;msi;msix;appx;apk;xapk;deb;rpm;appimage;pkg;jar;bat;cmd;ps1;sh;run" },
    { L"Subtitles",   L"srt;ass;ssa;sub;idx;vtt;sup;smi" },
};
#define NCATS ((int)(sizeof(g_cats) / sizeof(g_cats[0])))   /* index NCATS = "Other" */

/* Wildcard patterns (matched against the file name) for "Uncheck junk". */
static const WCHAR g_junk[] =
    L"thumbs.db;ehthumbs.db;ehthumbs_vista.db;desktop.ini;.ds_store;._*;.directory;"
    L"*.htm;*.html;*.shtml;*.xhtml;*.php;*.asp;*.aspx;*.jsp;*.cgi;*.css;*.js;"
    L"favicon.ico;robots.txt;.htaccess;.htpasswd;"
    L"*.tmp;*.temp;*.part;*.crdownload;~$*;*.lnk;*.url;*.sfv;*.md5;*.sha1;*.sha256;*.par2";

static const WCHAR *file_name_of(const WCHAR *rel)
{
    const WCHAR *n = wcsrchr(rel, L'/');
    return n ? n + 1 : rel;
}

static int match_patterns(const WCHAR *name, const WCHAR *pats)
{
    const WCHAR *p = pats;
    while (*p) {
        WCHAR tok[64]; int n = 0;
        while (*p && *p != L';') { if (n < 63) tok[n++] = *p; p++; }
        tok[n] = 0;
        if (*p) p++;
        if (n && PathMatchSpecW(name, tok)) return 1;
    }
    return 0;
}

static int file_cat(const WCHAR *rel)
{
    const WCHAR *name = file_name_of(rel);
    for (int c = 0; c < NCATS; c++)
        if (match_filter(name, g_cats[c].exts)) return c;
    return NCATS;
}

/* "10M", "1.5G", "500K", "300" (= MB). 0 = empty (no limit), -1 = can't read it. */
static LONGLONG parse_speed(const WCHAR *s);
static LONGLONG parse_size(const WCHAR *s)
{
    WCHAR b[64];
    int n = 0;
    for (const WCHAR *p = s; *p && n < 63; p++) if (*p != L' ') b[n++] = *p;
    b[n] = 0;
    if (!n) return 0;
    LONGLONG v = parse_speed(b);                 /* K/M/G/B suffixes; plain numbers are KB there */
    if (v < 0) return -1;
    return (b[n - 1] >= L'0' && b[n - 1] <= L'9') ? v * 1024 : v;
}

static int count_checked(void);
/* Unchecks files outside the Size min/max range (files of unknown size stay). */
static int apply_size_filter(void)
{
    WCHAR a[64], b[64];
    GetWindowTextW(g_hMinSize, a, 63);
    GetWindowTextW(g_hMaxSize, b, 63);
    LONGLONG mn = parse_size(a), mx = parse_size(b);
    if (mn < 0 || mx < 0) {
        append_log(L"Size filter ignored: can't read the min/max size (try 10M or 2G; a plain number means MB).");
        return 0;
    }
    if (!mn && !mx) return 0;
    int n = 0;
    for (int i = 0; i < g_nfiles; i++) {
        if (!g_files[i].checked || g_files[i].size < 0) continue;
        if ((mn && g_files[i].size < mn) || (mx && g_files[i].size > mx)) { g_files[i].checked = FALSE; n++; }
    }
    if (n) {
        list_changed();
        WCHAR m[200];
        _snwprintf(m, 199, L"Size filter: unchecked %d file(s) outside %ls - %ls. %d checked now.", n,
                   a[0] ? a : L"0", b[0] ? b : L"any", count_checked());
        m[199] = 0;
        append_log(m);
    }
    return n;
}

static int count_checked(void)
{
    int n = 0;
    for (int i = 0; i < g_nfiles; i++) if (g_files[i].checked) n++;
    return n;
}

static void apply_category(int cat, int action)
{
    for (int r = 0; r < g_nview; r++) {
        int i = g_view[r];
        BOOL in = file_cat(g_files[i].rel) == cat;
        if (action == CAT_ONLY)              g_files[i].checked = in;
        else if (action == CAT_ADD && in)    g_files[i].checked = TRUE;
        else if (action == CAT_REMOVE && in) g_files[i].checked = FALSE;
    }
    list_changed();

    WCHAR msg[200];
    static const WCHAR *verb[] = { L"Checked only", L"Added", L"Unchecked" };
    _snwprintf(msg, 199, L"%ls %ls%ls - %d of %d files now checked.", verb[action],
               cat < NCATS ? g_cats[cat].name : L"other files",
               g_nview != g_nfiles ? L" (among the files shown)" : L"", count_checked(), g_nfiles);
    msg[199] = 0;
    append_log(msg);
}

static void invert_checks(void)
{
    for (int r = 0; r < g_nview; r++) g_files[g_view[r]].checked = !g_files[g_view[r]].checked;
    list_changed();
}

static void show_type_menu(void)
{
    int counts[NCATS + 1];
    memset(counts, 0, sizeof(counts));
    for (int r = 0; r < g_nview; r++) counts[file_cat(g_files[g_view[r]].rel)]++;   /* shown files */

    HMENU top = CreatePopupMenu();
    for (int c = 0; c <= NCATS; c++) {
        if (c == NCATS) AppendMenuW(top, MF_SEPARATOR, 0, NULL);
        HMENU sub = CreatePopupMenu();
        AppendMenuW(sub, MF_STRING, IDM_CAT_BASE + c * 4 + CAT_ONLY,   L"Check &only these");
        AppendMenuW(sub, MF_STRING, IDM_CAT_BASE + c * 4 + CAT_ADD,    L"&Add to checked");
        AppendMenuW(sub, MF_STRING, IDM_CAT_BASE + c * 4 + CAT_REMOVE, L"&Uncheck these");
        WCHAR label[80];
        _snwprintf(label, 79, L"%ls\t%d", c < NCATS ? g_cats[c].name : L"Other", counts[c]);
        label[79] = 0;
        AppendMenuW(top, MF_POPUP | (counts[c] ? 0 : MF_GRAYED), (UINT_PTR)sub, label);
    }
    AppendMenuW(top, MF_SEPARATOR, 0, NULL);
    AppendMenuW(top, MF_STRING, IDM_INVERT, L"&Invert checks");

    RECT rc;
    GetWindowRect(g_hSelType, &rc);
    int cmd = (int)TrackPopupMenu(top, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON,
                                  rc.left, rc.top, 0, g_hwnd, NULL);
    DestroyMenu(top);   /* also destroys the submenus */

    if (cmd == IDM_INVERT) invert_checks();
    else if (cmd >= IDM_CAT_BASE) apply_category((cmd - IDM_CAT_BASE) / 4, (cmd - IDM_CAT_BASE) % 4);
}

static void uncheck_junk(void)
{
    int n = 0;
    for (int r = 0; r < g_nview; r++) {
        int i = g_view[r];
        if (g_files[i].checked && match_patterns(file_name_of(g_files[i].rel), g_junk)) {
            g_files[i].checked = FALSE;
            n++;
        }
    }
    list_changed();
    WCHAR msg[200];
    _snwprintf(msg, 199, L"Unchecked %d junk file(s) (web pages, thumbs.db, desktop.ini, .DS_Store, temp files...). "
                         L"%d of %d files now checked.", n, count_checked(), g_nfiles);
    msg[199] = 0;
    append_log(msg);
}

static void trim_inplace(WCHAR *s)
{
    WCHAR *p = s;
    while (*p == L' ' || *p == L'\t' || *p == L'"') p++;
    if (p != s) memmove(s, p, (wcslen(p) + 1) * sizeof(WCHAR));
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'\t' || s[n - 1] == L'"')) s[--n] = 0;
}

/* ---- taskbar button progress (Windows 7+) --------------------------------- */
static ITaskbarList3 *g_taskbar;
static UINT g_msgTaskbarCreated;
static BOOL g_tbError;                  /* red "had failures" state shown until the window is activated */

static void tb_init(void)
{
    static const GUID clsidTaskbarList = { 0x56FDF344, 0xFD6D, 0x11d0, { 0x95, 0x8A, 0x00, 0x60, 0x97, 0xC9, 0xA0, 0x90 } };
    static const GUID iidTaskbarList3  = { 0xea1afb91, 0x9e28, 0x4b86, { 0x90, 0xe9, 0x9e, 0x9f, 0x8a, 0x5e, 0xef, 0xaf } };
    if (g_taskbar || g_headless) return;
    if (SUCCEEDED(CoCreateInstance(&clsidTaskbarList, NULL, CLSCTX_INPROC_SERVER, &iidTaskbarList3, (void **)&g_taskbar))) {
        if (FAILED(g_taskbar->lpVtbl->HrInit(g_taskbar))) { g_taskbar->lpVtbl->Release(g_taskbar); g_taskbar = NULL; }
    }
}

static void tb_state(TBPFLAG f)
{
    if (g_taskbar) g_taskbar->lpVtbl->SetProgressState(g_taskbar, g_hwnd, f);
}

static void tb_value(int permille)
{
    if (g_taskbar) g_taskbar->lpVtbl->SetProgressValue(g_taskbar, g_hwnd, (ULONGLONG)permille, 1000);
}

/* ---- "finished" notification (a toast on Windows 10/11) ------------------- */
#define TRAY_TIMER 3
static BOOL g_trayShown;

static void tray_remove(void)
{
    if (!g_trayShown) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayShown = FALSE;
    KillTimer(g_hwnd, TRAY_TIMER);
}

static void notify(const WCHAR *title, const WCHAR *text, BOOL warning)
{
    tray_remove();
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_INFO;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = (HICON)GetClassLongPtrW(g_hwnd, GCLP_HICONSM);
    wcsncpy(nid.szTip, APP_TITLE, 127);
    wcsncpy(nid.szInfoTitle, title, 63);
    wcsncpy(nid.szInfo, text, 255);
    nid.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        g_trayShown = TRUE;
        SetTimer(g_hwnd, TRAY_TIMER, 30000, NULL);   /* tidy up the icon afterwards */
    }
}

static void bring_to_front(void)
{
    if (IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
    SetForegroundWindow(g_hwnd);
}

static void start_thread(unsigned (__stdcall *fn)(void *), void *job, int mode)
{
    InterlockedExchange(&g_cancel, 0);
    g_busy = mode;
    g_thread = (HANDLE)_beginthreadex(NULL, 0, fn, job, 0, NULL);
    if (g_thread) {
        g_tbError = FALSE;
        if (mode == 1) tb_state(TBPF_INDETERMINATE);      /* scanning: no percentage yet */
        else { tb_state(TBPF_NORMAL); tb_value(0); }
    }
    if (!g_thread) {
        g_busy = 0;
        ui_error(L"Could not start worker thread.");
    }
    update_ui();
}

/* ======================================================================== */
/*  Login: storage (DPAPI-encrypted in oddl.ini) and the Login window       */
/* ======================================================================== */
#define INI_LOGINS L"Logins"

/* "scheme://host[:port]" in lower case, without any user:pass@ part. */
static BOOL url_origin(const WCHAR *url, WCHAR *out, size_t cch)
{
    WCHAR tmp[URL_MAX];
    wcsncpy(tmp, url, URL_MAX - 8);
    tmp[URL_MAX - 8] = 0;
    trim_inplace(tmp);
    if (!wcsstr(tmp, L"://")) {
        memmove(tmp + 7, tmp, (wcslen(tmp) + 1) * sizeof(WCHAR));
        memcpy(tmp, L"http://", 7 * sizeof(WCHAR));
    }
    WCHAR *hs = wcsstr(tmp, L"://") + 3;
    WCHAR *end = wcspbrk(hs, L"/?#");
    if (end) *end = 0;
    WCHAR *at = wcsrchr(hs, L'@');
    if (at) memmove(hs, at + 1, (wcslen(at + 1) + 1) * sizeof(WCHAR));
    if (!*hs || wcslen(tmp) >= cch) return FALSE;
    CharLowerW(tmp);
    wcscpy(out, tmp);
    return TRUE;
}

static void wipe(void *p, size_t n) { SecureZeroMemory(p, n); }

/* Encrypts with DPAPI: only this Windows user account can decrypt it. Returns base64. */
static WCHAR *protect_string(const WCHAR *s)
{
    DATA_BLOB in, out;
    in.cbData = (DWORD)((wcslen(s) + 1) * sizeof(WCHAR));
    in.pbData = (BYTE *)s;
    memset(&out, 0, sizeof(out));
    if (!CryptProtectData(&in, L"Open Directory Downloader", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return NULL;
    DWORD n = 0;
    WCHAR *b = NULL;
    if (CryptBinaryToStringW(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &n) &&
        (b = (WCHAR *)malloc(n * sizeof(WCHAR))) != NULL &&
        !CryptBinaryToStringW(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, b, &n)) {
        free(b);
        b = NULL;
    }
    LocalFree(out.pbData);
    return b;
}

static BOOL unprotect_string(const WCHAR *b64, WCHAR *out, size_t cch)
{
    DWORD n = 0;
    if (!CryptStringToBinaryW(b64, 0, CRYPT_STRING_BASE64, NULL, &n, NULL, NULL) || !n) return FALSE;
    BYTE *bin = (BYTE *)malloc(n);
    if (!bin) return FALSE;
    BOOL ok = FALSE;
    if (CryptStringToBinaryW(b64, 0, CRYPT_STRING_BASE64, bin, &n, NULL, NULL)) {
        DATA_BLOB in, o;
        in.cbData = n; in.pbData = bin;
        memset(&o, 0, sizeof(o));
        if (CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &o)) {
            size_t chars = o.cbData / sizeof(WCHAR);
            if (chars && chars <= cch) {
                memcpy(out, o.pbData, chars * sizeof(WCHAR));
                out[chars - 1] = 0;
                ok = TRUE;
            }
            wipe(o.pbData, o.cbData);
            LocalFree(o.pbData);
        }
    }
    free(bin);
    return ok;
}

static void ini_ensure_file(void)
{
    if (GetFileAttributesW(g_iniPath) != INVALID_FILE_ATTRIBUTES) return;
    HANDLE f = CreateFileW(g_iniPath, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        static const BYTE bom[] = { 0xFF, 0xFE };
        DWORD w;
        WriteFile(f, bom, 2, &w, NULL);
        CloseHandle(f);
    }
}

static void pw_key(const WCHAR *origin, WCHAR *key, size_t cch)
{
    _snwprintf(key, cch - 1, L"%ls password", origin);
    key[cch - 1] = 0;
}

/* Saves the user name, and the encrypted password if remember is on. */
static void save_login(const WCHAR *origin, const WCHAR *user, const WCHAR *pass, BOOL remember)
{
    WCHAR key[600], q[300];
    ini_ensure_file();
    pw_key(origin, key, 600);
    if (!user[0]) {
        WritePrivateProfileStringW(INI_LOGINS, origin, NULL, g_iniPath);
        WritePrivateProfileStringW(INI_LOGINS, key, NULL, g_iniPath);
        return;
    }
    _snwprintf(q, 299, L"\"%ls\"", user);
    q[299] = 0;
    WritePrivateProfileStringW(INI_LOGINS, origin, q, g_iniPath);
    WCHAR *enc = (remember && pass[0]) ? protect_string(pass) : NULL;
    WritePrivateProfileStringW(INI_LOGINS, key, enc, g_iniPath);   /* NULL deletes it */
    free(enc);
}

/* Loads the saved login for a site into g_cred*. Returns TRUE if one was found. */
static BOOL load_login(const WCHAR *origin)
{
    WCHAR user[256], key[600], blob[4096];
    GetPrivateProfileStringW(INI_LOGINS, origin, L"", user, 256, g_iniPath);
    if (!user[0]) return FALSE;
    wipe(g_credPass, sizeof(g_credPass));
    wcscpy(g_credOrigin, origin);
    wcscpy(g_credUser, user);
    g_credRemember = FALSE;
    pw_key(origin, key, 600);
    GetPrivateProfileStringW(INI_LOGINS, key, L"", blob, 4096, g_iniPath);
    if (blob[0]) {
        if (unprotect_string(blob, g_credPass, 256)) g_credRemember = TRUE;
        else {
            WCHAR msg[700];
            _snwprintf(msg, 699, L"The saved password for %ls can't be decrypted here (it was saved by another "
                                 L"Windows account or PC). Please enter it again via Login...", origin);
            msg[699] = 0;
            append_log(msg);
        }
    }
    return TRUE;
}

/* Called when the URL changes: shows whether a login applies, loading a saved one if any. */
static void on_url_changed(void)
{
    if (!g_hLogin) return;
    WCHAR url[URL_MAX], origin[512];
    GetWindowTextW(g_hUrl, url, URL_MAX);
    BOOL have = FALSE;
    if (url_origin(url, origin, 512)) {
        if (_wcsicmp(origin, g_credOrigin) != 0) load_login(origin);
        have = g_credUser[0] && !_wcsicmp(origin, g_credOrigin);
    }
    SetWindowTextW(g_hLogin, have ? L"Lo&gin \x2713" : L"Lo&gin...");
}

/* Builds the Authorization header for a job that works on `origin`. */
/* Reads a saved login without changing the current one. pass may come back empty. */
static BOOL read_login(const WCHAR *origin, WCHAR *user, WCHAR *pass)
{
    WCHAR key[600], blob[4096];
    user[0] = pass[0] = 0;
    GetPrivateProfileStringW(INI_LOGINS, origin, L"", user, 256, g_iniPath);
    if (!user[0]) return FALSE;
    pw_key(origin, key, 600);
    GetPrivateProfileStringW(INI_LOGINS, key, L"", blob, 4096, g_iniPath);
    if (blob[0] && !unprotect_string(blob, pass, 256)) pass[0] = 0;
    return TRUE;
}

static BOOL build_auth_header(const WCHAR *user, const WCHAR *pass, WCHAR *out, size_t cch)
{
    WCHAR up[520];
    BOOL ok = FALSE;
    _snwprintf(up, 519, L"%ls:%ls", user, pass);
    up[519] = 0;
    char *u8 = w_to_utf8(up);
    wipe(up, sizeof(up));
    if (!u8) return FALSE;
    DWORD len = (DWORD)strlen(u8);
    char b64[1024];
    DWORD n = sizeof(b64);
    if (CryptBinaryToStringA((const BYTE *)u8, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, b64, &n)) {
        WCHAR *w = utf8_to_w(b64, -1);
        if (w) {
            _snwprintf(out, cch - 1, L"Authorization: Basic %ls\r\n", w);
            out[cch - 1] = 0;
            wipe(w, wcslen(w) * sizeof(WCHAR));
            free(w);
            ok = TRUE;
        }
    }
    wipe(b64, sizeof(b64));
    wipe(u8, len);
    free(u8);
    return ok;
}

/* Builds the Authorization headers for every site of the current list: the
   login entered in this session, or a saved one. Logs who we log in as. */
static void prepare_auth(BOOL logIt)
{
    wipe(g_authHeader, sizeof(g_authHeader));
    memset(g_authOrigin, 0, sizeof(g_authOrigin));
    g_nauth = 0;
    for (int k = 0; k < g_nsites && g_nauth < MAX_SITES; k++) {
        const WCHAR *origin = g_siteOrigin[k];
        WCHAR user[256], pass[256];
        if (g_credUser[0] && !_wcsicmp(origin, g_credOrigin)) { wcscpy(user, g_credUser); wcscpy(pass, g_credPass); }
        else if (!read_login(origin, user, pass)) continue;
        if (user[0] && build_auth_header(user, pass, g_authHeader[g_nauth], 1100)) {
            wcsncpy(g_authOrigin[g_nauth], origin, 255);
            g_nauth++;
            if (logIt) {
                WCHAR logm[700];
                _snwprintf(logm, 699, L"Logging in to %ls as %ls%ls", origin, user,
                           !_wcsnicmp(origin, L"http://", 7) ? L"  (note: plain http, login is not encrypted in transit)" : L"");
                logm[699] = 0;
                append_log(logm);
            }
        }
        wipe(pass, sizeof(pass));
    }
}

/* ---- the Login window ------------------------------------------------------- */
enum { IDC_LG_USER = 300, IDC_LG_PASS, IDC_LG_SHOW, IDC_LG_REMEMBER, IDC_LG_CLEAR };
typedef struct { BOOL done, accepted, cleared; } LoginState;
static LoginState *g_login;

static LRESULT CALLBACK LoginWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK:         g_login->accepted = TRUE; g_login->done = TRUE; return 0;
        case IDCANCEL:     g_login->done = TRUE; return 0;
        case IDC_LG_CLEAR: g_login->cleared = TRUE; g_login->done = TRUE; return 0;
        case IDC_LG_SHOW: {
            HWND pw = GetDlgItem(h, IDC_LG_PASS);
            BOOL show = IsDlgButtonChecked(h, IDC_LG_SHOW) == BST_CHECKED;
            SendMessageW(pw, EM_SETPASSWORDCHAR, show ? 0 : 0x25CF, 0);
            InvalidateRect(pw, NULL, TRUE);
            return 0;
        }
        }
        break;
    case WM_CLOSE:
        g_login->done = TRUE;
        return 0;
    case DM_GETDEFID:
        return MAKELONG(IDOK, DC_HASDEFID);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static HWND mk_in(HWND parent, const WCHAR *cls, const WCHAR *text, DWORD style, DWORD ex, int id,
                  int x, int y, int w, int h)
{
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                             parent, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}

static void show_login(void)
{
    WCHAR url[URL_MAX], origin[512];
    GetWindowTextW(g_hUrl, url, URL_MAX);
    if (!url_origin(url, origin, 512)) {
        MessageBoxW(g_hwnd, L"Enter the URL of the site first, then click Login.", APP_TITLE, MB_ICONINFORMATION);
        return;
    }
    if (_wcsicmp(origin, g_credOrigin) != 0) load_login(origin);
    BOOL same = !_wcsicmp(origin, g_credOrigin);

    static BOOL registered;
    if (!registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = LoginWndProc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"ODDLLoginWnd";
        registered = RegisterClassExW(&wc) != 0;
    }

    int cw = S(430), chh = S(262), m = S(12), lw = S(84), rh = S(24);
    RECT wr = { 0, 0, cw, chh };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME;
    AdjustWindowRectEx(&wr, style, FALSE, ex);
    RECT pr;
    GetWindowRect(g_hwnd, &pr);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int x = pr.left + ((pr.right - pr.left) - ww) / 2, y = pr.top + ((pr.bottom - pr.top) - wh) / 3;

    HWND dlg = CreateWindowExW(ex, L"ODDLLoginWnd", L"Login", style, x, y, ww, wh, g_hwnd, NULL,
                               GetModuleHandleW(NULL), NULL);
    if (!dlg) return;
    LoginState st = { FALSE, FALSE, FALSE };
    g_login = &st;

    WCHAR head[600];
    _snwprintf(head, 599, L"Login for  %ls", origin);
    head[599] = 0;
    HWND hHead = mk_in(dlg, L"STATIC", head, SS_LEFT | SS_ENDELLIPSIS, 0, 0, m, m, cw - 2 * m, S(18));
    if (g_fontBold) SendMessageW(hHead, WM_SETFONT, (WPARAM)g_fontBold, TRUE);
    int yy = m + S(30);
    mk_in(dlg, L"STATIC", L"User name:", SS_LEFT, 0, 0, m, yy + S(4), lw, S(18));
    HWND hUser = mk_in(dlg, L"EDIT", same ? g_credUser : L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE,
                       IDC_LG_USER, m + lw, yy, cw - 2 * m - lw, rh);
    SendMessageW(hUser, EM_SETLIMITTEXT, 250, 0);
    yy += rh + S(8);
    mk_in(dlg, L"STATIC", L"Password:", SS_LEFT, 0, 0, m, yy + S(4), lw, S(18));
    HWND hPass = mk_in(dlg, L"EDIT", same ? g_credPass : L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD,
                       WS_EX_CLIENTEDGE, IDC_LG_PASS, m + lw, yy, cw - 2 * m - lw, rh);
    SendMessageW(hPass, EM_SETLIMITTEXT, 250, 0);
    yy += rh + S(6);
    mk_in(dlg, L"BUTTON", L"&Show password", WS_TABSTOP | BS_AUTOCHECKBOX, 0, IDC_LG_SHOW,
          m + lw, yy, S(150), S(22));
    yy += S(24);
    HWND hRem = mk_in(dlg, L"BUTTON", L"&Remember password", WS_TABSTOP | BS_AUTOCHECKBOX, 0, IDC_LG_REMEMBER,
                      m + lw, yy, S(200), S(22));
    if (same && g_credRemember) SendMessageW(hRem, BM_SETCHECK, BST_CHECKED, 0);
    yy += S(28);
    BOOL plain = !_wcsnicmp(origin, L"http://", 7);
    mk_in(dlg, L"STATIC",
          plain ? L"A remembered password is encrypted with Windows DPAPI, so only your Windows account "
                  L"on this PC can read it.\nNote: this site uses http://, so the login travels unencrypted."
                : L"A remembered password is encrypted with Windows DPAPI, so only your Windows account "
                  L"on this PC can read it.",
          SS_LEFT, 0, 0, m, yy, cw - 2 * m, S(50));
    int by = chh - m - S(26), bw = S(88);
    mk_in(dlg, L"BUTTON", L"&Clear login", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_LG_CLEAR, m, by, S(100), S(26));
    mk_in(dlg, L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, IDOK, cw - m - 2 * bw - S(8), by, bw, S(26));
    mk_in(dlg, L"BUTTON", L"Cancel", WS_TABSTOP | BS_PUSHBUTTON, 0, IDCANCEL, cw - m - bw, by, bw, S(26));

    EnableWindow(g_hwnd, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(GetWindowTextLengthW(hUser) ? hPass : hUser);

    MSG msg;
    BOOL quit = FALSE;
    while (!st.done) {
        if (GetMessageW(&msg, NULL, 0, 0) <= 0) { quit = TRUE; break; }
        if (!IsDialogMessageW(dlg, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }

    if (st.accepted) {
        WCHAR user[256], pass[256];
        GetWindowTextW(hUser, user, 256);
        GetWindowTextW(hPass, pass, 256);
        trim_inplace(user);
        BOOL remember = SendMessageW(hRem, BM_GETCHECK, 0, 0) == BST_CHECKED;
        wcscpy(g_credOrigin, origin);
        wcscpy(g_credUser, user);
        wipe(g_credPass, sizeof(g_credPass));
        wcscpy(g_credPass, pass);
        g_credRemember = remember && pass[0];
        save_login(origin, user, pass, remember);
        wipe(pass, sizeof(pass));
        WCHAR logm[700];
        if (user[0]) _snwprintf(logm, 699, L"Login set for %ls as %ls%ls", origin, user,
                                g_credRemember ? L" (password saved, encrypted)" : L"");
        else         _snwprintf(logm, 699, L"Login removed for %ls", origin);
        logm[699] = 0;
        append_log(logm);
    } else if (st.cleared) {
        if (!_wcsicmp(origin, g_credOrigin)) {
            g_credUser[0] = 0;
            wipe(g_credPass, sizeof(g_credPass));
            g_credRemember = FALSE;
        }
        save_login(origin, L"", L"", FALSE);
        WCHAR logm[700];
        _snwprintf(logm, 699, L"Login cleared for %ls (saved login deleted)", origin);
        logm[699] = 0;
        append_log(logm);
    }
    /* wipe the edit boxes before the window goes away */
    SetWindowTextW(hPass, L"");
    EnableWindow(g_hwnd, TRUE);
    DestroyWindow(dlg);
    SetActiveWindow(g_hwnd);
    g_login = NULL;
    if (quit) PostQuitMessage((int)msg.wParam);
    on_url_changed();
}

/* Pulls "user:pass@" out of a URL (if present) and uses it as the login. */
static void take_login_from_url(WCHAR *url)
{
    WCHAR *hs = wcsstr(url, L"://");
    if (!hs) return;
    hs += 3;
    WCHAR *end = wcspbrk(hs, L"/?#");
    WCHAR *at = NULL;
    for (WCHAR *p = hs; *p && p != end; p++) if (*p == L'@') at = p;
    if (!at) return;
    *at = 0;
    WCHAR *colon = wcschr(hs, L':');
    if (colon) *colon = 0;
    WCHAR *user = url_decode(hs), *pass = colon ? url_decode(colon + 1) : NULL;
    memmove(hs, at + 1, (wcslen(at + 1) + 1) * sizeof(WCHAR));
    WCHAR origin[512];
    if (user && url_origin(url, origin, 512) && wcslen(user) < 256 && (!pass || wcslen(pass) < 256)) {
        wcscpy(g_credOrigin, origin);
        wcscpy(g_credUser, user);
        wipe(g_credPass, sizeof(g_credPass));
        if (pass) wcscpy(g_credPass, pass);
        g_credRemember = FALSE;
        if (!g_headless) save_login(origin, user, L"", FALSE);   /* remembers the user name only */
        WCHAR logm[700];
        _snwprintf(logm, 699, L"Using the login from the URL for %ls (removed from the URL box; "
                              L"use Login... to remember the password)", origin);
        logm[699] = 0;
        append_log(logm);
    }
    if (user) { wipe(user, wcslen(user) * sizeof(WCHAR)); free(user); }
    if (pass) { wipe(pass, wcslen(pass) * sizeof(WCHAR)); free(pass); }
}

/* ---- recent URLs (dropdown of the URL box, saved in oddl.ini [Recent]) ---- */
#define RECENT_MAX 15
#define INI_RECENT L"Recent"

static int recent_read(WCHAR list[][URL_MAX], int max)
{
    int n = 0;
    for (int i = 1; i <= max; i++) {
        WCHAR key[16];
        _snwprintf(key, 15, L"Url%d", i);
        key[15] = 0;
        GetPrivateProfileStringW(INI_RECENT, key, L"", list[n], URL_MAX, g_iniPath);
        if (list[n][0]) n++;
    }
    return n;
}

/* Reads URLs from a text file (one per line; blank lines and lines starting
   with # or ; are skipped). Returns them joined by spaces, or NULL. */
static WCHAR *read_url_list(const WCHAR *path, int *count)
{
    *count = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    DWORD size = GetFileSize(f, NULL), got = 0;
    if (size == INVALID_FILE_SIZE || size > 8u * 1024 * 1024) { CloseHandle(f); return NULL; }
    BYTE *buf = (BYTE *)malloc(size + 4);
    if (!buf) { CloseHandle(f); return NULL; }
    BOOL rd = ReadFile(f, buf, size, &got, NULL);
    CloseHandle(f);
    if (!rd) { free(buf); return NULL; }
    buf[got] = buf[got + 1] = buf[got + 2] = buf[got + 3] = 0;
    WCHAR *text;
    if (got >= 2 && buf[0] == 0xFF && buf[1] == 0xFE) text = wdup((const WCHAR *)(buf + 2));        /* UTF-16 */
    else if (got >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) text = utf8_to_w((const char *)buf + 3, -1);
    else text = utf8_to_w((const char *)buf, -1);
    free(buf);
    if (!text) return NULL;
    WCHAR *out = (WCHAR *)malloc((wcslen(text) + 2) * sizeof(WCHAR));
    if (!out) { free(text); return NULL; }
    out[0] = 0;
    size_t o = 0;
    for (WCHAR *line = text; line && *line; ) {
        WCHAR *nl = wcspbrk(line, L"\r\n");
        if (nl) *nl = 0;
        trim_inplace(line);
        if (line[0] && line[0] != L'#' && line[0] != L';') {
            if (o) out[o++] = L' ';
            wcscpy(out + o, line);
            o += wcslen(line);
            (*count)++;
        }
        if (!nl) break;
        line = nl + 1;
        while (*line == L'\r' || *line == L'\n') line++;
    }
    out[o] = 0;
    free(text);
    if (!*count) { free(out); return NULL; }
    return out;
}

static void recent_load(void)
{
    WCHAR cur[URL_MAX];
    GetWindowTextW(g_hUrl, cur, URL_MAX);
    SendMessageW(g_hUrl, CB_RESETCONTENT, 0, 0);
    WCHAR (*list)[URL_MAX] = malloc(sizeof(WCHAR[URL_MAX]) * RECENT_MAX);
    if (list) {
        int n = recent_read(list, RECENT_MAX);
        for (int i = 0; i < n; i++) SendMessageW(g_hUrl, CB_ADDSTRING, 0, (LPARAM)list[i]);
        free(list);
    }
    SetWindowTextW(g_hUrl, cur);
}

/* Puts url at the top of the recent list (no duplicates, at most RECENT_MAX). */
static void recent_add(const WCHAR *url)
{
    if (g_headless || !url[0]) return;
    WCHAR (*list)[URL_MAX] = malloc(sizeof(WCHAR[URL_MAX]) * RECENT_MAX);
    if (!list) return;
    int n = recent_read(list, RECENT_MAX);
    ini_ensure_file();
    int out = 1;
    WCHAR key[16], q[URL_MAX + 4];
    _snwprintf(q, URL_MAX + 3, L"\"%ls\"", url); q[URL_MAX + 3] = 0;
    WritePrivateProfileStringW(INI_RECENT, L"Url1", q, g_iniPath);
    for (int i = 0; i < n && out < RECENT_MAX; i++) {
        if (!_wcsicmp(list[i], url)) continue;
        out++;
        _snwprintf(key, 15, L"Url%d", out); key[15] = 0;
        _snwprintf(q, URL_MAX + 3, L"\"%ls\"", list[i]); q[URL_MAX + 3] = 0;
        WritePrivateProfileStringW(INI_RECENT, key, q, g_iniPath);
    }
    for (int i = out + 1; i <= RECENT_MAX; i++) {
        _snwprintf(key, 15, L"Url%d", i); key[15] = 0;
        WritePrivateProfileStringW(INI_RECENT, key, NULL, g_iniPath);
    }
    free(list);
    recent_load();
}

static void recent_clear(void)
{
    WritePrivateProfileStringW(INI_RECENT, NULL, NULL, g_iniPath);   /* deletes the section */
    recent_load();
    append_log(L"Recent URL list cleared.");
}

/* "https://example.com/pub/files/" -> "example.com/pub/files" (batch subfolder) */
static void site_folder(const WCHAR *url, WCHAR *out, size_t cch)
{
    out[0] = 0;
    const WCHAR *hs = wcsstr(url, L"://");
    if (!hs) return;
    hs += 3;
    const WCHAR *end = wcspbrk(hs, L"/?#");
    size_t hl = end ? (size_t)(end - hs) : wcslen(hs);
    const WCHAR *at = NULL;
    for (const WCHAR *p = hs; p < hs + hl; p++) if (*p == L'@') at = p;
    if (at) { hl -= (size_t)(at + 1 - hs); hs = at + 1; }
    if (hl >= cch - 1) hl = cch - 2;
    wcsncpy(out, hs, hl);
    out[hl] = 0;
    if (end && *end == L'/') {
        WCHAR path[URL_MAX];
        wcsncpy(path, end + 1, URL_MAX - 1);
        path[URL_MAX - 1] = 0;
        WCHAR *q = wcspbrk(path, L"?#");
        if (q) *q = 0;
        WCHAR *last = wcsrchr(path, L'/');
        if (last) *last = 0; else path[0] = 0;     /* keep only the folder part */
        WCHAR *dec = path[0] ? url_decode(path) : NULL;
        if (dec && wcslen(out) + wcslen(dec) + 2 < cch) { wcscat(out, L"/"); wcscat(out, dec); }
        free(dec);
    }
}

static void free_queue(void)
{
    for (int i = 0; i < g_queueN; i++) free(g_queue[i]);
    free(g_queue);
    g_queue = NULL;
    g_queueN = g_queuePos = 0;
}

/* Starts scanning URL number k of the queue. */
static int start_scan_one(int k)
{
    ScanJob *job = (ScanJob *)calloc(1, sizeof(ScanJob));
    WCHAR *enc = url_encode_unsafe(g_queue[k]);
    if (!job || !enc) { free(job); free(enc); return 2; }
    wcsncpy(job->url, enc, URL_MAX - 1);
    free(enc);
    job->hwnd = g_hwnd;
    GetWindowTextW(g_hFilter, job->filter, 511);
    GetWindowTextW(g_hExclude, job->exclude, 511);
    if (g_multi) site_folder(g_queue[k], job->prefix, 512);
    if (SendMessageW(g_hRecursive, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        BOOL ok;
        int dpt = (int)GetDlgItemInt(g_hwnd, IDC_DEPTH, &ok, FALSE);
        job->maxDepth = ok ? (dpt > 100 ? 100 : dpt) : 5;
    }
    if (g_multi) {
        WCHAR m[URL_MAX + 64];
        _snwprintf(m, URL_MAX + 63, L"Site %d of %d: %ls", k + 1, g_queueN, g_queue[k]);
        m[URL_MAX + 63] = 0;
        append_log(m);
    } else {
        append_log(L"Scanning...");
    }
    start_thread(scan_thread, job, 1);
    return g_busy ? 0 : 2;
}

#define URLBOX_MAX 32000

/* Scans one URL, or several separated by spaces/new lines (a batch). */
static int start_scan_text(const WCHAR *input)
{
    save_settings();
    size_t tl = wcslen(input);
    WCHAR *text = (WCHAR *)malloc((tl + 16) * sizeof(WCHAR));
    if (!text) return 2;
    wcscpy(text, input);
    trim_inplace(text);
    if (!text[0]) { free(text); ui_error(L"Enter the URL of an open directory first."); return 2; }

    /* several URLs? only if every whitespace-separated piece looks like a URL */
    int ntok = 0;
    BOOL allUrls = TRUE;
    for (WCHAR *p = text; *p; ) {
        while (*p && iswspace(*p)) p++;
        if (!*p) break;
        WCHAR *e = p;
        while (*e && !iswspace(*e)) e++;
        WCHAR save = *e; *e = 0;
        if (!wcsstr(p, L"://")) allUrls = FALSE;
        *e = save;
        ntok++;
        p = e;
    }
    BOOL multi = ntok > 1 && allUrls;

    free_queue();
    g_queue = (WCHAR **)calloc((size_t)(multi ? ntok : 1), sizeof(WCHAR *));
    if (!g_queue) { free(text); return 2; }
    WCHAR *p = text;
    for (int k = 0; k < (multi ? ntok : 1); k++) {
        WCHAR *tok;
        if (multi) {
            while (*p && iswspace(*p)) p++;
            WCHAR *e = p;
            while (*e && !iswspace(*e)) e++;
            if (*e) *e++ = 0;
            tok = p;
            p = e;
        } else {
            tok = text;
        }
        WCHAR *u = (WCHAR *)malloc((wcslen(tok) + 16) * sizeof(WCHAR));
        if (!u) { free(text); free_queue(); return 2; }
        if (!wcsstr(tok, L"://")) { wcscpy(u, L"http://"); wcscat(u, tok); }
        else wcscpy(u, tok);
        if (_wcsnicmp(u, L"http://", 7) && _wcsnicmp(u, L"https://", 8)) {
            WCHAR m[URL_MAX];
            _snwprintf(m, URL_MAX - 1, L"Only http:// and https:// URLs are supported (%ls).", u);
            m[URL_MAX - 1] = 0;
            ui_error(m);
            free(u); free(text); free_queue();
            return 2;
        }
        if (wcschr(u, L'@')) take_login_from_url(u);
        g_queue[g_queueN++] = u;
    }

    /* show the cleaned-up text (http:// added, login removed) and remember it */
    if (!multi && wcscmp(g_queue[0], text)) { SetWindowTextW(g_hUrl, g_queue[0]); save_settings(); }
    if (!multi) recent_add(g_queue[0]);
    else if (wcslen(input) < URL_MAX - 8) recent_add(input);
    free(text);

    /* the sites involved, for logins */
    g_nsites = 0;
    for (int k = 0; k < g_queueN; k++) {
        WCHAR o[256];
        if (!url_origin(g_queue[k], o, 256)) continue;
        BOOL dup = FALSE;
        for (int j = 0; j < g_nsites; j++) if (!_wcsicmp(g_siteOrigin[j], o)) dup = TRUE;
        if (!dup && g_nsites < MAX_SITES) wcscpy(g_siteOrigin[g_nsites++], o);
    }
    wcscpy(g_scanOrigin, g_nsites ? g_siteOrigin[0] : L"");
    if (g_scanOrigin[0] && _wcsicmp(g_scanOrigin, g_credOrigin) != 0) load_login(g_scanOrigin);
    prepare_auth(TRUE);

    g_multi = multi;
    clear_list();
    if (multi) {
        WCHAR m[160];
        _snwprintf(m, 159, L"Batch: %d sites. Each one is saved in its own folder.", g_queueN);
        m[159] = 0;
        append_log(m);
    }
    return start_scan_one(0);
}

static int start_scan(void)
{
    WCHAR *text = (WCHAR *)malloc((URLBOX_MAX + 16) * sizeof(WCHAR));
    if (!text) return 2;
    GetWindowTextW(g_hUrl, text, URLBOX_MAX);
    int r = start_scan_text(text);
    free(text);
    return r;
}

static int get_parallel(void)
{
    BOOL ok;
    int par = (int)GetDlgItemInt(g_hwnd, IDC_PARALLEL, &ok, FALSE);
    if (!ok || par < 1) par = 1;
    if (par > MAX_PARALLEL) par = MAX_PARALLEL;
    SendMessageW(g_hParSpin, UDM_SETPOS32, 0, par);
    return par;
}

/* checkedOnly: headless runs only ask about the files they will download. */
static void start_sizing(BOOL checkedOnly)
{
    int n = 0;
    for (int i = 0; i < g_nfiles; i++)
        if (g_files[i].size == SIZE_NOT_ASKED && (!checkedOnly || g_files[i].checked)) n++;
    if (!n) return;
    SizeJob *job = (SizeJob *)calloc(1, sizeof(SizeJob));
    if (!job) return;
    job->rows = (int *)malloc((size_t)n * sizeof(int));
    job->urls = (const WCHAR **)malloc((size_t)n * sizeof(WCHAR *));
    if (!job->rows || !job->urls) { free(job->rows); free((void *)job->urls); free(job); return; }
    for (int i = 0; i < g_nfiles; i++) {
        if (g_files[i].size != SIZE_NOT_ASKED) continue;
        if (checkedOnly && !g_files[i].checked) continue;
        job->rows[job->n] = i;
        job->urls[job->n] = g_files[i].url;
        job->n++;
    }
    job->hwnd = g_hwnd;
    job->parallel = get_parallel();
    prepare_auth(FALSE);
    append_log(g_headless ? L"Getting file sizes..." : L"Getting file sizes... (press Stop to skip, or Download to start right away)");
    SendMessageW(g_hProgress, PBM_SETPOS, 0, 0);
    start_thread(size_thread, job, 3);
}

/* Works out how much space the checked files still need and compares it with
   the free space on the destination drive. Returns FALSE to cancel. */
static BOOL check_free_space(const WCHAR *dest, int skipExisting)
{
    WCHAR *base = long_path(dest);
    if (!base) return TRUE;
    ULONGLONG need = 0;
    int unknown = 0;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    for (int i = 0; i < g_nfiles; i++) {
        if (!g_files[i].checked) continue;
        LONGLONG sz = g_files[i].size;
        if (sz < 0) { unknown++; continue; }
        WCHAR *path = make_local_path(base, g_files[i].rel);
        if (!path) continue;
        LONGLONG existing = -1, have = 0;
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &fad) && !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            existing = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        size_t pl = wcslen(path);
        WCHAR *part = (WCHAR *)malloc((pl + 8) * sizeof(WCHAR));
        if (part) {
            wcscpy(part, path);
            wcscat(part, L".part");
            if (GetFileAttributesExW(part, GetFileExInfoStandard, &fad))
                have = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            free(part);
        }
        free(path);
        if (skipExisting && existing == sz && have == 0) continue;   /* will be skipped */
        if (have > 0 && have <= sz) sz -= have;                       /* will be resumed */
        need += (ULONGLONG)sz;
    }
    free(base);

    WCHAR vol[MAX_PATH * 2];
    if (!GetVolumePathNameW(dest, vol, MAX_PATH * 2)) { wcsncpy(vol, dest, MAX_PATH * 2 - 1); vol[MAX_PATH * 2 - 1] = 0; }
    ULARGE_INTEGER avail;
    if (!GetDiskFreeSpaceExW(vol, &avail, NULL, NULL)) return TRUE;   /* can't tell: don't block */

    WCHAR needText[32], freeText[32], msg[512];
    StrFormatByteSizeW((LONGLONG)need, needText, 32);
    StrFormatByteSizeW((LONGLONG)avail.QuadPart, freeText, 32);
    if (unknown) _snwprintf(msg, 511, L"Space needed: %ls (+ %d file(s) of unknown size), free on %ls: %ls",
                            needText, unknown, vol, freeText);
    else         _snwprintf(msg, 511, L"Space needed: %ls, free on %ls: %ls", needText, vol, freeText);
    msg[511] = 0;
    append_log(msg);

    if (need > avail.QuadPart) {
        _snwprintf(msg, 511, L"Not enough free space.\n\nThe checked files need %ls%ls, but %ls only has %ls free.\n\n"
                             L"Download anyway? (Files that don't fit will fail with a disk write error.)",
                   needText, unknown ? L" plus files of unknown size" : L"", vol, freeText);
        msg[511] = 0;
        if (g_headless) {
            if (g_cli.force) { append_log(L"Warning: not enough free space, continuing because of --force."); return TRUE; }
            _snwprintf(msg, 511, L"Not enough free space: need %ls%ls, but %ls only has %ls free. "
                                 L"Use --force to download anyway.",
                       needText, unknown ? L" plus files of unknown size" : L"", vol, freeText);
            msg[511] = 0;
            ui_error(msg);
            return FALSE;
        }
        return MessageBoxW(g_hwnd, msg, APP_TITLE, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
    }
    return TRUE;
}

/* Returns 0 if started, 2 for a setup problem, 4 if cancelled for lack of space. */
static int start_download(void)
{
    save_settings();
    apply_size_filter();
    int n = 0;
    for (int i = 0; i < g_nfiles; i++) if (g_files[i].checked) n++;
    if (!n) { ui_error(L"No files are checked."); return 2; }

    DlJob *job = (DlJob *)calloc(1, sizeof(DlJob));
    if (!job) return 2;
    GetWindowTextW(g_hDest, job->dest, MAX_PATH * 2 - 1);
    trim_inplace(job->dest);
    if (!job->dest[0]) {
        free(job);
        ui_error(L"Choose a folder to save into.");
        return 2;
    }
    job->items = (DlItem *)malloc((size_t)n * sizeof(DlItem));
    if (!job->items) { free(job); return 2; }
    job->hwnd = g_hwnd;
    job->skipExisting = SendMessageW(g_hSkip, BM_GETCHECK, 0, 0) == BST_CHECKED;
    job->mirror = SendMessageW(g_hMirror, BM_GETCHECK, 0, 0) == BST_CHECKED;
    job->keepDates = job->mirror || SendMessageW(g_hKeepDates, BM_GETCHECK, 0, 0) == BST_CHECKED;  /* mirror needs dates */
    if (job->mirror) append_log(L"Mirror mode: only new or changed files are downloaded.");
    if (!check_free_space(job->dest, job->skipExisting || job->mirror)) {
        append_log(L"Download cancelled.");
        free(job->items);
        free(job);
        return 4;
    }
    job->parallel = get_parallel();
    prepare_auth(FALSE);
    for (int i = 0; i < g_nfiles; i++) {
        if (!g_files[i].checked) continue;
        DlItem *it = &job->items[job->n++];
        it->row = i; it->url = g_files[i].url; it->rel = g_files[i].rel;   /* stable while busy */
        it->size = g_files[i].size; it->mtime = g_files[i].mtime;
        g_files[i].state = FS_NONE;
        wcscpy(g_files[i].status, L"Queued");
    }
    SendMessageW(g_hProgress, PBM_SETPOS, 0, 0);
    g_progress = 0;
    set_retry_visible(FALSE);
    apply_rate_limit();
    reset_rate_state();
    start_thread(download_thread, job, 2);
    if (g_busy == 2) SetTimer(g_hwnd, RATE_TIMER, 1000, NULL);
    return g_busy ? 0 : 2;
}

static void browse_dest(void)
{
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof(bi));
    bi.hwndOwner = g_hwnd;
    bi.lpszTitle = L"Choose the folder to save downloads into";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        WCHAR path[MAX_PATH];
        if (SHGetPathFromIDListW(pidl, path)) SetWindowTextW(g_hDest, path);
        CoTaskMemFree(pidl);
    }
}

static void open_dest(void)
{
    WCHAR dest[MAX_PATH * 2];
    GetWindowTextW(g_hDest, dest, MAX_PATH * 2 - 1);
    trim_inplace(dest);
    if (!dest[0]) return;
    SHCreateDirectoryExW(g_hwnd, dest, NULL);
    ShellExecuteW(g_hwnd, L"open", dest, NULL, NULL, SW_SHOWNORMAL);
}

/* ---- file-type icons ----------------------------------------------------- */
typedef struct { WCHAR ext[16]; int idx; } IconCacheEntry;
static IconCacheEntry g_iconCache[512];
static int g_nIconCache;

/* Index into the system image list of the icon Windows uses for this file type. */
static int icon_for(const WCHAR *rel)
{
    const WCHAR *ext = PathFindExtensionW(file_name_of(rel));
    size_t el = wcslen(ext);
    if (el < 16) {
        for (int i = 0; i < g_nIconCache; i++)
            if (!_wcsicmp(g_iconCache[i].ext, ext)) return g_iconCache[i].idx;
    }
    WCHAR probe[40] = L"file";
    if (el < 30) wcscat(probe, ext);
    SHFILEINFOW sfi;
    memset(&sfi, 0, sizeof(sfi));
    SHGetFileInfoW(probe, FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                   SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
    if (el < 16 && g_nIconCache < (int)(sizeof(g_iconCache) / sizeof(g_iconCache[0]))) {
        wcscpy(g_iconCache[g_nIconCache].ext, ext);
        g_iconCache[g_nIconCache].idx = sfi.iIcon;
        g_nIconCache++;
    }
    return sfi.iIcon;
}

/* ---- clipboard / saving / exporting ---------------------------------------- */
static void set_clipboard_text(const WCHAR *text)
{
    size_t n = wcslen(text) + 1;
    if (n == 1 || !OpenClipboard(g_hwnd)) return;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, n * sizeof(WCHAR));
    if (mem) {
        memcpy(GlobalLock(mem), text, n * sizeof(WCHAR));
        GlobalUnlock(mem);
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    }
    CloseClipboard();
}

/* URLs of the files, one per line. which: 0 = all, 1 = checked, 2 = highlighted rows. */
/* URLs of the files, one per line. which: 0 = all, 1 = checked, 2 = highlighted rows. */
static WCHAR *join_urls(int which, int *count)
{
    int *pick = (int *)malloc(((size_t)g_nfiles + 1) * sizeof(int)), np = 0;
    if (!pick) return NULL;
    if (which == 2) {
        int r = -1;
        while ((r = ListView_GetNextItem(g_hList, r, LVNI_SELECTED)) >= 0) if (row_file(r) >= 0) pick[np++] = row_file(r);
    } else {
        for (int i = 0; i < g_nfiles; i++) if (which == 0 || g_files[i].checked) pick[np++] = i;
    }
    size_t total = 1;
    for (int k = 0; k < np; k++) total += wcslen(g_files[pick[k]].url) + 2;
    WCHAR *out = (WCHAR *)malloc(total * sizeof(WCHAR)), *p = out;
    if (out) {
        for (int k = 0; k < np; k++) {
            size_t l = wcslen(g_files[pick[k]].url);
            memcpy(p, g_files[pick[k]].url, l * sizeof(WCHAR));
            p += l;
            *p++ = L'\r'; *p++ = L'\n';
        }
        *p = 0;
    }
    if (count) *count = np;
    free(pick);
    return out;
}

static void copy_selected_urls(void)
{
    WCHAR *t = join_urls(2, NULL);
    if (t) { set_clipboard_text(t); free(t); }
}

static WCHAR *get_log_text(void)
{
    int n = GetWindowTextLengthW(g_hLog);
    WCHAR *t = (WCHAR *)malloc((size_t)(n + 1) * sizeof(WCHAR));
    if (t) GetWindowTextW(g_hLog, t, n + 1);
    return t;
}

/* Shows a Save As dialog. path holds the suggested name and receives the result. */
static BOOL ask_save_path(const WCHAR *title, WCHAR *path, DWORD cch)
{
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"Text files (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = cch;
    ofn.lpstrTitle = title;
    ofn.lpstrDefExt = L"txt";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    return GetSaveFileNameW(&ofn);
}

/* Writes text as UTF-8. The BOM helps Notepad/Excel with logs; URL lists go
   without it because wget/aria2 would read it as part of the first URL. */
static BOOL write_text_file(const WCHAR *path, const WCHAR *text, BOOL bom)
{
    char *u = w_to_utf8(text);
    if (!u) return FALSE;
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    BOOL ok = FALSE;
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w1 = 0, w2 = 0, len = (DWORD)strlen(u);
        static const unsigned char bomBytes[] = { 0xEF, 0xBB, 0xBF };
        ok = (!bom || WriteFile(f, bomBytes, 3, &w1, NULL)) && WriteFile(f, u, len, &w2, NULL) && w2 == len;
        CloseHandle(f);
    }
    free(u);
    return ok;
}

static void save_text_as(const WCHAR *title, const WCHAR *prefix, const WCHAR *text, const WCHAR *what, BOOL bom)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    WCHAR path[MAX_PATH * 2];
    _snwprintf(path, MAX_PATH * 2 - 1, L"%ls-%04u%02u%02u-%02u%02u%02u.txt",
               prefix, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    path[MAX_PATH * 2 - 1] = 0;
    if (!ask_save_path(title, path, MAX_PATH * 2)) return;
    WCHAR msg[MAX_PATH * 2 + 64];
    if (write_text_file(path, text, bom)) _snwprintf(msg, MAX_PATH * 2 + 63, L"Saved %ls to %ls", what, path);
    else                             _snwprintf(msg, MAX_PATH * 2 + 63, L"Could not save %ls to %ls (error %lu)", what, path, GetLastError());
    msg[MAX_PATH * 2 + 63] = 0;
    append_log(msg);
}

static void export_urls(int checkedOnly)
{
    int n = 0;
    WCHAR *t = join_urls(checkedOnly ? 1 : 0, &n);
    if (!t) return;
    if (!n) MessageBoxW(g_hwnd, checkedOnly ? L"No files are checked." : L"The file list is empty.", APP_TITLE, MB_ICONINFORMATION);
    else {
        WCHAR what[64];
        _snwprintf(what, 63, L"%d URL(s)", n);
        what[63] = 0;
        save_text_as(checkedOnly ? L"Export checked URLs" : L"Export all URLs", L"oddl-urls", t, what, FALSE);
    }
    free(t);
}

static void show_log_menu(void)
{
    HMENU m = CreatePopupMenu();
    UINT hasLog = GetWindowTextLengthW(g_hLog) ? 0 : MF_GRAYED;
    UINT hasFiles = g_nfiles ? 0 : MF_GRAYED;
    AppendMenuW(m, MF_STRING | hasLog, IDM_LOG_SAVE, L"&Save log as...");
    AppendMenuW(m, MF_STRING | hasLog, IDM_LOG_COPY, L"&Copy log to clipboard");
    AppendMenuW(m, MF_STRING | hasLog, IDM_LOG_CLEAR, L"C&lear log");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | hasFiles, IDM_EXPORT_CHECKED, L"Export c&hecked URLs...");
    AppendMenuW(m, MF_STRING | hasFiles, IDM_EXPORT_ALL, L"Export &all URLs...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (SendMessageW(g_hUrl, CB_GETCOUNT, 0, 0) > 0 ? 0 : MF_GRAYED),
                IDM_RECENT_CLEAR, L"Clear &recent URLs");
    RECT rc;
    GetWindowRect(g_hLogMenu, &rc);
    int cmd = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON,
                                  rc.right, rc.top, 0, g_hwnd, NULL);
    DestroyMenu(m);

    if (cmd == IDM_LOG_SAVE || cmd == IDM_LOG_COPY) {
        WCHAR *t = get_log_text();
        if (t) {
            if (cmd == IDM_LOG_COPY) set_clipboard_text(t);
            else save_text_as(L"Save log", L"oddl-log", t, L"log", TRUE);
            free(t);
        }
    } else if (cmd == IDM_LOG_CLEAR) {
        SetWindowTextW(g_hLog, L"");
    } else if (cmd == IDM_RECENT_CLEAR) {
        recent_clear();
    } else if (cmd == IDM_EXPORT_ALL || cmd == IDM_EXPORT_CHECKED) {
        export_urls(cmd == IDM_EXPORT_CHECKED);
    }
}

/* Red rounded outline drawn on top of the themed "Download checked" button. */
static LRESULT draw_download_outline(NMCUSTOMDRAW *cd)
{
    if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYPOSTPAINT;
    if (cd->dwDrawStage == CDDS_POSTPAINT && IsWindowEnabled(g_hDownload)) {
        BOOL hot = (cd->uItemState & (CDIS_HOT | CDIS_FOCUS)) != 0;
        HPEN pen = CreatePen(PS_INSIDEFRAME, S(2), hot ? RGB(240, 30, 30) : RGB(200, 35, 35));
        HGDIOBJ op = SelectObject(cd->hdc, pen);
        HGDIOBJ ob = SelectObject(cd->hdc, GetStockObject(NULL_BRUSH));
        RoundRect(cd->hdc, cd->rc.left, cd->rc.top, cd->rc.right, cd->rc.bottom, S(6), S(6));
        SelectObject(cd->hdc, ob);
        SelectObject(cd->hdc, op);
        DeleteObject(pen);
    }
    return CDRF_DODEFAULT;
}


/* ======================================================================== */
/*  Command line                                                            */
/* ======================================================================== */
static const WCHAR g_helpText[] =
L"ODDL - Open Directory Downloader " APP_VERSION L" by " APP_AUTHOR L"  (" APP_WEBSITE L")\r\n"
L"\r\n"
L"Usage:\r\n"
L"  oddlc URL [URL...] [options]  run without a window (best for scripts)\r\n"
L"  oddl  URL [options]        same, from the windowed exe\r\n"
L"  oddl  URL                  open the window with the URL filled in\r\n"
L"  oddl  URL --gui [options]  open the window with these options filled in\r\n"
L"\r\n"
L"What to get:\r\n"
L"  -r, --recursive            go into subfolders (default)\r\n"
L"      --no-recursive         only the given folder\r\n"
L"  -d, --depth N              max subfolder depth, 0-100 (default 5)\r\n"
L"  -t, --types LIST           file types, e.g. \"mp4;mkv;*.iso\" (default: all)\r\n"
L"  -c, --category LIST        only these kinds: pictures,videos,audio,documents,\r\n"
L"                             archives,discimages,programs,subtitles,other\r\n"
L"                             (short forms work too: pics,movies,music,docs,isos,subs...)\r\n"
L"  -j, --no-junk              skip junk (web pages, thumbs.db, desktop.ini, temp...)\r\n"
L"  -x, --exclude LIST         leave out matching files and folders,\r\n"
L"                             e.g. \"*sample*;*.nfo;extras/\" (folders end with /)\r\n"
L"      --min-size SIZE        only files at least this big, e.g. 10M (plain number = MB)\r\n"
L"      --max-size SIZE        only files at most this big, e.g. 2G\r\n"
L"\r\n"
L"Where and how:\r\n"
L"  -o, --output DIR           save to this folder (default: Downloads\\OpenDir)\r\n"
L"  -p, --parallel N           files at a time, 1-16 (default 3)\r\n"
L"  -l, --limit SPEED          total speed cap, e.g. 500K or 2M (per second)\r\n"
L"      --overwrite            re-download files that already exist\r\n"
L"      --retries N            retries per file after network/server errors, 0-10 (default 2)\r\n"
L"      --no-sizes             don't look up sizes first (skips the free space check)\r\n"
L"      --mirror               only fetch new or changed files (by size and date)\r\n"
L"      --no-dates             don't give files the server's dates\r\n"
L"\r\n"
L"Several sites:\r\n"
L"  -i, --input FILE           read URLs from FILE, one per line (# for comments)\r\n"
L"                             With more than one URL, each site gets its own subfolder.\r\n"
L"      --force                download even if free space looks too low\r\n"
L"\r\n"
L"Login (HTTP Basic auth; a login saved in the window is used automatically):\r\n"
L"  -u, --user NAME            user name\r\n"
L"      --password PASS        password (visible to other programs - prefer the\r\n"
L"                             ODDL_PASSWORD environment variable, or let oddlc ask)\r\n"
L"\r\n"
L"Output:\r\n"
L"      --list                 only list the files (size<TAB>path<TAB>URL), no download\r\n"
L"      --export FILE          also save the selected URLs to FILE (for wget -i etc.)\r\n"
L"      --log FILE             write the log to FILE\r\n"
L"  -q, --quiet                print errors only\r\n"
L"  -v, --verbose              print every file as it finishes\r\n"
L"  -h, --help                 this help        --version   show the version\r\n"
L"\r\n"
L"Exit codes: 0 OK, 1 some files failed, 2 bad options or setup problem,\r\n"
L"            3 nothing to download, 4 not enough disk space, 5 stopped with Ctrl+C\r\n"
L"\r\n"
L"Example:\r\n"
L"  oddlc https://example.com/pub/ -o D:\\Mirror -c videos,subtitles -j -p 4 -l 2M\r\n";

/* "500K", "2M", "1.5M", "800" (= KB/s). Returns bytes/s, or -1 if invalid. */
static LONGLONG parse_speed(const WCHAR *s)
{
    /* small manual parser (wcstod would pull ~130 KB of floating-point code into the exe) */
    const WCHAR *e = s;
    double v = 0, frac = 0.1;
    BOOL digits = FALSE;
    while (*e >= L'0' && *e <= L'9') { v = v * 10 + (*e - L'0'); e++; digits = TRUE; }
    if (*e == L'.' || *e == L',') {
        e++;
        while (*e >= L'0' && *e <= L'9') { v += (*e - L'0') * frac; frac /= 10; e++; digits = TRUE; }
    }
    if (!digits) return -1;
    double mult = 1024.0;
    WCHAR u = (WCHAR)towupper(*e);
    if (u == L'M') mult = 1024.0 * 1024.0;
    else if (u == L'G') mult = 1024.0 * 1024.0 * 1024.0;
    else if (u == L'B') mult = 1.0;
    else if (u != L'K' && u != 0) return -1;
    if (u && u != L'B') e++;
    if (towupper(*e) == L'B') e++;
    if (*e == L'/' && towupper(e[1]) == L'S') e += 2;
    if (*e) return -1;
    return (LONGLONG)(v * mult);
}

/* Accepts full names or the first 3+ letters: "pic", "videos", "disc-images"... */
static int find_category(const WCHAR *tok)
{
    WCHAR t[40]; int n = 0;
    for (const WCHAR *p = tok; *p && n < 39; p++)
        if (*p != L' ' && *p != L'-' && *p != L'_') t[n++] = (WCHAR)towlower(*p);
    t[n] = 0;
    if (n < 3) return -1;
    static const struct { const WCHAR *alias, *cat; } aliases[] = {
        { L"images", L"Pictures" }, { L"photos", L"Pictures" }, { L"pics", L"Pictures" }, { L"imgs", L"Pictures" },
        { L"movies", L"Videos" },   { L"films", L"Videos" },    { L"video", L"Videos" },  { L"tv", L"Videos" },
        { L"music", L"Audio" },     { L"sound", L"Audio" },     { L"songs", L"Audio" },   { L"podcasts", L"Audio" },
        { L"docs", L"Documents" },  { L"books", L"Documents" }, { L"ebooks", L"Documents" }, { L"comics", L"Documents" },
        { L"zips", L"Archives" },   { L"compressed", L"Archives" },
        { L"isos", L"Disc images" }, { L"iso", L"Disc images" }, { L"disks", L"Disc images" }, { L"roms", L"Disc images" },
        { L"apps", L"Programs" },   { L"software", L"Programs" }, { L"executables", L"Programs" }, { L"exe", L"Programs" },
        { L"subs", L"Subtitles" },  { L"captions", L"Subtitles" }
    };
    for (size_t k = 0; k < sizeof(aliases) / sizeof(aliases[0]); k++) {
        if (wcscmp(t, aliases[k].alias)) continue;
        for (int c = 0; c < NCATS; c++) if (!wcscmp(g_cats[c].name, aliases[k].cat)) return c;
    }
    for (int c = 0; c <= NCATS; c++) {
        WCHAR name[40]; int k = 0;
        const WCHAR *src = c < NCATS ? g_cats[c].name : L"Other";
        for (const WCHAR *p = src; *p && k < 39; p++) if (*p != L' ') name[k++] = (WCHAR)towlower(*p);
        name[k] = 0;
        if (!wcsncmp(name, t, (size_t)n)) return c;
    }
    return -1;
}

/* Fills g_cli. On error writes a message to err and returns FALSE. */
static BOOL parse_cli(int argc, WCHAR **argv, WCHAR *err, size_t cch)
{
    memset(&g_cli, 0, sizeof(g_cli));
    g_cli.recursive = -1; g_cli.depth = -1; g_cli.limit = -1; g_cli.retries = -1;
    err[0] = 0;
    for (int i = 1; i < argc; i++) {
        WCHAR *a = argv[i], *val = NULL, name[64];
        if (!wcscmp(a, L"/?")) { g_cli.help = TRUE; continue; }
        if (a[0] != L'-' || !a[1]) {
            if (g_cli.nurls >= 256) { _snwprintf(err, cch - 1, L"Too many URLs (use --input FILE)"); return FALSE; }
            if (!g_cli.url) g_cli.url = a;
            g_cli.urls[g_cli.nurls++] = a;
            continue;
        }
        wcsncpy(name, a, 63); name[63] = 0;
        WCHAR *eq = (a[1] == L'-') ? wcschr(name, L'=') : NULL;
        if (eq) { *eq = 0; val = a + (eq - name) + 1; }
#define IS(l, sh) (!wcscmp(name, l) || ((sh)[0] && !wcscmp(name, sh)))
#define NEED() do { if (!val) { if (i + 1 >= argc) { _snwprintf(err, cch - 1, L"%ls needs a value", name); return FALSE; } \
                    val = argv[++i]; } } while (0)
        if      (IS(L"--help", L"-h"))        g_cli.help = TRUE;
        else if (IS(L"--version", L""))       g_cli.version = TRUE;
        else if (IS(L"--gui", L""))           g_cli.gui = TRUE;
        else if (IS(L"--headless", L""))      g_cli.headless = TRUE;
        else if (IS(L"--recursive", L"-r"))   g_cli.recursive = 1;
        else if (IS(L"--no-recursive", L""))  g_cli.recursive = 0;
        else if (IS(L"--no-junk", L"-j"))     g_cli.noJunk = TRUE;
        else if (IS(L"--overwrite", L""))     g_cli.overwrite = TRUE;
        else if (IS(L"--no-sizes", L""))      g_cli.noSizes = TRUE;
        else if (IS(L"--force", L""))         g_cli.force = TRUE;
        else if (IS(L"--list", L""))          g_cli.list = TRUE;
        else if (IS(L"--mirror", L""))        g_cli.mirror = TRUE;
        else if (IS(L"--no-dates", L""))      g_cli.noDates = TRUE;
        else if (IS(L"--input", L"-i"))       { NEED(); g_cli.inputFile = val; }
        else if (IS(L"--exclude", L"-x"))     { NEED(); g_cli.exclude = val; }
        else if (IS(L"--min-size", L"") || IS(L"--max-size", L"")) {
            BOOL isMin = !wcscmp(name, L"--min-size");
            NEED();
            if (parse_size(val) < 0) { _snwprintf(err, cch - 1, L"%ls: can't read \"%ls\" (try 10M or 2G)", name, val); return FALSE; }
            if (isMin) g_cli.minSize = val; else g_cli.maxSize = val;
        }
        else if (IS(L"--quiet", L"-q"))       g_cli.quiet = TRUE;
        else if (IS(L"--verbose", L"-v"))     g_cli.verbose = TRUE;
        else if (IS(L"--output", L"-o"))      { NEED(); g_cli.output = val; }
        else if (IS(L"--types", L"-t"))       { NEED(); g_cli.types = val; }
        else if (IS(L"--user", L"-u"))        { NEED(); g_cli.user = val; }
        else if (IS(L"--password", L""))      { NEED(); g_cli.password = val; }
        else if (IS(L"--export", L""))        { NEED(); g_cli.exportFile = val; }
        else if (IS(L"--log", L""))           { NEED(); g_cli.logFile = val; }
        else if (IS(L"--depth", L"-d")) {
            NEED();
            WCHAR *e; long v = wcstol(val, &e, 10);
            if (*e || v < 0 || v > 100) { _snwprintf(err, cch - 1, L"--depth must be 0-100 (got \"%ls\")", val); return FALSE; }
            g_cli.depth = (int)v;
        } else if (IS(L"--parallel", L"-p")) {
            NEED();
            WCHAR *e; long v = wcstol(val, &e, 10);
            if (*e || v < 1 || v > MAX_PARALLEL) { _snwprintf(err, cch - 1, L"--parallel must be 1-%d (got \"%ls\")", MAX_PARALLEL, val); return FALSE; }
            g_cli.parallel = (int)v;
        } else if (IS(L"--retries", L"")) {
            NEED();
            WCHAR *e; long v = wcstol(val, &e, 10);
            if (*e || v < 0 || v > 10) { _snwprintf(err, cch - 1, L"--retries must be 0-10 (got \"%ls\")", val); return FALSE; }
            g_cli.retries = (int)v;
        } else if (IS(L"--limit", L"-l")) {
            NEED();
            g_cli.limit = parse_speed(val);
            if (g_cli.limit < 0) { _snwprintf(err, cch - 1, L"--limit: can't read \"%ls\" (try 500K or 2M)", val); return FALSE; }
        } else if (IS(L"--category", L"-c")) {
            NEED();
            WCHAR buf[256]; wcsncpy(buf, val, 255); buf[255] = 0;
            WCHAR *p = buf;
            while (*p) {
                WCHAR *tok = p;
                while (*p && *p != L',' && *p != L';') p++;
                if (*p) *p++ = 0;
                if (!*tok) continue;
                int c = find_category(tok);
                if (c < 0) { _snwprintf(err, cch - 1, L"Unknown category \"%ls\"", tok); return FALSE; }
                g_cli.catSel[c] = TRUE;
                g_cli.haveCats = TRUE;
            }
        } else {
            _snwprintf(err, cch - 1, L"Unknown option: %ls", a);
            return FALSE;
        }
#undef IS
#undef NEED
    }
    return TRUE;
}

/* Puts command-line options into the window's controls (used in both modes). */
static void apply_cli_to_controls(void)
{
    if (g_cli.nurls) {                   /* several URLs: a batch, separated by spaces */
        size_t len = 1;
        for (int k = 0; k < g_cli.nurls; k++) len += wcslen(g_cli.urls[k]) + 1;
        WCHAR *t = (WCHAR *)malloc(len * sizeof(WCHAR));
        if (t) {
            t[0] = 0;
            for (int k = 0; k < g_cli.nurls; k++) { if (k) wcscat(t, L" "); wcscat(t, g_cli.urls[k]); }
            SetWindowTextW(g_hUrl, t);
            free(t);
        }
    }
    if (g_cli.exclude) SetWindowTextW(g_hExclude, g_cli.exclude);
    if (g_cli.minSize) SetWindowTextW(g_hMinSize, g_cli.minSize);
    if (g_cli.maxSize) SetWindowTextW(g_hMaxSize, g_cli.maxSize);
    if (g_cli.mirror)  SendMessageW(g_hMirror, BM_SETCHECK, BST_CHECKED, 0);
    if (g_cli.noDates && !g_cli.mirror) SendMessageW(g_hKeepDates, BM_SETCHECK, BST_UNCHECKED, 0);
    if (g_cli.output) SetWindowTextW(g_hDest, g_cli.output);
    if (g_cli.types)  SetWindowTextW(g_hFilter, g_cli.types);
    if (g_cli.recursive >= 0) SendMessageW(g_hRecursive, BM_SETCHECK, g_cli.recursive ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_cli.depth >= 0) SetDlgItemInt(g_hwnd, IDC_DEPTH, (UINT)g_cli.depth, FALSE);
    if (g_cli.parallel > 0) {
        SendMessageW(g_hParSpin, UDM_SETPOS32, 0, g_cli.parallel);
        SetDlgItemInt(g_hwnd, IDC_PARALLEL, (UINT)g_cli.parallel, FALSE);
    }
    if (g_cli.limit >= 0) {
        LONGLONG mb = 1024LL * 1024;
        if (g_cli.limit == 0) SetWindowTextW(g_hRate, L"");
        else if (g_cli.limit % mb == 0) {
            SetDlgItemInt(g_hwnd, IDC_RATE, (UINT)(g_cli.limit / mb), FALSE);
            SendMessageW(g_hRateUnit, CB_SETCURSEL, 1, 0);
        } else {
            SetDlgItemInt(g_hwnd, IDC_RATE, (UINT)((g_cli.limit + 1023) / 1024), FALSE);
            SendMessageW(g_hRateUnit, CB_SETCURSEL, 0, 0);
        }
        apply_rate_limit();
    }
    if (g_cli.overwrite) SendMessageW(g_hSkip, BM_SETCHECK, BST_UNCHECKED, 0);
    if (g_cli.retries >= 0) InterlockedExchange(&g_retries, g_cli.retries);
    update_ui();
}

/* Password typed at the console without echo (oddlc only). */
static BOOL prompt_password(const WCHAR *user, const WCHAR *origin, WCHAR *out, DWORD cch)
{
#ifdef ODDL_CONSOLE
    HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
    DWORD mode;
    if (in == INVALID_HANDLE_VALUE) return FALSE;
    if (!GetConsoleMode(in, &mode)) { CloseHandle(in); return FALSE; }
    WCHAR prompt[700];
    _snwprintf(prompt, 699, L"Password for %ls at %ls: ", user, origin);
    prompt[699] = 0;
    out_write(g_err, prompt);
    SetConsoleMode(in, (mode & ~ENABLE_ECHO_INPUT) | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT);
    DWORD n = 0;
    BOOL ok = ReadConsoleW(in, out, cch - 1, &n, NULL);
    SetConsoleMode(in, mode);
    CloseHandle(in);
    out_write(g_err, L"\r\n");
    if (!ok) return FALSE;
    out[n] = 0;
    while (n && (out[n - 1] == L'\r' || out[n - 1] == L'\n')) out[--n] = 0;
    return TRUE;
#else
    (void)user; (void)origin; (void)out; (void)cch;
    return FALSE;
#endif
}

static void headless_finish(int code)
{
    g_exitCode = code;
    clear_progress();
    DestroyWindow(g_hwnd);
}

/* One updating line on the console: "Downloading  45%  3.2 MB/s" */
static void cli_progress(const WCHAR *what, int permille, BOOL withSpeed)
{
    static ULONGLONG last;
    if (!g_headless || g_cli.quiet || !g_errIsConsole) return;
    ULONGLONG now = GetTickCount64();
    if (now - last < 250 && permille < 1000) return;
    last = now;
    WCHAR line[160], spd[32] = L"";
    if (withSpeed) {
        StrFormatByteSizeW((LONGLONG)g_rateShown, spd, 32);
        wcscat(spd, L"/s");
    }
    _snwprintf(line, 159, L"\r%ls %3d%%  %ls%ls            ", what, permille / 10, spd,
               withSpeed && g_rateLimit > 0 ? L" (limited)" : L"");
    line[159] = 0;
    out_write(g_err, line);
    g_progressShown = TRUE;
}

/* Applies --category and --no-junk to the scanned list. */
static void cli_select(void)
{
    if (g_cli.haveCats) {
        for (int i = 0; i < g_nfiles; i++)
            g_files[i].checked = (g_cli.catSel[file_cat(g_files[i].rel)]) ? TRUE : FALSE;
    }
    if (g_cli.noJunk) {
        for (int i = 0; i < g_nfiles; i++)
            if (match_patterns(file_name_of(g_files[i].rel), g_junk)) g_files[i].checked = FALSE;
    }
}

static void cli_list(void)
{
    for (int i = 0; i < g_nfiles; i++) {
        if (!g_files[i].checked) continue;
        WCHAR num[32];
        _i64tow(g_files[i].size >= 0 ? g_files[i].size : -1, num, 10);
        out_write(g_out, num);
        out_write(g_out, L"\t");
        out_write(g_out, g_files[i].rel);
        out_write(g_out, L"\t");
        out_write(g_out, g_files[i].url);
        out_write(g_out, L"\r\n");
    }
}

/* Runs the next step after each phase: scan -> sizes -> (list | download) -> exit. */
static void headless_next(int was, WPARAM failed)
{
    if (g_interrupted) {
        ui_error(L"Stopped by Ctrl+C. Partial downloads are kept and resume on the next run.");
        headless_finish(5);
        return;
    }
    if (was == 1) {
        if (!g_nfiles) { ui_error(L"No files found."); headless_finish(3); return; }
        cli_select();
        int n = count_checked();
        WCHAR msg[160];
        _snwprintf(msg, 159, L"%d of %d files selected.", n, g_nfiles);
        msg[159] = 0;
        append_log(msg);
        if (!n) { ui_error(L"No files match the selection."); headless_finish(3); return; }
        if (!g_cli.noSizes) {
            start_sizing(TRUE);
            if (g_busy) return;
        }
        was = 3;
    }
    if (was == 3) {
        clear_progress();
        apply_size_filter();
        if (!count_checked()) { ui_error(L"No files match the selection."); headless_finish(3); return; }
        if (g_cli.exportFile) {
            int n = 0;
            WCHAR *t = join_urls(1, &n);
            WCHAR msg[MAX_PATH * 2 + 64];
            if (t && write_text_file(g_cli.exportFile, t, FALSE))
                _snwprintf(msg, MAX_PATH * 2 + 63, L"Exported %d URL(s) to %ls", n, g_cli.exportFile);
            else
                _snwprintf(msg, MAX_PATH * 2 + 63, L"Could not write %ls (error %lu)", g_cli.exportFile, GetLastError());
            msg[MAX_PATH * 2 + 63] = 0;
            if (t && msg[0] == L'E') append_log(msg); else ui_error(msg);
            free(t);
        }
        if (g_cli.list) { update_title(); cli_list(); headless_finish(0); return; }
        int r = start_download();
        if (r) headless_finish(r);
        return;
    }
    if (was == 2) {
        for (int i = 0; i < g_nfiles; i++) {
            if (g_files[i].state != FS_FAILED) continue;
            WCHAR st[200], ts[32], line[1400];
            lstrcpynW(st, g_files[i].status, 200);
            timestamp(ts, 32);
            _snwprintf(line, 1399, L"%ls: %ls", st, g_files[i].rel);
            line[1399] = 0;
            cli_emit(ts, line, TRUE);
        }
        headless_finish(failed ? 1 : 0);
    }
}

static BOOL WINAPI ctrl_handler(DWORD type)
{
    (void)type;
    InterlockedExchange(&g_interrupted, 1);
    InterlockedExchange(&g_cancel, 1);
    if (!g_busy) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
    return TRUE;    /* handled: let the running step stop cleanly */
}

/* Called once the (hidden) window exists. */
static void headless_start(void)
{
    if (g_cli.logFile) {
        g_logFile = CreateFileW(g_cli.logFile, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_logFile == INVALID_HANDLE_VALUE) {
            WCHAR m[MAX_PATH * 2 + 64];
            _snwprintf(m, MAX_PATH * 2 + 63, L"Can't open log file %ls (error %lu)", g_cli.logFile, GetLastError());
            m[MAX_PATH * 2 + 63] = 0;
            ui_error(m);
            headless_finish(2);
            return;
        }
        LARGE_INTEGER z; z.QuadPart = 0;
        SetFilePointerEx(g_logFile, z, NULL, FILE_END);
    }
    append_log(L"ODDL " APP_VERSION L" (command line)");
    /* all URLs: the ones on the command line, then the --input file */
    size_t len = 1;
    for (int k = 0; k < g_cli.nurls; k++) len += wcslen(g_cli.urls[k]) + 1;
    WCHAR *listText = NULL;
    int listCount = 0;
    if (g_cli.inputFile) {
        listText = read_url_list(g_cli.inputFile, &listCount);
        if (!listText) {
            WCHAR m[MAX_PATH * 2 + 64];
            _snwprintf(m, MAX_PATH * 2 + 63, L"Can't read any URLs from %ls", g_cli.inputFile);
            m[MAX_PATH * 2 + 63] = 0;
            ui_error(m);
            headless_finish(2);
            return;
        }
        len += wcslen(listText) + 1;
    }
    WCHAR *all = (WCHAR *)malloc(len * sizeof(WCHAR));
    if (!all) { free(listText); headless_finish(2); return; }
    all[0] = 0;
    for (int k = 0; k < g_cli.nurls; k++) { if (all[0]) wcscat(all, L" "); wcscat(all, g_cli.urls[k]); }
    if (listText) { if (all[0]) wcscat(all, L" "); wcscat(all, listText); free(listText); }
    if (!all[0]) { free(all); ui_error(L"No URL given. Run with --help for usage."); headless_finish(2); return; }
    WCHAR first[URL_MAX];
    {
        const WCHAR *e = all;
        while (*e && !iswspace(*e)) e++;
        size_t fl = (size_t)(e - all);
        if (fl >= URL_MAX) fl = URL_MAX - 1;
        wcsncpy(first, all, fl);
        first[fl] = 0;
    }

    if (g_cli.user) {
        WCHAR origin[512];
        if (!url_origin(first, origin, 512)) { free(all); ui_error(L"Invalid URL."); headless_finish(2); return; }
        WCHAR pass[256] = L"";
        if (g_cli.password) wcsncpy(pass, g_cli.password, 255);
        else if (!GetEnvironmentVariableW(L"ODDL_PASSWORD", pass, 256)) {
            /* same user as the saved login? use its password */
            if (!(g_credUser[0] && !_wcsicmp(origin, g_credOrigin) && !wcscmp(g_credUser, g_cli.user) && g_credPass[0])) {
                if (!prompt_password(g_cli.user, origin, pass, 256)) pass[0] = 0;
            } else {
                wcscpy(pass, g_credPass);
            }
        }
        pass[255] = 0;
        if (!pass[0]) {
            WCHAR m[600];
            _snwprintf(m, 599, L"Warning: no password for %ls. Use --password, the ODDL_PASSWORD environment "
                               L"variable, or save the login in the window.", g_cli.user);
            m[599] = 0;
            append_log(m);
        }
        wcscpy(g_credOrigin, origin);
        wcsncpy(g_credUser, g_cli.user, 255);
        g_credUser[255] = 0;
        wipe(g_credPass, sizeof(g_credPass));
        wcscpy(g_credPass, pass);
        wipe(pass, sizeof(pass));
        g_credRemember = FALSE;
    }
    SetConsoleCtrlHandler(ctrl_handler, TRUE);
    int r = start_scan_text(all);
    free(all);
    if (r) headless_finish(r);
}

/* Console setup for headless runs. oddl.exe borrows the console of the
   command prompt it was started from, if any. */
static void console_init(void)
{
#ifndef ODDL_CONSOLE
    AttachConsole(ATTACH_PARENT_PROCESS);
#endif
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    g_err = GetStdHandle(STD_ERROR_HANDLE);
    if (!g_out || g_out == INVALID_HANDLE_VALUE)
        g_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (!g_err || g_err == INVALID_HANDLE_VALUE) g_err = g_out;
    DWORD mode;
    g_errIsConsole = g_err && g_err != INVALID_HANDLE_VALUE && GetConsoleMode(g_err, &mode);
#ifndef ODDL_CONSOLE
    if (g_errIsConsole) out_write(g_err, L"\r\n");   /* the prompt has already been printed */
#endif
}

/* ======================================================================== */
/*  About window (tabs: About / How to use / Command line / More)           */
/* ======================================================================== */
enum { IDC_AB_TAB = 400, IDC_AB_TEXT, IDC_AB_MONO, IDC_AB_LINK };
enum { AB_ABOUT = 0, AB_HOWTO, AB_CMDLINE, AB_MORE, AB_COUNT };

typedef struct {
    BOOL   done;
    HWND   tab, text, mono;
    WCHAR *pages[AB_COUNT];
} AboutState;
static AboutState *g_about;

/* Edit controls need \r\n line breaks. */
static WCHAR *crlf(const WCHAR *s)
{
    size_t n = 0;
    for (const WCHAR *p = s; *p; p++) n += (*p == L'\n' && (p == s || p[-1] != L'\r')) ? 2 : 1;
    WCHAR *o = (WCHAR *)malloc((n + 1) * sizeof(WCHAR)), *q = o;
    if (!o) return NULL;
    for (const WCHAR *p = s; *p; p++) {
        if (*p == L'\n' && (p == s || p[-1] != L'\r')) *q++ = L'\r';
        *q++ = *p;
    }
    *q = 0;
    return o;
}

/* Fills the rich text area: lines become paragraphs that wrap to the full width.
   "N.  text" gets a hanging indent; lines starting with 5 spaces are indented. */
/* Fills the rich text area: lines become paragraphs that wrap to the full width.
   "N.  text" gets a hanging indent; lines starting with 5 spaces are indented.
   Built as RTF and loaded in one go, so the box never scrolls or flickers. */
static void rich_set(HWND h, const WCHAR *src)
{
    /* indent = width of "8.  " in the text font, in twips; font size in half-points */
    LOGFONTW lf;
    GetObjectW(g_font, sizeof(lf), &lf);
    HDC dc = GetDC(h);
    HGDIOBJ old = SelectObject(dc, g_font);
    SIZE sz = { 0, 0 };
    GetTextExtentPoint32W(dc, L"8.   ", 5, &sz);
    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    SelectObject(dc, old);
    ReleaseDC(h, dc);
    if (!dpi) dpi = 96;
    long ind = (long)sz.cx * 1440 / dpi;
    long fs = (long)((lf.lfHeight < 0 ? -lf.lfHeight : lf.lfHeight) * 144 / dpi);   /* half-points */
    if (fs < 12) fs = 18;

    size_t cap = wcslen(src) * 8 + 512 + wcslen(lf.lfFaceName) * 8;
    char *r = (char *)malloc(cap);
    if (!r) { SetWindowTextW(h, src); return; }
    size_t o = 0;
#define PUT(str) do { size_t l_ = strlen(str); if (o + l_ < cap) { memcpy(r + o, str, l_); o += l_; } } while (0)
    char tmp[64];
    PUT("{\\rtf1\\ansi\\deff0{\\fonttbl{\\f0 ");
    for (const WCHAR *f = lf.lfFaceName; *f; f++) {
        if (*f < 128 && *f != '\\' && *f != '{' && *f != '}' && *f != ';') { tmp[0] = (char)*f; tmp[1] = 0; }
        else wsprintfA(tmp, "\\u%d?", (int)(short)*f);
        PUT(tmp);
    }
    wsprintfA(tmp, ";}}\\f0\\fs%ld\\pard\\par", fs);   /* blank first line */
    PUT(tmp);
    for (const WCHAR *p = src; *p; ) {
        const WCHAR *e = p;
        while (*e && *e != L'\r' && *e != L'\n') e++;
        const WCHAR *q = p;
        if (e - p >= 5 && !wcsncmp(p, L"     ", 5)) {                         /* indented line */
            wsprintfA(tmp, "\\pard\\li%ld ", ind);
            q = p + 5;
        } else if (e - p >= 4 && iswdigit(p[0]) && p[1] == L'.' && p[2] == L' ' && p[3] == L' ') {   /* step */
            wsprintfA(tmp, "\\pard\\li%ld\\fi-%ld\\tx%ld %c.\\tab ", ind, ind, ind, (char)p[0]);
            q = p + 4;
        } else {
            wsprintfA(tmp, "\\pard ");
        }
        PUT(tmp);
        for (; q < e; q++) {
            WCHAR c = *q;
            if (c == L'\\' || c == L'{' || c == L'}') { tmp[0] = '\\'; tmp[1] = (char)c; tmp[2] = 0; }
            else if (c == L'\t') strcpy(tmp, "\\tab ");
            else if (c < 128) { tmp[0] = (char)c; tmp[1] = 0; }
            else wsprintfA(tmp, "\\u%d?", (int)(short)c);
            PUT(tmp);
        }
        PUT("\\par\n");
        if (!*e) break;
        if (*e == L'\r') e++;
        if (*e == L'\n') e++;
        p = e;
    }
    PUT("}");
#undef PUT
    r[o] = 0;
    SETTEXTEX st;
    st.flags = ST_DEFAULT;
    st.codepage = CP_ACP;
    SendMessageW(h, EM_SETTEXTEX, (WPARAM)&st, (LPARAM)r);
    free(r);
    POINT top = { 0, 0 };
    SendMessageW(h, EM_SETSCROLLPOS, 0, (LPARAM)&top);
}

static BOOL g_richOk;   /* Msftedit.dll (rich text) available */

static void about_select(int page)
{
    AboutState *a = g_about;
    BOOL mono = page == AB_CMDLINE;      /* fixed-width font so the option columns line up */
    HWND show = mono ? a->mono : a->text, hide = mono ? a->text : a->mono;
    const WCHAR *body = a->pages[page] ? a->pages[page] : L"";
    if (!mono && g_richOk) {
        rich_set(show, body);
    } else {
        /* a blank first line keeps the text off the top edge */
        WCHAR *t = (WCHAR *)malloc((wcslen(body) + 3) * sizeof(WCHAR));
        if (t) { wcscpy(t, L"\r\n"); wcscat(t, body); SetWindowTextW(show, t); free(t); }
        else SetWindowTextW(show, body);
        SendMessageW(show, EM_SETSEL, 0, 0);
        SendMessageW(show, EM_SCROLLCARET, 0, 0);
    }
    ShowWindow(hide, SW_HIDE);
    ShowWindow(show, SW_SHOW);
    TabCtrl_SetCurSel(a->tab, page);
}

static LRESULT CALLBACK AboutWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)lp;
        if (nh->idFrom == IDC_AB_TAB && nh->code == TCN_SELCHANGE) about_select(TabCtrl_GetCurSel(g_about->tab));
        if (nh->idFrom == IDC_AB_LINK && (nh->code == NM_CLICK || nh->code == NM_RETURN))
            ShellExecuteW(h, L"open", ((NMLINK *)lp)->item.szUrl, NULL, NULL, SW_SHOWNORMAL);
        return 0;
    }
    case WM_CTLCOLORSTATIC:          /* read-only edits: white background, like a document */
        if ((HWND)lp == g_about->text || (HWND)lp == g_about->mono) {
            SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
            SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT));
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) { g_about->done = TRUE; return 0; }
        break;
    case WM_CLOSE:
        g_about->done = TRUE;
        return 0;
    case DM_GETDEFID:
        return MAKELONG(IDOK, DC_HASDEFID);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void show_about_page(int startPage)
{
    static BOOL registered;
    if (!registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = AboutWndProc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"ODDLAboutWnd";
        wc.hIcon = g_appIcon;
        registered = RegisterClassExW(&wc) != 0;
    }

    AboutState st;
    memset(&st, 0, sizeof(st));

    /* ---- page texts ---- */
    WCHAR about[2048];
    _snwprintf(about, 2047,
        L"Author: " APP_AUTHOR L"\n"
        L"Website: " APP_WEBSITE L"\n"
        L"Version " APP_VERSION L", built " TEXT(__DATE__) L"\n\n"
        L"Finds and downloads files from web \"open directory\" listings (Apache, nginx, IIS and "
        L"similar index pages).\nNative Win32 app written in C.\n\n"
        L"Settings (%ls) are saved in:\n%ls\n\n"
        L"Please only download content you're allowed to access, and go easy on other people's servers.",
        g_portable ? L"portable mode" : L"normal mode", g_iniPath);
    about[2047] = 0;
    st.pages[AB_ABOUT] = crlf(about);

    /* One line per paragraph: the text area wraps them to the window width.
       "N.  " starts a step, 5 spaces indent a line under it (hanging indents). */
    st.pages[AB_HOWTO] = crlf(
        L"1.  Paste a folder URL (e.g. http://example.com/files/), drop a link on the window, or pick a recent one from the URL box's dropdown, and press Scan.\n"
        L"     Recursive and Max depth control how far into subfolders it goes. File types limits the list, e.g. mp4;mkv;zip (empty = all files).\n"
        L"     Exclude leaves things out, e.g. *sample*; *.nfo; extras/ (folders end with /).\n"
        L"     Several URLs separated by spaces (or a dropped .txt list) make a batch: each site is saved in its own subfolder.\n\n"
        L"2.  File sizes and dates are fetched automatically after the scan. The title bar shows how many files are checked and their total size.\n"
        L"     Click a column heading to sort; type in Search to filter the list.\n\n"
        L"3.  Choose files: tick them by hand, or use Select type \x25BE (Pictures, Videos...) and Uncheck junk (web pages, thumbs.db, temp files...). These act on the files shown, so you can search first.\n"
        L"     Size min/max unchecks files outside that range (e.g. 10M to 2G; a plain number means MB).\n\n"
        L"4.  Pick a folder in Save to, set Parallel (how many at once), and press Download checked. Free space is checked before anything starts.\n"
        L"     Speed limit caps the total speed (empty = no limit); it can be changed mid-download.\n"
        L"     Keep server dates gives files the date they have on the server.\n"
        L"     Mirror only fetches files that are new or changed since last time (by size and date), so re-running it keeps a copy up to date.\n\n"
        L"5.  Stop at any time. Partial files (.part) resume next time, and with Skip existing on, finished files are not downloaded again.\n"
        L"     Network and server errors are retried automatically (twice). If files still fail, a Retry failed button appears.\n\n"
        L"6.  Right-click a file for more: open it, show it in its folder, open its URL in your browser, copy URLs, or check/uncheck the highlighted files. Double-click a downloaded file to open it.");

    size_t cl = wcslen(g_helpText) + 1024;
    WCHAR *cmd = (WCHAR *)malloc(cl * sizeof(WCHAR));
    if (cmd) {
        _snwprintf(cmd, cl - 1,
            L"Both oddl and oddlc accept the same options.\r\n"
            L"oddlc is designed for scripting: the command prompt waits for it, output can be\r\n"
            L"redirected and exit codes work. oddl runs in the background from a prompt.\r\n"
            L"\r\n"
            L"------------------------------------------------------------------------------\r\n"
            L"\r\n%ls", g_helpText);
        cmd[cl - 1] = 0;
        st.pages[AB_CMDLINE] = cmd;
    }

    st.pages[AB_MORE] = crlf(
        L"Login...\n"
        L"     Sets a user name/password for sites that ask for one (HTTP Basic auth). It is only sent to that site. A remembered password is encrypted with Windows DPAPI.\n\n"
        L"Log \x25BE\n"
        L"     Saves or copies the log, exports URL lists (for wget -i / aria2c -i), and clears the recent URL list.\n\n"
        L"Taskbar and notifications\n"
        L"     Progress shows on the taskbar button (red if some files failed). If the window isn't in front when a download finishes, a notification pops up; click it to bring ODDL back.\n\n"
        L"Remembered settings\n"
        L"     Your settings and window position are remembered between runs.\n\n"
        L"Portable mode (e.g. on a USB stick)\n"
        L"     Put a file named oddl.ini in the same folder as oddl.exe (copy the one shown on the About tab, or create an empty one) and restart ODDL. Settings are then kept next to the exe.\n"
        L"     The folder must be writable, and saved passwords only work on the PC and Windows account that saved them. To go back, delete or rename that oddl.ini.\n\n"
        L"Shortcuts\n"
        L"     Enter = Scan,  Ctrl+C in the list = copy URLs,  Ctrl+A = highlight all,  F1 = this window,  Ctrl+Tab = next tab here.");

    /* ---- window ---- */
    int cw = S(760), chh = S(520), m = S(12);
    RECT wr = { 0, 0, cw, chh };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME;
    AdjustWindowRectEx(&wr, style, FALSE, ex);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    RECT pr;
    GetWindowRect(g_hwnd, &pr);
    int x = pr.left + ((pr.right - pr.left) - ww) / 2, y = pr.top + ((pr.bottom - pr.top) - wh) / 3;
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {                  /* keep it on screen */
        if (x + ww > mi.rcWork.right) x = mi.rcWork.right - ww;
        if (y + wh > mi.rcWork.bottom) y = mi.rcWork.bottom - wh;
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y < mi.rcWork.top) y = mi.rcWork.top;
    }
    HWND dlg = CreateWindowExW(ex, L"ODDLAboutWnd", L"About " APP_TITLE, style, x, y, ww, wh, g_hwnd, NULL,
                               GetModuleHandleW(NULL), NULL);
    if (!dlg) { for (int i = 0; i < AB_COUNT; i++) free(st.pages[i]); return; }
    g_about = &st;

    /* header: icon, name, version */
    HWND ic = mk_in(dlg, L"STATIC", L"", SS_ICON, 0, 0, m, m, S(32), S(32));
    if (g_appIcon) SendMessageW(ic, STM_SETICON, (WPARAM)g_appIcon, 0);
    HWND t1 = mk_in(dlg, L"STATIC", APP_TITLE L" (ODDL)", SS_LEFT, 0, 0, m + S(44), m, cw - 2 * m - S(44), S(18));
    if (g_fontBold) SendMessageW(t1, WM_SETFONT, (WPARAM)g_fontBold, TRUE);
    /* clickable link to the author's GitHub (SysLink control) */
    mk_in(dlg, WC_LINK, L"Version " APP_VERSION L"  \x00B7  by " APP_AUTHOR
          L"  \x00B7  <a href=\"" APP_WEBSITE L"\">github.com/UberGuidoZ</a>", WS_TABSTOP, 0, IDC_AB_LINK,
          m + S(44), m + S(18), cw - 2 * m - S(44), S(18));

    /* tabs */
    int ty = m + S(44), by = chh - m - S(26);
    st.tab = mk_in(dlg, WC_TABCONTROLW, L"", WS_TABSTOP | WS_CLIPSIBLINGS, 0, IDC_AB_TAB,
                   m, ty, cw - 2 * m, by - S(10) - ty);
    static const WCHAR *names[AB_COUNT] = { L"About", L"How to use", L"Command line", L"More" };
    for (int i = 0; i < AB_COUNT; i++) {
        TCITEMW ti;
        memset(&ti, 0, sizeof(ti));
        ti.mask = TCIF_TEXT;
        ti.pszText = (LPWSTR)names[i];
        TabCtrl_InsertItem(st.tab, i, &ti);
    }
    RECT r = { m, ty, cw - m, by - S(10) };
    TabCtrl_AdjustRect(st.tab, FALSE, &r);
    InflateRect(&r, -S(2), -S(2));
    static HMODULE richLib;
    if (!richLib) richLib = LoadLibraryW(L"Msftedit.dll");
    g_richOk = richLib != NULL;
    st.text = mk_in(dlg, g_richOk ? MSFTEDIT_CLASS : L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_TABSTOP, 0, IDC_AB_TEXT,
                    r.left, r.top, r.right - r.left, r.bottom - r.top);
    st.mono = mk_in(dlg, L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_HSCROLL | ES_AUTOHSCROLL | WS_TABSTOP,
                    0, IDC_AB_MONO, r.left, r.top, r.right - r.left, r.bottom - r.top);
    if (!st.text && g_richOk) {                 /* rich text unavailable after all: plain edit */
        g_richOk = FALSE;
        st.text = mk_in(dlg, L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_TABSTOP, 0, IDC_AB_TEXT,
                        r.left, r.top, r.right - r.left, r.bottom - r.top);
    }
    if (g_richOk) SendMessageW(st.text, EM_SETBKGNDCOLOR, 0, (LPARAM)GetSysColor(COLOR_WINDOW));
    SendMessageW(st.text, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(S(8), S(8)));
    SendMessageW(st.mono, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(S(8), S(8)));

    NONCLIENTMETRICSW ncm;
    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    LOGFONTW lf = ncm.lfMessageFont;
    wcscpy(lf.lfFaceName, L"Consolas");
    lf.lfWeight = FW_NORMAL;
    HFONT mono = CreateFontIndirectW(&lf);
    if (mono) SendMessageW(st.mono, WM_SETFONT, (WPARAM)mono, TRUE);

    mk_in(dlg, L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, IDOK, cw - m - S(88), by, S(88), S(26));

    if (startPage < 0 || startPage >= AB_COUNT) startPage = 0;
    about_select(startPage);

    EnableWindow(g_hwnd, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(GetDlgItem(dlg, IDOK));

    MSG msg;
    BOOL quit = FALSE;
    while (!st.done) {
        if (GetMessageW(&msg, NULL, 0, 0) <= 0) { quit = TRUE; break; }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && (GetKeyState(VK_CONTROL) & 0x8000) &&
            GetAncestor(msg.hwnd, GA_ROOT) == dlg) {
            int n = AB_COUNT, cur = TabCtrl_GetCurSel(st.tab);
            cur = (GetKeyState(VK_SHIFT) & 0x8000) ? (cur + n - 1) % n : (cur + 1) % n;
            about_select(cur);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }

    EnableWindow(g_hwnd, TRUE);
    DestroyWindow(dlg);
    SetActiveWindow(g_hwnd);
    g_about = NULL;
    if (mono) DeleteObject(mono);
    for (int i = 0; i < AB_COUNT; i++) free(st.pages[i]);
    if (quit) PostQuitMessage((int)msg.wParam);
}

static void show_about(void) { show_about_page(AB_ABOUT); }

/* ======================================================================== */
/*  File list: right-click menu and double-click                            */
/* ======================================================================== */
/* Where a row's file is (or would be) saved, as a normal path. Caller frees. */
static WCHAR *plain_local_path(int row)
{
    WCHAR dest[MAX_PATH * 2], full[MAX_PATH * 2];
    GetWindowTextW(g_hDest, dest, MAX_PATH * 2 - 1);
    trim_inplace(dest);
    if (!dest[0] || !GetFullPathNameW(dest, MAX_PATH * 2, full, NULL)) return NULL;
    size_t n = wcslen(full);
    while (n && full[n - 1] == L'\\') full[--n] = 0;
    return make_local_path(full, g_files[row].rel);
}

static BOOL is_file(const WCHAR *path)
{
    DWORD a = path ? GetFileAttributesW(path) : INVALID_FILE_ATTRIBUTES;
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void open_local_file(int row)
{
    WCHAR *path = plain_local_path(row);
    if (!is_file(path)) { free(path); return; }
    /* programs get a confirmation, since opening them runs them */
    const WCHAR *cat = file_cat(g_files[row].rel) < NCATS ? g_cats[file_cat(g_files[row].rel)].name : L"";
    if (!wcscmp(cat, L"Programs")) {
        WCHAR q[MAX_PATH * 2 + 160];
        _snwprintf(q, MAX_PATH * 2 + 159, L"%ls\n\nThis is a program or script, so opening it will run it. "
                                          L"Only run files you trust.\n\nRun it now?", path);
        q[MAX_PATH * 2 + 159] = 0;
        if (MessageBoxW(g_hwnd, q, APP_TITLE, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) { free(path); return; }
    }
    if ((INT_PTR)ShellExecuteW(g_hwnd, NULL, path, NULL, NULL, SW_SHOWNORMAL) <= 32)
        ShellExecuteW(g_hwnd, L"openas", path, NULL, NULL, SW_SHOWNORMAL);   /* no app for it: "Open with" */
    free(path);
}

static void show_in_folder(int row)
{
    WCHAR *path = plain_local_path(row);
    if (!path) return;
    if (is_file(path)) {
        PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path);
        if (pidl) { SHOpenFolderAndSelectItems(pidl, 0, NULL, 0); ILFree(pidl); }
    } else {
        WCHAR *slash = wcsrchr(path, L'\\');
        if (slash) *slash = 0;
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            ShellExecuteW(g_hwnd, L"open", path, NULL, NULL, SW_SHOWNORMAL);
    }
    free(path);
}

static void check_highlighted(BOOL on)
{
    int r = -1;
    while ((r = ListView_GetNextItem(g_hList, r, LVNI_SELECTED)) >= 0)
        if (row_file(r) >= 0) g_files[row_file(r)].checked = on;
    list_changed();
}

/* x, y in screen coordinates; -1, -1 when opened from the keyboard. */
static void show_list_menu(int x, int y)
{
    int firstRow = ListView_GetNextItem(g_hList, -1, LVNI_SELECTED);
    int first = row_file(firstRow);
    if (first < 0) return;
    int nsel = (int)ListView_GetSelectedCount(g_hList);
    WCHAR *path = plain_local_path(first);
    BOOL exists = is_file(path);
    free(path);

    HMENU m = CreatePopupMenu();
    WCHAR chk[64], unchk[64];
    if (nsel > 1) {
        _snwprintf(chk, 63, L"Chec&k %d highlighted", nsel);
        _snwprintf(unchk, 63, L"&Uncheck %d highlighted", nsel);
    } else {
        wcscpy(chk, L"Chec&k");
        wcscpy(unchk, L"&Uncheck");
    }
    AppendMenuW(m, MF_STRING | (exists ? 0 : MF_GRAYED), IDM_CTX_OPENFILE, L"&Open file");
    AppendMenuW(m, MF_STRING, IDM_CTX_SHOWFOLDER, L"Show in &folder");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_CTX_OPENURL, L"Open URL in &browser");
    AppendMenuW(m, MF_STRING, IDM_CTX_COPY, nsel > 1 ? L"&Copy URLs\tCtrl+C" : L"&Copy URL\tCtrl+C");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_CTX_CHECK, chk);
    AppendMenuW(m, MF_STRING, IDM_CTX_UNCHECK, unchk);
    if (exists) SetMenuDefaultItem(m, IDM_CTX_OPENFILE, FALSE);

    if (x == -1 && y == -1) {
        RECT r;
        ListView_GetItemRect(g_hList, firstRow, &r, LVIR_LABEL);
        POINT pt = { r.left, r.bottom };
        ClientToScreen(g_hList, &pt);
        x = pt.x; y = pt.y;
    }
    int cmd = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, g_hwnd, NULL);
    DestroyMenu(m);

    switch (cmd) {
    case IDM_CTX_OPENFILE:   open_local_file(first); break;
    case IDM_CTX_SHOWFOLDER: show_in_folder(first); break;
    case IDM_CTX_OPENURL:    ShellExecuteW(g_hwnd, L"open", g_files[first].url, NULL, NULL, SW_SHOWNORMAL); break;
    case IDM_CTX_COPY:       copy_selected_urls(); break;
    case IDM_CTX_CHECK:      check_highlighted(TRUE); break;
    case IDM_CTX_UNCHECK:    check_highlighted(FALSE); break;
    }
}

/* ======================================================================== */
/*  Drag and drop: drop a link from a browser (or a .url shortcut) on the window */
/* ======================================================================== */
static const GUID kIID_IUnknown    = { 0x00000000, 0x0000, 0x0000, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
static const GUID kIID_IDropTarget = { 0x00000122, 0x0000, 0x0000, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };

static BOOL data_get_text(IDataObject *d, CLIPFORMAT cf, BOOL wide, WCHAR *out, size_t cch)
{
    FORMATETC fe = { cf, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM stg;
    out[0] = 0;
    if (FAILED(d->lpVtbl->GetData(d, &fe, &stg))) return FALSE;
    void *p = GlobalLock(stg.hGlobal);
    if (p) {
        SIZE_T bytes = GlobalSize(stg.hGlobal);
        if (wide) {
            size_t n = bytes / sizeof(WCHAR);
            if (n > cch - 1) n = cch - 1;
            wcsncpy(out, (const WCHAR *)p, n);
            out[n] = 0;
        } else {
            int n = MultiByteToWideChar(CP_ACP, 0, (const char *)p, (int)strnlen((const char *)p, bytes), out, (int)cch - 1);
            out[n > 0 ? n : 0] = 0;
        }
        GlobalUnlock(stg.hGlobal);
    }
    ReleaseStgMedium(&stg);
    return out[0] != 0;
}

/* Finds a URL in dropped data: browser link formats, plain text, or a .url shortcut file. */
static BOOL dropped_url(IDataObject *d, WCHAR *url, size_t cch)
{
    static CLIPFORMAT cfUrlW, cfUrlA;
    if (!cfUrlW) cfUrlW = (CLIPFORMAT)RegisterClipboardFormatW(L"UniformResourceLocatorW");
    if (!cfUrlA) cfUrlA = (CLIPFORMAT)RegisterClipboardFormatW(L"UniformResourceLocator");
    BOOL ok = data_get_text(d, cfUrlW, TRUE, url, cch) || data_get_text(d, cfUrlA, FALSE, url, cch);
    if (!ok && data_get_text(d, CF_UNICODETEXT, TRUE, url, cch)) {
        WCHAR *nl = wcspbrk(url, L"\r\n");
        if (nl) *nl = 0;
        trim_inplace(url);
        ok = wcsstr(url, L"://") != NULL || !_wcsnicmp(url, L"www.", 4);
    }
    if (!ok) {
        FORMATETC fe = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg;
        if (SUCCEEDED(d->lpVtbl->GetData(d, &fe, &stg))) {
            WCHAR file[MAX_PATH];
            if (DragQueryFileW((HDROP)stg.hGlobal, 0, file, MAX_PATH)) {
                if (!_wcsicmp(PathFindExtensionW(file), L".url")) {             /* internet shortcut */
                    GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", url, (DWORD)cch, file);
                    ok = url[0] != 0;
                } else if (!_wcsicmp(PathFindExtensionW(file), L".txt")) {      /* a list of URLs: batch */
                    int n = 0;
                    WCHAR *list = read_url_list(file, &n);
                    if (list && wcslen(list) < cch) { wcscpy(url, list); ok = TRUE; }
                    free(list);
                }
            }
            ReleaseStgMedium(&stg);
        }
    }
    if (ok) trim_inplace(url);
    return ok && (!_wcsnicmp(url, L"http://", 7) || !_wcsnicmp(url, L"https://", 8) || !_wcsnicmp(url, L"www.", 4));   /* also covers lists */
}

static BOOL g_dropOk;

static DWORD drop_effect(DWORD allowed)
{
    if (!g_dropOk || g_busy || !IsWindowEnabled(g_hwnd)) return DROPEFFECT_NONE;
    return (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : (allowed & DROPEFFECT_COPY);
}

static HRESULT STDMETHODCALLTYPE dt_QueryInterface(IDropTarget *t, REFIID riid, void **ppv)
{
    if (!memcmp(riid, &kIID_IUnknown, sizeof(GUID)) || !memcmp(riid, &kIID_IDropTarget, sizeof(GUID))) {
        *ppv = t;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE dt_AddRef(IDropTarget *t)  { (void)t; return 2; }   /* static object */
static ULONG STDMETHODCALLTYPE dt_Release(IDropTarget *t) { (void)t; return 1; }
static HRESULT STDMETHODCALLTYPE dt_DragEnter(IDropTarget *t, IDataObject *d, DWORD keys, POINTL pt, DWORD *eff)
{
    (void)t; (void)keys; (void)pt;
    WCHAR *tmp = (WCHAR *)malloc((URLBOX_MAX + 1) * sizeof(WCHAR));
    g_dropOk = tmp && dropped_url(d, tmp, URLBOX_MAX);
    free(tmp);
    *eff = drop_effect(*eff);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dt_DragOver(IDropTarget *t, DWORD keys, POINTL pt, DWORD *eff)
{
    (void)t; (void)keys; (void)pt;
    *eff = drop_effect(*eff);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE dt_DragLeave(IDropTarget *t) { (void)t; g_dropOk = FALSE; return S_OK; }
static HRESULT STDMETHODCALLTYPE dt_Drop(IDropTarget *t, IDataObject *d, DWORD keys, POINTL pt, DWORD *eff)
{
    (void)t; (void)keys; (void)pt;
    WCHAR *url = (WCHAR *)malloc((URLBOX_MAX + 1) * sizeof(WCHAR));
    *eff = DROPEFFECT_NONE;
    if (url && !g_busy && IsWindowEnabled(g_hwnd) && dropped_url(d, url, URLBOX_MAX)) {
        *eff = drop_effect(DROPEFFECT_COPY | DROPEFFECT_LINK);
        SetWindowTextW(g_hUrl, url);
        on_url_changed();
        SetForegroundWindow(g_hwnd);
        SetFocus(g_hUrl);
        WCHAR m[URL_MAX + 64];
        if (wcschr(url, L' ')) _snwprintf(m, URL_MAX + 63, L"URL list dropped (a batch of several sites; press Enter or Scan to start)");
        else _snwprintf(m, URL_MAX + 63, L"URL dropped: %ls  (press Enter or Scan to start)", url);
        m[URL_MAX + 63] = 0;
        append_log(m);
    }
    free(url);
    g_dropOk = FALSE;
    return S_OK;
}

static IDropTargetVtbl g_dropVtbl = { dt_QueryInterface, dt_AddRef, dt_Release,
                                      dt_DragEnter, dt_DragOver, dt_DragLeave, dt_Drop };
static IDropTarget g_dropTarget = { &g_dropVtbl };

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_msgTaskbarCreated && g_msgTaskbarCreated) { tb_init(); return 0; }
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        create_controls();
        if (!g_headless) recent_load();
        apply_cli_to_controls();
        on_url_changed();
        HMENU sys = GetSystemMenu(hwnd, FALSE);
        if (sys) {
            AppendMenuW(sys, MF_SEPARATOR, 0, NULL);
            AppendMenuW(sys, MF_STRING, IDM_SYS_ABOUT, L"&About " APP_TITLE L"...\tF1");
        }
        update_ui();
        return 0;
    }

    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE && g_tbError && !g_busy) { tb_state(TBPF_NOPROGRESS); g_tbError = FALSE; }
        break;

    case WM_APP_URLPICKED:                   /* the box shows the picked text only after CBN_SELCHANGE */
        on_url_changed();
        return 0;

    case WM_CONTEXTMENU:
        if ((HWND)wp == g_hList) { show_list_menu((short)LOWORD(lp), (short)HIWORD(lp)); return 0; }
        break;

    case WM_APP_TRAY:                       /* NOTIFYICON_VERSION_4: event in LOWORD(lParam) */
        switch (LOWORD(lp)) {
        case NIN_BALLOONUSERCLICK:
        case WM_LBUTTONUP:
        case NIN_SELECT:
            bring_to_front();
            tray_remove();
            break;
        case NIN_BALLOONTIMEOUT:
            tray_remove();
            break;
        }
        return 0;

    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == IDM_SYS_ABOUT) { show_about(); return 0; }
        break;

    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) layout(LOWORD(lp), HIWORD(lp));
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mi = (MINMAXINFO *)lp;
        mi->ptMinTrackSize.x = S(1060);
        mi->ptMinTrackSize.y = S(520);
        return 0;
    }

    case DM_GETDEFID:
        if (GetFocus() == g_hSearch) return 0;     /* Enter in Search must not start a new scan */
        return MAKELONG(IDC_SCAN, DC_HASDEFID);

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_SEARCH && HIWORD(wp) == EN_CHANGE) {
            GetWindowTextW(g_hSearch, g_search, 255);
            trim_inplace(g_search);
            schedule_view();
            return 0;
        }
        if (LOWORD(wp) == IDC_URL && HIWORD(wp) == CBN_EDITCHANGE) { on_url_changed(); return 0; }
        if (LOWORD(wp) == IDC_URL && HIWORD(wp) == CBN_SELCHANGE) { PostMessageW(hwnd, WM_APP_URLPICKED, 0, 0); return 0; }
        if (LOWORD(wp) == IDC_RATE && HIWORD(wp) == EN_CHANGE) { apply_rate_limit(); schedule_title(); return 0; }
        if (LOWORD(wp) == IDC_RATEUNIT && HIWORD(wp) == CBN_SELCHANGE) { apply_rate_limit(); schedule_title(); return 0; }
        switch (LOWORD(wp)) {
        case IDOK:          /* Enter: refresh the filter in Search, otherwise Scan */
            if (GetFocus() == g_hSearch) { KillTimer(hwnd, VIEW_TIMER); rebuild_view(); schedule_title(); }
            else if (!g_busy) start_scan();
            break;
        case IDC_SCAN:      if (!g_busy) start_scan(); break;
        case IDC_STOP:      InterlockedExchange(&g_cancel, 1); append_log(L"Stopping..."); break;
        case IDC_BROWSE:    browse_dest(); break;
        case IDC_OPENDIR:   open_dest(); break;
        case IDC_RECURSIVE: update_ui(); break;
        case IDC_MIRROR:    update_ui(); break;
        case IDC_SELALL:    set_all_checks(TRUE); break;
        case IDC_SELNONE:   set_all_checks(FALSE); break;
        case IDC_SELTYPE:   if (!g_busy || g_busy == 3) show_type_menu(); break;
        case IDC_JUNK:      if (!g_busy || g_busy == 3) uncheck_junk(); break;
        case IDC_LOGMENU:   show_log_menu(); break;
        case IDC_ABOUT:     show_about(); break;
        case IDC_LOGIN:     if (!g_busy) show_login(); break;
        case IDC_CLEAR:     if (!g_busy) { clear_list(); update_ui(); } break;
        case IDC_RETRY:
            if (!g_busy) {
                SendMessageW(g_hList, WM_SETREDRAW, FALSE, 0);
                for (int i = 0; i < g_nfiles; i++) g_files[i].checked = (g_files[i].state == FS_FAILED) ? TRUE : FALSE;
                list_changed();
                SendMessageW(g_hList, WM_SETREDRAW, TRUE, 0);
                InvalidateRect(g_hList, NULL, TRUE);
                append_log(L"Retrying the failed files...");
                start_download();
            }
            break;
        case IDC_DOWNLOAD:
            if (!g_busy) start_download();
            else if (g_busy == 3) {          /* stop fetching sizes, then download */
                g_downloadAfterSizing = TRUE;
                InterlockedExchange(&g_cancel, 1);
            }
            break;
        }
        return 0;

    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)lp;
        if (nh->hwndFrom == g_hDownload && nh->code == NM_CUSTOMDRAW)
            return draw_download_outline((NMCUSTOMDRAW *)lp);
        if (nh->idFrom == IDC_LIST && nh->code == LVN_ITEMCHANGED) {
            NMLISTVIEW *lv = (NMLISTVIEW *)lp;
            if ((lv->uChanged & LVIF_STATE) && ((lv->uNewState ^ lv->uOldState) & LVIS_STATEIMAGEMASK))
                schedule_title();
            return 0;
        }
        if (nh->idFrom == IDC_LIST && nh->code == LVN_GETDISPINFOW) {
            NMLVDISPINFOW *di = (NMLVDISPINFOW *)lp;
            int idx = row_file(di->item.iItem);
            if (idx < 0) return 0;
            FileItem *f = &g_files[idx];
            if ((di->item.mask & LVIF_TEXT) && di->item.pszText && di->item.cchTextMax > 0) {
                WCHAR *t = di->item.pszText;
                int n = di->item.cchTextMax;
                t[0] = 0;
                switch (di->item.iSubItem) {
                case 0: lstrcpynW(t, f->rel, n); break;
                case 1:
                    if (f->size >= 0) StrFormatByteSizeW(f->size, t, (UINT)n);
                    else if (f->size == SIZE_UNKNOWN) lstrcpynW(t, L"?", n);
                    break;
                case 2: format_mtime(f->mtime, t, n); break;
                case 3: lstrcpynW(t, f->status, n); break;
                }
            }
            if (di->item.mask & LVIF_IMAGE) di->item.iImage = f->icon;
            if (di->item.mask & LVIF_STATE) {
                di->item.state = INDEXTOSTATEIMAGEMASK(f->checked ? 2 : 1);
                di->item.stateMask = LVIS_STATEIMAGEMASK;
            }
            return 0;
        }
        if (nh->idFrom == IDC_LIST && nh->code == NM_CLICK) {
            /* the list is virtual, so check boxes are toggled here */
            NMITEMACTIVATE *ia = (NMITEMACTIVATE *)lp;
            LVHITTESTINFO ht;
            memset(&ht, 0, sizeof(ht));
            ht.pt = ia->ptAction;
            ListView_SubItemHitTest(g_hList, &ht);
            int idx = row_file(ht.iItem);
            if (idx >= 0 && (ht.flags & LVHT_ONITEMSTATEICON)) {
                BOOL on = !g_files[idx].checked;
                BOOL inSel = (ListView_GetItemState(g_hList, ht.iItem, LVIS_SELECTED) & LVIS_SELECTED) != 0;
                if (inSel && ListView_GetSelectedCount(g_hList) > 1) check_highlighted(on);   /* like Explorer */
                else { g_files[idx].checked = on; list_changed(); }
            }
            return 0;
        }
        if (nh->idFrom == IDC_LIST && nh->code == LVN_COLUMNCLICK) {
            int c = ((NMLISTVIEW *)lp)->iSubItem;
            if (c == g_sortCol) g_sortDesc = !g_sortDesc;
            else { g_sortCol = c; g_sortDesc = (c == 1 || c == 2); }   /* biggest / newest first */
            rebuild_view();
            return 0;
        }
        if (nh->idFrom == IDC_LIST && nh->code == LVN_ODFINDITEMW) {
            /* type-ahead: jump to the next file whose name starts with what was typed */
            NMLVFINDITEMW *fi = (NMLVFINDITEMW *)lp;
            if (!(fi->lvfi.flags & (LVFI_STRING | LVFI_PARTIAL)) || !fi->lvfi.psz || !g_nview) return -1;
            size_t n = wcslen(fi->lvfi.psz);
            for (int k = 0; k < g_nview; k++) {
                int r = (fi->iStart + k) % g_nview;
                if (!_wcsnicmp(file_name_of(g_files[g_view[r]].rel), fi->lvfi.psz, n) ||
                    !_wcsnicmp(g_files[g_view[r]].rel, fi->lvfi.psz, n)) return r;
            }
            return -1;
        }
        if (nh->idFrom == IDC_LIST && nh->code == NM_DBLCLK) {
            NMITEMACTIVATE *ia = (NMITEMACTIVATE *)lp;
            LVHITTESTINFO ht;
            memset(&ht, 0, sizeof(ht));
            ht.pt = ia->ptAction;
            ListView_SubItemHitTest(g_hList, &ht);
            /* double-click on a row (not its checkbox) opens the downloaded file */
            if (row_file(ia->iItem) >= 0 && !(ht.flags & LVHT_ONITEMSTATEICON)) open_local_file(row_file(ia->iItem));
            return 0;
        }
        if (nh->idFrom == IDC_LIST && nh->code == LVN_KEYDOWN) {
            NMLVKEYDOWN *kd = (NMLVKEYDOWN *)lp;
            if (kd->wVKey == 'C' && (GetKeyState(VK_CONTROL) & 0x8000)) copy_selected_urls();
            if (kd->wVKey == VK_SPACE) {
                int fr = row_file(ListView_GetNextItem(g_hList, -1, LVNI_FOCUSED));
                if (fr >= 0) check_highlighted(!g_files[fr].checked);
            }
            if (kd->wVKey == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) ListView_SetItemState(g_hList, -1, LVIS_SELECTED, LVIS_SELECTED);
        }
        return 0;
    }

    case WM_APP_FOUND: {
        FileItem *fi = (FileItem *)lp;
        if (g_nfiles == g_capfiles) {
            int nc = g_capfiles ? g_capfiles * 2 : 256;
            FileItem *nf = (FileItem *)realloc(g_files, (size_t)nc * sizeof(FileItem));
            if (nf) g_files = nf;
            int *nv = (int *)realloc(g_view, (size_t)nc * sizeof(int));
            if (nv) g_view = nv;
            int *nr = (int *)realloc(g_rowOf, (size_t)nc * sizeof(int));
            if (nr) g_rowOf = nr;
            if (!nf || !nv || !nr) { free_payload(msg, lp); return 0; }
            g_capfiles = nc;
        }
        g_files[g_nfiles] = *fi;
        free(fi);
        FileItem *f = &g_files[g_nfiles];
        f->checked = TRUE;
        f->status[0] = 0;
        f->icon = g_headless ? 0 : icon_for(f->rel);
        g_rowOf[g_nfiles] = -1;
        if (view_match(g_nfiles)) {
            g_view[g_nview] = g_nfiles;
            g_rowOf[g_nfiles] = g_nview++;
            ListView_SetItemCountEx(g_hList, g_nview, LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
        }
        g_nfiles++;
        if (g_sortCol >= 0) schedule_view();   /* keep the chosen order while results arrive */
        if (g_nfiles == 1) update_ui();
        schedule_title();
        return 0;
    }
    case WM_APP_LOG:
        append_log((WCHAR *)lp);
        free((void *)lp);
        return 0;
    case WM_APP_STATUS:
        if (g_headless && (int)wp >= 0 && (int)wp < g_nfiles) {
            const WCHAR *t = (const WCHAR *)lp;
            /* failures are reported at the end (a failed attempt may still be retried) */
            BOOL fin = !wcsncmp(t, L"Done", 4) || !wcsncmp(t, L"Already exists", 14) || !wcsncmp(t, L"Up to date", 10);
            if (fin && g_cli.verbose) {
                WCHAR ts[32], line[1200];
                timestamp(ts, 32);
                _snwprintf(line, 1199, L"%ls: %ls", t, g_files[(int)wp].rel);
                line[1199] = 0;
                cli_emit(ts, line, FALSE);
            }
        }
        if ((int)wp >= 0 && (int)wp < g_nfiles) {
            const WCHAR *t = (const WCHAR *)lp;
            if (!wcsncmp(t, L"Done", 4))                  g_files[(int)wp].state = FS_DONE;
            else if (!wcsncmp(t, L"Already exists", 14) || !wcsncmp(t, L"Up to date", 10)) g_files[(int)wp].state = FS_SKIPPED;
            else if (!wcsncmp(t, L"Failed", 6) || !wcsncmp(t, L"Incomplete", 10)) g_files[(int)wp].state = FS_FAILED;
            else if (!wcsncmp(t, L"Retrying", 8) || !wcsncmp(t, L"Stopped", 7)) g_files[(int)wp].state = FS_NONE;
        }
        if ((int)wp >= 0 && (int)wp < g_nfiles) {
            lstrcpynW(g_files[(int)wp].status, (const WCHAR *)lp, 80);
            redraw_file((int)wp);
        }
        free((void *)lp);
        return 0;
    case WM_APP_SIZE: {
        int row = (int)wp;
        FileInfoMsg info = *(FileInfoMsg *)lp;
        free((void *)lp);
        if (row < 0 || row >= g_nfiles) return 0;
        if (info.size != SIZE_KEEP) g_files[row].size = info.size;
        if (info.mtime) g_files[row].mtime = info.mtime;
        redraw_file(row);
        schedule_title();
        return 0;
    }
    case WM_TIMER:
        if (wp == TITLE_TIMER) { KillTimer(hwnd, TITLE_TIMER); update_title(); }
        if (wp == TRAY_TIMER) tray_remove();
        if (wp == VIEW_TIMER) { KillTimer(hwnd, VIEW_TIMER); rebuild_view(); schedule_title(); }
        if (wp == RATE_TIMER) { update_title(); cli_progress(L"Downloading", g_progress, TRUE); }
        return 0;
    case WM_APP_PROGRESS:
        if (g_busy == 2 || g_busy == 3) tb_value((int)wp);
        g_progress = (int)wp;
        if (g_busy == 2) schedule_title();
        if (g_busy == 3) cli_progress(L"Getting sizes", (int)wp, FALSE);
        SendMessageW(g_hProgress, PBM_SETPOS, wp, 0);
        return 0;
    case WM_APP_DONE:
        if (g_thread) { WaitForSingleObject(g_thread, 5000); CloseHandle(g_thread); g_thread = NULL; }
    {
        int was = g_busy;
        BOOL stopped = g_cancel != 0;
        g_busy = 0;
        KillTimer(hwnd, RATE_TIMER);
        update_ui();
        /* batch: scan the next site before moving on */
        if (was == 1 && !stopped && g_queuePos + 1 < g_queueN) {
            g_queuePos++;
            if (start_scan_one(g_queuePos) == 0) return 0;
        }
        if (g_headless) { headless_next(was, wp); return 0; }
        if (g_sortCol >= 1) rebuild_view();     /* sizes, dates or statuses changed */
        if (was == 2) {
            int nf = 0;
            for (int i = 0; i < g_nfiles; i++) if (g_files[i].state == FS_FAILED) nf++;
            set_retry_visible(nf > 0);
            if (nf) {
                WCHAR m2[160];
                _snwprintf(m2, 159, L"%d file(s) failed. Click Retry failed to try them again.", nf);
                m2[159] = 0;
                append_log(m2);
            }
        }
        if (was == 1 && !stopped && g_nfiles > 0) { start_sizing(FALSE); return 0; }   /* scan done: get sizes */
        if (was == 3) apply_size_filter();
        if (was == 3 && g_downloadAfterSizing) { g_downloadAfterSizing = FALSE; start_download(); return 0; }
        g_downloadAfterSizing = FALSE;
        /* taskbar button: red if files failed (until the window is activated), otherwise cleared */
        if (was == 2 && !stopped && g_lastFailed > 0) { tb_state(TBPF_ERROR); tb_value(1000); g_tbError = TRUE; }
        else tb_state(TBPF_NOPROGRESS);
        if (GetForegroundWindow() != hwnd) {
            FlashWindow(hwnd, TRUE);
            if (was == 2 && !stopped) {
                WCHAR txt[200];
                _snwprintf(txt, 199, L"%ld downloaded, %ld skipped, %ld failed.", g_lastOk, g_lastSkipped, g_lastFailed);
                txt[199] = 0;
                notify(g_lastFailed ? L"Download finished with errors" : L"Download finished", txt, g_lastFailed > 0);
            }
        }
        return 0;
    }

    case WM_CLOSE:
        if (g_busy) {
            if (MessageBoxW(hwnd, L"A scan or download is still running. Stop it and exit?\n"
                                  L"(Partial downloads are kept and can be resumed later.)",
                            APP_TITLE, MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
            InterlockedExchange(&g_cancel, 1);
            if (g_thread) WaitForSingleObject(g_thread, 8000);
        }
        save_settings();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        RevokeDragDrop(hwnd);
        tray_remove();
        if (g_taskbar) { g_taskbar->lpVtbl->Release(g_taskbar); g_taskbar = NULL; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmd, int show)
{
    (void)hPrev; (void)cmd;
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES | ICC_UPDOWN_CLASS | ICC_TAB_CLASSES | ICC_LINK_CLASS;
    InitCommonControlsEx(&icc);
    OleInitialize(NULL);   /* COM + OLE drag and drop (single-threaded apartment) */

    InitializeCriticalSection(&g_rateLock);
    init_ini_path();
    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarButtonCreated");

    /* ---- command line ---- */
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);   /* kept for the whole run */
    WCHAR cliErr[400];
    BOOL cliOk = parse_cli(argc, argv, cliErr, 400);
    cliErr[399] = 0;
    BOOL noArgsHelp = FALSE;
#ifdef ODDL_CONSOLE
    g_headless = !g_cli.gui;
    if (cliOk && !g_cli.url && !g_cli.inputFile && !g_cli.version && !g_cli.help && !g_cli.gui) { g_cli.help = TRUE; noArgsHelp = TRUE; }
#else
    /* No arguments, or just a URL: normal window. Anything else: headless, unless --gui. */
    BOOL onlyUrl = cliOk && argc == 2 && g_cli.url;
    g_headless = !g_cli.gui && argc > 1 && !onlyUrl;
#endif
    if (g_headless || g_cli.help || g_cli.version || !cliOk) {
        console_init();
        if (!cliOk) {
            out_write(g_err, L"Error: ");
            out_write(g_err, cliErr);
            out_write(g_err, L"  (see --help)\r\n");
            return 2;   /* no dialog: it could hang a scheduled task */
        }
        if (g_cli.help || g_cli.version) {
            const WCHAR *text = g_cli.help ? g_helpText : L"ODDL (Open Directory Downloader) " APP_VERSION L" by " APP_AUTHOR L"\r\n" APP_WEBSITE L"\r\n";
            HANDLE h = g_out;
            DWORD mode;
            if (h && h != INVALID_HANDLE_VALUE && (GetConsoleMode(h, &mode) || GetFileType(h) != FILE_TYPE_UNKNOWN))
                out_write(h, text);
            else
                MessageBoxW(NULL, text, APP_TITLE, MB_ICONINFORMATION);
            return noArgsHelp ? 2 : 0;
        }
    }

    HDC dc = GetDC(NULL);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(NULL, dc);

    NONCLIENTMETRICSW ncm;
    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    ncm.lfMessageFont.lfWeight = FW_BOLD;
    g_fontBold = CreateFontIndirectW(&ncm.lfMessageFont);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"OpenDirDownloaderWnd";
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!wc.hIcon) wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    if (!wc.hIconSm) wc.hIconSm = wc.hIcon;
    g_appIcon = wc.hIcon;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, APP_TITLE, WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, S(1120), S(720), NULL, NULL, hInst, NULL);
    if (!hwnd) return 2;
    if (g_headless) {
        headless_start();            /* window stays hidden */
    } else {
        if (!restore_window(hwnd) || (show != SW_SHOWNORMAL && show != SW_SHOWDEFAULT)) ShowWindow(hwnd, show);
        UpdateWindow(hwnd);
        RegisterDragDrop(hwnd, &g_dropTarget);
    }

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_F1 && GetAncestor(m.hwnd, GA_ROOT) == hwnd) {
            show_about_page(AB_HOWTO);
            continue;
        }
        if (!IsDialogMessageW(hwnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (g_font) DeleteObject(g_font);
    if (g_fontBold) DeleteObject(g_fontBold);
    if (g_logFile != INVALID_HANDLE_VALUE) CloseHandle(g_logFile);
    OleUninitialize();
    return g_headless ? g_exitCode : (int)m.wParam;
}
