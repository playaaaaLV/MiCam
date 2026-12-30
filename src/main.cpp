// MiCam: live view of Xiaomi cameras. The window and the camera connection are native; the page in ui/ decodes and
// draws the video (WebCodecs, on the GPU). Media reaches it through one shared memory ring.
#include "session.h"

#include <windowsx.h>
#include <shellapi.h>
#include <wrl.h>

#include <algorithm>
#include <deque>

#include "WebView2.h"
#include "snap.h"
#include "WebView2EnvironmentOptions.h"
#include "win11_caption.h"

using namespace Microsoft::WRL;

namespace {

constexpr wchar_t kClass[] = L"MiCamMain";
constexpr UINT WM_RUN = WM_APP + 1;   // run what Post queued
constexpr UINT WM_SHOW_MAIN = WM_APP + 2;
constexpr COLORREF kBackground = RGB(13, 15, 21), kForeground = RGB(236, 238, 246);  // --bg and --text in ui/style.css
constexpr int kSignInBarDip = 52;  // height of the bar above the sign-in page, #signin-bar in ui/style.css
constexpr UINT WM_TRAY = WM_APP + 3;
enum { kMenuOpen = 1, kMenuPip, kMenuExit };
constexpr UINT_PTR kPipTimer = 1;
constexpr UINT32 kRingSize = 16 << 20;
constexpr wchar_t kUiUrl[] = L"https://micam.example/index.html";
constexpr wchar_t kSignInUrl[] = L"https://account.xiaomi.com/pass/serviceLogin?sid=xiaomiio&_locale=en";
constexpr wchar_t kCookieUrl[] = L"https://account.xiaomi.com/pass/serviceLogin";

struct App {
    HWND main = nullptr;
    win11::Caption caption;
    UINT taskbarCreated = 0;
    NOTIFYICONDATAW nid{};
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> uiCtl, signInCtl;
    ComPtr<ICoreWebView2> ui, signIn;
    ComPtr<ICoreWebView2SharedBuffer> ring;
    BYTE* ringData = nullptr;
    UINT32 ringAt = 0;
    bool uiReady = false;

    json::Value settings;
    std::shared_ptr<Cloud> cloud = std::make_shared<Cloud>();
    std::vector<Camera> cameras;
    std::unique_ptr<Session> session;
    int epoch = 0;  // goes up with every session: what an older one still sends is ignored
    std::string state = "loading", detail;

