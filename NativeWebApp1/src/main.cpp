#include "AppWindow.h"

#include <windows.h>

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    AppWindow app;
    if (!app.Create(hInstance, nCmdShow)) {
        CoUninitialize();
        return 1;
    }

    const int code = app.Run();
    CoUninitialize();
    return code;
}
