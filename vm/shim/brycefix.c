/*
 * brycefix.dll: makes "copy from the screen" behave as on Windows for Bryce.
 *
 * Bryce (2, 3D and 4) draws drop shadows and similar effects by copying the
 * pixels behind a dialog or palette from the screen (BitBlt/StretchBlt with a
 * screen DC as the source) and darkening them. Wine keeps every window's
 * pixels separately, so a screen DC only sees the empty desktop: the copy is
 * black and the "shadow" becomes a black slab.
 *
 * This DLL is loaded into Bryce through AppInit_DLLs. It patches the import
 * tables of Bryce's modules (not Wine) so that BitBlt and StretchBlt from a
 * screen DC first compose the requested area from Bryce's visible top-level
 * windows, bottom to top, the way the screen would look on Windows, and copy
 * from that. All other calls go straight to gdi32.
 *
 * Build (32-bit, like Bryce): i686-w64-mingw32-gcc -O2 -shared -s -o brycefix.dll brycefix.c -lgdi32 -luser32
 * Debug log: set BRYCEFIX_LOG=C:\path\to\file.log in the environment.
 *
 * MIT License, part of https://github.com/highda/bryce-macos-installer
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef BOOL (WINAPI *BitBlt_t)(HDC, int, int, int, int, HDC, int, int, DWORD);
typedef BOOL (WINAPI *StretchBlt_t)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD);
typedef HMODULE (WINAPI *LoadLibraryA_t)(LPCSTR);
typedef HMODULE (WINAPI *LoadLibraryW_t)(LPCWSTR);
typedef HMODULE (WINAPI *LoadLibraryExA_t)(LPCSTR, HANDLE, DWORD);
typedef HMODULE (WINAPI *LoadLibraryExW_t)(LPCWSTR, HANDLE, DWORD);
typedef FARPROC (WINAPI *GetProcAddress_t)(HMODULE, LPCSTR);

static BitBlt_t real_BitBlt;
static StretchBlt_t real_StretchBlt;
static LoadLibraryA_t real_LoadLibraryA;
static LoadLibraryW_t real_LoadLibraryW;
static LoadLibraryExA_t real_LoadLibraryExA;
static LoadLibraryExW_t real_LoadLibraryExW;
static GetProcAddress_t real_GetProcAddress;
static HMODULE self;
static FILE *logf;

/* Import table entries to replace: real function -> ours. */
struct hook { void **real; void *mine; };
static struct hook hooks[24];
static int nhooks;

static void logmsg(const char *fmt, ...)
{
    va_list ap;
    if (!logf) return;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fflush(logf);
}

/* A DC that draws on the screen itself: a display DC of the desktop (GetDC(0),
 * GetWindowDC(GetDesktopWindow())) or one from CreateDC("DISPLAY"). */
static BOOL is_screen_dc(HDC hdc)
{
    HWND w;
    if (!hdc || GetObjectType(hdc) != OBJ_DC) return FALSE;
    if (GetDeviceCaps(hdc, TECHNOLOGY) != DT_RASDISPLAY) return FALSE;
    w = WindowFromDC(hdc);
    return w == NULL || w == GetDesktopWindow();
}

#define MAX_WINDOWS 512
struct winlist { HWND w[MAX_WINDOWS]; int n; DWORD pid; };

static BOOL CALLBACK collect(HWND w, LPARAM lp)
{
    struct winlist *l = (struct winlist *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == l->pid && IsWindowVisible(w) && !IsIconic(w) && l->n < MAX_WINDOWS)
        l->w[l->n++] = w;                       /* top to bottom */
    return TRUE;
}

/* Builds the screen area (x, y, cx, cy) in a new memory DC: what the screen DC
 * gives (the desktop), then this process's visible top-level windows from the
 * bottom of the stacking order to the top, each clipped to its window shape. */
