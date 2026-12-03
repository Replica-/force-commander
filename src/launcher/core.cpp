// FCLauncher core: everything needed to prepare the install and start the game.
//
// Every launch it:
//   1. finds the game folder (GamePath in fclauncher.ini, or the launcher's own folder),
//   2. rewrites Resource\Focom.ini from a pristine backup so all paths point at that folder,
//   3. installs the chosen renderer (a folder under renderers\) into Resource\,
//   4. applies [dgVoodoo.*] overrides from fclauncher.ini to Resource\dgVoodoo.conf,
//   5. starts Resource\focom.exe suspended, sets CPU affinity, resumes it.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "launcher.h"

namespace {

// Files a renderer may provide. Only these names are ever removed from Resource\.
const wchar_t* const kManagedFiles[] = {
    L"ddraw.dll",   L"d3dimm.dll",   L"d3d8.dll",     L"d3d9.dll",
    L"d3d11.dll",   L"dxgi.dll",     L"opengl32.dll", L"dgVoodoo.conf",
    L"ReShade.ini", L"dgVoodooCpl.exe",
};

const char kDefaultIni[] =
    "; FCLauncher settings. Run FCLauncher.exe to change them in a window, or edit here.\r\n"
    "; Delete this file to get the defaults back.\r\n"
    "\r\n"
    "[Game]\r\n"
    "; Folder that contains Resource\\focom.exe. Empty = the folder FCLauncher.exe is in.\r\n"
    "GamePath=\r\n"
    "; CPU cores the game may use, as a bit mask (1 = first core only, which avoids\r\n"
    "; old timing and audio bugs). 0 = leave it to Windows.\r\n"
    "AffinityMask=1\r\n"
    "; 1 = point the game's CD check at the game folder instead of D:\\\r\n"
    "NoCD=1\r\n"
    "\r\n"
    "[Mod]\r\n"
    "; 1 = load fcfix.dll (fixes and widescreen) into the game when it's next to the launcher\r\n"
    "Load=1\r\n"
    "\r\n"
    "[Display]\r\n"
    "; true = fcfix.dll owns the game window: borderless full screen or a normal window,\r\n"
    "; Alt+Enter switches (the 'full screen' setting picks the start mode). dgVoodoo only.\r\n"
    "ManageWindow=true\r\n"
    "; true = freeze the game (and mute it) while its window isn't in front\r\n"
    "PauseInBackground=true\r\n"
    "; true = the Windows mouse cursor stays free: the game's cursor follows it, and in a\r\n"
    "; window it can leave the game. false = the game captures the mouse (the original way)\r\n"
    "FreeCursor=true\r\n"
    "; true = the mission camera is drawn one game tick (~125 ms) sooner: it starts and\r\n"
    "; stops moving earlier. false = the original delay\r\n"
    "ResponsiveCamera=true\r\n"
    "; menu animations this many times faster (1 = original, up to 4); missions, music and\r\n"
    "; movies keep their normal speed\r\n"
    "MenuSpeed=2\r\n"
    "; brightness of terrain nobody has explored yet (0 = black, the original; 0.5 = dimmed)\r\n"
    "RevealTerrain=0.5\r\n"
    "\r\n"
    "[Performance]\r\n"
    "; true = only the game's own threads stay on the AffinityMask cores; dgVoodoo, the\r\n"
    "; graphics driver and audio use the other cores (smoother). Needs fcfix.dll.\r\n"
    "GameThreadsOnOneCore=true\r\n"
    "; true = at most one frame queued and a modern (flip-model) swap chain: less input lag\r\n"
    "LowLatency=true\r\n"
    "; true = cap at the monitor's refresh rate; false = uncapped, tearing allowed\r\n"
    "VSync=true\r\n"
    "\r\n"
    "[Textures]\r\n"
    "; true = use replacement textures from textures\\<W>x<H>_<hash>.png (any size). Needs fcfix.dll.\r\n"
    "Replace=true\r\n"
    "; true = save every texture the game loads to textures\\dump\\ (to make replacements)\r\n"
    "Dump=false\r\n"
    "\r\n"
    "[Widescreen]\r\n"
    "; off, auto (your screen's shape), 16:9, 16:10, 21:9, or a number such as 1.7778.\r\n"
    "; Shows more of the battlefield at the sides. Needs fcfix.dll and a dgVoodoo renderer.\r\n"
    "Aspect=off\r\n"
    "; compact = menus as a centred 4:3 picture; in missions the battlefield fills the screen\r\n"
    ";           and the HUD sits in the bottom corners at its true shape (needs FreeCursor)\r\n"
    "; center  = HUD and menus as a centred 4:3 panel (clicks on the world drift at the sides)\r\n"
    "Hud=compact\r\n"
    "; size of the compact HUD, 0.3 to 1 (1 = as tall as the original)\r\n"
    "HudScale=0.75\r\n"
    "\r\n"
    "[Renderer]\r\n"
    "; A folder name under renderers\\:\r\n"
    ";   dgvoodoo = dgVoodoo2 from the install, without ReShade\r\n"
    ";   legacy   = everything the install came with (dgVoodoo2 + ReShade, if present)\r\n"
    ";   native   = no wrapper DLLs at all\r\n"
    "Name=dgvoodoo\r\n"
    "\r\n"
    "; Any [dgVoodoo.<Section>] block overrides keys in that section of dgVoodoo.conf,\r\n"
    "; when the chosen renderer ships one. Remove a line to keep the renderer's value.\r\n"
    "[dgVoodoo.General]\r\n"
    "; bestavailable, d3d11_fl11_0, d3d11_fl10_1, d3d11_fl10_0, d3d11warp\r\n"
    "OutputAPI=bestavailable\r\n"
    "; true = full screen, false = windowed\r\n"
    "FullScreenMode=true\r\n"
    "; unspecified, centered, stretched, centered_ar, stretched_ar, stretched_4_3, stretched_4_3_crt\r\n"
    "ScalingMode=stretched_4_3\r\n"
    "\r\n"
    "[dgVoodoo.DirectX]\r\n"
    "; unforced, 2x, 3x, 4x, max, max_isf, or a size such as 1920x1440 or 1920x1440@60\r\n"
    "Resolution=2x\r\n"
    "; appdriven, off, 2x, 4x, 8x, 16x\r\n"
    "Antialiasing=4x\r\n"
    "; appdriven, pointsampled, bilinear, linearmip, trilinear, or 1-16 (anisotropic level)\r\n"
    "Filtering=appdriven\r\n"
    "ForceVerticalSync=false\r\n"
    "dgVoodooWatermark=false\r\n";

FILE* g_log = nullptr;

[[noreturn]] void Fail(const std::wstring& msg) {
    Log("ERROR: %s", Narrow(msg).c_str());
    throw LaunchError{msg};
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring Join(std::wstring a, const std::wstring& b) {
    if (!a.empty() && a.back() != L'\\' && a.back() != L'/') a += L'\\';
    return a + b;
}

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool IsDir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring FullPath(const std::wstring& p) {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), (DWORD)std::size(buf), buf, nullptr);
    std::wstring r = (n && n < std::size(buf)) ? std::wstring(buf, n) : p;
    while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
    return r;
}