    bool fullscreen = false, pip = false;
    POINT grip{};  // of the cursor in the picture-in-picture window that is being dragged
    WINDOWPLACEMENT placement{sizeof placement};  // of the normal window, while it is one of these
} g;

std::mutex postMutex;
std::deque<std::function<void()>> posted;

// Runs f on the window's thread.
void Post(std::function<void()> f) {
    { std::lock_guard lock(postMutex); posted.push_back(std::move(f)); }
    PostMessageW(g.main, WM_RUN, 0, 0);
}

void RunPosted() {
    std::deque<std::function<void()>> work;
    { std::lock_guard lock(postMutex); work.swap(posted); }
    for (auto& f : work) f();
}

void SaveSettings() { WriteFileBytes(DataDir() / L"settings.json", json::Dump(g.settings, true)); }

void Tell(const json::Value& v) {
    if (g.ui && g.uiReady) g.ui->PostWebMessageAsJson(Widen(json::Dump(v)).c_str());
}

void TellState() {
    json::Value v;
    v["t"] = "state";
    v["state"] = g.state;
    v["detail"] = g.detail;
    Tell(v);
}

void SetState(const std::string& state, const std::string& detail = {}) {
    g.state = state;
    g.detail = detail;
    TellState();
}

void TellCameras() {
    json::Value v;
    v["t"] = "cameras";
    v["current"] = g.session ? g.session->Cam().did : "";
    v["list"] = json::Value::MakeArray();
    for (auto& c : g.cameras) {
        json::Value o;
        o["did"] = c.did;
        o["name"] = c.name;
        v["list"].Push(o);
    }
    Tell(v);
}

void SendMedia(const Media& m) {
    if (!g.uiReady || !g.ringData || m.data.size() > kRingSize / 4) return;
    if (g.ringAt + m.data.size() > kRingSize) g.ringAt = 0;
    memcpy(g.ringData + g.ringAt, m.data.data(), m.data.size());
    wchar_t text[200];
    swprintf_s(text, L"{\"t\":\"media\",\"codec\":%d,\"key\":%s,\"rate\":%d,\"at\":%u,\"size\":%u}", m.codec,
               m.key ? L"true" : L"false", m.sampleRate, g.ringAt, (UINT32)m.data.size());
    g.ringAt += (UINT32)m.data.size();
    g.ui->PostWebMessageAsJson(text);
}

void StopSession() {
    ++g.epoch;
    if (!g.session) return;
    // Ending it may take as long as a request that is under way: not on the window's thread.
    std::thread([s = std::move(g.session)]() mutable { s.reset(); }).detach();
}

void Watch(const std::string& did) {
    auto it = std::find_if(g.cameras.begin(), g.cameras.end(), [&](const Camera& c) { return c.did == did; });
    if (it == g.cameras.end()) return;
    StopSession();
    g.settings["camera"] = it->did;
    g.settings["region"] = it->region;
    SaveSettings();
    const int epoch = g.epoch;
    Session::Events events;
    events.status = [epoch](const std::string& state, const std::string& detail) {
        Post([=] {
            if (epoch != g.epoch) return;
            if (state == "signedout") StopSession();
            SetState(state, detail);
        });
    };
    events.media = [epoch](Media&& m) {
        Post([epoch, m = std::move(m)] { if (epoch == g.epoch) SendMedia(m); });
    };
    g.session = std::make_unique<Session>(g.cloud, *it, g.settings["quality"].AsInt(2), std::move(events));
    TellCameras();
}

void StoreToken() {
    g.settings["token"] = Protect(g.cloud->PassToken());
    SaveSettings();
}

void LoadCameras() {
    StopSession();
    SetState("loading");
    const int epoch = g.epoch;
    std::thread([epoch, cloud = g.cloud, region = g.settings["region"].AsString()] {
        std::vector<Camera> list;
        std::string state, detail;
        try {
            list = cloud->Cameras(region);
            if (list.empty()) state = "nocameras";
        } catch (const SignInNeeded& e) {
            state = "signedout";
            if (cloud->HasToken()) detail = e.what();
        } catch (const std::exception& e) {
            state = "error";
            detail = e.what();
        }
        Post([=] {
            if (epoch != g.epoch) return;
            g.cameras = list;
            TellCameras();
            if (!state.empty()) return SetState(state, detail);
            StoreToken();
            const std::string saved = g.settings["camera"].AsString();
            bool known = std::any_of(list.begin(), list.end(), [&](const Camera& c) { return c.did == saved; });
            Watch(known ? saved : list[0].did);
        });
    }).detach();
}

// ---------- layout ----------

void Layout() {
    if (!g.main) return;
    RECT rc;
    GetClientRect(g.main, &rc);
    rc.top = std::min<LONG>(win11::Caption::inset(g.main), rc.bottom);
    if (g.signInCtl) {  // the page keeps only its bar, the rest is Xiaomi's
        RECT bar = rc;
        bar.bottom = rc.top = std::min<LONG>(rc.top + MulDiv(kSignInBarDip, GetDpiForWindow(g.main), 96), rc.bottom);
        g.signInCtl->put_Bounds(rc);
        rc = bar;
    }
    if (g.uiCtl) g.uiCtl->put_Bounds(rc);
}

void TellMode() {
    json::Value v;
    v["t"] = "mode";
    v["fullscreen"] = g.fullscreen;
    v["pip"] = g.pip;
    Tell(v);
}

void SetFullscreen(bool on) {
    if (on == g.fullscreen || g.pip) return;
    g.fullscreen = on;
    const LONG_PTR style = GetWindowLongPtrW(g.main, GWL_STYLE);
    if (on) {
        GetWindowPlacement(g.main, &g.placement);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(g.main, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT& r = mi.rcMonitor;
        SetWindowLongPtrW(g.main, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g.main, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongPtrW(g.main, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g.main, &g.placement);
        SetWindowPos(g.main, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    }
    g.caption.sync(g.main);
    Layout();
    TellMode();
}

void RememberPip() {
    RECT r;
    GetWindowRect(g.main, &r);
    json::Value p;
    p["x"] = (int)r.left;
    p["y"] = (int)r.top;
    p["w"] = (int)(r.right - r.left);
    g.settings["pip"] = p;
}

// A small frameless window above all others, 16:9 like the picture. The page starts its moving and sizing (DragWindow).
void SetPip(bool on) {
    if (on == g.pip || g.signInCtl) return;
    if (on) SetFullscreen(false);
    const LONG_PTR style = GetWindowLongPtrW(g.main, GWL_STYLE), exStyle = GetWindowLongPtrW(g.main, GWL_EXSTYLE);
    const DWM_WINDOW_CORNER_PREFERENCE corners = on ? DWMWCP_ROUND : DWMWCP_DEFAULT;
    DwmSetWindowAttribute(g.main, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof corners);
    if (on) {
        GetWindowPlacement(g.main, &g.placement);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(g.main, MONITOR_DEFAULTTONEAREST), &mi);
        const int dpi = GetDpiForWindow(g.main), gap = MulDiv(16, dpi, 96);
        int w = MulDiv(400, dpi, 96), h = w * 9 / 16;
        int x = mi.rcWork.right - w - gap, y = mi.rcWork.bottom - h - gap;
        const json::Value saved = g.settings["pip"];
        if (saved["w"].AsInt() > 0) {
            const int sw = saved["w"].AsInt(), sh = sw * 9 / 16;
            const POINT middle{saved["x"].AsInt() + sw / 2, saved["y"].AsInt() + sh / 2};
            if (MonitorFromPoint(middle, MONITOR_DEFAULTTONULL)) { x = saved["x"].AsInt(); y = saved["y"].AsInt(); w = sw; h = sh; }
        }
        g.pip = true;
        if (IsZoomed(g.main)) ShowWindow(g.main, SW_SHOWNORMAL);
        ShowWindow(g.main, SW_HIDE);  // the taskbar notices WS_EX_TOOLWINDOW only on a window being shown
        SetWindowLongPtrW(g.main, GWL_EXSTYLE, exStyle | WS_EX_TOOLWINDOW);
        SetWindowLongPtrW(g.main, GWL_STYLE, (GetWindowLongPtrW(g.main, GWL_STYLE) & ~WS_OVERLAPPEDWINDOW) | WS_POPUP | WS_THICKFRAME);
        SetWindowPos(g.main, HWND_TOPMOST, x, y, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        SetTimer(g.main, kPipTimer, 1000, nullptr);
    } else {
        KillTimer(g.main, kPipTimer);
        RememberPip();
        g.pip = false;
        ShowWindow(g.main, SW_HIDE);
        SetWindowLongPtrW(g.main, GWL_EXSTYLE, exStyle & ~WS_EX_TOOLWINDOW);
        SetWindowLongPtrW(g.main, GWL_STYLE, (style & ~(WS_POPUP | WS_VISIBLE)) | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g.main, &g.placement);
        SetWindowPos(g.main, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        SaveSettings();
    }
    g.caption.sync(g.main);
    Layout();
    TellMode();
}

// ---------- tray ----------

void ShowMain() {
    SetPip(false);
    ShowWindow(g.main, IsIconic(g.main) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g.main);
}

void AddTrayIcon() {
    g.nid.cbSize = sizeof g.nid;
    g.nid.hWnd = g.main;
    g.nid.uID = 1;
    g.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g.nid.uCallbackMessage = WM_TRAY;
    if (!g.nid.hIcon)  // once: the icon is added again each time Explorer starts anew
        g.nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                        GetSystemMetrics(SM_CYSMICON), 0);
    wcscpy_s(g.nid.szTip, L"MiCam");
    Shell_NotifyIconW(NIM_ADD, &g.nid);
}

void ShowTrayMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, kMenuOpen, L"Open");
    AppendMenuW(m, MF_STRING | (g.pip ? MF_CHECKED : 0) | (g.signInCtl ? MF_GRAYED : 0), kMenuPip, L"Picture in picture");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kMenuExit, L"Exit");
    SetMenuDefaultItem(m, kMenuOpen, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g.main);
    const UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.main, nullptr);
    DestroyMenu(m);
    if (cmd == kMenuOpen) ShowMain();
    else if (cmd == kMenuPip) SetPip(!g.pip);
    else if (cmd == kMenuExit) PostMessageW(g.main, WM_CLOSE, 0, 0);
}

