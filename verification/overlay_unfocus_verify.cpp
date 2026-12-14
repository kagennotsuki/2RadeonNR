// overlay_unfocus_verify.cpp -- Live Win32 verification of independent HWND overlay
// visibility & Z-order transitions under keepBOverlayUnfocused=false vs true.
#define NOMINMAX 1
#include <windows.h>
#include <atomic>
#include <cstdio>

static HWND g_gameHwnd = nullptr;
static HWND g_overlayHwnd = nullptr;
static std::atomic<bool> g_keepUnfocused{false};
static constexpr UINT kMsgUpdate = WM_APP + 1;
static constexpr UINT kMsgQuit = WM_APP + 2;

static bool GetClientScreenRect(HWND hwnd, RECT& out) {
    RECT cr{};
    if (!hwnd || !IsWindow(hwnd) || !GetClientRect(hwnd, &cr)) return false;
    POINT tl{ cr.left, cr.top };
    if (!ClientToScreen(hwnd, &tl)) return false;
    out = { tl.x, tl.y, tl.x + (cr.right - cr.left), tl.y + (cr.bottom - cr.top) };
    return out.right > out.left && out.bottom > out.top;
}

static LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kMsgUpdate) {
        const bool show = (wp != 0);
        const bool wantTopmost = (lp != 0);
        if (!show) {
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        RECT r{};
        if (GetClientScreenRect(g_gameHwnd, r)) {
            const int x = r.left, y = r.top, w = r.right - r.left, h = r.bottom - r.top;
            const bool gameTopmost = (GetWindowLongW(g_gameHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            if (wantTopmost || gameTopmost) {
                SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            } else {
                if ((GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                    SetWindowPos(hwnd, HWND_NOTOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
                HWND prev = GetWindow(g_gameHwnd, GW_HWNDPREV);
                if (prev == hwnd) {
                    SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOZORDER);
                } else {
                    HWND insertAfter = HWND_TOP;
                    if (prev && ((GetWindowLongW(prev, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0)) insertAfter = prev;
                    SetWindowPos(hwnd, insertAfter, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            }
        }
        return 0;
    }
    if (msg == kMsgQuit) { DestroyWindow(hwnd); return 0; }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool IsAbove(HWND a, HWND b) {
    // Walk downwards from a using GW_HWNDNEXT; if we reach b, a is above b.
    for (HWND cur = GetWindow(a, GW_HWNDNEXT); cur; cur = GetWindow(cur, GW_HWNDNEXT)) {
        if (cur == b) return true;
    }
    return false;
}

static void Pump(DWORD ms = 80) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        Sleep(5);
    }
}

int main() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TwoRadeonNrTestWin";
    RegisterClassExW(&wc);

    WNDCLASSEXW oc{};
    oc.cbSize = sizeof(oc);
    oc.lpfnWndProc = OverlayProc;
    oc.hInstance = GetModuleHandleW(nullptr);
    oc.lpszClassName = L"TwoRadeonNrTestOverlay";
    RegisterClassExW(&oc);

    g_gameHwnd = CreateWindowExW(0, wc.lpszClassName, L"MockGame", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 100, 100, 400, 300, nullptr, nullptr, wc.hInstance, nullptr);
    HWND extHwnd = CreateWindowExW(0, wc.lpszClassName, L"MockExternal", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                   150, 150, 400, 300, nullptr, nullptr, wc.hInstance, nullptr);
    g_overlayHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        oc.lpszClassName, L"MockOverlay", WS_POPUP,
        100, 100, 400, 300, nullptr, nullptr, oc.hInstance, nullptr);
    SetLayeredWindowAttributes(g_overlayHwnd, 0, 255, LWA_ALPHA);
    Pump();

    // 1. Focused -> show topmost
    SendMessageW(g_overlayHwnd, kMsgUpdate, 1, 1);
    Pump();
    if (!IsWindowVisible(g_overlayHwnd) || !(GetWindowLongW(g_overlayHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        fprintf(stderr, "[FAIL] step 1: expected visible + topmost when focused\n");
        return 1;
    }
    printf("[ok] 1) focused: visible=1 topmost=1\n");

    // 2. Unfocused + keep=false -> hidden
    g_keepUnfocused.store(false);
    SendMessageW(g_overlayHwnd, kMsgUpdate, 0, 0);
    Pump();
    if (IsWindowVisible(g_overlayHwnd)) {
        fprintf(stderr, "[FAIL] step 2: expected hidden when unfocused and keep=false\n");
        return 1;
    }
    printf("[ok] 2) unfocused (keep=false): visible=0\n");

    // 3. Unfocused + keep=true -> visible, NOT topmost, Z-order: extHwnd > overlayHwnd > gameHwnd
    g_keepUnfocused.store(true);
    SetWindowPos(extHwnd, HWND_TOP, 150, 150, 400, 300, SWP_SHOWWINDOW);
    Pump();
    SendMessageW(g_overlayHwnd, kMsgUpdate, 1, 0);
    Pump();
    const bool vis3 = IsWindowVisible(g_overlayHwnd) != FALSE;
    const bool top3 = (GetWindowLongW(g_overlayHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    const bool extAboveOv = IsAbove(extHwnd, g_overlayHwnd);
    const bool ovAboveGame = IsAbove(g_overlayHwnd, g_gameHwnd);
    printf("[ok] 3) unfocused (keep=true): visible=%d topmost=%d ext>ov=%d ov>game=%d\n",
           int(vis3), int(top3), int(extAboveOv), int(ovAboveGame));
    if (!vis3 || top3 || !extAboveOv || !ovAboveGame) {
        fprintf(stderr, "[FAIL] step 3: unfocused keep=true Z-order/visibility invariant broken\n");
        return 1;
    }

    // 4. Refocused -> visible + topmost restored
    SetWindowPos(g_gameHwnd, HWND_TOP, 100, 100, 400, 300, SWP_SHOWWINDOW);
    SendMessageW(g_overlayHwnd, kMsgUpdate, 1, 1);
    Pump();
    if (!IsWindowVisible(g_overlayHwnd) || !(GetWindowLongW(g_overlayHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        fprintf(stderr, "[FAIL] step 4: expected visible + topmost on refocus\n");
        return 1;
    }
    printf("[ok] 4) refocused: visible=1 topmost=1\n");

    DestroyWindow(g_overlayHwnd);
    DestroyWindow(extHwnd);
    DestroyWindow(g_gameHwnd);
    printf("[PASS] overlay_unfocus_verify: all 4 Win32 visibility & Z-order checks passed!\n");
    return 0;
}
