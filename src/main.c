/*
 * Key Remapper - rebind any keyboard key or mouse button to another one.
 *
 * How it works:
 *  - A dedicated high-priority thread installs low-level keyboard + mouse hooks.
 *  - When a mapped key/button is pressed, the original event is swallowed and the
 *    replacement is sent with SendInput, tagged with a magic value so our own
 *    events are never remapped again (no loops, swaps like A<->B work).
 *  - The hook thread owns all remapping state; the UI talks to it only through
 *    thread messages, so a busy UI can never delay input.
 *  - Ctrl+Shift+F12 (physical keys) toggles remapping from anywhere.
 *  - Settings are saved to %APPDATA%\KeyRemapper\config.txt
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#define WINVER 0x0601
#define _WIN32_IE 0x0600
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "resource.h"

/* ------------------------------------------------------------------ IDs */

#define NUM_IDS      264          /* 0..255 = virtual keys, 256.. = mouse */
#define M_LEFT       256
#define M_RIGHT      257
#define M_MIDDLE     258
#define M_X1         259
#define M_X2         260
#define M_WHEELUP    261
#define M_WHEELDOWN  262
#define ID_DISABLED  1000         /* target: swallow the key, send nothing */

#define INJECT_MAGIC ((ULONG_PTR)0x4B524D50u) /* "KRMP" */

#define UM_CAPTURED   (WM_APP + 1)
#define UM_ENABLED    (WM_APP + 2)
#define UM_TRAY       (WM_APP + 3)
#define UM_SHOW       (WM_APP + 4)
#define UM_NEXTPACK   (WM_APP + 5)
#define HM_SETMAP     (WM_APP + 10)
#define HM_SETENABLED (WM_APP + 11)
#define HM_CAPTURE    (WM_APP + 12)
#define HM_PING       (WM_APP + 13)
#define HM_DEBUG_UNHOOK (WM_APP + 14)

#define TIMER_CAPTURE 1

enum {
    IDC_SWITCH = 1001, IDC_STATE, IDC_HINT, IDC_LIST, IDC_REMOVE, IDC_CLEAR,
    IDC_GROUP, IDC_LBL_FROM, IDC_FROM, IDC_DETECT_FROM, IDC_LBL_TO, IDC_TO,
    IDC_DETECT_TO, IDC_SAVE, IDC_CAPSTATUS, IDC_STARTUP, IDC_FOOTER
};
enum { IDM_OPEN = 2001, IDM_TOGGLE, IDM_EXIT };

static const wchar_t *CLASS_NAME = L"KeyRemapperMainWindow_v1";
static const wchar_t *RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t *RUN_VALUE = L"KeyRemapper";

typedef struct { WORD src, dst; } Mapping;

/* ------------------------------------------------- hook-thread state
 * Only ever touched on the hook thread. */
static HHOOK h_kb, h_ms;
static WORD  h_map[NUM_IDS];
static WORD  h_active[NUM_IDS];   /* target currently held down by source */
static BYTE  h_phys[NUM_IDS];     /* physical down state (non-injected) */
static BYTE  h_swallow[NUM_IDS];  /* swallow the rest of this press */
static BOOL  h_enabled;
static int   h_capture;           /* 0 = off, 1 = "from" field, 2 = "to" field */
static int   h_wheelAccum;

/* ------------------------------------------------------- UI state */
static HINSTANCE g_inst;
static volatile HWND g_hwnd;
static HWND g_list, g_from, g_to, g_switch, g_state, g_hint, g_capStatus, g_startup;
static HFONT g_font, g_fontBold;
static HBRUSH g_bgBrush;
static int g_dpi = 96;
static DWORD g_hookThreadId;
static HANDLE g_hookThread, g_hookReady;
static volatile BOOL g_hookOk;
static volatile DWORD g_hookErr;
static BOOL g_enabled = TRUE;
static BOOL g_tipShown;
static int g_capField, g_capSecs;
static BOOL g_capHighlight;
static NOTIFYICONDATAW g_nid;
static BOOL g_trayAdded;
static UINT g_taskbarCreated;
static HICON g_icoOn, g_icoOff, g_icoOnSm, g_icoOffSm;
static wchar_t g_cfgPath[MAX_PATH];

static int S(int v) { return MulDiv(v, g_dpi, 96); }

/* ============================================================ SENDING
 * The hook callbacks must answer Windows instantly, otherwise Windows silently
 * removes the hook. So callbacks never call SendInput themselves: they push the
 * events into a lock-free queue and a dedicated sender thread injects them.
 * While the queue is not empty, even unmapped events are queued (re-injected)
 * so the order of everything you press is always preserved. */

#define QSIZE 8192                     /* power of two */
static INPUT q_buf[QSIZE];
static volatile LONG q_head;           /* written only by hook thread */
static volatile LONG q_tail;           /* written only by sender thread */
static HANDLE q_event, q_thread;
static volatile LONG q_quit;

static void Q_Push(const INPUT *in)
{
    LONG h = q_head;
    if ((LONG)(h - q_tail) >= QSIZE) {         /* never expected; stay correct anyway */
        INPUT copy = *in;
        SendInput(1, &copy, sizeof copy);
        return;
    }
    q_buf[h & (QSIZE - 1)] = *in;
    MemoryBarrier();
    InterlockedExchange(&q_head, h + 1);
}
static BOOL Q_Busy(void) { return q_head != q_tail; }
static void Q_Kick(void) { if (q_event) SetEvent(q_event); }

static DWORD WINAPI SendThread(LPVOID unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    INPUT batch[64];
    for (;;) {
        WaitForSingleObject(q_event, INFINITE);
        for (;;) {
            LONG t = q_tail, h = q_head;
            if (t == h) break;
            MemoryBarrier();
            int n = 0;
            while (t + n != h && n < 64) { batch[n] = q_buf[(t + n) & (QSIZE - 1)]; n++; }
            SendInput((UINT)n, batch, sizeof(INPUT));
            InterlockedExchange(&q_tail, t + n);
        }
        if (q_quit) break;
    }
    return 0;
}

static BOOL IsExtendedVk(WORD vk)
{
    switch (vk) {
    case VK_RMENU: case VK_RCONTROL: case VK_INSERT: case VK_DELETE:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
    case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
    case VK_NUMLOCK: case VK_SNAPSHOT: case VK_DIVIDE:
    case VK_LWIN: case VK_RWIN: case VK_APPS:
    case VK_VOLUME_MUTE: case VK_VOLUME_DOWN: case VK_VOLUME_UP:
    case VK_MEDIA_NEXT_TRACK: case VK_MEDIA_PREV_TRACK: case VK_MEDIA_STOP:
    case VK_MEDIA_PLAY_PAUSE: case VK_BROWSER_BACK: case VK_BROWSER_FORWARD:
    case VK_BROWSER_REFRESH: case VK_BROWSER_STOP: case VK_BROWSER_SEARCH:
    case VK_BROWSER_FAVORITES: case VK_BROWSER_HOME: case VK_LAUNCH_MAIL:
    case VK_LAUNCH_MEDIA_SELECT: case VK_LAUNCH_APP1: case VK_LAUNCH_APP2:
        return TRUE;
    default:
        return FALSE;
    }
}

