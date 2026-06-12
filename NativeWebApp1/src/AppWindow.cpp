#include "AppWindow.h"

#include "AppLog.h"
#include "DelimitedImporter.h"
#include "SchemaOverlay.h"
#include "XlsxImporter.h"

#include <Shlwapi.h>
#include <WebView2.h>
#include <wrl/event.h>

#include <commdlg.h>
#include <filesystem>
#include <shobjidl.h>
#include <sstream>
#include <stdexcept>
#include <thread>

#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "Ole32.lib")

namespace {

constexpr wchar_t kWindowClassName[] = L"WebView2HostWindow";
constexpr wchar_t kVirtualHost[] = L"app.local";

struct ImportJobResult {
    ImportResult result;
    std::wstring path;
    std::wstring sheetName;
};

struct SheetsJobResult {
    XlsxOpenJobResult outcome;
    std::wstring path;
};

AppWindow* GetAppFromHwnd(HWND hwnd) {
    return reinterpret_cast<AppWindow*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
}

std::wstring EscapeJson(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        switch (c) {
        case L'\\': out += L"\\\\"; break;
        case L'"': out += L"\\\""; break;
        default: out += c; break;
        }
    }
    return out;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int byteCount =
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (byteCount <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(byteCount), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), byteCount, nullptr,
                        nullptr);
    return out;
}

std::wstring NormalizeWebViewMessage(std::wstring message) {
    if (message.size() >= 2 && message.front() == L'"' && message.back() == L'"') {
        std::wstring unescaped;
        unescaped.reserve(message.size());
        for (size_t i = 1; i + 1 < message.size(); ++i) {
            const wchar_t c = message[i];
            if (c == L'\\' && i + 1 < message.size() - 1) {
                const wchar_t next = message[i + 1];
                if (next == L'"' || next == L'\\' || next == L'/') {
                    unescaped += next;
                    ++i;
                    continue;
                }
            }
            unescaped += c;
        }
        if (!unescaped.empty() && unescaped.front() == L'{') {
            return unescaped;
        }
    }
    return message;
}

std::wstring FindImportedSheetName(const XlsxSheetList& sheets) {
    for (const auto& sheet : sheets.sheets) {
        if (sheet.importable) {
            return sheet.name;
        }
    }
    return L"";
}

enum class ImportFileKind { Xlsx, Delimited };