bool ReadFileBytes(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    GetFileSizeEx(h, &size);
    out.resize((size_t)size.QuadPart);
    DWORD got = 0;
    BOOL ok = out.empty() || ReadFile(h, &out[0], (DWORD)out.size(), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
}

// Writes to a temp file first, then replaces, so a failure never leaves a half-written file.
bool WriteFileBytes(const std::wstring& path, const std::string& data) {
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    BOOL ok = data.empty() || WriteFile(h, data.data(), (DWORD)data.size(), &put, nullptr);
    CloseHandle(h);
    if (!ok || put != data.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

std::vector<std::string> SplitLines(const std::string& text, std::string& eol) {
    eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            if (pos < text.size()) lines.push_back(text.substr(pos));
            break;
        }
        std::string line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        pos = nl + 1;
    }
    return lines;
}

std::string JoinLines(const std::vector<std::string>& lines, const std::string& eol, bool finalEol) {
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size() || finalEol) out += eol;
    }
    return out;
}

bool EndsWithNewline(const std::string& s) { return !s.empty() && s.back() == '\n'; }

std::wstring IniGet(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[2048];
    GetPrivateProfileStringW(sec, key, def, buf, (DWORD)std::size(buf), ini.c_str());
    return buf;
}

// Splits "\0"-separated lists returned by GetPrivateProfileSection*.
std::vector<std::wstring> MultiSz(const wchar_t* p) {
    std::vector<std::wstring> out;
    while (*p) {
        out.emplace_back(p);
        p += out.back().size() + 1;
    }
    return out;
}

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool IEquals(const std::string& a, const std::string& b) {
    return a.size() == b.size() && _strnicmp(a.c_str(), b.c_str(), a.size()) == 0;
}