static void SendKey(WORD vk, BOOL up)
{
    INPUT in;
    ZeroMemory(&in, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwExtraInfo = INJECT_MAGIC;
    /* Fill in the scan code too: games that read raw input / scan codes
     * (Roblox included) then see a real key, not "scan code 0". */
    UINT sc = MapVirtualKeyW(vk, 4 /* MAPVK_VK_TO_VSC_EX */);
    in.ki.wScan = (WORD)(sc & 0xFF);
    DWORD f = up ? KEYEVENTF_KEYUP : 0;
    if ((sc & 0xFF00) == 0xE000 || IsExtendedVk(vk)) f |= KEYEVENTF_EXTENDEDKEY;
    in.ki.dwFlags = f;
    Q_Push(&in);
}

static void SendMouse(WORD id, BOOL up)
{
    INPUT in;
    ZeroMemory(&in, sizeof in);
    in.type = INPUT_MOUSE;
    in.mi.dwExtraInfo = INJECT_MAGIC;
    switch (id) {
    case M_LEFT:   in.mi.dwFlags = up ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_LEFTDOWN; break;
    case M_RIGHT:  in.mi.dwFlags = up ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_RIGHTDOWN; break;
    case M_MIDDLE: in.mi.dwFlags = up ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_MIDDLEDOWN; break;
    case M_X1:     in.mi.dwFlags = up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN; in.mi.mouseData = XBUTTON1; break;
    case M_X2:     in.mi.dwFlags = up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN; in.mi.mouseData = XBUTTON2; break;
    case M_WHEELUP:
        if (up) return;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL; in.mi.mouseData = WHEEL_DELTA; break;
    case M_WHEELDOWN:
        if (up) return;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL; in.mi.mouseData = (DWORD)(-WHEEL_DELTA); break;
    default: return;
    }
    Q_Push(&in);
}

static void SendTarget(WORD id, BOOL up)
{
    if (id == 0 || id == ID_DISABLED) return;
    if (id < 256) SendKey(id, up);
    else SendMouse(id, up);
}

static BOOL IsWheel(WORD id) { return id == M_WHEELUP || id == M_WHEELDOWN; }

/* ======================================================= HOOK LOGIC */

static volatile DWORD h_lastCb;        /* tick of the last hook callback */
static volatile LONG h_rehooks, h_deadFound;

static void H_ReleaseAll(void)
{
    for (int i = 0; i < NUM_IDS; i++) {
        if (h_active[i]) {
            WORD t = h_active[i];
            h_active[i] = 0;
            SendTarget(t, TRUE);
        }
    }
    Q_Kick();
}

static void H_SetEnabled(BOOL e)
{
    if (!e) H_ReleaseAll();
    h_enabled = e;
}

/* returns TRUE to swallow the original event */
static BOOL H_Down(WORD src)
{
    BOOL wasDown = h_phys[src];
    h_phys[src] = 1;

    if (h_active[src]) {                 /* auto-repeat of a mapped key */
        WORD t = h_active[src];
        if (t < 256 || IsWheel(t)) SendTarget(t, FALSE);
        return TRUE;
    }
    if (wasDown) return FALSE;           /* repeat of a press that began unmapped */
    if (!h_enabled) return FALSE;
    WORD t = h_map[src];
    if (!t) return FALSE;
    h_active[src] = t;
    SendTarget(t, FALSE);
    return TRUE;
}

static BOOL H_Up(WORD src)
{
    h_phys[src] = 0;
    WORD t = h_active[src];
    if (!t) return FALSE;                /* press was passed through: pass release too */
    h_active[src] = 0;
    SendTarget(t, TRUE);
    return TRUE;
}

static BOOL H_Process(WORD src, BOOL up)
{
    if (!up) {
        if (h_capture) {
            int field = h_capture;
            h_capture = 0;
            h_swallow[src] = 1;
            h_phys[src] = 1;
            if (g_hwnd) PostMessageW(g_hwnd, UM_CAPTURED, (WPARAM)field, (LPARAM)src);
            return TRUE;
        }
        if ((src == VK_F12 || src == VK_F11) && !h_phys[src] &&
            (h_phys[VK_LCONTROL] || h_phys[VK_RCONTROL]) &&
            (h_phys[VK_LSHIFT] || h_phys[VK_RSHIFT])) {
            h_swallow[src] = 1;
            h_phys[src] = 1;
            if (src == VK_F12) {
                H_SetEnabled(!h_enabled);
                if (g_hwnd) PostMessageW(g_hwnd, UM_ENABLED, (WPARAM)h_enabled, 0);
            } else if (g_hwnd) {
                PostMessageW(g_hwnd, UM_NEXTPACK, 0, 0);
            }
            return TRUE;
        }
        if (h_swallow[src]) return TRUE;
        return H_Down(src);
    }
    if (h_swallow[src]) {
        h_swallow[src] = 0;
        h_phys[src] = 0;
        return TRUE;
    }
    return H_Up(src);
}

static BOOL H_Wheel(WORD src, int delta)
{
    if (h_capture) {
        int field = h_capture;
        h_capture = 0;
        if (g_hwnd) PostMessageW(g_hwnd, UM_CAPTURED, (WPARAM)field, (LPARAM)src);
        return TRUE;
    }
    if (!h_enabled) return FALSE;
    WORD t = h_map[src];
    if (!t) return FALSE;

    /* precision mice send small deltas: accumulate to whole notches */
    if ((h_wheelAccum > 0) != (delta > 0)) h_wheelAccum = 0;
    h_wheelAccum += delta;
    int notches = 0;
    while (h_wheelAccum >= WHEEL_DELTA)  { h_wheelAccum -= WHEEL_DELTA; notches++; }
    while (h_wheelAccum <= -WHEEL_DELTA) { h_wheelAccum += WHEEL_DELTA; notches++; }
    if (notches > 10) notches = 10;
    for (int i = 0; i < notches; i++) {
        SendTarget(t, FALSE);
        if (!IsWheel(t)) SendTarget(t, TRUE);
    }
    return TRUE;
}

static LRESULT CALLBACK KbProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        h_lastCb = GetTickCount();
        if (k->dwExtraInfo != INJECT_MAGIC && k->vkCode > 0 && k->vkCode < 255) {
            BOOL up = (k->flags & LLKHF_UP) != 0;
            LONG before = q_head;
            BOOL swallow = H_Process((WORD)k->vkCode, up);
            if (!swallow && Q_Busy()) {
                /* something is still being sent: queue this key behind it to keep order */
                INPUT in;
                ZeroMemory(&in, sizeof in);
                in.type = INPUT_KEYBOARD;
                in.ki.wVk = (WORD)k->vkCode;
                in.ki.wScan = (WORD)k->scanCode;
                in.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | ((k->flags & LLKHF_EXTENDED) ? KEYEVENTF_EXTENDEDKEY : 0);
                in.ki.dwExtraInfo = INJECT_MAGIC;
                Q_Push(&in);
                swallow = TRUE;
            }
            if (q_head != before) Q_Kick();
            if (swallow) return 1;
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static LRESULT CALLBACK MsProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        h_lastCb = GetTickCount();
        if (wp == WM_MOUSEMOVE) return CallNextHookEx(NULL, code, wp, lp);   /* fast path */
        const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
        if (m->dwExtraInfo != INJECT_MAGIC) {
            WORD src = 0; BOOL up = FALSE, swallow = FALSE, known = TRUE;
            DWORD replayFlags = 0, replayData = 0;
            LONG before = q_head;
            switch (wp) {
            case WM_LBUTTONDOWN: src = M_LEFT;   replayFlags = MOUSEEVENTF_LEFTDOWN; break;
            case WM_LBUTTONUP:   src = M_LEFT;   up = TRUE; replayFlags = MOUSEEVENTF_LEFTUP; break;
            case WM_RBUTTONDOWN: src = M_RIGHT;  replayFlags = MOUSEEVENTF_RIGHTDOWN; break;
            case WM_RBUTTONUP:   src = M_RIGHT;  up = TRUE; replayFlags = MOUSEEVENTF_RIGHTUP; break;
            case WM_MBUTTONDOWN: src = M_MIDDLE; replayFlags = MOUSEEVENTF_MIDDLEDOWN; break;
            case WM_MBUTTONUP:   src = M_MIDDLE; up = TRUE; replayFlags = MOUSEEVENTF_MIDDLEUP; break;
            case WM_XBUTTONDOWN:
            case WM_XBUTTONUP:
                src = (HIWORD(m->mouseData) == XBUTTON1) ? M_X1 : M_X2;
                up = (wp == WM_XBUTTONUP);
                replayFlags = up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
                replayData = HIWORD(m->mouseData);
                break;
            case WM_MOUSEWHEEL: {
                int d = (short)HIWORD(m->mouseData);
                replayFlags = MOUSEEVENTF_WHEEL; replayData = (DWORD)d;
                if (d != 0) swallow = H_Wheel(d > 0 ? M_WHEELUP : M_WHEELDOWN, d);
                break;
            }
            case WM_MOUSEHWHEEL:
                replayFlags = MOUSEEVENTF_HWHEEL; replayData = (DWORD)(int)(short)HIWORD(m->mouseData);
                break;
            default: known = FALSE; break;
            }
            if (src) swallow = H_Process(src, up);
            if (!swallow && known && Q_Busy()) {
                INPUT in;
                ZeroMemory(&in, sizeof in);
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = replayFlags;
                in.mi.mouseData = replayData;
                in.mi.dwExtraInfo = INJECT_MAGIC;
                Q_Push(&in);
                swallow = TRUE;
            }
            if (q_head != before) Q_Kick();
            if (swallow) return 1;
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

/* Re-attach both hooks without any gap: install the new one first, then drop
 * the old one. Repairs the hook if Windows ever removed it silently. */
static void H_Rehook(void)
{
    HINSTANCE hi = GetModuleHandleW(NULL);
    HHOOK nk = SetWindowsHookExW(WH_KEYBOARD_LL, KbProc, hi, 0);
    if (nk) { if (h_kb) UnhookWindowsHookEx(h_kb); h_kb = nk; }
    HHOOK nm = SetWindowsHookExW(WH_MOUSE_LL, MsProc, hi, 0);
    if (nm) { if (h_ms) UnhookWindowsHookEx(h_ms); h_ms = nm; }
    InterlockedIncrement(&h_rehooks);
}

static void H_Health(void)
{
    LASTINPUTINFO li;
    li.cbSize = sizeof li;
    if (GetLastInputInfo(&li) && (LONG)(li.dwTime - h_lastCb) > 1000) {
        /* input happened that our hooks never saw (hook was removed, or an
         * admin window / lock screen had it): forget held state so nothing sticks */
        H_ReleaseAll();
        memset(h_phys, 0, sizeof h_phys);
        memset(h_swallow, 0, sizeof h_swallow);
        h_wheelAccum = 0;
        h_lastCb = GetTickCount();
        InterlockedIncrement(&h_deadFound);
    }
    H_Rehook();
}

static DWORD WINAPI HookThread(LPVOID unused)
{
    (void)unused;
    MSG msg;
    PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE); /* create queue */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    q_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    q_thread = CreateThread(NULL, 0, SendThread, NULL, 0, NULL);

    HINSTANCE hi = GetModuleHandleW(NULL);
    h_lastCb = GetTickCount();
    h_kb = SetWindowsHookExW(WH_KEYBOARD_LL, KbProc, hi, 0);
    if (!h_kb) g_hookErr = GetLastError();
    h_ms = SetWindowsHookExW(WH_MOUSE_LL, MsProc, hi, 0);
    if (!h_ms && !g_hookErr) g_hookErr = GetLastError();
    g_hookOk = (h_kb != NULL && h_ms != NULL && q_event != NULL && q_thread != NULL);
    SetEvent(g_hookReady);

    UINT_PTR timer = SetTimer(NULL, 0, 2000, NULL);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        switch (msg.message) {
        case WM_TIMER:      H_Health(); break;
        case HM_SETMAP: {
            WORD *m = (WORD *)msg.lParam;
            if (m) { memcpy(h_map, m, sizeof h_map); free(m); }
            break;
        }
        case HM_SETENABLED: H_SetEnabled(msg.wParam != 0); break;
        case HM_CAPTURE:    h_capture = (int)msg.wParam; break;
        case HM_PING:       if (msg.lParam) SetEvent((HANDLE)msg.lParam); break;
        case HM_DEBUG_UNHOOK:   /* self-test only: simulate Windows removing the hooks */
            if (h_kb) UnhookWindowsHookEx(h_kb);
            if (h_ms) UnhookWindowsHookEx(h_ms);
            break;
        default: break;
        }
    }
    if (timer) KillTimer(NULL, timer);
    H_ReleaseAll();
    if (h_kb) UnhookWindowsHookEx(h_kb);
    if (h_ms) UnhookWindowsHookEx(h_ms);
    h_kb = h_ms = NULL;
    InterlockedExchange(&q_quit, 1);
    Q_Kick();
    if (q_thread) WaitForSingleObject(q_thread, 1000);
    return 0;
}

/* ========================================================= KEY NAMES */

typedef struct { WORD id; const wchar_t *name; } KeyDef;
static const KeyDef kNamed[] = {
    {M_LEFT, L"Mouse: Left Click"}, {M_RIGHT, L"Mouse: Right Click"},
    {M_MIDDLE, L"Mouse: Middle Click (wheel press)"},
    {M_X1, L"Mouse: Back (side button)"}, {M_X2, L"Mouse: Forward (side button)"},
    {M_WHEELUP, L"Mouse: Wheel Up"}, {M_WHEELDOWN, L"Mouse: Wheel Down"},
    {VK_ESCAPE, L"Esc"}, {VK_TAB, L"Tab"}, {VK_CAPITAL, L"Caps Lock"},
    {VK_LSHIFT, L"Left Shift"}, {VK_RSHIFT, L"Right Shift"},
    {VK_LCONTROL, L"Left Ctrl"}, {VK_RCONTROL, L"Right Ctrl"},
    {VK_LMENU, L"Left Alt"}, {VK_RMENU, L"Right Alt / AltGr"},
    {VK_LWIN, L"Left Windows"}, {VK_RWIN, L"Right Windows"}, {VK_APPS, L"Menu key"},
    {VK_SPACE, L"Space"}, {VK_RETURN, L"Enter"}, {VK_BACK, L"Backspace"},
    {VK_INSERT, L"Insert"}, {VK_DELETE, L"Delete"}, {VK_HOME, L"Home"}, {VK_END, L"End"},
    {VK_PRIOR, L"Page Up"}, {VK_NEXT, L"Page Down"},
    {VK_UP, L"Arrow Up"}, {VK_DOWN, L"Arrow Down"}, {VK_LEFT, L"Arrow Left"}, {VK_RIGHT, L"Arrow Right"},
    {VK_SNAPSHOT, L"Print Screen"}, {VK_SCROLL, L"Scroll Lock"}, {VK_PAUSE, L"Pause"},
    {VK_NUMLOCK, L"Num Lock"},
    {VK_MULTIPLY, L"Numpad *"}, {VK_ADD, L"Numpad +"}, {VK_SUBTRACT, L"Numpad -"},
    {VK_DECIMAL, L"Numpad ."}, {VK_DIVIDE, L"Numpad /"}, {VK_CLEAR, L"Numpad 5 (Num Lock off)"},
    {VK_VOLUME_MUTE, L"Media: Mute"}, {VK_VOLUME_DOWN, L"Media: Volume Down"},
    {VK_VOLUME_UP, L"Media: Volume Up"}, {VK_MEDIA_PLAY_PAUSE, L"Media: Play / Pause"},
    {VK_MEDIA_NEXT_TRACK, L"Media: Next Track"}, {VK_MEDIA_PREV_TRACK, L"Media: Previous Track"},
    {VK_MEDIA_STOP, L"Media: Stop"},
    {VK_BROWSER_BACK, L"Browser Back"}, {VK_BROWSER_FORWARD, L"Browser Forward"},
    {VK_BROWSER_REFRESH, L"Browser Refresh"}, {VK_BROWSER_HOME, L"Browser Home"},
    {VK_LAUNCH_MAIL, L"Launch Mail"}, {VK_LAUNCH_APP2, L"Launch Calculator"},
};
#define NAMED_COUNT ((int)(sizeof kNamed / sizeof kNamed[0]))

static const WORD kOem[] = {
    VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS, VK_OEM_PERIOD, VK_OEM_2,
    VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_OEM_8, VK_OEM_102
};

static void KeyName(WORD id, wchar_t *buf, int n)
{
    if (id == ID_DISABLED) { wcsncpy(buf, L"Nothing (disable it)", n); buf[n - 1] = 0; return; }
    for (int i = 0; i < NAMED_COUNT; i++)
        if (kNamed[i].id == id) { wcsncpy(buf, kNamed[i].name, n); buf[n - 1] = 0; return; }
    if ((id >= 'A' && id <= 'Z') || (id >= '0' && id <= '9')) { swprintf(buf, n, L"%lc", (wchar_t)id); return; }
    if (id >= VK_F1 && id <= VK_F24) { swprintf(buf, n, L"F%d", id - VK_F1 + 1); return; }
    if (id >= VK_NUMPAD0 && id <= VK_NUMPAD9) { swprintf(buf, n, L"Numpad %d", id - VK_NUMPAD0); return; }
    if (id < 256) {
        /* punctuation keys depend on the keyboard layout (e.g. Swiss: Ü, Ö, Ä, $) */
        UINT ch = MapVirtualKeyW(id, 2 /* MAPVK_VK_TO_CHAR */) & 0xFFFF;
        if (ch >= 0x20) {
            wchar_t c = (wchar_t)ch;
            CharUpperBuffW(&c, 1);
            swprintf(buf, n, L"%lc  key", c);
            return;
        }
        UINT sc = MapVirtualKeyW(id, 0 /* MAPVK_VK_TO_VSC */);
        if (sc) {
            LONG lp = (LONG)(sc << 16);
            if (IsExtendedVk(id)) lp |= (1 << 24);
            wchar_t tmp[64];
            if (GetKeyNameTextW(lp, tmp, 64) > 0) { swprintf(buf, n, L"%ls", tmp); return; }
        }
    }
    swprintf(buf, n, L"Key code %u", (unsigned)id);
}

static WORD g_order[400];
static int g_orderN;

static void OrderAdd(WORD id) { if (g_orderN < (int)(sizeof g_order / sizeof g_order[0])) g_order[g_orderN++] = id; }

static void BuildOrder(void)
{
    g_orderN = 0;
    for (WORD m = M_LEFT; m <= M_WHEELDOWN; m++) OrderAdd(m);
    for (WORD c = 'A'; c <= 'Z'; c++) OrderAdd(c);
    for (WORD c = '0'; c <= '9'; c++) OrderAdd(c);
    for (WORD f = VK_F1; f <= VK_F12; f++) OrderAdd(f);
    for (int i = 0; i < NAMED_COUNT; i++) {
        WORD id = kNamed[i].id;
        if (id >= 256) continue;
        if (id == VK_MULTIPLY) {                         /* numpad block */
            for (WORD np = VK_NUMPAD0; np <= VK_NUMPAD9; np++) OrderAdd(np);
        }
        if (id == VK_VOLUME_MUTE) {                      /* before media: punctuation + F13-24 */
            for (size_t k = 0; k < sizeof kOem / sizeof kOem[0]; k++) OrderAdd(kOem[k]);
            for (WORD f = VK_F13; f <= VK_F24; f++) OrderAdd(f);
        }
        OrderAdd(id);
    }
}

/* ================================================= KEYBIND PACKS + CONFIG */

#define MAX_PACKS 64
#define NAME_LEN  48

typedef struct {
    wchar_t name[NAME_LEN];
    wchar_t app[MAX_PATH];        /* lower-case .exe name for auto-switch, "" = off */
    Mapping maps[NUM_IDS];
    int count;
} Pack;

static Pack g_packs[MAX_PACKS];
static int g_packCount;
static int g_active;              /* pack currently remapping */
static int g_manual;              /* pack chosen by the user (auto-switch returns here) */
#define CUR (&g_packs[g_active])

enum {
    IDC_PACK = 1101, IDC_LBL_PACK, IDC_NEWPACK, IDC_RENAMEPACK, IDC_DELPACK,
    IDC_LBL_AUTO, IDC_AUTOTEXT, IDC_LINK
};
#define IDM_PACK_BASE  3000
#define IDM_LINK_NONE  3100
#define IDM_LINK_BASE  3200
#define MAX_LINK_APPS  60

static HWND g_packCombo, g_autoText;
static HWINEVENTHOOK g_fgHook;

static BOOL ValidSrc(int id) { return (id > 0 && id < 255) || (id >= M_LEFT && id <= M_WHEELDOWN); }
static BOOL ValidDst(int id) { return ValidSrc(id) || id == ID_DISABLED; }

static int FindMap(const Pack *p, WORD src)
{
    for (int i = 0; i < p->count; i++) if (p->maps[i].src == src) return i;
    return -1;
}

static int FindPackByName(const wchar_t *name, int except)
{
    for (int i = 0; i < g_packCount; i++)
        if (i != except && _wcsicmp(g_packs[i].name, name) == 0) return i;
    return -1;
}

static void TrimW(wchar_t *s)
{
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'\t')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == L' ' || s[i] == L'\t') i++;
    if (i) memmove(s, s + i, (wcslen(s + i) + 1) * sizeof(wchar_t));
}