static HDC compose(HDC screen, int x, int y, int cx, int cy, HBITMAP *bmp_out, HGDIOBJ *old_out)
{
    struct winlist l;
    HDC mem;
    HBITMAP bmp;
    RECT area = { x, y, x + cx, y + cy };
    int i;

    if (cx <= 0 || cy <= 0) return NULL;
    mem = CreateCompatibleDC(screen);
    bmp = CreateCompatibleBitmap(screen, cx, cy);
    if (!mem || !bmp) { if (mem) DeleteDC(mem); if (bmp) DeleteObject(bmp); return NULL; }
    *old_out = SelectObject(mem, bmp);
    *bmp_out = bmp;
    real_BitBlt(mem, 0, 0, cx, cy, screen, x, y, SRCCOPY);

    l.n = 0;
    l.pid = GetCurrentProcessId();
    EnumWindows(collect, (LPARAM)&l);
    for (i = l.n - 1; i >= 0; i--) {
        RECT wr, hit;
        HDC wdc;
        HRGN shape;
        if (!GetWindowRect(l.w[i], &wr) || !IntersectRect(&hit, &wr, &area)) continue;
        wdc = GetWindowDC(l.w[i]);
        if (!wdc) continue;
        /* Shaped windows (SetWindowRgn): copy only their shape. The region is
         * relative to the window; move it into the memory DC's coordinates. */
        shape = CreateRectRgn(0, 0, 0, 0);
        if (GetWindowRgn(l.w[i], shape) != ERROR) {
            OffsetRgn(shape, wr.left - x, wr.top - y);
            SelectClipRgn(mem, shape);
        } else {
            SelectClipRgn(mem, NULL);
        }
        real_BitBlt(mem, wr.left - x, wr.top - y, wr.right - wr.left, wr.bottom - wr.top, wdc, 0, 0, SRCCOPY);
        SelectClipRgn(mem, NULL);
        DeleteObject(shape);
        ReleaseDC(l.w[i], wdc);
    }
    return mem;
}

static void release(HDC mem, HBITMAP bmp, HGDIOBJ old)
{
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

/* Screen DC coordinates are screen coordinates once the DC's own origin is added. */
static void to_screen(HDC hdc, int *x, int *y)
{
    POINT p = { *x, *y };
    POINT org;
    LPtoDP(hdc, &p, 1);
    if (GetDCOrgEx(hdc, &org)) { p.x += org.x; p.y += org.y; }
    *x = p.x; *y = p.y;
}

static BOOL WINAPI my_BitBlt(HDC dst, int dx, int dy, int cx, int cy, HDC src, int sx, int sy, DWORD rop)
{
    if (src && is_screen_dc(src) && cx > 0 && cy > 0) {
        HBITMAP bmp; HGDIOBJ old; HDC mem;
        int x = sx, y = sy;
        to_screen(src, &x, &y);
        mem = compose(src, x, y, cx, cy, &bmp, &old);
        if (mem) {
            BOOL r = real_BitBlt(dst, dx, dy, cx, cy, mem, 0, 0, rop);
            logmsg("BitBlt from screen %d,%d %dx%d\n", x, y, cx, cy);
            release(mem, bmp, old);
            return r;
        }
    }
    return real_BitBlt(dst, dx, dy, cx, cy, src, sx, sy, rop);
}

static BOOL WINAPI my_StretchBlt(HDC dst, int dx, int dy, int dcx, int dcy,
                                 HDC src, int sx, int sy, int scx, int scy, DWORD rop)
{
    if (src && is_screen_dc(src) && scx > 0 && scy > 0) {
        HBITMAP bmp; HGDIOBJ old; HDC mem;
        int x = sx, y = sy;
        to_screen(src, &x, &y);
        mem = compose(src, x, y, scx, scy, &bmp, &old);
        if (mem) {
            BOOL r = real_StretchBlt(dst, dx, dy, dcx, dcy, mem, 0, 0, scx, scy, rop);
            logmsg("StretchBlt from screen %d,%d %dx%d\n", x, y, scx, scy);
            release(mem, bmp, old);
            return r;
        }
    }
    return real_StretchBlt(dst, dx, dy, dcx, dcy, src, sx, sy, scx, scy, rop);
}

static void patch_module(HMODULE mod);

static HMODULE WINAPI my_LoadLibraryA(LPCSTR n) { HMODULE m = real_LoadLibraryA(n); patch_module(m); return m; }
static HMODULE WINAPI my_LoadLibraryW(LPCWSTR n) { HMODULE m = real_LoadLibraryW(n); patch_module(m); return m; }
static HMODULE WINAPI my_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl) { HMODULE m = real_LoadLibraryExA(n, f, fl); patch_module(m); return m; }
static HMODULE WINAPI my_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl) { HMODULE m = real_LoadLibraryExW(n, f, fl); patch_module(m); return m; }

