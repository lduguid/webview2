#pragma once

#include "DataChannel.h"
#include "DatasetStore.h"
#include "HostBridge.h"

#include <WebView2.h>
#include <wrl/client.h>

#include <string>

class AppWindow {
public:
    AppWindow();
    ~AppWindow();

    bool Create(HINSTANCE instance, int showCommand);
    int Run();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void InitializeWebView();
    void ResizeWebView();
    void ShutdownWebView();
    std::wstring GetUiFolderPath() const;

    HINSTANCE m_instance = nullptr;
    HWND m_hwnd = nullptr;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> m_controller;
    Microsoft::WRL::ComPtr<ICoreWebView2> m_webview;
    Microsoft::WRL::ComPtr<ICoreWebView2Environment> m_environment;

    DatasetStore m_dataset;
    DataChannel m_dataChannel;
    HostBridge* m_hostBridge = nullptr;
    bool m_webViewShutdown = false;

    EventRegistrationToken m_webMessageToken{};
    EventRegistrationToken m_sharedBufferToken{};
};