// ---------------------------------------------------------------------------------------
// Focom.ini: the game's startup script. Lines are "<Key><whitespace><value>".

// Keys whose value is a path inside the install ("...\Resource\...").
const char* const kPathKeys[] = {"RPKFile", "RPKDir", "LoadAppFileName", "Workspace",
                                 "Movies",  "Music",  "GameFiles",       "Players"};

void RewriteFocomIni(const std::wstring& resDir, const std::wstring& gameDir, bool noCd) {
    std::wstring ini = Join(resDir, L"Focom.ini");
    std::wstring orig = Join(resDir, L"Focom.ini.orig");
    if (!Exists(orig)) {
        if (!Exists(ini)) Fail(L"Resource\\Focom.ini is missing, so the game can't start.");
        if (!CopyFileW(ini.c_str(), orig.c_str(), TRUE)) Fail(L"Could not back up Focom.ini to Focom.ini.orig.");
        Log("Backed up Focom.ini to Focom.ini.orig");
    }
    std::string text;
    if (!ReadFileBytes(orig, text)) Fail(L"Could not read Focom.ini.orig.");

    BOOL lossy = FALSE;
    std::string root;
    {
        int n = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, gameDir.c_str(), (int)gameDir.size(), nullptr, 0, nullptr, &lossy);
        root.resize(n);
        WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, gameDir.c_str(), (int)gameDir.size(), &root[0], n, nullptr, &lossy);
    }
    if (lossy)
        Fail(L"The game folder path has characters the game can't read. Move it to a plain path such as C:\\Games\\ForceCommander.");
    if (root.back() != '\\') root += '\\';

    std::string eol;
    std::vector<std::string> out;
    std::set<std::string> seen;  // drops duplicate RPKDir/RPKFile lines created by the rewrite
    for (const std::string& line : SplitLines(text, eol)) {
        size_t keyEnd = line.find_first_of(" \t");
        std::string key = line.substr(0, keyEnd);
        if (keyEnd == std::string::npos) {
            out.push_back(line);
            continue;
        }
        size_t valStart = line.find_first_not_of(" \t", keyEnd);
        std::string sep = line.substr(keyEnd, valStart == std::string::npos ? std::string::npos : valStart - keyEnd);
        std::string value = valStart == std::string::npos ? "" : line.substr(valStart);

        std::string newValue = value;
        if (IEquals(key, "CheckCD")) {
            if (noCd) newValue = root;
        } else if (std::any_of(std::begin(kPathKeys), std::end(kPathKeys),
                               [&](const char* k) { return IEquals(key, k); })) {
            std::string lower = value;
            for (auto& c : lower) c = (char)tolower((unsigned char)c);
            size_t at = lower.find("resource\\");
            if (at != std::string::npos) newValue = root + value.substr(at);
        }
        std::string newLine = key + sep + newValue;
        if (IEquals(key, "RPKDir") || IEquals(key, "RPKFile")) {
            std::string id = key + "|" + newValue;
            for (auto& c : id) c = (char)tolower((unsigned char)c);
            if (!seen.insert(id).second) {
                Log("Focom.ini: dropped duplicate '%s'", Trim(newLine).c_str());
                continue;
            }
        }
        if (newValue != value) Log("Focom.ini: %s -> %s", key.c_str(), newValue.c_str());
        out.push_back(newLine);
    }
    if (!WriteFileBytes(ini, JoinLines(out, eol, EndsWithNewline(text)))) Fail(L"Could not write Resource\\Focom.ini.");
}

// ---------------------------------------------------------------------------------------
// Renderers

