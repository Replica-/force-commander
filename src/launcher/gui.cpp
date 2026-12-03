// FCLauncher settings window: edits fclauncher.ini and starts the game.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <cwctype>
#include <iterator>
#include <string>
#include <vector>

#include "launcher.h"

namespace {

enum : int {
    kIdGamePath = 100,
    kIdBrowse,
    kIdRenderer,
    kIdOpenFolder,
    kIdSave,
    kIdStatus,
    kIdGroupGfx,
    kIdAffinity,
    kIdNoCd,
    kIdFirstChoice = 200,  // one per kChoices entry
    kIdFirstToggle = 300,  // one per kToggles entry
};

struct Item {
    const wchar_t* value;  // written to the ini; L"" = remove the key (renderer's own value)
    const wchar_t* label;
};

struct Choice {
    const wchar_t* section;
    const wchar_t* key;
    const wchar_t* label;
    bool editable;  // the user may type a value that isn't in the list
    std::vector<Item> items;
};

const wchar_t kKeep[] = L"Renderer's own setting";

const Choice kChoices[] = {
    {L"Widescreen", L"Aspect", L"Widescreen", false,
     {{L"off", L"Off (original 4:3)"},
      {L"auto", L"Auto (match my screen)"},
      {L"16:9", L"16:9"},
      {L"16:10", L"16:10"},
      {L"21:9", L"21:9 (ultrawide)"}}},
    {L"Widescreen", L"Hud", L"Widescreen HUD", false,
     {{L"compact", L"Compact, in the corners (free cursor)"},
      {L"center", L"Centred 4:3 (mouse off at sides)"}}},
    {L"Widescreen", L"HudScale", L"Compact HUD size", false,
     {{L"0.75", L"75%"}, {L"0.6", L"60%"}, {L"0.9", L"90%"}, {L"1", L"100%"}}},
    {L"Display", L"RevealTerrain", L"Unexplored terrain", false,
     {{L"0.5", L"Shown, dimmed"}, {L"0.3", L"Shown, dark"}, {L"0.75", L"Shown, bright"}, {L"0", L"Black (original)"}}},
    {L"Display", L"MenuSpeed", L"Menu animations", false,
     {{L"2", L"2x faster"}, {L"1.5", L"1.5x faster"}, {L"3", L"3x faster"}, {L"1", L"Original speed"}}},
    {L"dgVoodoo.General", L"OutputAPI", L"Output API", false,
     {{L"", kKeep},
      {L"bestavailable", L"Best available"},
      {L"d3d11_fl11_0", L"Direct3D 11 (feature level 11.0)"},
      {L"d3d11_fl10_1", L"Direct3D 11 (feature level 10.1)"},
      {L"d3d11_fl10_0", L"Direct3D 11 (feature level 10.0)"},
      {L"d3d11warp", L"Direct3D 11 software (slow, for testing)"}}},
    {L"dgVoodoo.DirectX", L"Resolution", L"Render resolution", true,
     {{L"", kKeep},
      {L"unforced", L"Game's own resolution"},
      {L"2x", L"2x the game's resolution"},
      {L"3x", L"3x the game's resolution"},
      {L"4x", L"4x the game's resolution"},
      {L"max", L"Your desktop resolution"},
      {L"max_isf", L"Desktop, integer scale only (sharpest)"}}},
    {L"dgVoodoo.DirectX", L"Antialiasing", L"Antialiasing", false,
     {{L"", kKeep},
      {L"appdriven", L"Let the game decide"},
      {L"off", L"Off"},
      {L"2x", L"2x MSAA"},
      {L"4x", L"4x MSAA"},
      {L"8x", L"8x MSAA"},
      {L"16x", L"16x MSAA"}}},
    {L"dgVoodoo.DirectX", L"Filtering", L"Texture filtering", false,
     {{L"", kKeep},
      {L"appdriven", L"Let the game decide"},
      {L"pointsampled", L"Point (pixelated)"},
      {L"bilinear", L"Bilinear"},
      {L"trilinear", L"Trilinear"},
      {L"4", L"Anisotropic 4x"},
      {L"8", L"Anisotropic 8x"},
      {L"16", L"Anisotropic 16x"}}},
    {L"dgVoodoo.General", L"ScalingMode", L"Picture shape (4:3)", false,
     {{L"", kKeep},
      {L"stretched_4_3", L"4:3, stretched to screen height"},
      {L"stretched_ar", L"Keep the game's aspect ratio"},
      {L"centered_ar", L"Keep aspect ratio, no upscale"},
      {L"stretched", L"Stretch to fill the screen"},
      {L"centered", L"Centered, unscaled"},
      {L"stretched_4_3_crt", L"4:3 with CRT look"},
      {L"unspecified", L"Let the driver decide"}}},
};

struct Toggle {
    const wchar_t* section;
    const wchar_t* key;
    const wchar_t* label;
    bool defaultOn;
};

const Toggle kToggles[] = {
    {L"dgVoodoo.General", L"FullScreenMode", L"Start full screen (Alt+Enter)", true},
    {L"Display", L"PauseInBackground", L"Pause in background", true},
    {L"Display", L"FreeCursor", L"Free mouse cursor", true},
    {L"Display", L"ResponsiveCamera", L"Responsive camera (one tick less lag)", true},
    {L"Performance", L"LowLatency", L"Low-latency mode (less input lag)", true},
    {L"Performance", L"VSync", L"VSync (off = uncapped fps)", true},
    {L"Performance", L"GameThreadsOnOneCore", L"Other work on spare CPU cores", true},
    {L"dgVoodoo.DirectX", L"dgVoodooWatermark", L"dgVoodoo logo", false},
};

struct State {
    AppContext ctx;
    std::wstring rendererOverride;
    HWND wnd = nullptr;
    HFONT font = nullptr;
    int dpi = 96;
    bool renderersReady = false;
};
State* g = nullptr;

int S(int px) { return MulDiv(px, g->dpi, 96); }
HWND Ctl(int id) { return GetDlgItem(g->wnd, id); }

std::wstring Text(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n) GetWindowTextW(h, &s[0], n + 1);
    return s;
}