static FARPROC WINAPI my_GetProcAddress(HMODULE m, LPCSTR name)
{
    FARPROC p = real_GetProcAddress(m, name);
    if ((ULONG_PTR)name > 0xffff && p) {
        int h;
        for (h = 0; h < nhooks; h++)
            if (p == (FARPROC)*hooks[h].real && hooks[h].real != (void **)&real_GetProcAddress) return (FARPROC)hooks[h].mine;
    }
    return p;
}

/* ---- Measuring (only when BRYCEFIX_LOG is set) -------------------------------
 * Records the screen-size questions Bryce asks and where it puts its top-level
 * windows: each distinct call/result once when first seen, and at exit how
 * often and until when it was repeated. Used to plan larger workspaces. */
typedef int (WINAPI *GetSystemMetrics_t)(int);
typedef BOOL (WINAPI *SystemParametersInfoA_t)(UINT, UINT, PVOID, UINT);
typedef int (WINAPI *GetDeviceCaps_t)(HDC, int);
typedef BOOL (WINAPI *GetRect_t)(HWND, LPRECT);
typedef BOOL (WINAPI *EnumDisplaySettingsA_t)(LPCSTR, DWORD, DEVMODEA *);
typedef BOOL (WINAPI *GetMonitorInfoA_t)(HMONITOR, LPMONITORINFO);
typedef HWND (WINAPI *CreateWindowExA_t)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
typedef BOOL (WINAPI *SetWindowPos_t)(HWND, HWND, int, int, int, int, UINT);
typedef BOOL (WINAPI *MoveWindow_t)(HWND, int, int, int, int, BOOL);

static GetSystemMetrics_t real_GetSystemMetrics;
static SystemParametersInfoA_t real_SystemParametersInfoA;
static GetDeviceCaps_t real_GetDeviceCaps;
static GetRect_t real_GetWindowRect, real_GetClientRect;
static EnumDisplaySettingsA_t real_EnumDisplaySettingsA;
static GetMonitorInfoA_t real_GetMonitorInfoA;
static CreateWindowExA_t real_CreateWindowExA;
static SetWindowPos_t real_SetWindowPos;
static MoveWindow_t real_MoveWindow;

#define MAX_SEEN 512
struct seen { char key[120]; DWORD first, last, count; };
static struct seen seen[MAX_SEEN];
static int nseen;
static DWORD t0;
static CRITICAL_SECTION seen_lock;

static void note(const char *fmt, ...)
{
    char key[120];
    va_list ap;
    DWORD now = GetTickCount() - t0;
    int i;
    va_start(ap, fmt);
    vsnprintf(key, sizeof(key), fmt, ap);
    va_end(ap);
    EnterCriticalSection(&seen_lock);
    for (i = 0; i < nseen && strcmp(seen[i].key, key); i++) ;
    if (i == nseen && nseen < MAX_SEEN) {
        strcpy(seen[nseen].key, key);
        seen[nseen].first = now;
        seen[nseen].count = 0;
        nseen++;
        logmsg("%6lu ms  %s\n", now, key);
    }
    if (i < nseen) { seen[i].last = now; seen[i].count++; }
    LeaveCriticalSection(&seen_lock);
}