/* makes `name` unique among packs (adds " 2", " 3", ...) */
static void MakeUnique(wchar_t *name, int except)
{
    if (FindPackByName(name, except) < 0) return;
    wchar_t base[NAME_LEN];
    wcsncpy(base, name, NAME_LEN - 6); base[NAME_LEN - 6] = 0;
    for (int n = 2; n < 1000; n++) {
        swprintf(name, NAME_LEN, L"%ls %d", base, n);
        if (FindPackByName(name, except) < 0) return;
    }
}

static Pack *AddPack(const wchar_t *name)
{
    if (g_packCount >= MAX_PACKS) return NULL;
    Pack *p = &g_packs[g_packCount];
    ZeroMemory(p, sizeof *p);
    wcsncpy(p->name, name, NAME_LEN - 1);
    TrimW(p->name);
    if (!p->name[0]) wcscpy(p->name, L"Pack");
    MakeUnique(p->name, g_packCount);
    g_packCount++;
    return p;
}

static void InitConfigPath(void)
{
    wchar_t dir[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, dir))) {
        wcsncat(dir, L"\\KeyRemapper", MAX_PATH - wcslen(dir) - 1);
        CreateDirectoryW(dir, NULL);
    } else {
        GetModuleFileNameW(NULL, dir, MAX_PATH);
        wchar_t *slash = wcsrchr(dir, L'\\');
        if (slash) *slash = 0;
    }
    swprintf(g_cfgPath, MAX_PATH, L"%ls\\config.txt", dir);
}