void DragWindow(int hit) {
    if (!g.pip || hit < HTCAPTION || hit > HTBOTTOMRIGHT || !(GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000)) return;
    POINT p;
    GetCursorPos(&p);
    ReleaseCapture();
    // Posted: Windows moves the window in a loop of its own, and the media queue must not wait for that.
    PostMessageW(g.main, WM_NCLBUTTONDOWN, hit, MAKELPARAM(p.x, p.y));
}

void PaintCaption(HDC dc) {
    win11::Caption::clearGlass(g.main, dc);
    RECT r = win11::Caption::artwork(g.main);
    if (IsRectEmpty(&r)) return;
    const int dpi = GetDpiForWindow(g.main);
    r.left += MulDiv(16, dpi, 96);
    HFONT font = CreateFontW(-MulDiv(14, dpi, 96), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, kForeground);
    DrawTextW(dc, L"MiCam", -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(font);
}

// ---------- sign-in: Xiaomi's own page in this window ----------

void CloseSignIn() {
    if (g.signInCtl) g.signInCtl->Close();
    g.signInCtl.Reset();
    g.signIn.Reset();
    Layout();
}

void CheckSignIn() {
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2CookieManager> jar;
    if (!g.signIn || FAILED(g.signIn.As(&w2)) || FAILED(w2->get_CookieManager(&jar))) return;
    jar->GetCookies(kCookieUrl, Callback<ICoreWebView2GetCookiesCompletedHandler>([](HRESULT hr, ICoreWebView2CookieList* list) -> HRESULT {
        if (FAILED(hr) || !list || !g.signIn) return S_OK;
        std::string userId, token;
        UINT count = 0;
        list->get_Count(&count);
        for (UINT i = 0; i < count; ++i) {
            ComPtr<ICoreWebView2Cookie> c;
            LPWSTR name = nullptr, value = nullptr;
            if (FAILED(list->GetValueAtIndex(i, &c))) continue;
            c->get_Name(&name);
            c->get_Value(&value);
            if (name && value && !wcscmp(name, L"userId")) userId = Narrow(value);
            if (name && value && !wcscmp(name, L"passToken")) token = Narrow(value);
            CoTaskMemFree(name);
            CoTaskMemFree(value);
        }
        if (userId.empty() || token.empty()) return S_OK;
        Log("sign-in: done");
        g.cloud->SetToken(userId, token);
        g.settings["user"] = userId;
        StoreToken();
        Post([] { CloseSignIn(); LoadCameras(); });
        return S_OK;
    }).Get());
}

void ClearXiaomiCookies(ICoreWebView2* view) {
    ComPtr<ICoreWebView2> v(view);
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2CookieManager> jar;
    if (v && SUCCEEDED(v.As(&w2)) && SUCCEEDED(w2->get_CookieManager(&jar))) jar->DeleteAllCookies();
}

void OpenSignIn() {
    if (!g.env || g.signInCtl) return;
    SetPip(false);
    StopSession();
    SetState("signin");
    ClearXiaomiCookies(g.ui.Get());  // an expired token would look like a finished sign-in
    g.env->CreateCoreWebView2Controller(g.main, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>([](HRESULT hr, ICoreWebView2Controller* ctl) -> HRESULT {
        if (FAILED(hr) || !ctl) { SetState("signedout", "The sign-in page could not be opened"); return S_OK; }
        if (g.state != "signin" || g.signInCtl) { ctl->Close(); return S_OK; }
        g.signInCtl = ctl;
        ctl->get_CoreWebView2(&g.signIn);
        ComPtr<ICoreWebView2Settings> s;
        g.signIn->get_Settings(&s);
        s->put_IsWebMessageEnabled(FALSE);
        s->put_AreDevToolsEnabled(FALSE);
        g.signIn->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT { CheckSignIn(); return S_OK; }).Get(), nullptr);
        g.signIn->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2* view, ICoreWebView2NewWindowRequestedEventArgs* a) -> HRESULT {
                LPWSTR uri = nullptr;
                a->put_Handled(TRUE);
                if (SUCCEEDED(a->get_Uri(&uri)) && uri && !_wcsnicmp(uri, L"https://", 8)) view->Navigate(uri);
                CoTaskMemFree(uri);
                return S_OK;
            }).Get(), nullptr);
        Layout();
        g.signIn->Navigate(kSignInUrl);
        ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return S_OK;
    }).Get());
}

