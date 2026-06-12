#include "AppWindow.h"
#include "AppLog.h"

#include <windows.h>

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    AppLog::Initialize();

    AppWindow app;
    if (!app.Create(hInstance, nCmdShow)) {
        AppLog::Error("App", "Failed to create main window");
        AppLog::Shutdown();
        CoUninitialize();
        return 1;
    }

    const int code = app.Run();
    AppLog::Shutdown();
    CoUninitialize();
    return code;
}