std::wstring Trimmed(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    size_t a = 0;
    while (a < s.size() && iswspace(s[a])) ++a;
    return s.substr(a);
}

std::wstring LowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring Ini(const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[1024];
    GetPrivateProfileStringW(sec, key, def, buf, (DWORD)std::size(buf), g->ctx.launcherIni.c_str());
    return Trimmed(buf);
}

bool IniHas(const wchar_t* sec, const wchar_t* key) {
    return Ini(sec, key, L"\x1") != L"\x1";
}

void IniSet(const wchar_t* sec, const wchar_t* key, const std::wstring& value, bool remove = false) {
    WritePrivateProfileStringW(sec, key, remove ? nullptr : value.c_str(), g->ctx.launcherIni.c_str());
}

HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, DWORD ex = 0) {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g->wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g->font, FALSE);
    return c;
}

void Label(const wchar_t* text, int x, int y, int w) { Make(L"STATIC", text, SS_LEFT, x, y + 4, w, 20, -1); }

// ---------------------------------------------------------------------------------------

bool SamePath(const std::wstring& a, const std::wstring& b) { return LowerW(a) == LowerW(b); }

GamePaths CurrentGame() { return FindGame(g->ctx, Trimmed(Text(Ctl(kIdGamePath)))); }

std::wstring SelectedRenderer() {
    HWND c = Ctl(kIdRenderer);
    int i = (int)SendMessageW(c, CB_GETCURSEL, 0, 0);
    if (i < 0) return L"";
    wchar_t buf[260];
    SendMessageW(c, CB_GETLBTEXT, i, (LPARAM)buf);
    return buf;
}

void FillRenderers(const std::wstring& want) {
    HWND c = Ctl(kIdRenderer);
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    std::vector<std::wstring> names = ListRenderers(g->ctx);
    bool present = false;
    for (const auto& n : names) present |= SamePath(n, want);
    if (!present && !want.empty()) names.insert(names.begin(), want);  // keep the saved choice visible
    int sel = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)names[i].c_str());
        if (SamePath(names[i], want)) sel = (int)i;
    }
    SendMessageW(c, CB_SETCURSEL, sel, 0);
}