void SignOut() {
    StopSession();
    g.cloud->SetToken("", "");
    for (auto k : {"token", "user", "camera"}) g.settings[k] = "";
    SaveSettings();
    ClearXiaomiCookies(g.ui.Get());
    g.cameras.clear();
    TellCameras();
    SetState("signedout");
}

// ---------- the page ----------

void OnReady() {
    g.uiReady = true;
    ComPtr<ICoreWebView2_17> w17;
    if (!g.ring) {
        ComPtr<ICoreWebView2Environment12> e12;
        if (SUCCEEDED(g.env.As(&e12)) && SUCCEEDED(e12->CreateSharedBuffer(kRingSize, &g.ring))) g.ring->get_Buffer(&g.ringData);
    }
    if (!g.ring || FAILED(g.ui.As(&w17)) ||
        FAILED(w17->PostSharedBufferToScript(g.ring.Get(), COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY, L"{}")))
        return SetState("error", "Please update the Microsoft Edge WebView2 Runtime");
    json::Value v;
    v["t"] = "settings";
    v["quality"] = g.settings["quality"].AsInt(2);
    v["volume"] = g.settings["volume"].AsNumber(1);
    v["muted"] = g.settings["muted"].AsBool();
    Tell(v);
    TellCameras();
    TellMode();
    TellState();
    if (g.session) g.session->SetQuality(g.settings["quality"].AsInt(2));  // the page was reloaded and needs a key frame
    else if (g.state == "loading") LoadCameras();
}

