#pragma once

#include "DataChannel.h"
#include "DatasetImporter.h"
#include "DatasetStore.h"
#include "HostBridge.h"

#include <WebView2.h>
#include <wrl/client.h>

#include <memory>
#include <string>

class AppWindow {
public:
    AppWindow();
    ~AppWindow();

    bool Create(HINSTANCE instance, int showCommand);
    int Run();

private:
    static constexpr UINT WM_APP_IMPORT_DONE = WM_APP + 1;
    static constexpr UINT WM_APP_SHEETS_READY = WM_APP + 2;
    static constexpr int IDM_FILE_OPEN = 1001;
    static constexpr int IDM_FILE_EXIT = 1002;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void InitializeWebView();
    void ResizeWebView();
    void ShutdownWebView();
    void CreateMainMenu();
    void OnFileOpen();
    void BeginFileImport(const std::wstring& path);
    void BeginXlsxSheetList(const std::wstring& path);
    void BeginDelimitedImport(const std::wstring& path);
    void OnSheetsReady(XlsxOpenJobResult outcome, const std::wstring& path);
    void BeginXlsxImport(const std::wstring& path, const std::wstring& sheetName);
    void OnImportComplete(ImportResult result, const std::wstring& path, const std::wstring& sheetName);
    void HandleImportXlsxSheetMessage(const std::wstring& json);
    void PostImportStatus(const std::wstring& state, const std::wstring& detail);
    void PostXlsxSheets(const std::wstring& path, const XlsxSheetList& sheets);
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
    std::wstring m_pendingImportPath;

    EventRegistrationToken m_webMessageToken{};
    EventRegistrationToken m_sharedBufferToken{};
};