std::vector<std::wstring> ListEntries(const std::wstring& dir, bool wantDirs) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        std::wstring name = fd.cFileName;
        if (isDir == wantDirs && name != L"." && name != L"..") out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

std::vector<std::wstring> ListFiles(const std::wstring& dir) { return ListEntries(dir, false); }

bool IsManaged(const std::wstring& name) {
    std::wstring l = Lower(name);
    return std::any_of(std::begin(kManagedFiles), std::end(kManagedFiles),
                       [&](const wchar_t* m) { return Lower(m) == l; });
}

bool IsDgVoodooFile(const std::wstring& name) {
    std::wstring l = Lower(name);
    return l == L"ddraw.dll" || l == L"d3dimm.dll" || l == L"d3d8.dll" || l == L"d3d9.dll" ||
           l == L"dgvoodoo.conf" || l == L"dgvoodoocpl.exe";
}

// First run: keep the wrapper DLLs that shipped with the install as renderers\legacy.
void CaptureLegacyRenderer(const std::wstring& resDir, const std::wstring& renderersDir) {
    std::wstring legacy = Join(renderersDir, L"legacy");
    if (IsDir(legacy)) return;
    CreateDirectoryW(renderersDir.c_str(), nullptr);
    if (!CreateDirectoryW(legacy.c_str(), nullptr)) Fail(L"Could not create renderers\\legacy.");
    int n = 0;
    for (const auto& f : ListFiles(resDir)) {
        if (!IsManaged(f)) continue;
        if (!CopyFileW(Join(resDir, f).c_str(), Join(legacy, f).c_str(), TRUE))
            Fail(L"Could not back up " + f + L" to renderers\\legacy.");
        ++n;
    }
    Log("Saved %d original renderer file(s) to renderers\\legacy", n);
    CreateDirectoryW(Join(renderersDir, L"native").c_str(), nullptr);
}

// renderers\dgvoodoo: the dgVoodoo files from legacy\ without ReShade (dxgi.dll etc.).
void CreateDgVoodooRenderer(const std::wstring& renderersDir) {
    std::wstring legacy = Join(renderersDir, L"legacy");
    std::wstring dst = Join(renderersDir, L"dgvoodoo");
    if (IsDir(dst) || !IsDir(legacy)) return;
    std::vector<std::wstring> files;
    for (const auto& f : ListFiles(legacy))
        if (IsDgVoodooFile(f)) files.push_back(f);
    if (files.empty()) return;
    if (!CreateDirectoryW(dst.c_str(), nullptr)) Fail(L"Could not create renderers\\dgvoodoo.");
    for (const auto& f : files)
        if (!CopyFileW(Join(legacy, f).c_str(), Join(dst, f).c_str(), TRUE))
            Fail(L"Could not copy " + f + L" to renderers\\dgvoodoo.");
    Log("Created renderers\\dgvoodoo (%d file(s), no ReShade)", (int)files.size());
}

void InstallRenderer(const std::wstring& resDir, const std::wstring& renderersDir, const std::wstring& name) {
    std::wstring src = Join(renderersDir, name);
    if (!IsDir(src)) Fail(L"Renderer '" + name + L"' not found. Expected a folder at:\n" + src);

    std::vector<std::wstring> files = ListFiles(src);
    for (const auto& f : files)
        if (!IsManaged(f))
            Fail(L"renderers\\" + name + L"\\" + f +
                 L" isn't a known renderer file, so the launcher won't copy it into the game.");

    // Remove managed files the new renderer doesn't provide. Safe: originals are in legacy\.
    for (const auto& f : ListFiles(resDir)) {
        if (!IsManaged(f)) continue;
        bool provided = std::any_of(files.begin(), files.end(), [&](const std::wstring& g) { return Lower(g) == Lower(f); });
        if (!provided) {
            if (!DeleteFileW(Join(resDir, f).c_str())) Fail(L"Could not remove Resource\\" + f + L". Is the game still running?");
            Log("Renderer: removed %s", Narrow(f).c_str());
        }
    }
    for (const auto& f : files) {
        if (!CopyFileW(Join(src, f).c_str(), Join(resDir, f).c_str(), FALSE))
            Fail(L"Could not copy " + f + L" into Resource\\. Is the game still running?");
    }
    Log("Renderer '%s' installed (%d file(s))", Narrow(name).c_str(), (int)files.size());
}