static void LoadConfig(void)
{
    FILE *f = _wfopen(g_cfgPath, L"rb");
    int active = 0;
    if (f) {
        char line[2048];
        Pack *p = NULL;
        BOOL first = TRUE;
        while (fgets(line, sizeof line, f)) {
            char *s = line;
            if (first && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s += 3;
            first = FALSE;
            size_t n = strlen(s);
            while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
            int a = 0, b = 0;
            if (strncmp(s, "profile=", 8) == 0) {
                wchar_t nm[NAME_LEN] = L"";
                if (!MultiByteToWideChar(CP_UTF8, 0, s + 8, -1, nm, NAME_LEN)) nm[0] = 0;
                nm[NAME_LEN - 1] = 0;
                p = AddPack(nm);
            } else if (strncmp(s, "app=", 4) == 0) {
                if (p && !MultiByteToWideChar(CP_UTF8, 0, s + 4, -1, p->app, MAX_PATH)) p->app[0] = 0;
                if (p) { p->app[MAX_PATH - 1] = 0; CharLowerW(p->app); }
            } else if (sscanf(s, "map=%d,%d", &a, &b) == 2) {
                if (!p) p = AddPack(L"Default");      /* settings from the first version */
                if (p && ValidSrc(a) && ValidDst(b) && a != b && p->count < NUM_IDS && FindMap(p, (WORD)a) < 0) {
                    p->maps[p->count].src = (WORD)a;
                    p->maps[p->count].dst = (WORD)b;
                    p->count++;
                }
            } else if (sscanf(s, "enabled=%d", &a) == 1) {
                g_enabled = (a != 0);
            } else if (sscanf(s, "tipshown=%d", &a) == 1) {
                g_tipShown = (a != 0);
            } else if (sscanf(s, "active=%d", &a) == 1) {
                active = a;
            }
        }
        fclose(f);
    }
    if (g_packCount == 0) AddPack(L"Default");
    if (active < 0 || active >= g_packCount) active = 0;
    g_active = g_manual = active;
}

static void SaveConfig(void)
{
    wchar_t tmp[MAX_PATH + 8];
    swprintf(tmp, MAX_PATH + 8, L"%ls.tmp", g_cfgPath);
    FILE *f = _wfopen(tmp, L"wb");
    if (!f) return;
    fprintf(f, "# Key Remapper settings\nenabled=%d\ntipshown=%d\nactive=%d\n",
            g_enabled ? 1 : 0, g_tipShown ? 1 : 0, g_manual);
    for (int k = 0; k < g_packCount; k++) {
        const Pack *p = &g_packs[k];
        char u[MAX_PATH * 3];
        WideCharToMultiByte(CP_UTF8, 0, p->name, -1, u, sizeof u, NULL, NULL);
        fprintf(f, "\nprofile=%s\n", u);
        if (p->app[0]) {
            WideCharToMultiByte(CP_UTF8, 0, p->app, -1, u, sizeof u, NULL, NULL);
            fprintf(f, "app=%s\n", u);
        }
        for (int i = 0; i < p->count; i++) fprintf(f, "map=%d,%d\n", p->maps[i].src, p->maps[i].dst);
    }
    BOOL ok = (fflush(f) == 0);
    fclose(f);
    if (ok) MoveFileExW(tmp, g_cfgPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    else DeleteFileW(tmp);
}

static void PushMap(void)
{
    WORD *m = (WORD *)calloc(NUM_IDS, sizeof(WORD));
    if (!m) return;
    const Pack *p = CUR;
    for (int i = 0; i < p->count; i++) m[p->maps[i].src] = p->maps[i].dst;
    if (!g_hookThreadId || !PostThreadMessageW(g_hookThreadId, HM_SETMAP, 0, (LPARAM)m)) free(m);
}

/* ------------------------------------------------ start with Windows */

static BOOL StartupIsOn(void)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return FALSE;
    LONG r = RegQueryValueExW(k, RUN_VALUE, NULL, NULL, NULL, NULL);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static BOOL StartupSet(BOOL on)
{
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS)
        return FALSE;
    LONG r;
    if (on) {
        wchar_t exe[MAX_PATH], cmd[MAX_PATH + 16];
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        swprintf(cmd, MAX_PATH + 16, L"\"%ls\" /tray", exe);
        r = RegSetValueExW(k, RUN_VALUE, 0, REG_SZ, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, RUN_VALUE);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

/* ============================================================== TRAY */

static void TrayFill(void)
{
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = UM_TRAY;
    g_nid.hIcon = g_enabled ? g_icoOnSm : g_icoOffSm;
    swprintf(g_nid.szTip, 128, L"Key Remapper \x2014 %ls\nPack: %ls", g_enabled ? L"ON" : L"OFF", CUR->name);
}

static void TrayAdd(void)
{
    if (!g_hwnd) return;
    TrayFill();
    if (g_trayAdded) { Shell_NotifyIconW(NIM_MODIFY, &g_nid); return; }
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void TrayUpdate(void)
{
    if (!g_trayAdded) { TrayAdd(); return; }
    TrayFill();
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void TrayBalloon(const wchar_t *title, const wchar_t *text)
{
    if (!g_trayAdded) return;
    TrayFill();
    g_nid.uFlags |= NIF_INFO;
    wcsncpy(g_nid.szInfoTitle, title, 63); g_nid.szInfoTitle[63] = 0;
    wcsncpy(g_nid.szInfo, text, 255); g_nid.szInfo[255] = 0;
    g_nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    g_nid.uFlags &= ~NIF_INFO;
}

/* ======================================================= TEXT INPUT BOX */

static wchar_t *g_ibBuf;
static int g_ibCap, g_ibResult;
static HWND g_ibEdit;

static LRESULT CALLBACK InputProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            wchar_t t[NAME_LEN];
            GetWindowTextW(g_ibEdit, t, NAME_LEN);
            TrimW(t);
            if (!t[0]) { MessageBeep(MB_ICONWARNING); SetFocus(g_ibEdit); return 0; }
            wcsncpy(g_ibBuf, t, (size_t)g_ibCap - 1);
            g_ibBuf[g_ibCap - 1] = 0;
            g_ibResult = 1;
            DestroyWindow(h);
        } else if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(h);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
        return (LRESULT)g_bgBrush;
    default:
        break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static BOOL InputBox(HWND owner, const wchar_t *title, const wchar_t *prompt, wchar_t *buf, int cap)
{
    static BOOL registered;
    if (!registered) {
        WNDCLASSEXW wc;
        ZeroMemory(&wc, sizeof wc);
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = InputProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = L"KeyRemapperInput";
        registered = RegisterClassExW(&wc) != 0;
        if (!registered) return FALSE;
    }
    g_ibBuf = buf; g_ibCap = cap; g_ibResult = 0;

    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT r = {0, 0, S(340), S(122)};
    AdjustWindowRectEx(&r, style, FALSE, WS_EX_DLGMODALFRAME);
    RECT orc; GetWindowRect(owner, &orc);
    int w = r.right - r.left, h = r.bottom - r.top;
    int x = orc.left + ((orc.right - orc.left) - w) / 2, y = orc.top + S(120);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, L"KeyRemapperInput", title, style,
                               x, y, w, h, owner, NULL, g_inst, NULL);
    if (!dlg) return FALSE;
    HWND st = CreateWindowExW(0, L"STATIC", prompt, WS_CHILD | WS_VISIBLE | SS_LEFT,
                              S(16), S(14), S(308), S(20), dlg, NULL, g_inst, NULL);
    g_ibEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", buf, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                               S(16), S(38), S(308), S(26), dlg, (HMENU)100, g_inst, NULL);
    HWND ok = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                              S(152), S(80), S(82), S(28), dlg, (HMENU)IDOK, g_inst, NULL);
    HWND ca = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                              S(242), S(80), S(82), S(28), dlg, (HMENU)IDCANCEL, g_inst, NULL);
    HWND all[4] = {st, g_ibEdit, ok, ca};
    for (int i = 0; i < 4; i++) if (all[i]) SendMessageW(all[i], WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_ibEdit, EM_LIMITTEXT, NAME_LEN - 1, 0);
    SendMessageW(g_ibEdit, EM_SETSEL, 0, -1);

    EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    SetFocus(g_ibEdit);
    MSG msg;
    BOOL quit = FALSE;
    while (IsWindow(dlg)) {
        BOOL got = GetMessageW(&msg, NULL, 0, 0);
        if (got <= 0) { quit = TRUE; break; }
        if (!IsDialogMessageW(dlg, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    EnableWindow(owner, TRUE);
    if (IsWindow(dlg)) DestroyWindow(dlg);
    SetForegroundWindow(owner);
    if (quit) PostQuitMessage((int)msg.wParam);
    return g_ibResult != 0;
}

/* ================================================================ UI */

static void AddComboItem(HWND c, WORD id)
{
    wchar_t name[96];
    KeyName(id, name, 96);
    LRESULT i = SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)name);
    if (i >= 0) SendMessageW(c, CB_SETITEMDATA, (WPARAM)i, (LPARAM)id);
}

static void SelectComboId(HWND c, WORD id)
{
    int n = (int)SendMessageW(c, CB_GETCOUNT, 0, 0);
    for (int i = 0; i < n; i++) {
        if ((WORD)SendMessageW(c, CB_GETITEMDATA, (WPARAM)i, 0) == id) {
            SendMessageW(c, CB_SETCURSEL, (WPARAM)i, 0);
            return;
        }
    }
    AddComboItem(c, id);
    SendMessageW(c, CB_SETCURSEL, (WPARAM)(SendMessageW(c, CB_GETCOUNT, 0, 0) - 1), 0);
}

static int ComboId(HWND c)
{
    LRESULT i = SendMessageW(c, CB_GETCURSEL, 0, 0);
    if (i == CB_ERR) return -1;
    return (int)(WORD)SendMessageW(c, CB_GETITEMDATA, (WPARAM)i, 0);
}

static void SetCapStatus(const wchar_t *text, BOOL highlight)
{
    g_capHighlight = highlight;
    SetWindowTextW(g_capStatus, text);
    InvalidateRect(g_capStatus, NULL, TRUE);
}

static void UpdateStatus(void)
{
    SetWindowTextW(g_state, g_enabled ? L"Remapping is ON" : L"Remapping is OFF");
    wchar_t hint[200];
    int c = CUR->count;
    swprintf(hint, 200, L"%d keybind%ls   \x2022   Ctrl+Shift+F12 on/off   \x2022   Ctrl+Shift+F11 next pack",
             c, c == 1 ? L"" : L"s");
    SetWindowTextW(g_hint, hint);
    InvalidateRect(g_switch, NULL, FALSE);
    if (g_hwnd) {
        wchar_t title[NAME_LEN + 32];
        swprintf(title, NAME_LEN + 32, L"Key Remapper \x2014 %ls", CUR->name);
        SetWindowTextW(g_hwnd, title);
        SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)(g_enabled ? g_icoOn : g_icoOff));
        SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)(g_enabled ? g_icoOnSm : g_icoOffSm));
    }
    TrayUpdate();
}

