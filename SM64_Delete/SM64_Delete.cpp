#include <windows.h>
#include <shellapi.h> // För CommandLineToArgvW
#include <taskschd.h> // För Windows Task Scheduler COM API (ITaskService)
#include <string>
#include <sstream>
#include <cstring>
#pragma comment(lib, "taskschd.lib")

// Funktion för att radera ett registernamn med rätt root-handle
bool DeleteRegistryValue(HKEY hRoot, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY hKey;
    // Öppna nyckeln med rätt access
    LONG res = RegOpenKeyExW(hRoot, subKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hKey);
    if (res != ERROR_SUCCESS) return false;

    // Försök ta bort värdet
    res = RegDeleteValueW(hKey, valueName);
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS;
}

//---------------------------------------------------------------------
// Funktion för att återställa ett REG_SZ-värde (t.ex. Winlogon Revert)
//---------------------------------------------------------------------
bool SetRegistryStringValue(HKEY hRoot, const wchar_t* subKey, const wchar_t* valueName, const std::wstring& valueData) {
    HKEY hKey = NULL;
    LONG res = RegOpenKeyExW(hRoot, subKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hKey);
    if (res != ERROR_SUCCESS) return false;

    DWORD byteSize = static_cast<DWORD>((valueData.size() + 1) * sizeof(wchar_t));
    res = RegSetValueExW(
        hKey,
        valueName,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(valueData.c_str()),
        byteSize);
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS;
}

//--------------------------------------------------------------------------
// Funktion för att inaktivera en autostartpost via Windows StartupApproved
//--------------------------------------------------------------------------
bool DisableStartupApprovedValue(HKEY hRoot, const wchar_t* approvedSubKey, const wchar_t* valueName) {
    HKEY hKey = NULL;
    // Skapa eller öppna StartupApproved-nyckeln med skrivrättighet
    LONG res = RegCreateKeyExW(
        hRoot,
        approvedSubKey,
        0,
        NULL,
        0,
        KEY_SET_VALUE | KEY_WOW64_64KEY,
        NULL,
        &hKey,
        NULL);
    if (res != ERROR_SUCCESS) return false;

    // Bygg 12-bytes REG_BINARY: 0x03 (Inaktiverad) + 3 nollbytes + 8-bytes FILETIME-tidsstämpel
    BYTE disabledData[12] = {};
    disabledData[0] = 0x03;
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    std::memcpy(&disabledData[4], &ft, sizeof(FILETIME));

    res = RegSetValueExW(hKey, valueName, 0, REG_BINARY, disabledData, sizeof(disabledData));
    RegCloseKey(hKey);
    return res == ERROR_SUCCESS;
}

//---------------------------------------------------------------------
// Funktion för att radera en schemalagd uppgift via Task Scheduler API
//---------------------------------------------------------------------
bool DeleteScheduledTask(const std::wstring& fullTaskPath) {
    if (fullTaskPath.empty()) return false;

    // Dela upp sökvägen i mapp och uppgiftsnamn (t.ex. "\Mapp\Uppgift" -> "\Mapp" och "Uppgift")
    size_t lastSlash = fullTaskPath.find_last_of(L'\\');
    std::wstring folderPath = L"\\";
    std::wstring taskName = fullTaskPath;

    if (lastSlash != std::wstring::npos) {
        folderPath = (lastSlash == 0) ? L"\\" : fullTaskPath.substr(0, lastSlash);
        taskName = fullTaskPath.substr(lastSlash + 1);
    }

    if (taskName.empty()) return false;

    HRESULT hrInit = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool comInitialized = SUCCEEDED(hrInit);
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) {
        return false;
    }

    bool deleted = false;
    ITaskService* pService = NULL;
    HRESULT hr = CoCreateInstance(
        CLSID_TaskScheduler,
        NULL,
        CLSCTX_INPROC_SERVER,
        IID_ITaskService,
        reinterpret_cast<void**>(&pService));

    if (SUCCEEDED(hr) && pService != NULL) {
        VARIANT vEmpty;
        VariantInit(&vEmpty);
        hr = pService->Connect(vEmpty, vEmpty, vEmpty, vEmpty);

        if (SUCCEEDED(hr)) {
            BSTR bstrFolder = SysAllocString(folderPath.c_str());
            ITaskFolder* pFolder = NULL;
            hr = pService->GetFolder(bstrFolder, &pFolder);
            SysFreeString(bstrFolder);

            if (SUCCEEDED(hr) && pFolder != NULL) {
                BSTR bstrTask = SysAllocString(taskName.c_str());
                hr = pFolder->DeleteTask(bstrTask, 0);
                SysFreeString(bstrTask);

                if (SUCCEEDED(hr)) {
                    deleted = true;
                }
                pFolder->Release();
            }
        }
        pService->Release();
    }

    if (comInitialized) {
        CoUninitialize();
    }

    return deleted;
}