struct ConfOverride {
    std::string section, key, value;
};

// Applies [dgVoodoo.<Section>] key overrides from fclauncher.ini, then `extra`, to a
// text-format dgVoodoo.conf.
void ApplyDgVoodooOverrides(const std::wstring& resDir, const std::wstring& launcherIni,
                            const std::vector<ConfOverride>& extra = {}) {
    std::wstring conf = Join(resDir, L"dgVoodoo.conf");
    if (!Exists(conf)) return;
    std::string text;
    if (!ReadFileBytes(conf, text)) Fail(L"Could not read Resource\\dgVoodoo.conf.");
    if (text.find('\0') != std::string::npos) {
        Log("dgVoodoo.conf is in binary format; overrides skipped (save it as text with dgVoodooCpl)");
        return;
    }

    std::vector<wchar_t> names(32768);
    GetPrivateProfileSectionNamesW(names.data(), (DWORD)names.size(), launcherIni.c_str());

    std::vector<ConfOverride> overrides;
    for (const auto& secName : MultiSz(names.data())) {
        if (Lower(secName).rfind(L"dgvoodoo.", 0) != 0) continue;
        std::vector<wchar_t> body(32768);
        GetPrivateProfileSectionW(secName.c_str(), body.data(), (DWORD)body.size(), launcherIni.c_str());
        for (const auto& kv : MultiSz(body.data())) {
            size_t eq = kv.find(L'=');
            if (eq == std::wstring::npos || kv[0] == L';') continue;
            overrides.push_back({Narrow(secName.substr(9)), Trim(Narrow(kv.substr(0, eq))), Trim(Narrow(kv.substr(eq + 1)))});
        }
    }
    overrides.insert(overrides.end(), extra.begin(), extra.end());

    std::string eol;
    std::vector<std::string> lines = SplitLines(text, eol);
    for (const auto& o : overrides) {
        bool inSec = false, done = false;
        for (auto& l : lines) {
            std::string t = Trim(l);
            if (!t.empty() && t[0] == '[') {
                inSec = IEquals(t, "[" + o.section + "]");
                continue;
            }
            if (!inSec || t.empty() || t[0] == ';') continue;
            size_t e = l.find('=');
            if (e == std::string::npos || !IEquals(Trim(l.substr(0, e)), o.key)) continue;
            l = l.substr(0, e + 1) + " " + o.value;
            done = true;
            break;
        }
        if (done) Log("dgVoodoo.conf: [%s] %s = %s", o.section.c_str(), o.key.c_str(), o.value.c_str());
        else Log("dgVoodoo.conf: [%s] %s not found, ignored", o.section.c_str(), o.key.c_str());
    }
    if (!WriteFileBytes(conf, JoinLines(lines, eol, EndsWithNewline(text)))) Fail(L"Could not write Resource\\dgVoodoo.conf.");
}

// The game's own settings. focom.exe has no manifest, so Windows redirects its HKLM
// writes to the per-user VirtualStore; we read and write that copy directly.
const wchar_t kScreenKey[] =
    L"Software\\Classes\\VirtualStore\\MACHINE\\SOFTWARE\\WOW6432Node\\"
    L"LucasArts Entertainment Company LLC\\Force Commander\\v1.0\\Settings\\Screen";

// Sets game registry values for one run and puts the old values back afterwards.
class ScreenSettingsOverride {
public:
    void Set(const wchar_t* name, DWORD value) {
        HKEY k;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kScreenKey, 0, nullptr, 0, KEY_READ | KEY_WRITE | KEY_WOW64_64KEY,
                            nullptr, &k, nullptr) != ERROR_SUCCESS) {
            Log("Could not open the game's Settings\\Screen key; %s not set", Narrow(name).c_str());
            return;
        }
        Saved s{name, 0, false};
        DWORD size = sizeof(s.value), type = 0;
        s.existed = RegQueryValueExW(k, name, nullptr, &type, (BYTE*)&s.value, &size) == ERROR_SUCCESS && type == REG_DWORD;
        RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&value, sizeof(value));
        RegCloseKey(k);
        saved_.push_back(s);
        Log("Game setting %s = %lu for this run", Narrow(name).c_str(), value);
    }
    ~ScreenSettingsOverride() {
        HKEY k;
        if (saved_.empty() ||
            RegOpenKeyExW(HKEY_CURRENT_USER, kScreenKey, 0, KEY_WRITE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS)
            return;
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
            if (it->existed) RegSetValueExW(k, it->name.c_str(), 0, REG_DWORD, (const BYTE*)&it->value, sizeof(DWORD));
            else RegDeleteValueW(k, it->name.c_str());
        }
        RegCloseKey(k);
        Log("Restored the game's screen settings");
    }