static void RefreshPackUI(void)
{
    if (!g_packCombo) return;
    SendMessageW(g_packCombo, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < g_packCount; i++) SendMessageW(g_packCombo, CB_ADDSTRING, 0, (LPARAM)g_packs[i].name);
    SendMessageW(g_packCombo, CB_SETCURSEL, (WPARAM)g_active, 0);
    wchar_t t[MAX_PATH + 64];
    if (CUR->app[0])
        swprintf(t, MAX_PATH + 64, L"On when %ls is in front%ls", CUR->app,
                 g_active != g_manual ? L"  (active now)" : L"");
    else
        swprintf(t, MAX_PATH + 64, L"Off \x2014 switch packs by hand");
    SetWindowTextW(g_autoText, t);
}

static void RefreshList(int selSrc)
{
    const Pack *p = CUR;
    SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g_list);
    int selRow = -1;
    for (int i = 0; i < p->count; i++) {
        wchar_t a[96], b[96];
        KeyName(p->maps[i].src, a, 96);
        KeyName(p->maps[i].dst, b, 96);
        LVITEMW it;
        ZeroMemory(&it, sizeof it);
        it.mask = LVIF_TEXT | LVIF_PARAM;
        it.iItem = i;
        it.pszText = a;
        it.lParam = p->maps[i].src;
        int row = (int)SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
        if (row < 0) continue;
        LVITEMW sub;
        ZeroMemory(&sub, sizeof sub);
        sub.iSubItem = 1;
        sub.pszText = b;
        SendMessageW(g_list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&sub);
        if (p->maps[i].src == selSrc) selRow = row;
    }
    if (selRow >= 0) {
        ListView_SetItemState(g_list, selRow, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_list, selRow, FALSE);
    }
    SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_list, NULL, TRUE);
    UpdateStatus();
}

/* switch the remapping to pack i. manual = chosen by the user (not auto-switch) */
static void ActivatePack(int i, BOOL manual)
{
    if (i < 0 || i >= g_packCount) return;
    g_active = i;
    if (manual) g_manual = i;
    PushMap();
    RefreshPackUI();
    RefreshList(-1);
    if (manual) SaveConfig();
}

static void SetEnabledUI(BOOL e, BOOL fromHotkey)
{
    g_enabled = e;
    if (!fromHotkey && g_hookThreadId) PostThreadMessageW(g_hookThreadId, HM_SETENABLED, (WPARAM)e, 0);
    SaveConfig();
    UpdateStatus();
    if (fromHotkey) Beep(e ? 880 : 440, 70);
}

/* ---------------------------------------------------- auto-switch */

static BOOL ExeOfWindow(HWND w, wchar_t *out, int cap, BOOL lower)
{
    DWORD pid = 0;
    if (!w || !GetWindowThreadProcessId(w, &pid) || !pid) return FALSE;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return FALSE;
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n);
    CloseHandle(h);
    if (!ok) return FALSE;
    const wchar_t *base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    wcsncpy(out, base, (size_t)cap - 1);
    out[cap - 1] = 0;
    if (lower) CharLowerW(out);
    return TRUE;
}

static void OnForeground(HWND w)
{
    wchar_t exe[MAX_PATH];
    if (!ExeOfWindow(w, exe, MAX_PATH, TRUE)) return;
    int target = g_manual;
    for (int i = 0; i < g_packCount; i++)
        if (g_packs[i].app[0] && wcscmp(g_packs[i].app, exe) == 0) { target = i; break; }
    if (target != g_active) ActivatePack(target, FALSE);
}

