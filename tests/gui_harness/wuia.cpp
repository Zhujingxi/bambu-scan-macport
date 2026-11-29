// wuia: drive Bambu Scan's Qt UI from inside Wine via UI Automation (no screenshots needed).
//   wuia dump [depth]            print the element tree of all top-level windows
//   wuia windows                 list every top-level window (visible/enabled flags, owner, class)
//   wuia children <hwnd-hex>     list a native dialog's Win32 controls and combo-box items
//   wuia cmd <hwnd-hex> <id>     post a button click by control id to a dialog (1=OK/Open, 2=Cancel)
//   wuia settext <hwnd-hex> <s>  set a control's text
//   wuia close <hwnd-hex>        post WM_CLOSE to a top-level window
//   wuia move <hwnd> x y w h     reposition/resize a top-level window
//   wuia invoke <name>           Invoke (or click) the first element whose Name contains <name>
//   wuia pinvoke <name>          posted click on the first element whose Name contains <name> (no foreground needed)
//   wuia click <x> <y>           left-click at screen coordinates (real input; app must be frontmost)
//   wuia pclick <x> <y>          left-click by posting mouse messages to the window under the point
//   wuia pdrag <x1> <y1> <x2> <y2>  left-drag between two screen points by posted messages
//   wuia cursor                  print the pointer position
//   wuia phover <x> <y>          move the pointer there by posted message (shows a tooltip; read it with dump)
//   wuia type <text>             type Unicode text into the focused control
//   wuia key <vk-hex>            press and release one virtual key (e.g. 0d = Enter)
//   wuia pkey <hwnd-hex> <vk>    post a key press to a window (no foreground needed)
#include <windows.h>
#include <uiautomation.h>
#include <stdio.h>
#include <wchar.h>

static IUIAutomation *g_uia;

static void print_el(IUIAutomationElement *e, int depth) {
    BSTR name = NULL, aid = NULL, cls = NULL;
    CONTROLTYPEID ct = 0; RECT r = {0, 0, 0, 0}; BOOL en = FALSE;
    e->get_CurrentName(&name); e->get_CurrentAutomationId(&aid); e->get_CurrentClassName(&cls);
    e->get_CurrentControlType(&ct); e->get_CurrentBoundingRectangle(&r); e->get_CurrentIsEnabled(&en);
    wprintf(L"%*ls[%d] \"%ls\" id=%ls cls=%ls rect=%ld,%ld,%ld,%ld%ls\n", depth * 2, L"", (int)ct,
            name ? name : L"", aid ? aid : L"", cls ? cls : L"", r.left, r.top, r.right, r.bottom,
            en ? L"" : L" (disabled)");
    SysFreeString(name); SysFreeString(aid); SysFreeString(cls);
}

// Wine's UIA has no TreeWalker (E_NOTIMPL), so recurse with FindAll(TreeScope_Children).
static void walk(IUIAutomationCondition *all, IUIAutomationElement *e, int depth, int maxd) {
    print_el(e, depth);
    if (depth >= maxd) return;
    IUIAutomationElementArray *arr = NULL; int n = 0;
    e->FindAll(TreeScope_Children, all, &arr);
    if (arr) arr->get_Length(&n);
    for (int i = 0; i < n; i++) {
        IUIAutomationElement *c = NULL;
        arr->GetElement(i, &c);
        if (c) { walk(all, c, depth + 1, maxd); c->Release(); }
    }
    if (arr) arr->Release();
}

static void click(LONG x, LONG y) {
    POINT pt = {x, y};   // input only reaches the foreground window (on macOS: the active app)
    HWND top = GetAncestor(WindowFromPoint(pt), GA_ROOT);
    if (top) { SetForegroundWindow(top); Sleep(100); }
    SetCursorPos(x, y); Sleep(50);
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_MOUSE;
    in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN; in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(2, in, sizeof(INPUT));
}