// dgVoodoo controls only matter when the renderer ships a dgVoodoo.conf.
void UpdateGraphicsEnabled() {
    std::wstring r = SelectedRenderer();
    std::wstring dir = g->ctx.renderersDir + L"\\" + r;
    bool hasDir = GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES;
    bool on = !hasDir || GetFileAttributesW((dir + L"\\dgVoodoo.conf").c_str()) != INVALID_FILE_ATTRIBUTES;
    for (int i = 0; i < (int)std::size(kChoices); ++i) EnableWindow(Ctl(kIdFirstChoice + i), on);
    for (int i = 0; i < (int)std::size(kToggles); ++i) EnableWindow(Ctl(kIdFirstToggle + i), on);
    SetWindowTextW(Ctl(kIdGroupGfx), on ? L"Graphics" : L"Graphics (not used by this renderer)");
}

void UpdateStatus() {
    GamePaths game = CurrentGame();
    if (game.found) {
        if (!g->renderersReady) {
            try {
                EnsureRenderers(g->ctx, game);
                g->renderersReady = true;
                std::wstring keep = SelectedRenderer();
                FillRenderers(keep.empty() ? Ini(L"Renderer", L"Name", L"dgvoodoo") : keep);
                UpdateGraphicsEnabled();
            } catch (const LaunchError& e) {
                MessageBoxW(g->wnd, e.message.c_str(), L"Force Commander Launcher", MB_ICONWARNING);
            }
        }
        SetWindowTextW(Ctl(kIdStatus), (L"Game found: " + game.gameDir).c_str());
    } else {
        SetWindowTextW(Ctl(kIdStatus), L"Game not found. Choose the folder that contains Resource\\focom.exe.");
    }
    EnableWindow(Ctl(IDOK), game.found);
    EnableWindow(Ctl(kIdOpenFolder), game.found);
}