//-------------------------------------------------------------------------
// Funktion för att inaktivera en schemalagd uppgift via Task Scheduler API
//-------------------------------------------------------------------------
bool DisableScheduledTask(const std::wstring& fullTaskPath) {
    if (fullTaskPath.empty()) return false;

    size_t lastSlash = fullTaskPath.find_last_of(L'\\');
    std::wstring folderPath = L"\\";
    std::wstring taskName = fullTaskPath;

    if (lastSlash != std::wstring::npos) {
        folderPath = (lastSlash == 0) ? L"\\" : fullTaskPath.substr(0, lastSlash);
        taskName = fullTaskPath.substr(lastSlash + 1);
    }

    if (taskName.empty()) return false;

    HRESULT hrInit = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool comInitialized = SUCCEEDED(hrInit);
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) {
        return false;
    }

    bool disabled = false;
    ITaskService* pService = NULL;
    HRESULT hr = CoCreateInstance(
        CLSID_TaskScheduler,
        NULL,
        CLSCTX_INPROC_SERVER,
        IID_ITaskService,
        reinterpret_cast<void**>(&pService));

    if (SUCCEEDED(hr) && pService != NULL) {
        VARIANT vEmpty;
        VariantInit(&vEmpty);
        hr = pService->Connect(vEmpty, vEmpty, vEmpty, vEmpty);

        if (SUCCEEDED(hr)) {
            BSTR bstrFolder = SysAllocString(folderPath.c_str());
            ITaskFolder* pFolder = NULL;
            hr = pService->GetFolder(bstrFolder, &pFolder);
            SysFreeString(bstrFolder);

            if (SUCCEEDED(hr) && pFolder != NULL) {
                BSTR bstrTask = SysAllocString(taskName.c_str());
                IRegisteredTask* pTask = NULL;
                hr = pFolder->GetTask(bstrTask, &pTask);
                SysFreeString(bstrTask);

                if (SUCCEEDED(hr) && pTask != NULL) {
                    // Sätt Enabled = FALSE (motsvarar "Inaktivera" i Windows Schemaläggare)
                    if (SUCCEEDED(pTask->put_Enabled(VARIANT_FALSE))) {
                        disabled = true;
                    }
                    pTask->Release();
                }
                pFolder->Release();
            }
        }
        pService->Release();
    }

    if (comInitialized) {
        CoUninitialize();
    }

    return disabled;
}

// Konvertera string till HKEY
HKEY StringToHKEY(const std::wstring& str) {
    if (str == L"HKLM" || str == L"HKEY_LOCAL_MACHINE") return HKEY_LOCAL_MACHINE;
    if (str == L"HKCU" || str == L"HKEY_CURRENT_USER") return HKEY_CURRENT_USER;
    return NULL;
}