/* Every 5 s, the summary is rewritten to <log>.summary (Bryce may be stopped
 * without a normal exit). */
static char summary_path[MAX_PATH];
static DWORD WINAPI summary_thread(LPVOID unused)
{
    for (;;) {
        FILE *f;
        int i;
        Sleep(5000);
        f = fopen(summary_path, "w");
        if (!f) continue;
        EnterCriticalSection(&seen_lock);
        fprintf(f, "calls  first_ms  last_ms  call\n");
        for (i = 0; i < nseen; i++)
            fprintf(f, "%6lu  %6lu  %6lu  %s\n", seen[i].count, seen[i].first, seen[i].last, seen[i].key);
        LeaveCriticalSection(&seen_lock);
        fclose(f);
    }
    return 0;
}

static void dump_seen(void)
{
    int i;
    logmsg("---- summary: calls, first ms, last ms ----\n");
    for (i = 0; i < nseen; i++)
        logmsg("%6lu  %6lu  %6lu  %s\n", seen[i].count, seen[i].first, seen[i].last, seen[i].key);
}

static const char *title(HWND w)
{
    static char t[48];
    t[0] = 0;
    if (w) GetWindowTextA(w, t, sizeof(t));
    return t;
}

static BOOL top_level(HWND w) { return w && !(GetWindowLongA(w, GWL_STYLE) & WS_CHILD); }

static int WINAPI my_GetSystemMetrics(int i)
{
    int r = real_GetSystemMetrics(i);
    note("GetSystemMetrics(%d) = %d", i, r);
    return r;
}

static BOOL WINAPI my_SystemParametersInfoA(UINT a, UINT b, PVOID p, UINT f)
{
    BOOL r = real_SystemParametersInfoA(a, b, p, f);
    if (a == SPI_GETWORKAREA && r && p) {
        RECT *rc = (RECT *)p;
        note("SystemParametersInfo(GETWORKAREA) = %ld,%ld-%ld,%ld", rc->left, rc->top, rc->right, rc->bottom);
    } else {
        note("SystemParametersInfo(%u)", a);
    }
    return r;
}

static int WINAPI my_GetDeviceCaps(HDC h, int i)
{
    int r = real_GetDeviceCaps(h, i);
    if (i == HORZRES || i == VERTRES || i == DESKTOPHORZRES || i == DESKTOPVERTRES || i == BITSPIXEL)
        note("GetDeviceCaps(%d) = %d", i, r);
    return r;
}

static BOOL WINAPI my_GetWindowRect(HWND w, LPRECT rc)
{
    BOOL r = real_GetWindowRect(w, rc);
    if (r && w == GetDesktopWindow())
        note("GetWindowRect(desktop) = %ld,%ld-%ld,%ld", rc->left, rc->top, rc->right, rc->bottom);
    return r;
}

static BOOL WINAPI my_GetClientRect(HWND w, LPRECT rc)
{
    BOOL r = real_GetClientRect(w, rc);
    if (r && w == GetDesktopWindow())
        note("GetClientRect(desktop) = %ld,%ld-%ld,%ld", rc->left, rc->top, rc->right, rc->bottom);
    return r;
}

static BOOL WINAPI my_EnumDisplaySettingsA(LPCSTR dev, DWORD mode, DEVMODEA *dm)
{
    BOOL r = real_EnumDisplaySettingsA(dev, mode, dm);
    note("EnumDisplaySettings(%ld) = %d %lux%lu", (long)mode, r, r ? dm->dmPelsWidth : 0, r ? dm->dmPelsHeight : 0);
    return r;
}