void LoadSettings() {
    SetWindowTextW(Ctl(kIdGamePath), GamePathSetting(g->ctx).c_str());
    FillRenderers(g->rendererOverride.empty() ? Ini(L"Renderer", L"Name", L"dgvoodoo") : g->rendererOverride);

    for (int i = 0; i < (int)std::size(kChoices); ++i) {
        const Choice& c = kChoices[i];
        HWND h = Ctl(kIdFirstChoice + i);
        std::wstring v = IniHas(c.section, c.key) ? Ini(c.section, c.key, L"") : L"";
        int sel = -1;
        for (size_t j = 0; j < c.items.size(); ++j)
            if (LowerW(c.items[j].value) == LowerW(v)) sel = (int)j;
        if (sel < 0 && v.empty()) sel = 0;  // key missing: lists without a "keep" entry start at their default
        if (sel >= 0) {
            SendMessageW(h, CB_SETCURSEL, sel, 0);
        } else if (c.editable) {
            SetWindowTextW(h, v.c_str());
        } else {  // value from a hand-edited ini that isn't in the list: keep it selectable
            sel = (int)SendMessageW(h, CB_ADDSTRING, 0, (LPARAM)v.c_str());
            SendMessageW(h, CB_SETCURSEL, sel, 0);
        }
    }
    for (int i = 0; i < (int)std::size(kToggles); ++i) {
        const Toggle& t = kToggles[i];
        std::wstring v = LowerW(Ini(t.section, t.key, t.defaultOn ? L"true" : L"false"));
        CheckDlgButton(g->wnd, kIdFirstToggle + i, (v == L"true" || v == L"1") ? BST_CHECKED : BST_UNCHECKED);
    }
    unsigned long mask = wcstoul(Ini(L"Game", L"AffinityMask", L"1").c_str(), nullptr, 0);
    CheckDlgButton(g->wnd, kIdAffinity, mask ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(g->wnd, kIdNoCd, Ini(L"Game", L"NoCD", L"1") != L"0" ? BST_CHECKED : BST_UNCHECKED);
    UpdateGraphicsEnabled();
}

bool IsCompactResolution(const std::wstring& v) {
    // "1920x1440" or "1920x1440@60"
    size_t x = v.find(L'x');
    if (x == 0 || x == std::wstring::npos) return false;
    size_t at = v.find(L'@');
    auto digits = [&](size_t a, size_t b) {
        if (a >= b) return false;
        for (size_t i = a; i < b; ++i)
            if (!iswdigit(v[i])) return false;
        return true;
    };
    size_t end = at == std::wstring::npos ? v.size() : at;
    return digits(0, x) && digits(x + 1, end) && (at == std::wstring::npos || digits(at + 1, v.size()));
}

bool SaveSettings() {
    // Validate first so nothing is half-saved.
    std::vector<std::wstring> values(std::size(kChoices));
    for (int i = 0; i < (int)std::size(kChoices); ++i) {
        const Choice& c = kChoices[i];
        HWND h = Ctl(kIdFirstChoice + i);
        int sel = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
        std::wstring text = Trimmed(Text(h));
        std::wstring v;
        bool matched = false;
        for (const auto& it : c.items)
            if (text == it.label) v = it.value, matched = true;
        if (!matched && sel >= 0 && !c.editable) {
            wchar_t buf[260];
            SendMessageW(h, CB_GETLBTEXT, sel, (LPARAM)buf);
            v = buf;  // an extra value loaded from the ini
            matched = true;
        }
        if (!matched) {
            v = LowerW(text);
            bool known = false;
            for (const auto& it : c.items) known |= v == it.value;
            if (!known && !IsCompactResolution(v)) {
                MessageBoxW(g->wnd,
                            L"Render resolution must be one of the choices in the list, or a size such as "
                            L"1920x1440 (optionally with a refresh rate, as in 1920x1440@60).",
                            L"Force Commander Launcher", MB_ICONWARNING);
                SetFocus(h);
                return false;
            }
        }
        values[i] = v;
    }

    std::wstring path = Trimmed(Text(Ctl(kIdGamePath)));
    if (!path.empty() && SamePath(FindGame(g->ctx, path).gameDir, g->ctx.launcherDir)) path.clear();
    IniSet(L"Game", L"GamePath", path);

    unsigned long mask = wcstoul(Ini(L"Game", L"AffinityMask", L"1").c_str(), nullptr, 0);
    bool pin = IsDlgButtonChecked(g->wnd, kIdAffinity) == BST_CHECKED;
    IniSet(L"Game", L"AffinityMask", pin ? (mask ? std::to_wstring(mask) : L"1") : L"0");
    IniSet(L"Game", L"NoCD", IsDlgButtonChecked(g->wnd, kIdNoCd) == BST_CHECKED ? L"1" : L"0");
    IniSet(L"Renderer", L"Name", SelectedRenderer());

    for (int i = 0; i < (int)std::size(kChoices); ++i)
        IniSet(kChoices[i].section, kChoices[i].key, values[i], values[i].empty());
    for (int i = 0; i < (int)std::size(kToggles); ++i)
        IniSet(kToggles[i].section, kToggles[i].key,
               IsDlgButtonChecked(g->wnd, kIdFirstToggle + i) == BST_CHECKED ? L"true" : L"false");
    Log("Settings saved from the launcher window");
    return true;
}

void Browse() {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"Choose the Force Commander folder (the one with Resource\\focom.exe)");
    GamePaths cur = CurrentGame();
    IShellItem* start = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(cur.gameDir.c_str(), nullptr, IID_PPV_ARGS(&start)))) {
        dlg->SetFolder(start);
        start->Release();
    }
    if (SUCCEEDED(dlg->Show(g->wnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                std::wstring chosen = p;
                CoTaskMemFree(p);
                // Accept the Resource folder itself, too.
                std::wstring lower = LowerW(chosen);
                if (lower.size() > 9 && lower.compare(lower.size() - 9, 9, L"\\resource") == 0)
                    chosen.resize(chosen.size() - 9);
                SetWindowTextW(Ctl(kIdGamePath), chosen.c_str());
            }
            item->Release();
        }
    }
    dlg->Release();
}