// Qt popups (submenus) track QCursor::pos(), not the message coordinates. winemac moves the real Mac
// pointer for SetCursorPos, so WUIA_NO_CURSOR=1 skips it on a machine someone is using.
static void move_cursor(POINT pt) {
    if (!_wgetenv(L"WUIA_NO_CURSOR")) SetCursorPos(pt.x, pt.y);
}

// Posted click: works even when the app isn't frontmost.
static int post_click(POINT pt) {
    move_cursor(pt);
    HWND h = WindowFromPoint(pt);
    if (!h) return 4;
    ScreenToClient(h, &pt);
    LPARAM lp = MAKELPARAM(pt.x, pt.y);
    PostMessageW(h, WM_MOUSEMOVE, 0, lp);
    PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, lp); Sleep(50);
    PostMessageW(h, WM_LBUTTONUP, 0, lp);
    return 0;
}

// Search under each visible top-level window: Wine's UIA root doesn't list app windows.
static IUIAutomationElement *find_by_name(const wchar_t *want, POINT *offset) {
    IUIAutomationCondition *all = NULL;
    g_uia->CreateTrueCondition(&all);
    IUIAutomationElement *hit = NULL;
    for (HWND h = GetTopWindow(NULL); h && !hit; h = GetWindow(h, GW_HWNDNEXT)) {
        IUIAutomationElement *top = NULL; IUIAutomationElementArray *arr = NULL; int n = 0;
        if (!IsWindowVisible(h) || FAILED(g_uia->ElementFromHandle(h, &top)) || !top) continue;
        top->FindAll(TreeScope_Subtree, all, &arr);
        if (arr) arr->get_Length(&n);
        for (int i = 0; i < n && !hit; i++) {
            IUIAutomationElement *e = NULL; BSTR name = NULL;
            arr->GetElement(i, &e); e->get_CurrentName(&name);
            if (name && wcsstr(name, want)) hit = e; else e->Release();
            SysFreeString(name);
        }
        if (hit) {
            RECT physical, reported;
            if (GetWindowRect(h, &physical) && SUCCEEDED(top->get_CurrentBoundingRectangle(&reported))
                && physical.right - physical.left == reported.right - reported.left
                && physical.bottom - physical.top == reported.bottom - reported.top) {
                offset->x = physical.left - reported.left;
                offset->y = physical.top - reported.top;
            }
        }
        if (arr) arr->Release();
        top->Release();
    }
    all->Release();
    return hit;
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) { fwprintf(stderr, L"usage: wuia dump|invoke|click|type|key ...\n"); return 2; }
    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, IID_IUIAutomation, (void **)&g_uia))) {
        fwprintf(stderr, L"UI Automation unavailable\n"); return 3;
    }
    if (!wcscmp(argv[1], L"dump")) {
        int maxd = argc > 2 ? _wtoi(argv[2]) : 12;
        IUIAutomationCondition *w = NULL;
        g_uia->CreateTrueCondition(&w);
        // Start from each visible top-level window: Wine's desktop root may not enumerate app windows.
        for (HWND h = GetTopWindow(NULL); h; h = GetWindow(h, GW_HWNDNEXT)) {
            wchar_t t[256] = L"";
            if (!IsWindowVisible(h)) continue;
            GetWindowTextW(h, t, 256);
            IUIAutomationElement *e = NULL;
            HRESULT hr = g_uia->ElementFromHandle(h, &e);
            if (!e) { wprintf(L"%p \"%ls\": ElementFromHandle failed hr=%08lx\n", (void *)h, t, (unsigned long)hr); continue; }
            walk(w, e, 0, maxd);
            e->Release();
        }
        return 0;
    }
    if (!wcscmp(argv[1], L"windows")) {   // all top-level windows, including hidden/disabled ones
        for (HWND h = GetTopWindow(NULL); h; h = GetWindow(h, GW_HWNDNEXT)) {
            wchar_t t[256] = L"", c[128] = L""; RECT r; DWORD pid = 0;
            GetWindowTextW(h, t, 256); GetClassNameW(h, c, 128); GetWindowRect(h, &r); GetWindowThreadProcessId(h, &pid);
            wprintf(L"%p pid=%lu %ls%ls owner=%p [%ld,%ld %ldx%ld] cls=%ls \"%ls\"\n", (void *)h, pid,
                    IsWindowVisible(h) ? L"V" : L"-", IsWindowEnabled(h) ? L"E" : L"-", (void *)GetWindow(h, GW_OWNER),
                    r.left, r.top, r.right - r.left, r.bottom - r.top, c, t);
        }
        return 0;
    }
    if (!wcscmp(argv[1], L"children") && argc > 2) {   // Win32 child controls of a native dialog (+ combo items)
        EnumChildWindows((HWND)(ULONG_PTR)wcstoull(argv[2], NULL, 16), [](HWND h, LPARAM) -> BOOL {
            wchar_t t[512] = L"", c[64] = L"";
            GetWindowTextW(h, t, 512); GetClassNameW(h, c, 64);
            wprintf(L"%p id=%d %ls \"%ls\"\n", (void *)h, GetDlgCtrlID(h), c, t);
            if (!wcscmp(c, L"ComboBox")) {
                LRESULT n = SendMessageW(h, CB_GETCOUNT, 0, 0);
                for (LRESULT i = 0; i < n; i++) {
                    SendMessageW(h, CB_GETLBTEXT, i, (LPARAM)t);
                    wprintf(L"    item %d: %ls\n", (int)i, t);
                }
            }
            return TRUE;
        }, 0);
        return 0;
    }
    if (!wcscmp(argv[1], L"cmd") && argc > 3) {   // press a dialog button by control id (1=OK/Open, 2=Cancel)
        HWND h = (HWND)(ULONG_PTR)wcstoull(argv[2], NULL, 16);
        return PostMessageW(h, WM_COMMAND, MAKEWPARAM(_wtoi(argv[3]), BN_CLICKED), 0) ? 0 : 5;
    }
    if (!wcscmp(argv[1], L"move") && argc > 6) {   // reposition a top-level window (coordinates assume a fixed layout)
        return SetWindowPos((HWND)(ULONG_PTR)wcstoull(argv[2], NULL, 16), NULL, _wtoi(argv[3]), _wtoi(argv[4]),
                            _wtoi(argv[5]), _wtoi(argv[6]), SWP_NOZORDER | SWP_NOACTIVATE) ? 0 : 5;
    }
    if (!wcscmp(argv[1], L"close") && argc > 2) {   // ask a top-level window to close (works for Qt dialogs too)
        return PostMessageW((HWND)(ULONG_PTR)wcstoull(argv[2], NULL, 16), WM_CLOSE, 0, 0) ? 0 : 5;
    }
    if (!wcscmp(argv[1], L"settext") && argc > 3) {   // set a control's text (e.g. a file dialog's File name box)
        return SendMessageW((HWND)(ULONG_PTR)wcstoull(argv[2], NULL, 16), WM_SETTEXT, 0, (LPARAM)argv[3]) ? 0 : 5;
    }
    if (!wcscmp(argv[1], L"invoke") && argc > 2) {
        POINT offset = {};
        IUIAutomationElement *e = find_by_name(argv[2], &offset);
        if (!e) { fwprintf(stderr, L"not found: %ls\n", argv[2]); return 4; }
        print_el(e, 0);
        IUIAutomationInvokePattern *ip = NULL;
        e->GetCurrentPatternAs(UIA_InvokePatternId, IID_IUIAutomationInvokePattern, (void **)&ip);
        if (ip && SUCCEEDED(ip->Invoke())) { wprintf(L"invoked\n"); return 0; }
        RECT r; e->get_CurrentBoundingRectangle(&r);   // fall back to a real click at the element's center
        click((r.left + r.right) / 2 + offset.x, (r.top + r.bottom) / 2 + offset.y);
        wprintf(L"clicked\n");
        return 0;
    }
    if (!wcscmp(argv[1], L"click") && argc > 3) { click(_wtoi(argv[2]), _wtoi(argv[3])); return 0; }
    if (!wcscmp(argv[1], L"pclick") && argc > 3) return post_click({_wtoi(argv[2]), _wtoi(argv[3])});
    if (!wcscmp(argv[1], L"cursor")) {   // where Wine thinks the pointer is
        POINT pt; GetCursorPos(&pt); wprintf(L"%ld %ld\n", pt.x, pt.y); return 0;
    }
    if (!wcscmp(argv[1], L"pdrag") && argc > 5) {
        POINT a = {_wtoi(argv[2]), _wtoi(argv[3])}, b = {_wtoi(argv[4]), _wtoi(argv[5])};
        HWND h = WindowFromPoint(a);
        if (!h) return 4;
        for (int i = 0; i <= 10; i++) {   // the window under the start point keeps the whole drag, as with mouse capture
            POINT s = {a.x + (b.x - a.x) * i / 10, a.y + (b.y - a.y) * i / 10}, c = s;
            move_cursor(s);
            ScreenToClient(h, &c);
            PostMessageW(h, WM_MOUSEMOVE, i ? MK_LBUTTON : 0, MAKELPARAM(c.x, c.y));
            if (!i) PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(c.x, c.y));
            if (i == 10) PostMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(c.x, c.y));
            Sleep(40);
        }
        return 0;
    }
    if (!wcscmp(argv[1], L"phover") && argc > 3) {
        POINT pt = {_wtoi(argv[2]), _wtoi(argv[3])};
        move_cursor(pt);
        HWND h = WindowFromPoint(pt);
        if (!h) return 4;
        ScreenToClient(h, &pt);
        return PostMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x, pt.y)) ? 0 : 5;
    }
    if (!wcscmp(argv[1], L"pinvoke") && argc > 2) {
        POINT offset = {};
        IUIAutomationElement *e = find_by_name(argv[2], &offset);
        if (!e) { fwprintf(stderr, L"not found: %ls\n", argv[2]); return 4; }
        print_el(e, 0);
        RECT r; e->get_CurrentBoundingRectangle(&r);
        return post_click({(r.left + r.right) / 2 + offset.x, (r.top + r.bottom) / 2 + offset.y});
    }
    if (!wcscmp(argv[1], L"type") && argc > 2) {
        for (const wchar_t *p = argv[2]; *p; p++) {
            INPUT in[2] = {};
            in[0].type = in[1].type = INPUT_KEYBOARD;
            in[0].ki.wScan = in[1].ki.wScan = *p;
            in[0].ki.dwFlags = KEYEVENTF_UNICODE; in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            SendInput(2, in, sizeof(INPUT)); Sleep(10);
        }
        return 0;
    }
    if (!wcscmp(argv[1], L"pkey") && argc > 3) {   // posted key press to a window (no foreground needed)
        HWND h = (HWND)(ULONG_PTR)wcstoull(argv[2], NULL, 16);
        WPARAM vk = wcstoul(argv[3], NULL, 16);
        PostMessageW(h, WM_KEYDOWN, vk, 1); Sleep(30);
        PostMessageW(h, WM_KEYUP, vk, 0xC0000001);
        return 0;
    }
    if (!wcscmp(argv[1], L"key") && argc > 2) {
        INPUT in[2] = {};
        in[0].type = in[1].type = INPUT_KEYBOARD;
        in[0].ki.wVk = in[1].ki.wVk = (WORD)wcstoul(argv[2], NULL, 16);
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
        return 0;
    }
    fwprintf(stderr, L"bad command\n");
    return 2;
}