static BOOL WINAPI my_GetMonitorInfoA(HMONITOR m, LPMONITORINFO mi)
{
    BOOL r = real_GetMonitorInfoA(m, mi);
    if (r) note("GetMonitorInfo = monitor %ld,%ld-%ld,%ld work %ld,%ld-%ld,%ld",
                mi->rcMonitor.left, mi->rcMonitor.top, mi->rcMonitor.right, mi->rcMonitor.bottom,
                mi->rcWork.left, mi->rcWork.top, mi->rcWork.right, mi->rcWork.bottom);
    return r;
}

/* ---- Title bars ----------------------------------------------------------------
 * Bryce's main window can have a standard Windows title bar (Bryce 2; Bryce 3D
 * and 4 in "interface max" mode). With no taskbar there is nothing to bring a
 * minimised window back, and moving or resizing the main window breaks Bryce's
 * layout. So: no minimise for any window, and no maximise, restore, move or
 * size for the main (unowned) window; their title-bar buttons are removed.
 * Dialogs can still be moved; Close works as before. */
static const char guard_prop[] = "brycefix.proc";

static BOOL is_main(HWND w) { return GetWindow(w, GW_OWNER) == NULL; }

static DWORD without_boxes(HWND w, DWORD style)
{
    style &= ~WS_MINIMIZEBOX;
    if (is_main(w)) style &= ~WS_MAXIMIZEBOX;
    return style;
}

static LRESULT CALLBACK guard_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    WNDPROC old = (WNDPROC)GetPropA(w, guard_prop);
    if (msg == WM_SYSCOMMAND) {
        UINT cmd = wp & 0xFFF0;
        if (cmd == SC_MINIMIZE) return 0;
        if (is_main(w) && (cmd == SC_MAXIMIZE || cmd == SC_RESTORE || cmd == SC_MOVE || cmd == SC_SIZE)) return 0;
    } else if (msg == WM_STYLECHANGING && wp == (WPARAM)GWL_STYLE && lp) {
        STYLESTRUCT *ss = (STYLESTRUCT *)lp;
        ss->styleNew = without_boxes(w, ss->styleNew);
    } else if (msg == WM_NCDESTROY) {
        RemovePropA(w, guard_prop);
        if (old) SetWindowLongPtrA(w, GWLP_WNDPROC, (LONG_PTR)old);
    }
    return old ? CallWindowProcA(old, w, msg, wp, lp) : DefWindowProcA(w, msg, wp, lp);
}