static void CALLBACK FgEventProc(HWINEVENTHOOK hk, DWORD ev, HWND w, LONG obj, LONG child, DWORD th, DWORD t)
{
    (void)hk; (void)ev; (void)obj; (void)child; (void)th; (void)t;
    OnForeground(w);
}

/* ---------------------------------------------------- pack buttons */

static void NewPack(void)
{
    if (g_packCount >= MAX_PACKS) {
        MessageBoxW(g_hwnd, L"You have reached the maximum number of packs.", L"Key Remapper", MB_ICONINFORMATION);
        return;
    }
    wchar_t name[NAME_LEN];
    swprintf(name, NAME_LEN, L"Pack %d", g_packCount + 1);
    MakeUnique(name, -1);
    if (!InputBox(g_hwnd, L"New keybind pack", L"Name of the pack (for example the game):", name, NAME_LEN)) return;
    if (!AddPack(name)) return;
    ActivatePack(g_packCount - 1, TRUE);
    wchar_t t[NAME_LEN + 40];
    swprintf(t, NAME_LEN + 40, L"Created pack \"%ls\".", CUR->name);
    SetCapStatus(t, FALSE);
}

static void RenamePack(void)
{
    wchar_t name[NAME_LEN];
    wcscpy(name, CUR->name);
    if (!InputBox(g_hwnd, L"Rename keybind pack", L"New name:", name, NAME_LEN)) return;
    MakeUnique(name, g_active);
    wcscpy(CUR->name, name);
    SaveConfig();
    RefreshPackUI();
    UpdateStatus();
}