ImportFileKind ClassifyImportPath(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    for (wchar_t& c : ext) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    if (ext == L".xlsx") {
        return ImportFileKind::Xlsx;
    }
    if (ext == L".csv" || ext == L".tsv" || ext == L".txt" || ext == L".tab") {
        return ImportFileKind::Delimited;
    }
    return ImportFileKind::Delimited;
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

    CreateMainMenu();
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
    case WM_COMMAND: {
        const int commandId = LOWORD(wParam);
        if (commandId == IDM_FILE_OPEN) {
            OnFileOpen();
            return 0;
        }
        if (commandId == IDM_FILE_SAVE_PROJECT) {
            OnFileSaveProject();
            return 0;
        }
        if (commandId == IDM_FILE_OPEN_PROJECT) {
            OnFileOpenProject();
            return 0;
        }
        if (commandId == IDM_FILE_IMPORT_RESULT) {
            OnFileImportResult();
            return 0;
        }
        if (commandId == IDM_FILE_EXIT) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_APP_SHEETS_READY: {
        auto* payload = reinterpret_cast<SheetsJobResult*>(lParam);
        if (payload) {
            OnSheetsReady(std::move(payload->outcome), payload->path);
            delete payload;
        }
        return 0;
    }
    case WM_APP_IMPORT_DONE: {
        auto* payload = reinterpret_cast<ImportJobResult*>(lParam);
        if (payload) {
            OnImportComplete(std::move(payload->result), payload->path, payload->sheetName);
            delete payload;
        }
        return 0;
    }
    case WM_SIZE:
        ResizeWebView();
        return 0;
    case WM_DESTROY:
        ShutdownWebView();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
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

                                    m_dataChannel.Initialize(m_environment, m_webview, &m_catalog);

                                    m_webview->add_WebMessageReceived(
                                        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                            [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                                LPWSTR messageRaw = nullptr;
                                                std::wstring message;
                                                // JS uses postMessage(JSON.stringify(...)); prefer the raw string.
                                                if (SUCCEEDED(args->TryGetWebMessageAsString(&messageRaw)) &&
                                                    messageRaw) {
                                                    message = messageRaw;
                                                    CoTaskMemFree(messageRaw);
                                                } else if (SUCCEEDED(args->get_WebMessageAsJson(&messageRaw)) &&
                                                           messageRaw) {
                                                    message = messageRaw;
                                                    CoTaskMemFree(messageRaw);
                                                } else {
                                                    AppLog::Warn("AppWindow", "WebMessageReceived but message unreadable");
                                                    return S_OK;
                                                }
                                                message = NormalizeWebViewMessage(std::move(message));
                                                if (message.find(L"\"op\":\"importXlsxSheet\"") != std::wstring::npos ||
                                                    message.find(L"\"op\": \"importXlsxSheet\"") != std::wstring::npos) {
                                                    HandleImportXlsxSheetMessage(message);
                                                    return S_OK;
                                                }
                                                m_dataChannel.OnWebMessage(message);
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
        AppLog::Error("AppWindow", "CreateCoreWebView2EnvironmentWithOptions failed");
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

void AppWindow::CreateMainMenu() {
    HMENU menuBar = CreateMenu();
    HMENU fileMenu = CreatePopupMenu();
    AppendMenuW(fileMenu, MF_STRING, IDM_FILE_OPEN, L"Open Data...\tCtrl+O");
    AppendMenuW(fileMenu, MF_STRING, IDM_FILE_IMPORT_RESULT, L"Import Result...");
    AppendMenuW(fileMenu, MF_STRING, IDM_FILE_OPEN_PROJECT, L"Open Project...");
    AppendMenuW(fileMenu, MF_STRING, IDM_FILE_SAVE_PROJECT, L"Save Project...");
    AppendMenuW(fileMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(fileMenu, MF_STRING, IDM_FILE_EXIT, L"E&xit");
    AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(fileMenu), L"&File");
    SetMenu(m_hwnd, menuBar);
}

void AppWindow::PostImportStatus(const std::wstring& state, const std::wstring& detail) {
    if (state == L"error") {
        AppLog::Error("Import", WideToUtf8(detail));
    }
    if (!m_webview) {
        return;
    }
    std::wstringstream ss;
    ss << L"{\"op\":\"importStatus\",\"state\":\"" << state << L"\",\"detail\":\"" << EscapeJson(detail) << L"\"}";
    m_webview->PostWebMessageAsJson(ss.str().c_str());
}

void AppWindow::PostXlsxSheets(const std::wstring& path, const XlsxSheetList& sheets) {
    if (!m_webview) {
        return;
    }
    std::wstringstream ss;
    ss << L"{\"op\":\"xlsxSheets\",\"file\":\"" << EscapeJson(path) << L"\",\"sheets\":[";
    for (size_t i = 0; i < sheets.sheets.size(); ++i) {
        if (i > 0) {
            ss << L",";
        }
        const auto& sheet = sheets.sheets[i];
        ss << L"{\"index\":" << sheet.index << L",\"name\":\"" << EscapeJson(sheet.name) << L"\",\"type\":\""
           << EscapeJson(sheet.type) << L"\",\"importable\":" << (sheet.importable ? L"true" : L"false") << L"}";
    }
    ss << L"]}";
    m_webview->PostWebMessageAsJson(ss.str().c_str());
}

void AppWindow::PostImportResultReady(const TableAsset& asset, const std::wstring& path,
                                      const std::vector<std::string>& headers) {
    if (!m_webview) {
        return;
    }
    std::wstringstream ss;
    ss << L"{\"op\":\"importResultReady\",\"tableId\":\""
       << EscapeJson(std::wstring(asset.id.begin(), asset.id.end())) << L"\",\"path\":\"" << EscapeJson(path)
       << L"\",\"headers\":[";
    for (size_t i = 0; i < headers.size(); ++i) {
        if (i > 0) {
            ss << L",";
        }
        ss << L"\"" << EscapeJson(std::wstring(headers[i].begin(), headers[i].end())) << L"\"";
    }
    ss << L"]}";
    m_webview->PostWebMessageAsJson(ss.str().c_str());
}

void AppWindow::OnFileOpen() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return;
    }

    COMDLG_FILTERSPEC filter[] = {
        {L"Spreadsheet and data files", L"*.xlsx;*.csv;*.tsv;*.txt;*.tab"},
        {L"Excel Workbook", L"*.xlsx"},
        {L"CSV (comma-separated)", L"*.csv"},
        {L"Tab-separated (TSV/TXT/TAB)", L"*.tsv;*.txt;*.tab"},
    };
    dialog->SetFileTypes(static_cast<UINT>(std::size(filter)), filter);
    dialog->SetDefaultExtension(L"xlsx");
    dialog->SetTitle(L"Open data file");

    if (SUCCEEDED(dialog->Show(m_hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                BeginFileImport(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
}

void AppWindow::OnFileSaveProject() {
    IFileSaveDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return;
    }

    COMDLG_FILTERSPEC filter[] = {{L"Native Web Project", L"*.nwproj"}};
    dialog->SetFileTypes(1, filter);
    dialog->SetDefaultExtension(L"nwproj");
    dialog->SetTitle(L"Save project");

    if (SUCCEEDED(dialog->Show(m_hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                std::wstring projectPath = path;
                if (projectPath.size() < 7 || projectPath.substr(projectPath.size() - 7) != L".nwproj") {
                    projectPath += L".nwproj";
                }
                if (!m_catalog.SaveProject(projectPath)) {
                    PostImportStatus(L"error", L"Failed to save project");
                } else {
                    PostImportStatus(L"done", L"Project saved");
                }
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
}

void AppWindow::OnFileOpenProject() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return;
    }

    COMDLG_FILTERSPEC filter[] = {{L"Native Web Project", L"*.nwproj"}};
    dialog->SetFileTypes(1, filter);
    dialog->SetDefaultExtension(L"nwproj");
    dialog->SetTitle(L"Open project");

    if (SUCCEEDED(dialog->Show(m_hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                if (!m_catalog.LoadProject(path)) {
                    PostImportStatus(L"error", L"Failed to open project");
                } else if (m_webview) {
                    m_dataChannel.PublishDataset(
                        std::wstring(m_catalog.DefaultTableId().begin(), m_catalog.DefaultTableId().end()));
                    PostImportStatus(L"done", L"Project opened");
                }
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
}

void AppWindow::OnFileImportResult() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return;
    }

    COMDLG_FILTERSPEC filter[] = {
        {L"Spreadsheet and data files", L"*.xlsx;*.csv;*.tsv;*.txt;*.tab"},
        {L"Excel Workbook", L"*.xlsx"},
        {L"CSV (comma-separated)", L"*.csv"},
    };
    dialog->SetFileTypes(static_cast<UINT>(std::size(filter)), filter);
    dialog->SetTitle(L"Import external result file");

    if (SUCCEEDED(dialog->Show(m_hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                const std::wstring filePath = path;
                std::thread([hwnd = m_hwnd, filePath]() {
                    ImportJobResult* job = new ImportJobResult{};
                    job->path = filePath;
                    try {
                        ImportResult imported;
                        if (ClassifyImportPath(filePath) == ImportFileKind::Xlsx) {
                            imported = ImportRawXlsxFile(filePath, L"");
                        } else {
                            imported = ImportRawDelimitedFile(filePath);
                        }
                        job->result = std::move(imported);
                        if (job->result.ok()) {
                            job->sheetName = L"__result__";
                        }
                    } catch (const std::exception& ex) {
                        job->result.error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
                    }
                    PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, reinterpret_cast<LPARAM>(job));
                }).detach();
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
}

void AppWindow::BeginFileImport(const std::wstring& path) {
    if (ClassifyImportPath(path) == ImportFileKind::Xlsx) {
        BeginXlsxSheetList(path);
    } else {
        BeginDelimitedImport(path);
    }
}

void AppWindow::BeginXlsxSheetList(const std::wstring& path) {
    PostImportStatus(L"loading", path);
    std::thread([hwnd = m_hwnd, path]() {
        SheetsJobResult* job = new SheetsJobResult{};
        job->path = path;
        job->outcome = OpenXlsxWorkbook(path);
        PostMessageW(hwnd, WM_APP_SHEETS_READY, 0, reinterpret_cast<LPARAM>(job));
    }).detach();
}

void AppWindow::OnSheetsReady(XlsxOpenJobResult outcome, const std::wstring& path) {
    if (!outcome.sheets.ok()) {
        PostImportStatus(L"error", outcome.sheets.error);
        return;
    }

    m_pendingImportPath = path;

    if (outcome.importCompleted) {
        if (!outcome.import.ok()) {
            PostImportStatus(L"error", outcome.import.error);
            m_pendingImportPath.clear();
            return;
        }
        OnImportComplete(std::move(outcome.import), path, FindImportedSheetName(outcome.sheets));
        return;
    }

    size_t importableCount = 0;
    for (const auto& sheet : outcome.sheets.sheets) {
        if (sheet.importable) {
            ++importableCount;
        }
    }

    if (importableCount == 0) {
        if (outcome.sheets.sheets.empty()) {
            PostImportStatus(L"error", L"No worksheets found in workbook");
        } else {
            PostImportStatus(L"error", L"No importable worksheets found in workbook");
        }
        m_pendingImportPath.clear();
        return;
    }

    PostImportStatus(L"pickSheet", path);
    PostXlsxSheets(path, outcome.sheets);
}

void AppWindow::HandleImportXlsxSheetMessage(const std::wstring& json) {
    if (m_pendingImportPath.empty()) {
        PostImportStatus(L"error", L"No workbook is waiting for sheet selection");
        return;
    }

    std::wstring sheetName;
    const std::wstring nameToken = L"\"sheetName\":\"";
    const size_t namePos = json.find(nameToken);
    if (namePos != std::wstring::npos) {
        const size_t valueStart = namePos + nameToken.size();
        const size_t valueEnd = json.find(L'"', valueStart);
        if (valueEnd != std::wstring::npos) {
            sheetName = json.substr(valueStart, valueEnd - valueStart);
        }
    }

    if (sheetName.empty()) {
        PostImportStatus(L"error", L"Missing sheetName in import request");
        return;
    }

    BeginXlsxImport(m_pendingImportPath, sheetName);
}

void AppWindow::BeginDelimitedImport(const std::wstring& path) {
    PostImportStatus(L"loading", path);
    std::thread([hwnd = m_hwnd, path]() {
        ImportJobResult* job = new ImportJobResult{};
        job->path = path;
        job->sheetName.clear();
        job->result = ImportDelimitedFile(path);
        PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, reinterpret_cast<LPARAM>(job));
    }).detach();
}

void AppWindow::BeginXlsxImport(const std::wstring& path, const std::wstring& sheetName) {
    const std::wstring detail = sheetName.empty() ? path : (path + L" · " + sheetName);
    PostImportStatus(L"loading", detail);
    std::thread([hwnd = m_hwnd, path, sheetName]() {
        ImportJobResult* job = new ImportJobResult{};
        job->path = path;
        job->sheetName = sheetName;
        job->result = ImportXlsxFile(path, sheetName);
        PostMessageW(hwnd, WM_APP_IMPORT_DONE, 0, reinterpret_cast<LPARAM>(job));
    }).detach();
}

void AppWindow::OnImportComplete(ImportResult result, const std::wstring& path, const std::wstring& sheetName) {
    m_pendingImportPath.clear();
    if (!result.ok()) {
        PostImportStatus(L"error", result.error);
        return;
    }

    try {
        if (sheetName == L"__result__") {
            TableAsset& asset = m_catalog.ImportResultFile(result.data, path);
            if (m_webview) {
                m_dataChannel.PostProjectInfo();
                m_dataChannel.PublishDataset(std::wstring(asset.id.begin(), asset.id.end()));
                PostImportResultReady(asset, path, result.data.headers);
                PostImportStatus(L"done", path + L" — choose source link");
            }
            return;
        }

        TableAsset& asset = m_catalog.ImportSource(result.data, path, sheetName);
        if (m_webview) {
            m_dataChannel.PublishDataset(std::wstring(asset.id.begin(), asset.id.end()));
            const std::wstring detail = sheetName.empty() ? path : (path + L" · " + sheetName);
            PostImportStatus(L"done", detail + L" · " + std::wstring(asset.id.begin(), asset.id.end()));
        }
    } catch (const std::exception& ex) {
        PostImportStatus(L"error", std::wstring(ex.what(), ex.what() + std::strlen(ex.what())));
    } catch (...) {
        PostImportStatus(L"error", L"Import failed");
    }
}