static void guard_window(HWND w)
{
    LONG_PTR old;
    DWORD style;
    if (!w || GetPropA(w, guard_prop)) return;
    old = SetWindowLongPtrA(w, GWLP_WNDPROC, (LONG_PTR)guard_proc);
    if (!old) return;
    SetPropA(w, guard_prop, (HANDLE)old);
    style = GetWindowLongA(w, GWL_STYLE);
    if (without_boxes(w, style) != style) {
        SetWindowLongA(w, GWL_STYLE, without_boxes(w, style));
        real_SetWindowPos(w, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

static HWND WINAPI my_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int cx, int cy,
                                      HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    HWND w = real_CreateWindowExA(ex, cls, name, style, x, y, cx, cy, parent, menu, inst, param);
    if (!(style & WS_CHILD)) {
        if (logf) note("CreateWindow \"%s\" style %08lx at %d,%d %dx%d", (ULONG_PTR)name > 0xffff ? name : "", style, x, y, cx, cy);
        guard_window(w);
    }
    return w;
}

static BOOL WINAPI my_SetWindowPos(HWND w, HWND after, int x, int y, int cx, int cy, UINT f)
{
    if (logf && top_level(w)) {
        if (!(f & SWP_NOMOVE)) note("SetWindowPos \"%s\" move %d,%d", title(w), x, y);
        if (!(f & SWP_NOSIZE)) note("SetWindowPos \"%s\" size %dx%d", title(w), cx, cy);
    }
    return real_SetWindowPos(w, after, x, y, cx, cy, f);
}

static BOOL WINAPI my_MoveWindow(HWND w, int x, int y, int cx, int cy, BOOL repaint)
{
    if (logf && top_level(w)) note("MoveWindow \"%s\" %d,%d %dx%d", title(w), x, y, cx, cy);
    return real_MoveWindow(w, x, y, cx, cy, repaint);
}


static void add_hook(void **real, void *mine) { if (*real && nhooks < 24) { hooks[nhooks].real = real; hooks[nhooks].mine = mine; nhooks++; } }

/* Wine's own DLLs (and anything else in the Windows folder) are left alone:
 * only Bryce, its DLLs and plug-ins are patched. */
static BOOL in_windows_dir(HMODULE mod)
{
    char path[MAX_PATH], win[MAX_PATH];
    UINT n = GetWindowsDirectoryA(win, sizeof(win));
    if (!n || n >= sizeof(win) || !GetModuleFileNameA(mod, path, sizeof(path))) return TRUE;
    return _strnicmp(path, win, n) == 0 && (path[n] == '\\' || path[n] == 0);
}

/* Replaces the given functions in one module's import address table. */
static void patch_module(HMODULE mod)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_DATA_DIRECTORY *dir;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    int patched = 0;

    if (!mod || mod == self || in_windows_dir(mod)) return;
    dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress || !dir->Size) return;

    for (imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir->VirtualAddress); imp->Name; imp++) {
        IMAGE_THUNK_DATA *thunk = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; thunk->u1.Function; thunk++) {
            void **slot = (void **)&thunk->u1.Function;
            void *repl = NULL;
            int h;
            for (h = 0; h < nhooks && !repl; h++)
                if (*slot == *hooks[h].real) repl = hooks[h].mine;
            if (repl) {
                DWORD prot;
                if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &prot)) {
                    *slot = repl;
                    VirtualProtect(slot, sizeof(void *), prot, &prot);
                    patched++;
                }
            }
        }
    }
    if (patched) {
        char name[MAX_PATH] = "";
        GetModuleFileNameA(mod, name, sizeof(name));
        logmsg("patched %d imports in %s\n", patched, name);
    }
}

/* Patches every module loaded so far (walking the loader's module list). */
static void patch_all(void)
{
    MEMORY_BASIC_INFORMATION mbi;
    BYTE *p = NULL;
    HMODULE last = NULL;
    while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_IMAGE && mbi.AllocationBase == mbi.BaseAddress
            && (HMODULE)mbi.AllocationBase != last) {
            last = (HMODULE)mbi.AllocationBase;
            patch_module(last);
        }
        p = (BYTE *)mbi.BaseAddress + mbi.RegionSize;
        if ((ULONG_PTR)p < (ULONG_PTR)mbi.BaseAddress) break;
    }
}