private:
    struct Saved {
        std::wstring name;
        DWORD value;
        bool existed;
    };
    std::vector<Saved> saved_;
};

// Loads `dll` into the (still suspended) game with a remote LoadLibraryW call.
void InjectDll(HANDLE process, const std::wstring& dll) {
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) Fail(L"Could not load fcfix.dll into the game (VirtualAllocEx failed).");
    if (!WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        Fail(L"Could not load fcfix.dll into the game (WriteProcessMemory failed).");
    }
    // kernel32 is mapped at the same address in every 32-bit process of a session.
    auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
    if (!thread) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        Fail(L"Could not load fcfix.dll into the game (CreateRemoteThread error " + std::to_wstring(GetLastError()) + L").");
    }
    DWORD wait = WaitForSingleObject(thread, 15000);
    DWORD module = 0;
    GetExitCodeThread(thread, &module);
    CloseHandle(thread);
    if (wait == WAIT_OBJECT_0) VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    if (wait != WAIT_OBJECT_0 || module == 0)
        Fail(L"fcfix.dll did not load into the game. Set Load=0 under [Mod] in fclauncher.ini to start without it.");
    Log("Loaded %s into the game", Narrow(dll).c_str());
}

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
    std::wstring p(buf, n);
    return p.substr(0, p.find_last_of(L"\\/"));
}

}  // namespace

// ---------------------------------------------------------------------------------------
// Public API (launcher.h)

void OpenLog(const std::wstring& path) { g_log = _wfopen(path.c_str(), L"w"); }

void Log(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputs("\n", g_log);
    fflush(g_log);
}