// Huvudprogram (Windows-subsystem utan konsolfönster)
int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPWSTR lpCmdLine, _In_ int nCmdShow)
{
    // Gör processen DPI-aware så att MessageBox och annat ser bra ut på HiDPI/4K
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Hämta kommandoradsargument på samma sätt som wmain
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return 1;
    }

    // Kontrollera om vi ska radera en fil (t.ex. i All Users Startup-mappen)
    if (argc >= 3 && std::wstring(argv[1]) == L"FILE") {
        const wchar_t* filePath = argv[2];

        if (DeleteFileW(filePath)) {
            std::wstring msg = L"Successfully deleted file:\n" + std::wstring(filePath);
            MessageBoxW(NULL, msg.c_str(), L"SM64_Delete", MB_OK | MB_ICONINFORMATION);
            LocalFree(argv);
            return 0;
        }
        else {
            // Returnera felkod utan egen felruta så att inte dubbla felrutor visas (StartupMonitor64 visar varningen)
            LocalFree(argv);
            return 1;
        }
    }

    // Kontrollera om vi ska radera en schemalagd uppgift (Task Scheduler)
    if (argc >= 3 && std::wstring(argv[1]) == L"TASK") {
        std::wstring taskPath = argv[2];

        if (DeleteScheduledTask(taskPath)) {
            std::wstring msg = L"Successfully deleted scheduled task:\n" + taskPath;
            MessageBoxW(NULL, msg.c_str(), L"SM64_Delete", MB_OK | MB_ICONINFORMATION);
            LocalFree(argv);
            return 0;
        }
        else {
            // Returnera felkod utan egen felruta så att inte dubbla felrutor visas (StartupMonitor64 visar varningen)
            LocalFree(argv);
            return 1;
        }
    }

    // Kontrollera om vi ska inaktivera en schemalagd uppgift (Task Scheduler)
    if (argc >= 3 && std::wstring(argv[1]) == L"DISABLE_TASK") {
        std::wstring taskPath = argv[2];

        if (DisableScheduledTask(taskPath)) {
            std::wstring msg = L"Successfully disabled scheduled task:\n" + taskPath;
            MessageBoxW(NULL, msg.c_str(), L"SM64_Delete", MB_OK | MB_ICONINFORMATION);
            LocalFree(argv);
            return 0;
        }
        else {
            // Returnera felkod utan egen felruta så att inte dubbla felrutor visas (StartupMonitor64 visar varningen)
            LocalFree(argv);
            return 1;
        }
    }

    // Kontrollera om vi ska inaktivera en autostartpost via Windows StartupApproved
    if (argc >= 5 && std::wstring(argv[1]) == L"DISABLE_REG") {
        HKEY hRoot = StringToHKEY(argv[2]);
        const wchar_t* approvedSubKey = argv[3];
        const wchar_t* valueName = argv[4];

        if (!hRoot) {
            LocalFree(argv);
            return 1;
        }

        if (DisableStartupApprovedValue(hRoot, approvedSubKey, valueName)) {
            std::wstring msg = L"Successfully disabled \"" + std::wstring(valueName) + L"\" in Windows Startup.";
            MessageBoxW(NULL, msg.c_str(), L"SM64_Delete", MB_OK | MB_ICONINFORMATION);
            LocalFree(argv);
            return 0;
        }
        else {
            // Returnera felkod utan egen felruta så att inte dubbla felrutor visas (StartupMonitor64 visar varningen)
            LocalFree(argv);
            return 1;
        }
    }

    // Kontrollera om vi ska återställa ett registervärde (t.ex. Winlogon Userinit / Shell)
    if (argc >= 6 && std::wstring(argv[1]) == L"SET_REG") {
        HKEY hRoot = StringToHKEY(argv[2]);
        const wchar_t* subKey = argv[3];
        const wchar_t* valueName = argv[4];
        std::wstring valueData = argv[5];

        if (!hRoot) {
            LocalFree(argv);
            return 1;
        }

        if (SetRegistryStringValue(hRoot, subKey, valueName, valueData)) {
            std::wstring msg = L"Successfully reverted \"" + std::wstring(valueName) + L"\" in:\n" + std::wstring(argv[2]) + L"\\" + subKey;
            MessageBoxW(NULL, msg.c_str(), L"SM64_Delete", MB_OK | MB_ICONINFORMATION);
            LocalFree(argv);
            return 0;
        }
        else {
            // Returnera felkod utan egen felruta så att inte dubbla felrutor visas (StartupMonitor64 visar varningen)
            LocalFree(argv);
            return 1;
        }
    }

    // Kontrollera att vi fått alla tre argument: root, subKey, valueName
    if (argc < 4) {
        MessageBoxW(NULL,
            L"This helper should not be run manually.\nPlease run StartupMonitor64.exe instead.",
            L"SM64_Delete", MB_OK | MB_ICONWARNING);
        LocalFree(argv);
        return 1;
    }

    // Läs argumenten
    HKEY hRoot = StringToHKEY(argv[1]);
    const wchar_t* subKey = argv[2];
    const wchar_t* valueName = argv[3];

    // Kontrollera giltig root key
    if (!hRoot) {
        LocalFree(argv);
        return 1;
    }

    // Försök radera posten
    if (DeleteRegistryValue(hRoot, subKey, valueName)) {
        std::wstring msg = L"Successfully deleted \"" + std::wstring(valueName) + L"\" from:\n" + std::wstring(argv[1]) + L"\\" + subKey;
        MessageBoxW(NULL, msg.c_str(), L"SM64_Delete", MB_OK | MB_ICONINFORMATION);
        LocalFree(argv);
        return 0;
    }
    else {
        // Returnera felkod utan egen felruta så att inte dubbla felrutor visas (StartupMonitor64 visar varningen)
        LocalFree(argv);
        return 1;
    }
}
