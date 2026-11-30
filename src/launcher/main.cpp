// FCLauncher entry point.
//
//   FCLauncher.exe                 settings window (Play starts the game)
//   FCLauncher.exe --play          start the game with the saved settings, no window
//   FCLauncher.exe --no-launch     prepare the game files only, no window
//   --renderer=<name>              use this renderer for this run
//   --wait                         with --play: wait for the game to exit

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <string>

#include "launcher.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    AppContext ctx;
    LaunchOptions opts;
    bool showWindow = true;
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
            else bad = a;
        }
        LocalFree(argv);
        if (!bad.empty())
            throw LaunchError{L"Unknown option: " + bad +
                              L"\n\nOptions: --play  --no-launch  --renderer=<name>  --wait"};

        if (showWindow) return RunSettingsWindow(ctx, opts.rendererOverride);
        return PrepareAndLaunch(ctx, opts);
    } catch (const LaunchError& e) {
        MessageBoxW(nullptr, e.message.c_str(), L"Force Commander Launcher", MB_ICONERROR | MB_OK);
        return 1;
    }
}