void OnUiMessage(const json::Value& m) {
    const std::string& cmd = m["cmd"].AsString();
    if (cmd == "ready") OnReady();
    else if (cmd == "signIn") OpenSignIn();
    else if (cmd == "cancelSignIn") { CloseSignIn(); SetState("signedout"); }
    else if (cmd == "signOut") SignOut();
    else if (cmd == "select") Watch(m["did"].AsString());
    else if (cmd == "reload") LoadCameras();
    else if (cmd == "retry") { if (g.session) g.session->Retry(); }
    else if (cmd == "move") { if (g.session) g.session->Move(std::clamp(m["to"].AsInt(), (int)kMotorLeft, (int)kMotorDown)); }
    else if (cmd == "power") { if (g.session) g.session->SetPower(m["on"].AsBool()); }
    else if (cmd == "pip") SetPip(m["on"].AsBool());
    else if (cmd == "drag") DragWindow(m["hit"].AsInt());
    else if (cmd == "fullscreen") SetFullscreen(!g.fullscreen);
    else if (cmd == "exitFullscreen") SetFullscreen(false);
    else if (cmd == "log") Log("page: %.300s", m["text"].AsString().c_str());
    else if (cmd == "quality") {
        g.settings["quality"] = std::clamp(m["value"].AsInt(2), 0, 2);
        SaveSettings();
        if (g.session) g.session->SetQuality(g.settings["quality"].AsInt());
    } else if (cmd == "volume") {
        g.settings["volume"] = std::clamp(m["value"].AsNumber(1), 0.0, 1.0);
        g.settings["muted"] = m["muted"].AsBool();
        SaveSettings();
    }
}

void StartWeb();