static void DeletePack(void)
{
    if (g_packCount <= 1) {
        MessageBoxW(g_hwnd, L"You need at least one pack. Use \"Clear all\" to empty it instead.",
                    L"Key Remapper", MB_ICONINFORMATION);
        return;
    }
    wchar_t q[NAME_LEN + 120];
    swprintf(q, NAME_LEN + 120, L"Delete the pack \"%ls\" and its %d keybind%ls?", CUR->name,
             CUR->count, CUR->count == 1 ? L"" : L"s");
    if (MessageBoxW(g_hwnd, q, L"Key Remapper", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    int del = g_active;
    memmove(&g_packs[del], &g_packs[del + 1], (size_t)(g_packCount - del - 1) * sizeof(Pack));
    g_packCount--;
    if (g_manual == del) g_manual = 0;
    else if (g_manual > del) g_manual--;
    if (g_manual >= g_packCount) g_manual = g_packCount - 1;
    ActivatePack(g_manual, TRUE);
}

typedef struct { wchar_t exe[MAX_PATH]; wchar_t title[64]; } RunningApp;
static RunningApp *g_apps;
static int g_appCount;

static BOOL CALLBACK EnumAppsProc(HWND w, LPARAM lp)
{
    (void)lp;
    if (g_appCount >= MAX_LINK_APPS) return FALSE;
    if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    if (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    wchar_t title[64];
    if (GetWindowTextW(w, title, 64) <= 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    wchar_t exe[MAX_PATH];
    if (!ExeOfWindow(w, exe, MAX_PATH, FALSE)) return TRUE;
    if (_wcsicmp(exe, L"explorer.exe") == 0 || _wcsicmp(exe, L"applicationframehost.exe") == 0 ||
        _wcsicmp(exe, L"textinputhost.exe") == 0 || _wcsicmp(exe, L"shellexperiencehost.exe") == 0)
        return TRUE;
    for (int i = 0; i < g_appCount; i++) if (_wcsicmp(g_apps[i].exe, exe) == 0) return TRUE;
    wcscpy(g_apps[g_appCount].exe, exe);
    wcscpy(g_apps[g_appCount].title, title);
    g_appCount++;
    return TRUE;
}

static void LinkMenu(void)
{
    RunningApp apps[MAX_LINK_APPS];
    g_apps = apps;
    g_appCount = 0;
    EnumWindows(EnumAppsProc, 0);

    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING | (CUR->app[0] ? 0 : MF_CHECKED), IDM_LINK_NONE, L"Don't switch automatically");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    BOOL currentListed = FALSE;
    for (int i = 0; i < g_appCount; i++) {
        wchar_t label[MAX_PATH + 80];
        swprintf(label, MAX_PATH + 80, L"%ls\t%ls", apps[i].exe, apps[i].title);
        BOOL on = CUR->app[0] && _wcsicmp(CUR->app, apps[i].exe) == 0;
        if (on) currentListed = TRUE;
        AppendMenuW(m, MF_STRING | (on ? MF_CHECKED : 0), IDM_LINK_BASE + i, label);
    }
    if (CUR->app[0] && !currentListed) {
        wchar_t label[MAX_PATH + 40];
        swprintf(label, MAX_PATH + 40, L"%ls\t(not running)", CUR->app);
        AppendMenuW(m, MF_STRING | MF_CHECKED | MF_GRAYED, 0, label);
    }
    if (g_appCount == 0) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"No games or apps open right now");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Start your game first if it isn't listed");

    RECT br;
    GetWindowRect(GetDlgItem(g_hwnd, IDC_LINK), &br);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
                             br.left, br.bottom, 0, g_hwnd, NULL);
    DestroyMenu(m);
    if (cmd == IDM_LINK_NONE) {
        CUR->app[0] = 0;
    } else if (cmd >= IDM_LINK_BASE && cmd < IDM_LINK_BASE + g_appCount) {
        wchar_t exe[MAX_PATH];
        wcscpy(exe, apps[cmd - IDM_LINK_BASE].exe);
        CharLowerW(exe);
        for (int i = 0; i < g_packCount; i++)          /* one game = one pack */
            if (i != g_active && wcscmp(g_packs[i].app, exe) == 0) g_packs[i].app[0] = 0;
        wcscpy(CUR->app, exe);
        /* linking makes this the game's pack; your hand-picked pack stays the fallback */
    } else {
        return;
    }
    SaveConfig();
    RefreshPackUI();
    wchar_t t[MAX_PATH + 60];
    if (CUR->app[0]) swprintf(t, MAX_PATH + 60, L"Linked to %ls.", CUR->app);
    else wcscpy(t, L"Auto-switch turned off for this pack.");
    SetCapStatus(t, FALSE);
}

/* ---------------------------------------------------- detect + edit */

static void StopCapture(BOOL cancelled)
{
    KillTimer(g_hwnd, TIMER_CAPTURE);
    if (cancelled && g_hookThreadId) {
        PostThreadMessageW(g_hookThreadId, HM_CAPTURE, 0, 0);
        SetCapStatus(L"Detection cancelled.", FALSE);
    }
    g_capField = 0;
}

static void UpdateCapLabel(void)
{
    wchar_t t[96];
    swprintf(t, 96, L"Press a key or mouse button\x2026 (%d)", g_capSecs);
    SetCapStatus(t, TRUE);
}

static void StartCapture(int field)
{
    if (!g_hookOk) { SetCapStatus(L"Detection unavailable (hook failed).", FALSE); return; }
    if (g_capField) StopCapture(TRUE);
    g_capField = field;
    g_capSecs = 5;
    PostThreadMessageW(g_hookThreadId, HM_CAPTURE, (WPARAM)field, 0);
    SetTimer(g_hwnd, TIMER_CAPTURE, 1000, NULL);
    UpdateCapLabel();
}

static void FillFromRow(int row)
{
    if (row < 0 || row >= CUR->count) return;
    SelectComboId(g_from, CUR->maps[row].src);
    SelectComboId(g_to, CUR->maps[row].dst);
}

static void SaveMapping(void)
{
    int src = ComboId(g_from), dst = ComboId(g_to);
    if (src < 0 || dst < 0) {
        MessageBoxW(g_hwnd, L"Pick both: the key you press, and what it should do.", L"Key Remapper", MB_ICONINFORMATION);
        return;
    }
    if (!ValidSrc(src) || !ValidDst(dst)) return;
    if (src == dst) {
        MessageBoxW(g_hwnd, L"That maps a key to itself \x2014 pick a different target.", L"Key Remapper", MB_ICONINFORMATION);
        return;
    }
    if (src == M_LEFT &&
        MessageBoxW(g_hwnd,
            L"You are remapping LEFT CLICK.\n\nWhile remapping is ON, your normal left click will be replaced, "
            L"which makes clicking this window harder.\n\nPress Ctrl+Shift+F12 at any time to turn remapping off.\n\nContinue?",
            L"Key Remapper", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;

    Pack *p = CUR;
    int i = FindMap(p, (WORD)src);
    if (i >= 0) p->maps[i].dst = (WORD)dst;
    else if (p->count < NUM_IDS) { p->maps[p->count].src = (WORD)src; p->maps[p->count].dst = (WORD)dst; p->count++; }
    PushMap();
    SaveConfig();
    RefreshList(src);
    wchar_t a[96], b[96], t[220];
    KeyName((WORD)src, a, 96);
    KeyName((WORD)dst, b, 96);
    swprintf(t, 220, L"Saved: %ls \x2192 %ls", a, b);
    SetCapStatus(t, FALSE);
}

static void RemoveSelected(void)
{
    Pack *p = CUR;
    int row = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (row < 0 || row >= p->count) return;
    memmove(&p->maps[row], &p->maps[row + 1], (size_t)(p->count - row - 1) * sizeof(Mapping));
    p->count--;
    PushMap();
    SaveConfig();
    RefreshList(-1);
    if (p->count > 0) {
        int sel = row < p->count ? row : p->count - 1;
        ListView_SetItemState(g_list, sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
}

static void ClearAll(void)
{
    Pack *p = CUR;
    if (p->count == 0) return;
    wchar_t q[NAME_LEN + 60];
    swprintf(q, NAME_LEN + 60, L"Remove all keybinds from the pack \"%ls\"?", p->name);
    if (MessageBoxW(g_hwnd, q, L"Key Remapper", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    p->count = 0;
    PushMap();
    SaveConfig();
    RefreshList(-1);
}

static void ShowMain(void)
{
    ShowWindow(g_hwnd, SW_SHOW);
    if (IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
    SetForegroundWindow(g_hwnd);
}

static void TrayMenu(void)
{
    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING, IDM_OPEN, L"Open Key Remapper");
    AppendMenuW(m, MF_STRING, IDM_TOGGLE, g_enabled ? L"Turn remapping OFF" : L"Turn remapping ON");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    for (int i = 0; i < g_packCount; i++)
        AppendMenuW(m, MF_STRING | (i == g_active ? MF_CHECKED : 0), IDM_PACK_BASE + i, g_packs[i].name);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    SetMenuDefaultItem(m, IDM_OPEN, FALSE);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, p.y, 0, g_hwnd, NULL);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

/* pill-shaped on/off switch, drawn 4x and scaled down for smooth edges */
static void DrawSwitch(const DRAWITEMSTRUCT *d)
{
    int w = d->rcItem.right - d->rcItem.left, h = d->rcItem.bottom - d->rcItem.top;
    if (w <= 0 || h <= 0) return;
    const int SS = 4;
    int W = w * SS, H = h * SS;
    HDC mem = CreateCompatibleDC(d->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(d->hDC, W, H);
    if (!mem || !bmp) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    RECT all = {0, 0, W, H};
    FillRect(mem, &all, g_bgBrush);

    BOOL hot = (d->itemState & ODS_SELECTED) != 0;
    COLORREF track = g_enabled ? (hot ? RGB(36, 130, 74) : RGB(46, 158, 91))
                               : (hot ? RGB(150, 156, 164) : RGB(176, 182, 190));
    HBRUSH tb = CreateSolidBrush(track);
    HGDIOBJ oldPen = SelectObject(mem, GetStockObject(NULL_PEN));
    HGDIOBJ oldBr = SelectObject(mem, tb);
    RoundRect(mem, 0, 0, W + 1, H + 1, H, H);
    int pad = H / 8;
    int kd = H - 2 * pad;
    int kx = g_enabled ? W - pad - kd : pad;
    SelectObject(mem, GetStockObject(WHITE_BRUSH));
    Ellipse(mem, kx, pad, kx + kd + 1, pad + kd + 1);
    SelectObject(mem, oldBr);
    SelectObject(mem, oldPen);
    DeleteObject(tb);

    int oldMode = SetStretchBltMode(d->hDC, HALFTONE);
    SetBrushOrgEx(d->hDC, 0, 0, NULL);
    StretchBlt(d->hDC, d->rcItem.left, d->rcItem.top, w, h, mem, 0, 0, W, H, SRCCOPY);
    SetStretchBltMode(d->hDC, oldMode);
    if (d->itemState & ODS_FOCUS) {
        RECT fr = d->rcItem;
        DrawFocusRect(d->hDC, &fr);
    }
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

static HWND Ctl(const wchar_t *cls, const wchar_t *txt, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h),
                             g_hwnd, (HMENU)(INT_PTR)id, g_inst, NULL);
    if (c) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, FALSE);
    return c;
}

#define CLIENT_W 520
#define CLIENT_H 568

static void CreateControls(void)
{
    g_switch = Ctl(L"BUTTON", L"On/Off", BS_OWNERDRAW | WS_TABSTOP, 16, 18, 56, 30, IDC_SWITCH);
    g_state  = Ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 84, 15, 420, 24, IDC_STATE);
    SendMessageW(g_state, WM_SETFONT, (WPARAM)g_fontBold, FALSE);
    g_hint   = Ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 84, 40, 424, 18, IDC_HINT);

    /* ---- keybind pack row ---- */
    Ctl(L"STATIC", L"Keybind pack:", SS_LEFT, 16, 78, 92, 20, IDC_LBL_PACK);
    g_packCombo = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 110, 74, 180, 300, IDC_PACK);
    Ctl(L"BUTTON", L"New\x2026", BS_PUSHBUTTON | WS_TABSTOP, 298, 73, 64, 27, IDC_NEWPACK);
    Ctl(L"BUTTON", L"Rename\x2026", BS_PUSHBUTTON | WS_TABSTOP, 368, 73, 72, 27, IDC_RENAMEPACK);
    Ctl(L"BUTTON", L"Delete", BS_PUSHBUTTON | WS_TABSTOP, 446, 73, 58, 27, IDC_DELPACK);
    Ctl(L"STATIC", L"Auto-switch:", SS_LEFT, 16, 112, 92, 20, IDC_LBL_AUTO);
    g_autoText = Ctl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 110, 112, 262, 20, IDC_AUTOTEXT);
    Ctl(L"BUTTON", L"Link to game\x2026", BS_PUSHBUTTON | WS_TABSTOP, 380, 107, 124, 27, IDC_LINK);

    g_list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL |
                             LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                             S(16), S(144), S(488), S(186), g_hwnd, (HMENU)(INT_PTR)IDC_LIST, g_inst, NULL);
    SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, FALSE);
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowTheme(g_list, L"Explorer", NULL);
    LVCOLUMNW col;
    ZeroMemory(&col, sizeof col);
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = S(232); col.pszText = (LPWSTR)L"When I press";
    SendMessageW(g_list, LVM_INSERTCOLUMNW, 0, (LPARAM)&col);
    col.cx = S(232); col.pszText = (LPWSTR)L"It does";
    SendMessageW(g_list, LVM_INSERTCOLUMNW, 1, (LPARAM)&col);

    Ctl(L"BUTTON", L"Remove selected", BS_PUSHBUTTON | WS_TABSTOP, 16, 338, 124, 28, IDC_REMOVE);
    Ctl(L"BUTTON", L"Clear all", BS_PUSHBUTTON | WS_TABSTOP, 148, 338, 96, 28, IDC_CLEAR);

    Ctl(L"BUTTON", L"Add or change a keybind", BS_GROUPBOX, 16, 376, 488, 148, IDC_GROUP);
    Ctl(L"STATIC", L"When I press:", SS_LEFT, 32, 406, 112, 20, IDC_LBL_FROM);
    g_from = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 148, 402, 248, 320, IDC_FROM);
    Ctl(L"BUTTON", L"Detect\x2026", BS_PUSHBUTTON | WS_TABSTOP, 404, 401, 84, 27, IDC_DETECT_FROM);
    Ctl(L"STATIC", L"It should do:", SS_LEFT, 32, 442, 112, 20, IDC_LBL_TO);
    g_to = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 148, 438, 248, 320, IDC_TO);
    Ctl(L"BUTTON", L"Detect\x2026", BS_PUSHBUTTON | WS_TABSTOP, 404, 437, 84, 27, IDC_DETECT_TO);
    Ctl(L"BUTTON", L"Save keybind", BS_DEFPUSHBUTTON | WS_TABSTOP, 148, 478, 130, 30, IDC_SAVE);
    g_capStatus = Ctl(L"STATIC", L"Tip: click Detect\x2026 then press it.", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS,
                      288, 485, 208, 20, IDC_CAPSTATUS);

    g_startup = Ctl(L"BUTTON", L"Start with Windows", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 536, 190, 22, IDC_STARTUP);
    Ctl(L"STATIC", L"Closing the window keeps it running in the tray.", SS_RIGHT, 206, 539, 298, 20, IDC_FOOTER);

    SendMessageW(g_from, CB_SETMINVISIBLE, 16, 0);
    SendMessageW(g_to, CB_SETMINVISIBLE, 16, 0);
    SendMessageW(g_packCombo, CB_SETMINVISIBLE, 12, 0);
    AddComboItem(g_to, ID_DISABLED);
    for (int i = 0; i < g_orderN; i++) {
        AddComboItem(g_from, g_order[i]);
        AddComboItem(g_to, g_order[i]);
    }
    if (StartupIsOn()) {
        SendMessageW(g_startup, BM_SETCHECK, BST_CHECKED, 0);
        StartupSet(TRUE);           /* refresh path in case the .exe was moved */
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_taskbarCreated && msg == g_taskbarCreated) { g_trayAdded = FALSE; TrayAdd(); return 0; }

    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        CreateControls();
        RefreshPackUI();
        RefreshList(-1);
        return 0;

    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        HWND c = (HWND)lp;
        SetBkColor(dc, GetSysColor(COLOR_WINDOW));
        if (c == g_hint || GetDlgCtrlID(c) == IDC_FOOTER) SetTextColor(dc, RGB(100, 106, 115));
        else if (c == g_capStatus) SetTextColor(dc, g_capHighlight ? RGB(0, 95, 184) : RGB(100, 106, 115));
        else if (c == g_autoText) SetTextColor(dc, CUR->app[0] ? RGB(0, 95, 184) : RGB(100, 106, 115));
        else if (c == g_state) SetTextColor(dc, g_enabled ? RGB(30, 120, 66) : RGB(90, 96, 104));
        else SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        return (LRESULT)g_bgBrush;
    }

    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT *d = (const DRAWITEMSTRUCT *)lp;
        if (d->CtlID == IDC_SWITCH) { DrawSwitch(d); return TRUE; }
        break;
    }

    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= IDM_PACK_BASE && id < IDM_PACK_BASE + g_packCount) { ActivatePack(id - IDM_PACK_BASE, TRUE); return 0; }
        switch (id) {
        case IDC_PACK:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(g_packCombo, CB_GETCURSEL, 0, 0);
                if (sel >= 0) ActivatePack(sel, TRUE);
            }
            break;
        case IDC_NEWPACK:     NewPack(); break;
        case IDC_RENAMEPACK:  RenamePack(); break;
        case IDC_DELPACK:     DeletePack(); break;
        case IDC_LINK:        LinkMenu(); break;
        case IDC_SWITCH:      SetEnabledUI(!g_enabled, FALSE); break;
        case IDC_REMOVE:      RemoveSelected(); break;
        case IDC_CLEAR:       ClearAll(); break;
        case IDC_DETECT_FROM: StartCapture(1); break;
        case IDC_DETECT_TO:   StartCapture(2); break;
        case IDC_SAVE:        SaveMapping(); break;
        case IDC_STARTUP: {
            BOOL on = SendMessageW(g_startup, BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (!StartupSet(on)) {
                SendMessageW(g_startup, BM_SETCHECK, on ? BST_UNCHECKED : BST_CHECKED, 0);
                MessageBoxW(hwnd, L"Could not change the startup setting.", L"Key Remapper", MB_ICONWARNING);
            }
            break;
        }
        case IDM_OPEN:   ShowMain(); break;
        case IDM_TOGGLE: SetEnabledUI(!g_enabled, FALSE); break;
        case IDM_EXIT:   DestroyWindow(hwnd); break;
        default: break;
        }
        return 0;
    }

    case WM_NOTIFY: {
        const NMHDR *nh = (const NMHDR *)lp;
        if (nh->idFrom == IDC_LIST) {
            if (nh->code == LVN_ITEMCHANGED) {
                const NMLISTVIEW *p = (const NMLISTVIEW *)lp;
                if ((p->uChanged & LVIF_STATE) && (p->uNewState & LVIS_SELECTED) && !(p->uOldState & LVIS_SELECTED))
                    FillFromRow(p->iItem);
            } else if (nh->code == LVN_KEYDOWN) {
                if (((const NMLVKEYDOWN *)lp)->wVKey == VK_DELETE) RemoveSelected();
            }
        }
        break;
    }

    case WM_TIMER:
        if (wp == TIMER_CAPTURE && g_capField) {
            if (--g_capSecs <= 0) StopCapture(TRUE);
            else UpdateCapLabel();
        }
        return 0;

    case UM_CAPTURED: {
        StopCapture(FALSE);
        WORD id = (WORD)lp;
        if (wp == 1) {
            SelectComboId(g_from, id);
            int i = FindMap(CUR, id);
            if (i >= 0) SelectComboId(g_to, CUR->maps[i].dst);
        } else {
            SelectComboId(g_to, id);
        }
        wchar_t name[96], t[140];
        KeyName(id, name, 96);
        swprintf(t, 140, L"Detected: %ls", name);
        SetCapStatus(t, FALSE);
        return 0;
    }

    case UM_ENABLED:
        SetEnabledUI(wp != 0, TRUE);
        return 0;

    case UM_NEXTPACK: {
        ActivatePack((g_active + 1) % g_packCount, TRUE);
        Beep(660, 60);
        wchar_t t[NAME_LEN + 40];
        swprintf(t, NAME_LEN + 40, L"%ls  (%d keybind%ls)", CUR->name, CUR->count, CUR->count == 1 ? L"" : L"s");
        TrayBalloon(L"Keybind pack", t);
        return 0;
    }

    case UM_SHOW:
        ShowMain();
        return 0;

    case UM_TRAY:
        switch (LOWORD(lp)) {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK: ShowMain(); break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:   TrayMenu(); break;
        default: break;
        }
        return 0;

    case WM_CLOSE:
        if (g_capField) StopCapture(TRUE);
        if (!g_trayAdded) TrayAdd();
        if (!g_trayAdded) { DestroyWindow(hwnd); return 0; }
        ShowWindow(hwnd, SW_HIDE);
        if (!g_tipShown) {
            TrayBalloon(L"Key Remapper is still running",
                        L"Your keybinds stay active. Right-click the tray icon to exit.");
            g_tipShown = TRUE;
            SaveConfig();
        }
        return 0;

    case WM_ENDSESSION:
        if (wp) SaveConfig();
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_CAPTURE);
        if (g_fgHook) { UnhookWinEvent(g_fgHook); g_fgHook = NULL; }
        if (g_hookThreadId) PostThreadMessageW(g_hookThreadId, WM_QUIT, 0, 0);
        if (g_hookThread) WaitForSingleObject(g_hookThread, 1500);
        if (g_trayAdded) { Shell_NotifyIconW(NIM_DELETE, &g_nid); g_trayAdded = FALSE; }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HICON LoadIco(int id, int size)
{
    return (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(id), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR cmdLine, int nShow)
{
    (void)hPrev;
    g_inst = hInst;
    BOOL startInTray = (cmdLine && wcsstr(cmdLine, L"/tray") != NULL);

    HANDLE mutex = CreateMutexW(NULL, TRUE, L"Local\\KeyRemapper_SingleInstance_v1");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(CLASS_NAME, NULL);
        if (other) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, UM_SHOW, 0, 0);
        }
        CloseHandle(mutex);
        return 0;
    }

    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    HDC sdc = GetDC(NULL);
    if (sdc) { g_dpi = GetDeviceCaps(sdc, LOGPIXELSY); ReleaseDC(NULL, sdc); }
    if (g_dpi < 96) g_dpi = 96;

    g_font = CreateFontW(-MulDiv(9, g_dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    g_fontBold = CreateFontW(-MulDiv(12, g_dpi, 72), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    if (!g_font) g_font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    if (!g_fontBold) g_fontBold = g_font;
    g_bgBrush = GetSysColorBrush(COLOR_WINDOW);

    int big = GetSystemMetrics(SM_CXICON), sm = GetSystemMetrics(SM_CXSMICON);
    g_icoOn = LoadIco(IDI_APP_ON, big);    g_icoOnSm = LoadIco(IDI_APP_ON, sm);
    g_icoOff = LoadIco(IDI_APP_OFF, big);  g_icoOffSm = LoadIco(IDI_APP_OFF, sm);

    InitConfigPath();
    LoadConfig();
    BuildOrder();
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = g_icoOn;
    wc.hIconSm = g_icoOnSm;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = CLASS_NAME;
    if (!RegisterClassExW(&wc)) {
        MessageBoxW(NULL, L"Could not start (window class).", L"Key Remapper", MB_ICONERROR);
        return 1;
    }

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = {0, 0, S(CLIENT_W), S(CLIENT_H)};
    AdjustWindowRect(&r, style, FALSE);
    HWND hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, CLASS_NAME, L"Key Remapper", style,
                                CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                                NULL, NULL, hInst, NULL);
    if (!hwnd) {
        MessageBoxW(NULL, L"Could not start (window).", L"Key Remapper", MB_ICONERROR);
        return 1;
    }

    g_hookReady = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_hookThread = CreateThread(NULL, 0, HookThread, NULL, 0, &g_hookThreadId);
    if (!g_hookThread || WaitForSingleObject(g_hookReady, 5000) != WAIT_OBJECT_0 || !g_hookOk) {
        wchar_t t[200];
        swprintf(t, 200, L"Could not hook the keyboard/mouse (error %lu).\nRemapping will not work.", (unsigned long)g_hookErr);
        MessageBoxW(hwnd, t, L"Key Remapper", MB_ICONERROR);
    }
    PushMap();
    if (g_hookThreadId) PostThreadMessageW(g_hookThreadId, HM_SETENABLED, (WPARAM)g_enabled, 0);

    /* follow the active window for per-game auto-switching */
    g_fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, FgEventProc, 0, 0,
                               WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    OnForeground(GetForegroundWindow());

    TrayAdd();
    UpdateStatus();
    if (!startInTray) {
        ShowWindow(hwnd, nShow);
        UpdateWindow(hwnd);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (mutex) CloseHandle(mutex);
    return (int)msg.wParam;
}