void Play() {
    if (!SaveSettings()) return;
    try {
        SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        PrepareAndLaunch(g->ctx, LaunchOptions{});
        DestroyWindow(g->wnd);
    } catch (const LaunchError& e) {
        MessageBoxW(g->wnd, e.message.c_str(), L"Force Commander Launcher", MB_ICONERROR);
    }
}

void CreateControls() {
    const int W = 470;  // client width in 96-dpi pixels
    int y = 12;
    Label(L"Game folder", 14, y, 110);
    HWND path = Make(WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL, 128, y, W - 128 - 104, 24, kIdGamePath, WS_EX_CLIENTEDGE);
    SendMessageW(path, EM_SETCUEBANNER, TRUE, (LPARAM)L"(the folder FCLauncher.exe is in)");
    Make(WC_BUTTONW, L"Browse...", WS_TABSTOP | BS_PUSHBUTTON, W - 96, y - 1, 82, 26, kIdBrowse);
    y += 34;
    Label(L"Renderer", 14, y, 110);
    Make(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 128, y, W - 128 - 14, 300, kIdRenderer);
    y += 40;

    int rows = (int)std::size(kChoices);
    int toggleRows = ((int)std::size(kToggles) + 1) / 2;  // two checkboxes per row
    int groupH = 26 + rows * 32 + toggleRows * 26 + 8;
    Make(WC_BUTTONW, L"Graphics", BS_GROUPBOX, 8, y, W - 16, groupH, kIdGroupGfx);
    int gy = y + 24;
    for (int i = 0; i < rows; ++i) {
        const Choice& c = kChoices[i];
        Label(c.label, 22, gy, 120);
        HWND h = Make(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | (c.editable ? CBS_DROPDOWN : CBS_DROPDOWNLIST),
                      150, gy, W - 150 - 22, 300, kIdFirstChoice + i);
        for (const auto& it : c.items) SendMessageW(h, CB_ADDSTRING, 0, (LPARAM)it.label);
        if (c.editable) SendMessageW(h, CB_SETCUEBANNER, 0, (LPARAM)L"or type a size, e.g. 1920x1440");
        gy += 32;
    }
    for (int i = 0; i < (int)std::size(kToggles); ++i) {
        int col = i % 2, row = i / 2;
        Make(WC_BUTTONW, kToggles[i].label, WS_TABSTOP | BS_AUTOCHECKBOX, 22 + col * 215, gy + 2 + row * 26, 210, 22,
             kIdFirstToggle + i);
    }
    y += groupH + 10;

    Make(WC_BUTTONW, L"Compatibility", BS_GROUPBOX, 8, y, W - 16, 78, -1);
    Make(WC_BUTTONW, L"Run on one CPU core (avoids old timing and sound bugs)", WS_TABSTOP | BS_AUTOCHECKBOX,
         22, y + 22, W - 44, 22, kIdAffinity);
    Make(WC_BUTTONW, L"Skip the CD check", WS_TABSTOP | BS_AUTOCHECKBOX, 22, y + 46, W - 44, 22, kIdNoCd);
    y += 88;

    Make(L"STATIC", L"", SS_LEFT | SS_PATHELLIPSIS | SS_NOPREFIX, 14, y, W - 28, 20, kIdStatus);
    y += 28;
    Make(WC_BUTTONW, L"Open game folder", WS_TABSTOP | BS_PUSHBUTTON, 14, y, 130, 30, kIdOpenFolder);
    Make(WC_BUTTONW, L"Save", WS_TABSTOP | BS_PUSHBUTTON, W - 14 - 3 * 86 - 2 * 8, y, 86, 30, kIdSave);
    Make(WC_BUTTONW, L"Play", WS_TABSTOP | BS_DEFPUSHBUTTON, W - 14 - 2 * 86 - 8, y, 86, 30, IDOK);
    Make(WC_BUTTONW, L"Close", WS_TABSTOP | BS_PUSHBUTTON, W - 14 - 86, y, 86, 30, IDCANCEL);
    y += 30 + 14;

    RECT rc = {0, 0, S(W), S(y)};
    DWORD style = (DWORD)GetWindowLongPtrW(g->wnd, GWL_STYLE);
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, g->dpi);
    int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    SetWindowPos(g->wnd, nullptr, wa.left + (wa.right - wa.left - ww) / 2, wa.top + (wa.bottom - wa.top - wh) / 2, ww,
                 wh, SWP_NOZORDER);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: {
            int id = LOWORD(wp), code = HIWORD(wp);
            if (id == kIdBrowse && code == BN_CLICKED) Browse();
            else if (id == kIdGamePath && code == EN_CHANGE) UpdateStatus();
            else if (id == kIdRenderer && code == CBN_SELCHANGE) UpdateGraphicsEnabled();
            else if (id == kIdSave && code == BN_CLICKED) {
                if (SaveSettings()) SetWindowTextW(Ctl(kIdStatus), L"Settings saved.");
            } else if (id == kIdOpenFolder && code == BN_CLICKED) {
                GamePaths game = CurrentGame();
                if (game.found) ShellExecuteW(hwnd, L"open", game.gameDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (id == IDOK && IsWindowEnabled(Ctl(IDOK))) Play();
            else if (id == IDCANCEL) DestroyWindow(hwnd);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            // Plain window background behind labels and checkboxes.
            SetBkMode((HDC)wp, TRANSPARENT);
            return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int RunSettingsWindow(const AppContext& ctx, const std::wstring& rendererOverride, const std::wstring& screenshotPath) {
    State state;
    state.ctx = ctx;
    state.rendererOverride = rendererOverride;
    g = &state;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"FCLauncherSettings";
    // Borrow the game's icon from the user's own focom.exe; nothing of the game is built in.
    HICON iconBig = nullptr, iconSmall = nullptr;
    GamePaths game = FindGame(ctx, GamePathSetting(ctx));
    if (game.found) ExtractIconExW(game.gameExe.c_str(), 0, &iconBig, &iconSmall, 1);
    wc.hIcon = iconBig ? iconBig : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = iconSmall;
    RegisterClassExW(&wc);

    state.wnd = CreateWindowExW(0, wc.lpszClassName, L"Star Wars: Force Commander - Launcher",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT,
                                CW_USEDEFAULT, 100, 100, nullptr, nullptr, inst, nullptr);
    state.dpi = (int)GetDpiForWindow(state.wnd);
    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, state.dpi);
    state.font = CreateFontIndirectW(&ncm.lfMessageFont);

    CreateControls();
    LoadSettings();
    UpdateStatus();

    if (!screenshotPath.empty()) {
        // Testing: render the window off-screen without activating it, save it, and quit.
        RECT rc;
        GetWindowRect(state.wnd, &rc);
        int w = rc.right - rc.left, h = rc.bottom - rc.top;
        // Far outside the virtual desktop (not -32000, which Windows treats as minimised).
        SetWindowPos(state.wnd, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN) - w - 4000, 0, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        ShowWindow(state.wnd, SW_SHOWNOACTIVATE);
        UpdateWindow(state.wnd);
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        BITMAPINFO bi = {};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 24, BI_RGB};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        // Let the controls paint first, then capture through WM_PRINT.
        MSG pm;
        for (int i = 0; i < 20; ++i) {
            while (PeekMessageW(&pm, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&pm);
            Sleep(10);
        }
        PrintWindow(state.wnd, mem, 0);
        GdiFlush();
        DWORD row = ((DWORD)w * 3 + 3) & ~3u;
        BITMAPFILEHEADER fh = {0x4D42};
        bi.bmiHeader.biHeight = h;  // bottom-up on disk
        fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER);
        fh.bfSize = fh.bfOffBits + row * h;
        if (FILE* f = _wfopen(screenshotPath.c_str(), L"wb")) {
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f);
            for (int y = h - 1; y >= 0; --y) fwrite(static_cast<BYTE*>(bits) + y * row, 1, row, f);
            fclose(f);
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        DestroyWindow(state.wnd);
        DeleteObject(state.font);
        CoUninitialize();
        g = nullptr;
        return 0;
    }

    ShowWindow(state.wnd, SW_SHOWNORMAL);
    SetFocus(Ctl(IDOK));

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(state.wnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    DeleteObject(state.font);
    CoUninitialize();
    g = nullptr;
    return 0;
}