HRESULT OnUiCreated(HRESULT hr, ICoreWebView2Controller* ctl) {
    if (FAILED(hr) || !ctl) { Log("window page: %08lX", hr); return S_OK; }
    g.uiCtl = ctl;
    ctl->get_CoreWebView2(&g.ui);
    ComPtr<ICoreWebView2Controller2> c2;
    if (SUCCEEDED(g.uiCtl.As(&c2))) c2->put_DefaultBackgroundColor({255, GetRValue(kBackground), GetGValue(kBackground), GetBValue(kBackground)});
    ComPtr<ICoreWebView2Settings> s;
    g.ui->get_Settings(&s);
    s->put_AreDefaultContextMenusEnabled(FALSE);
    s->put_IsZoomControlEnabled(FALSE);
    s->put_IsStatusBarEnabled(FALSE);
    ComPtr<ICoreWebView2Settings3> s3;
    if (SUCCEEDED(s.As(&s3))) s3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
    ComPtr<ICoreWebView2_3> w3;
    if (SUCCEEDED(g.ui.As(&w3)))
        w3->SetVirtualHostNameToFolderMapping(L"micam.example", (ExeDir() / L"ui").c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
    g.ui->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>([](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
        LPWSTR text = nullptr;
        if (SUCCEEDED(a->get_WebMessageAsJson(&text)) && text) {
            const json::Value v = json::Parse(Narrow(text));
            Post([v] { OnUiMessage(v); });
        }
        CoTaskMemFree(text);
        return S_OK;
    }).Get(), nullptr);
    g.ui->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>([](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) -> HRESULT {
        LPWSTR uri = nullptr;
        a->get_Uri(&uri);
        if (!uri || wcscmp(uri, kUiUrl)) a->put_Cancel(TRUE);
        CoTaskMemFree(uri);
        g.uiReady = false;
        return S_OK;
    }).Get(), nullptr);
    g.ui->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>([](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* a) -> HRESULT {
        COREWEBVIEW2_PROCESS_FAILED_KIND kind;
        a->get_ProcessFailedKind(&kind);
        Log("web process failed, kind %d", (int)kind);
        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) Post([] { if (g.ui) g.ui->Reload(); });
        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) Post([] {
            const bool signingIn = g.state == "signin";
            g.uiReady = false;
            g.ringData = nullptr;
            g.ring.Reset();
            g.signIn.Reset();
            g.signInCtl.Reset();
            g.ui.Reset();
            g.uiCtl.Reset();
            g.env.Reset();
            if (signingIn) g.state = "signedout";
            StartWeb();
        });
        return S_OK;
    }).Get(), nullptr);
    Layout();
    g.ui->Navigate(kUiUrl);
    g.uiCtl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    return S_OK;
}

void StartWeb() {
    auto options = Make<CoreWebView2EnvironmentOptions>();
    options->put_AdditionalBrowserArguments(L"--autoplay-policy=no-user-gesture-required");
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, (DataDir() / L"WebView2").c_str(), options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(res) || !env) {
                Log("web environment: %08lX", res);
                MessageBoxW(g.main, L"Could not start the WebView2 Runtime.", L"MiCam", MB_ICONERROR);
                return S_OK;
            }
            g.env = env;
            return env->CreateCoreWebView2Controller(g.main, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(OnUiCreated).Get());
        }).Get());
    if (FAILED(hr)) MessageBoxW(g.main, L"The WebView2 Runtime is not installed.", L"MiCam", MB_ICONERROR);
}

// ---------- window ----------