/* Only act inside Bryce (AppInit_DLLs loads the DLL into every GUI program). */
static BOOL is_bryce(void)
{
    char path[MAX_PATH], *name;
    GetModuleFileNameA(NULL, path, sizeof(path));
    name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    return _strnicmp(name, "bryce", 5) == 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        HMODULE gdi = GetModuleHandleA("gdi32.dll"), k32 = GetModuleHandleA("kernel32.dll");
        char logpath[MAX_PATH];
        self = inst;
        DisableThreadLibraryCalls(inst);
        if (!is_bryce() || !gdi || !k32) return TRUE;
        if (GetEnvironmentVariableA("BRYCEFIX_LOG", logpath, sizeof(logpath))) {
            logf = fopen(logpath, "a");
            snprintf(summary_path, sizeof(summary_path), "%s.summary", logpath);
        }
        real_BitBlt = (BitBlt_t)GetProcAddress(gdi, "BitBlt");
        real_StretchBlt = (StretchBlt_t)GetProcAddress(gdi, "StretchBlt");
        real_LoadLibraryA = (LoadLibraryA_t)GetProcAddress(k32, "LoadLibraryA");
        real_LoadLibraryW = (LoadLibraryW_t)GetProcAddress(k32, "LoadLibraryW");
        real_LoadLibraryExA = (LoadLibraryExA_t)GetProcAddress(k32, "LoadLibraryExA");
        real_LoadLibraryExW = (LoadLibraryExW_t)GetProcAddress(k32, "LoadLibraryExW");
        real_GetProcAddress = (GetProcAddress_t)GetProcAddress(k32, "GetProcAddress");
        add_hook((void **)&real_BitBlt, (void *)my_BitBlt);
        add_hook((void **)&real_StretchBlt, (void *)my_StretchBlt);
        add_hook((void **)&real_LoadLibraryA, (void *)my_LoadLibraryA);
        add_hook((void **)&real_LoadLibraryW, (void *)my_LoadLibraryW);
        add_hook((void **)&real_LoadLibraryExA, (void *)my_LoadLibraryExA);
        add_hook((void **)&real_LoadLibraryExW, (void *)my_LoadLibraryExW);
        add_hook((void **)&real_GetProcAddress, (void *)my_GetProcAddress);
        {
            HMODULE u32 = GetModuleHandleA("user32.dll");
            real_CreateWindowExA = (CreateWindowExA_t)GetProcAddress(u32, "CreateWindowExA");
            real_SetWindowPos = (SetWindowPos_t)GetProcAddress(u32, "SetWindowPos");
            add_hook((void **)&real_CreateWindowExA, (void *)my_CreateWindowExA);
            if (logf) add_hook((void **)&real_SetWindowPos, (void *)my_SetWindowPos);
        }
        if (logf) {
            HMODULE u32 = GetModuleHandleA("user32.dll");
            InitializeCriticalSection(&seen_lock);
            t0 = GetTickCount();
            real_GetSystemMetrics = (GetSystemMetrics_t)GetProcAddress(u32, "GetSystemMetrics");
            real_SystemParametersInfoA = (SystemParametersInfoA_t)GetProcAddress(u32, "SystemParametersInfoA");
            real_GetDeviceCaps = (GetDeviceCaps_t)GetProcAddress(gdi, "GetDeviceCaps");
            real_GetWindowRect = (GetRect_t)GetProcAddress(u32, "GetWindowRect");
            real_GetClientRect = (GetRect_t)GetProcAddress(u32, "GetClientRect");
            real_EnumDisplaySettingsA = (EnumDisplaySettingsA_t)GetProcAddress(u32, "EnumDisplaySettingsA");
            real_GetMonitorInfoA = (GetMonitorInfoA_t)GetProcAddress(u32, "GetMonitorInfoA");

            real_MoveWindow = (MoveWindow_t)GetProcAddress(u32, "MoveWindow");
            add_hook((void **)&real_GetSystemMetrics, (void *)my_GetSystemMetrics);
            add_hook((void **)&real_SystemParametersInfoA, (void *)my_SystemParametersInfoA);
            add_hook((void **)&real_GetDeviceCaps, (void *)my_GetDeviceCaps);
            add_hook((void **)&real_GetWindowRect, (void *)my_GetWindowRect);
            add_hook((void **)&real_GetClientRect, (void *)my_GetClientRect);
            add_hook((void **)&real_EnumDisplaySettingsA, (void *)my_EnumDisplaySettingsA);
            add_hook((void **)&real_GetMonitorInfoA, (void *)my_GetMonitorInfoA);

            add_hook((void **)&real_MoveWindow, (void *)my_MoveWindow);
        }
        logmsg("brycefix loaded\n");
        patch_all();
        if (logf) CloseHandle(CreateThread(NULL, 0, summary_thread, NULL, 0, NULL));
    } else if (reason == DLL_PROCESS_DETACH && logf) {
        dump_seen();
    }
    return TRUE;
}
