// FCLauncher entry point.
//
//   FCLauncher.exe                 settings window (Play starts the game)
//   FCLauncher.exe --play          start the game with the saved settings, no window
//   FCLauncher.exe --no-launch     prepare the game files only, no window
//   --renderer=<name>              use this renderer for this run
//   --wait                         with --play: wait for the game to exit
//
// Testing (nothing appears on screen):
//   --headless                     run on a hidden desktop, windowed; implies --play and waits
//   --seconds=<n>                  close the game after n seconds (headless default: 30)
//   --shots=<frame,frame,...>      fcfix.dll saves fcfix_shot_<frame>.bmp at these frame numbers
//   --size=<n>                     use game resolution index n for this run
//   --input=<ms>:<action>,...      scripted input: key=<vk>, click, move=<dx>/<dy>
//                                  (ms from when the game window is set up)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <string>

#include "launcher.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    AppContext ctx;
    LaunchOptions opts;
    bool showWindow = true;
    std::wstring uiShot;  // --ui-screenshot=<file.bmp>: render the settings window to a file
    // Headless runs must never show anything, error boxes included.
    bool quiet = wcsstr(GetCommandLineW(), L"--headless") != nullptr || wcsstr(GetCommandLineW(), L"--ui-screenshot") != nullptr;
    try {
        ctx = MakeContext();
        OpenLog(ctx.launcherDir + L"\\fclauncher.log");
        Log("FCLauncher started from %s", Narrow(ctx.launcherDir).c_str());

        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        std::wstring bad;
        for (int i = 1; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a.rfind(L"--renderer=", 0) == 0) opts.rendererOverride = a.substr(11);
            else if (a == L"--play") showWindow = false;
            else if (a == L"--no-launch") showWindow = false, opts.launch = false;
            else if (a == L"--wait") opts.wait = true;
            else if (a == L"--headless") showWindow = false, opts.headless = true;
            else if (a.rfind(L"--seconds=", 0) == 0) opts.seconds = _wtoi(a.c_str() + 10);
            else if (a.rfind(L"--shots=", 0) == 0) opts.shotFrames = a.substr(8);
            else if (a.rfind(L"--size=", 0) == 0) opts.screenSize = _wtoi(a.c_str() + 7);
            else if (a.rfind(L"--input=", 0) == 0) opts.inputScript = a.substr(8);
            else if (a.rfind(L"--aspect=", 0) == 0) opts.aspect = a.substr(9);
            else if (a.rfind(L"--affinity=", 0) == 0) opts.affinity = (long long)wcstoull(a.c_str() + 11, nullptr, 0);
            else if (a.rfind(L"--split-threads=", 0) == 0) opts.splitThreads = _wtoi(a.c_str() + 16);
            else if (a.rfind(L"--ui-screenshot=", 0) == 0) uiShot = a.substr(16);
            else bad = a;
        }
        LocalFree(argv);
        if (!bad.empty())
            throw LaunchError{L"Unknown option: " + bad +
                              L"\n\nOptions: --play  --no-launch  --renderer=<name>  --wait\n"
                              L"Testing: --headless  --seconds=<n>  --shots=<frame,...>  --size=<n>  --input=<ms>:<action>,..."};
        if (opts.headless && opts.seconds <= 0) opts.seconds = 30;  // never leave a hidden game running

        if (showWindow || !uiShot.empty()) return RunSettingsWindow(ctx, opts.rendererOverride, uiShot);
        return PrepareAndLaunch(ctx, opts);
    } catch (const LaunchError& e) {
        Log("ERROR: %s", Narrow(e.message).c_str());
        if (!quiet) MessageBoxW(nullptr, e.message.c_str(), L"Force Commander Launcher", MB_ICONERROR | MB_OK);
        return 1;
    }
}
