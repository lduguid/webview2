#include "AppWindow.h"

#include <Shlwapi.h>
#include <WebView2.h>
#include <wrl/event.h>

#include <filesystem>
#include <sstream>
#include <stdexcept>

#pragma comment(lib, "Shlwapi.lib")

namespace {

constexpr wchar_t kWindowClassName[] = L"WebView2HostWindow";
constexpr wchar_t kVirtualHost[] = L"app.local";

AppWindow* GetAppFromHwnd(HWND hwnd) {
    return reinterpret_cast<AppWindow*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
}

} // namespace

AppWindow::AppWindow() = default;

AppWindow::~AppWindow() {
    ShutdownWebView();
}

void AppWindow::ShutdownWebView() {
    if (m_webViewShutdown) {
        return;
    }
    m_webViewShutdown = true;

    if (m_webview) {
        m_webview->remove_WebMessageReceived(m_webMessageToken);
        if (m_hostBridge) {
            m_hostBridge->SetDataChannel(nullptr);
            m_hostBridge->SetWebMessageHandler({});
        }
        m_webview->RemoveHostObjectFromScript(L"nativeHost");
    }

    if (m_controller) {
        m_controller->Close();
    }

    m_webview.Reset();
    m_controller.Reset();
    m_environment.Reset();

    HostBridge* bridge = m_hostBridge;
    m_hostBridge = nullptr;
    if (bridge) {
        bridge->Release();
    }
}

bool AppWindow::Create(HINSTANCE instance, int showCommand) {
    m_instance = instance;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = AppWindow::WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWindowClassName;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(0, kWindowClassName, L"WebView2 Large Buffer Demo", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                             CW_USEDEFAULT, 1280, 800, nullptr, nullptr, instance, this);
    if (!m_hwnd) {
        return false;
    }

    ShowWindow(m_hwnd, showCommand);
    UpdateWindow(m_hwnd);
    InitializeWebView();
    return true;
}

int AppWindow::Run() {
    MSG msg{};
    while (GetMessage(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK AppWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }

    AppWindow* app = GetAppFromHwnd(hwnd);
    if (app) {
        return app->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

LRESULT AppWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_SIZE:
        ResizeWebView();
        return 0;
    case WM_DESTROY:
        ShutdownWebView();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProc(hwnd, msg, wParam, lParam);
    }
}

std::wstring AppWindow::GetUiFolderPath() const {
    wchar_t modulePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    PathRemoveFileSpecW(modulePath);

    std::filesystem::path uiPath = std::filesystem::path(modulePath) / L"www";
    if (!std::filesystem::exists(uiPath)) {
        uiPath = std::filesystem::path(modulePath).parent_path() / L"www";
    }
    return uiPath.wstring();
}

void AppWindow::InitializeWebView() {
    m_dataset.GenerateDemo(100000);

    m_dataChannel.SetPostMessage([this](const std::wstring& json) {
        if (m_webview) {
            m_webview->PostWebMessageAsJson(json.c_str());
        }
    });

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment;
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, nullptr, nullptr,
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (m_webViewShutdown) {
                    return S_OK;
                }
                if (FAILED(result)) {
                    return result;
                }
                m_environment = env;

                return env->CreateCoreWebView2Controller(
                    m_hwnd, Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                [this](HRESULT result2, ICoreWebView2Controller* controller) -> HRESULT {
                                    if (m_webViewShutdown) {
                                        return S_OK;
                                    }
                                    if (FAILED(result2)) {
                                        return result2;
                                    }

                                    m_controller = controller;
                                    controller->get_CoreWebView2(&m_webview);

                                    Microsoft::WRL::ComPtr<ICoreWebView2Settings> settings;
                                    if (SUCCEEDED(m_webview->get_Settings(&settings))) {
                                        settings->put_IsScriptEnabled(TRUE);
                                        settings->put_AreDefaultScriptDialogsEnabled(TRUE);
                                        settings->put_IsWebMessageEnabled(TRUE);
                                    }

                                    const std::wstring uiFolder = GetUiFolderPath();
                                    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
                                    if (SUCCEEDED(m_webview->QueryInterface(IID_PPV_ARGS(&webview3)))) {
                                        webview3->SetVirtualHostNameToFolderMapping(
                                            kVirtualHost, uiFolder.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                                    }

                                    m_hostBridge = new HostBridge();
                                    m_hostBridge->SetDataChannel(&m_dataChannel);
                                    m_hostBridge->SetWebMessageHandler([this](const std::wstring& json) {
                                        if (m_webview) {
                                            m_webview->PostWebMessageAsJson(json.c_str());
                                        }
                                    });

                                    Microsoft::WRL::ComPtr<ICoreWebView2_13> webview13;
                                    if (SUCCEEDED(m_webview->QueryInterface(IID_PPV_ARGS(&webview13)))) {
                                        VARIANT variant{};
                                        variant.vt = VT_DISPATCH;
                                        variant.pdispVal = m_hostBridge;
                                        const HRESULT hostObjectHr =
                                            webview13->AddHostObjectToScript(L"nativeHost", &variant);
                                        VariantClear(&variant);
                                        if (SUCCEEDED(hostObjectHr)) {
                                            // AppWindow keeps its own ref; WebView holds one after AddHostObjectToScript.
                                            m_hostBridge->AddRef();
                                        }
                                    }

                                    m_dataChannel.Initialize(m_environment, m_webview, &m_dataset);

                                    m_webview->add_WebMessageReceived(
                                        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                            [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                                LPWSTR messageRaw = nullptr;
                                                if (SUCCEEDED(args->TryGetWebMessageAsString(&messageRaw)) && messageRaw) {
                                                    m_dataChannel.OnWebMessage(messageRaw);
                                                    CoTaskMemFree(messageRaw);
                                                    return S_OK;
                                                }
                                                if (SUCCEEDED(args->get_WebMessageAsJson(&messageRaw)) && messageRaw) {
                                                    m_dataChannel.OnWebMessage(messageRaw);
                                                    CoTaskMemFree(messageRaw);
                                                }
                                                return S_OK;
                                            })
                                            .Get(),
                                        &m_webMessageToken);

                                    ResizeWebView();
                                    m_webview->Navigate(L"https://app.local/index.html");
                                    return S_OK;
                                })
                            .Get());
            })
            .Get());

    if (FAILED(hr)) {
        throw std::runtime_error("CreateCoreWebView2EnvironmentWithOptions failed");
    }
}

void AppWindow::ResizeWebView() {
    if (!m_controller) {
        return;
    }
    RECT bounds{};
    GetClientRect(m_hwnd, &bounds);
    m_controller->put_Bounds(bounds);
}