std::string Narrow(const std::wstring& w, unsigned codePage) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(codePage, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(codePage, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

AppContext MakeContext() {
    AppContext ctx;
    ctx.launcherDir = ExeDir();
    ctx.launcherIni = Join(ctx.launcherDir, L"fclauncher.ini");
    ctx.renderersDir = Join(ctx.launcherDir, L"renderers");
    if (!Exists(ctx.launcherIni)) {
        WriteFileBytes(ctx.launcherIni, kDefaultIni);
        Log("Wrote default fclauncher.ini");
    }
    return ctx;
}

std::wstring GamePathSetting(const AppContext& ctx) { return IniGet(ctx.launcherIni, L"Game", L"GamePath", L""); }

GamePaths FindGame(const AppContext& ctx, const std::wstring& setting) {
    GamePaths g;
    std::wstring dir = setting;
    if (dir.empty()) dir = ctx.launcherDir;
    else if (dir.size() < 2 || dir[1] != L':') dir = Join(ctx.launcherDir, dir);  // relative to launcher
    g.gameDir = FullPath(dir);
    g.resDir = Join(g.gameDir, L"Resource");
    g.gameExe = Join(g.resDir, L"focom.exe");
    g.found = Exists(g.gameExe);
    return g;
}

void EnsureRenderers(const AppContext& ctx, const GamePaths& game) {
    if (!game.found) return;
    CaptureLegacyRenderer(game.resDir, ctx.renderersDir);
    CreateDgVoodooRenderer(ctx.renderersDir);
}

std::vector<std::wstring> ListRenderers(const AppContext& ctx) {
    std::vector<std::wstring> r = ListEntries(ctx.renderersDir, true);
    std::sort(r.begin(), r.end(), [](const std::wstring& a, const std::wstring& b) { return Lower(a) < Lower(b); });
    return r;
}

int PrepareAndLaunch(const AppContext& ctx, const LaunchOptions& options) {
    GamePaths game = FindGame(ctx, GamePathSetting(ctx));
    if (!game.found)
        Fail(L"Can't find the game at:\n" + game.gameExe +
             L"\n\nPut FCLauncher.exe in the Force Commander folder, or choose the game folder in the launcher.");
    Log("Game folder: %s", Narrow(game.gameDir).c_str());

    std::wstring renderer = options.rendererOverride.empty()
                                ? IniGet(ctx.launcherIni, L"Renderer", L"Name", L"dgvoodoo")
                                : options.rendererOverride;
    bool noCd = GetPrivateProfileIntW(L"Game", L"NoCD", 1, ctx.launcherIni.c_str()) != 0;
    DWORD_PTR affinity = (DWORD_PTR)wcstoul(IniGet(ctx.launcherIni, L"Game", L"AffinityMask", L"1").c_str(), nullptr, 0);
    if (options.affinity >= 0) affinity = (DWORD_PTR)options.affinity;

    RewriteFocomIni(game.resDir, game.gameDir, noCd);
    EnsureRenderers(ctx, game);
    InstallRenderer(game.resDir, ctx.renderersDir, renderer);
    // Widescreen works by letting dgVoodoo stretch the game's frame to the wide screen.
    // `saved` is what the user's settings imply; `extra` adds per-run test overrides.
    std::vector<ConfOverride> saved;
    std::wstring savedAspect = IniGet(ctx.launcherIni, L"Widescreen", L"Aspect", L"off");
    auto isWide = [](const std::wstring& a) { return !a.empty() && Lower(a) != L"off" && Lower(a) != L"4:3"; };
    if (isWide(savedAspect)) saved.push_back({"General", "ScalingMode", "stretched"});
    std::vector<ConfOverride> extra = saved;
    std::wstring aspect = options.aspect.empty() ? savedAspect : options.aspect;
    if (!options.aspect.empty()) {
        extra.clear();
        if (isWide(aspect)) extra.push_back({"General", "ScalingMode", "stretched"});
    }
    if (isWide(aspect)) Log("Widescreen %s: dgVoodoo scaling set to stretched", Narrow(aspect).c_str());

    // Window management: with fcfix.dll and a dgVoodoo renderer, dgVoodoo always runs
    // windowed and fcfix turns that window into borderless full screen or a normal window
    // (Alt+Enter switches). The user's "full screen" setting becomes the start mode.
    std::wstring fix = Join(ctx.launcherDir, L"fcfix.dll");
    bool loadFix = GetPrivateProfileIntW(L"Mod", L"Load", 1, ctx.launcherIni.c_str()) && Exists(fix);
    bool manageWindow = loadFix && Exists(Join(game.resDir, L"dgVoodoo.conf")) &&
                        Lower(IniGet(ctx.launcherIni, L"Display", L"ManageWindow", L"true")) != L"false";
    bool startFullscreen = Lower(IniGet(ctx.launcherIni, L"dgVoodoo.General", L"FullScreenMode", L"true")) != L"false";
    if (manageWindow) {
        for (auto* list : {&saved, &extra}) {
            list->push_back({"General", "FullScreenMode", "false"});
            list->push_back({"General", "KeepWindowAspectRatio", "false"});  // fcfix keeps the aspect itself
            // Otherwise the game's own full-screen request wins over FullScreenMode and
            // dgVoodoo switches the real display mode (e.g. to 1280x960).
            list->push_back({"DirectX", "AppControlledScreenMode", "false"});
        }
        Log("Window managed by fcfix: start %s", options.headless ? "windowed (headless)" : startFullscreen ? "full screen" : "windowed");
    }
    // Headless runs must never switch the real display mode, so always windowed.
    if (options.headless) extra.push_back({"General", "FullScreenMode", "false"});
    ApplyDgVoodooOverrides(game.resDir, ctx.launcherIni, extra);

    if (!options.launch) {
        Log("--no-launch given, not starting the game");
        return 0;
    }

    // Per-run game settings; the destructor puts the user's values back when we return.
    ScreenSettingsOverride screen;
    if (options.screenSize >= 0) screen.Set(L"Size", (DWORD)options.screenSize);
    if (options.headless) screen.Set(L"WindowKeepActive", 1);  // keep rendering without focus

    // fcfix.dll reads its per-run requests from the environment it inherits.
    SetEnvironmentVariableW(L"FCFIX_SHOT_FRAMES", options.shotFrames.empty() ? nullptr : options.shotFrames.c_str());
    SetEnvironmentVariableW(L"FCFIX_HEADLESS", options.headless ? L"1" : nullptr);
    SetEnvironmentVariableW(L"FCFIX_INPUT", options.inputScript.empty() ? nullptr : options.inputScript.c_str());
    SetEnvironmentVariableW(L"FCFIX_ASPECT", options.aspect.empty() ? nullptr : options.aspect.c_str());
    SetEnvironmentVariableW(L"FCFIX_MANAGE_WINDOW", manageWindow ? L"1" : nullptr);
    // Game threads on one core (default): give the process all cores so dgVoodoo, the
    // graphics driver and Windows audio run freely, and let fcfix keep only the game's own
    // threads on `affinity`. Without fcfix, fall back to pinning the whole process.
    bool threadsOnly = loadFix && affinity &&
                       (options.splitThreads >= 0 ? options.splitThreads == 1
                                                  : Lower(IniGet(ctx.launcherIni, L"Performance", L"GameThreadsOnOneCore", L"true")) != L"false");
    SetEnvironmentVariableW(L"FCFIX_GAME_CORES", threadsOnly ? std::to_wstring((unsigned long long)affinity).c_str() : nullptr);
    SetEnvironmentVariableW(L"FCFIX_START_MODE", (options.headless || !startFullscreen) ? L"windowed" : L"fullscreen");

    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    HDESK desk = nullptr;
    wchar_t deskName[] = L"FCLauncherHeadless";
    if (options.headless) {
        // A private desktop in the user's window station: windows on it are never shown.
        desk = CreateDesktopW(deskName, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!desk) Fail(L"Could not create the hidden desktop for headless mode (error " + std::to_wstring(GetLastError()) + L").");
        si.lpDesktop = deskName;
        Log("Headless: starting the game on hidden desktop '%s'", Narrow(deskName).c_str());
    }
    struct DeskCloser {
        HDESK d;
        ~DeskCloser() { if (d) CloseDesktop(d); }
    } deskCloser{desk};

    std::wstring cmd = L"\"" + game.gameExe + L"\"";
    if (!CreateProcessW(game.gameExe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                        game.resDir.c_str(), &si, &pi))
        Fail(L"Could not start focom.exe (error " + std::to_wstring(GetLastError()) + L").");

    if (threadsOnly) {
        Log("CPU: process on all cores, game threads on mask 0x%llx (via fcfix)", (unsigned long long)affinity);
    } else if (affinity) {
        DWORD_PTR procMask, sysMask;
        GetProcessAffinityMask(pi.hProcess, &procMask, &sysMask);
        DWORD_PTR use = affinity & sysMask;
        if (use && SetProcessAffinityMask(pi.hProcess, use)) Log("CPU affinity mask set to 0x%llx", (unsigned long long)use);
        else Log("Could not set affinity mask 0x%llx (system mask 0x%llx)", (unsigned long long)affinity, (unsigned long long)sysMask);
    }
    if (loadFix) {
        try {
            InjectDll(pi.hProcess, fix);
        } catch (...) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            throw;
        }
    }
    ResumeThread(pi.hThread);
    Log("Started focom.exe (pid %lu)", pi.dwProcessId);

    DWORD exitCode = 0;
    if (options.wait || options.headless || options.seconds > 0) {
        DWORD limit = options.seconds > 0 ? (DWORD)options.seconds * 1000 : INFINITE;
        if (WaitForSingleObject(pi.hProcess, limit) == WAIT_TIMEOUT) {
            Log("Closing the game after %d seconds", options.seconds);
            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 10000);
        }
        GetExitCodeProcess(pi.hProcess, &exitCode);
        Log("focom.exe exited with code %lu", exitCode);
        if (options.headless) ApplyDgVoodooOverrides(game.resDir, ctx.launcherIni, saved);  // back to the user's settings
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)exitCode;
}
