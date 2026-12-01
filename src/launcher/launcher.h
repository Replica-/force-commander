// Shared declarations for FCLauncher.
#pragma once

#include <string>
#include <vector>

// Thrown by the launch steps; the message is shown to the user as is.
struct LaunchError {
    std::wstring message;
};

struct AppContext {
    std::wstring launcherDir;   // folder FCLauncher.exe is in
    std::wstring launcherIni;   // launcherDir\fclauncher.ini
    std::wstring renderersDir;  // launcherDir\renderers
};

struct GamePaths {
    std::wstring gameDir;  // install root
    std::wstring resDir;   // gameDir\Resource
    std::wstring gameExe;  // resDir\focom.exe
    bool found = false;
};

struct LaunchOptions {
    std::wstring rendererOverride;  // empty = [Renderer] Name from the ini
    bool launch = true;             // false = prepare files only
    bool wait = false;              // wait for the game to exit
    // Headless: run on a hidden desktop, windowed, kept active without focus. Nothing
    // appears on the user's screen. Implies wait.
    bool headless = false;
    int seconds = 0;                // > 0: close the game after this many seconds
    std::wstring shotFrames;        // e.g. L"300,900": fcfix saves screenshots at these frames
    std::wstring inputScript;       // e.g. L"8000:click,9000:key=27": scripted input for fcfix
    std::wstring aspect;            // e.g. L"16:9" or L"off": widescreen aspect for this run
    int screenSize = -1;            // >= 0: game resolution index (Settings\Screen\Size) for this run
    long long affinity = -1;        // >= 0: CPU affinity mask for this run (0 = all cores)
    int splitThreads = -1;          // 0/1: override [Performance] GameThreadsOnOneCore for this run
};

void OpenLog(const std::wstring& path);
void Log(const char* fmt, ...);
std::string Narrow(const std::wstring& w, unsigned codePage = 65001 /* CP_UTF8 */);

// Finds the launcher folder and writes a default fclauncher.ini if there is none.
AppContext MakeContext();

// Resolves a GamePath setting (empty = launcher folder, relative = from the launcher folder).
GamePaths FindGame(const AppContext& ctx, const std::wstring& gamePathSetting);
std::wstring GamePathSetting(const AppContext& ctx);

// First-run setup of renderers\legacy, renderers\dgvoodoo and renderers\native.
void EnsureRenderers(const AppContext& ctx, const GamePaths& game);
std::vector<std::wstring> ListRenderers(const AppContext& ctx);

// Rewrites Focom.ini, installs the renderer, applies settings and starts the game.
// Returns the game's exit code with options.wait, else 0. Throws LaunchError.
int PrepareAndLaunch(const AppContext& ctx, const LaunchOptions& options);

// Shows the settings window. Returns the process exit code. With a screenshot path the
// window is rendered off-screen to that .bmp file and closed (for testing).
int RunSettingsWindow(const AppContext& ctx, const std::wstring& rendererOverride,
                      const std::wstring& screenshotPath = L"");