void SavePlacement() {
    WINDOWPLACEMENT p{sizeof p};
    if (g.pip) RememberPip();
    if (g.fullscreen || g.pip) p = g.placement;
    else if (!GetWindowPlacement(g.main, &p)) return;
    json::Value w;
    w["x"] = (int)p.rcNormalPosition.left;
    w["y"] = (int)p.rcNormalPosition.top;
    w["w"] = (int)(p.rcNormalPosition.right - p.rcNormalPosition.left);
    w["h"] = (int)(p.rcNormalPosition.bottom - p.rcNormalPosition.top);
    w["max"] = p.showCmd == SW_SHOWMAXIMIZED;
    g.settings["window"] = w;
    SaveSettings();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LRESULT handled = 0;
    if (g.caption.handle(hwnd, msg, wp, lp, handled)) return handled;
    if (msg == g.taskbarCreated && msg) {
        AddTrayIcon();
        return 0;
    }
    switch (msg) {
    case WM_RUN:
        RunPosted();
        return 0;
    case WM_NCCALCSIZE:
        if (g.pip) return 0;  // the sizing frame is there but takes no space
        break;
    case WM_SIZING:
        if (!g.pip) break;
        {
            MONITORINFO mi{sizeof mi};
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            KeepShape(wp, *(RECT*)lp, mi.rcWork, mi.rcMonitor);
        }
        return TRUE;
    case WM_ENTERSIZEMOVE: {
        RECT r;
        GetWindowRect(hwnd, &r);
        GetCursorPos(&g.grip);
        g.grip = {g.grip.x - r.left, g.grip.y - r.top};
        return 0;
    }
    case WM_MOVING: {
        if (!g.pip) break;
        // From the cursor, not from the proposed place: that one starts at the snapped place and would never let go.
        RECT& r = *(RECT*)lp;
        POINT p;
        GetCursorPos(&p);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
        OffsetRect(&r, p.x - g.grip.x - r.left, p.y - g.grip.y - r.top);
        SnapMove(r, mi.rcWork, mi.rcMonitor, MulDiv(16, GetDpiForWindow(hwnd), 96));
        return TRUE;
    }
    case WM_EXITSIZEMOVE:
        if (g.pip) { RememberPip(); SaveSettings(); }
        return 0;
    case WM_TIMER:  // stays above the others, also those that came on top later, and Show Desktop
        if (wp == kPipTimer && g.pip) {
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    case WM_SIZE:
        if (g.pip && wp == SIZE_MINIMIZED) { PostMessageW(hwnd, WM_TIMER, kPipTimer, 0); return 0; }
        Layout();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOVE:
        if (g.uiCtl) g.uiCtl->NotifyParentWindowPositionChanged();
        if (g.signInCtl) g.signInCtl->NotifyParentWindowPositionChanged();
        return 0;
    case WM_SETFOCUS:
        if (auto& c = g.signInCtl ? g.signInCtl : g.uiCtl) c->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBRUSH b = CreateSolidBrush(kBackground);
        FillRect(dc, &rc, b);
        DeleteObject(b);
        PaintCaption(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DPICHANGED: {
        const RECT& r = *(RECT*)lp;
        SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO:
        if (g.pip) {
            const int w = MulDiv(240, GetDpiForWindow(hwnd), 96);
            ((MINMAXINFO*)lp)->ptMinTrackSize = {w, w * 9 / 16};
            return 0;
        }
        ((MINMAXINFO*)lp)->ptMinTrackSize = {MulDiv(480, GetDpiForWindow(hwnd), 96), MulDiv(360, GetDpiForWindow(hwnd), 96)};
        return 0;
    case WM_SYSCOMMAND:
        if (g.pip && ((wp & 0xFFF0) == SC_MINIMIZE || (wp & 0xFFF0) == SC_MAXIMIZE)) return 0;
        if ((wp & 0xFFF0) == SC_MINIMIZE) {  // to the tray
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        if ((wp & 0xFFF0) == SC_KEYMENU && lp == 0) return 0;  // no menu bar to enter with a lone Alt
        break;
    case WM_SHOW_MAIN:
        ShowMain();
        return 0;
    case WM_TRAY:
        if (lp == WM_LBUTTONUP) ShowMain();
        else if (lp == WM_RBUTTONUP) ShowTrayMenu();
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC && g.session) g.session->Retry();
        return TRUE;
    case WM_CLOSE:
        SavePlacement();
        ShowWindow(hwnd, SW_HIDE);
        ++g.epoch;
        g.session.reset();  // says goodbye to the camera
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g.nid);
        CloseSignIn();
        if (g.uiCtl) g.uiCtl->Close();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    HANDLE once = CreateMutexW(nullptr, TRUE, L"MiCam-single-instance");
    if (once && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kClass, nullptr)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_SHOW_MAIN, 0, 0);
        }
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    LogInit(DataDir() / L"log.txt");

    std::string text;
    if (ReadFileBytes(DataDir() / L"settings.json", text)) g.settings = json::Parse(text);
    if (!g.settings.IsObject()) g.settings = json::Value::MakeObject();
    g.cloud->SetToken(g.settings["user"].AsString(), Unprotect(g.settings["token"].AsString()));
    if (!g.cloud->HasToken()) g.state = "signedout";

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    const UINT dpi = GetDpiForSystem();
    g.main = CreateWindowExW(0, kClass, L"MiCam", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                             MulDiv(1120, dpi, 96), MulDiv(690, dpi, 96), nullptr, nullptr, inst, nullptr);
    if (!g.main) return 1;
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();
    win11::Caption::palette(g.main, true, kBackground, kForeground);
    g.caption.sync(g.main);
    SetWindowPos(g.main, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    const json::Value w = g.settings["window"];
    int show = SW_SHOWNORMAL;
    if (w["w"].AsInt() > 0) {
        WINDOWPLACEMENT p{sizeof p};
        p.rcNormalPosition = {w["x"].AsInt(), w["y"].AsInt(), w["x"].AsInt() + w["w"].AsInt(), w["y"].AsInt() + w["h"].AsInt()};
        p.showCmd = SW_HIDE;
        if (MonitorFromRect(&p.rcNormalPosition, MONITOR_DEFAULTTONULL)) SetWindowPlacement(g.main, &p);
        if (w["max"].AsBool()) show = SW_SHOWMAXIMIZED;
    }
    ShowWindow(g.main, show);
    StartWeb();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ExitProcess(0);  // without waiting for detached requests
}
