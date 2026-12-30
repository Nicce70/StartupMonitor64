#include <windows.h>
#include <commctrl.h> // För TaskDialogIndirect (modern dialog med Allow / Disable / Delete)
#include <shellapi.h> // För Shell_NotifyIconW, CommandLineToArgvW och ShellExecuteW
#include <taskschd.h> // För Windows Task Scheduler COM API (ITaskService)
#include <wintrust.h> // För WinVerifyTrust (kontroll av digital signatur)
#include <softpub.h>  // För WINTRUST_ACTION_GENERIC_VERIFY_V2
#include <wincrypt.h> // För CryptQueryObject och utgivarnamn ur certifikat
#include <map>
#include <string>
#include <sstream>
#include <shlobj.h>   // SHGetKnownFolderPath
#include <vector>
#include <atomic>
#include <mutex>
#include <cstring>
#include <shlwapi.h>  // För PathRemoveFileSpecW
#include "Resource.h" // För programikoner (IDI_STARTUPMONITOR64, IDI_TRAY_NORMAL, IDI_STARTUPMONITOR64_PAUSE, IDI_TRAY_ALERT)
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

// Aktivera Common Controls v6 i manifestet (krävs för TaskDialogIndirect)
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// Struktur för snapshot
using RegistryMap = std::map<std::wstring, std::wstring>;

// Struktur för snapshot av schemalagda uppgifter (Task Scheduler)
struct ScheduledTaskInfo {
    std::wstring command;      // Exekverbar fil + eventuella argument
    std::wstring triggerDesc;  // Trigger-typ, t.ex. "At logon" / "At startup"
};
using TaskMap = std::map<std::wstring, ScheduledTaskInfo>;

// Struktur för väntande nya autostartposter i Silent Mode (Tray Only)
struct PendingDetection {
    std::wstring name;     // Programnamn / uppgiftsnamn / filnamn
    std::wstring target;   // Sökväg / kommando
    std::wstring location; // Plats (t.ex. HKCU\...\Run, Task Scheduler, osv.)
};

// Användarens val i varningsdialogen för nya/ändrade autostartposter
enum class StartupAction {
    Allow,
    Disable,
    Delete,
    Revert
};

// Vilka knappar som ska visas i varningsdialogen
enum class PromptButtons {
    AllowDisableDelete,
    AllowDelete,
    AllowDisable,
    AllowRevert
};

//--------------------------------------------------
// KONSTANTER & GLOBALA VARIABLER FÖR SYSTEM TRAY:
//--------------------------------------------------
constexpr UINT WM_TRAYICON          = WM_APP + 1;
constexpr UINT WM_UPDATE_TRAY_ICON  = WM_APP + 2; // Uppdatera tray-ikon trådsäkert på huvudtråden
constexpr UINT ID_TRAY_ICON         = 1;
constexpr UINT ID_TRAY_PAUSE        = 1001;
constexpr UINT ID_TRAY_OPEN_USER    = 1002;
constexpr UINT ID_TRAY_OPEN_COMMON  = 1003;
constexpr UINT ID_TRAY_ABOUT        = 1004;
constexpr UINT ID_TRAY_EXIT         = 1005;
constexpr UINT ID_TRAY_SHOW_PENDING = 1006;
constexpr UINT ID_TRAY_SILENT       = 1007;
constexpr UINT ID_TRAY_LOG_VIEW     = 1008;
constexpr UINT ID_TRAY_LOG_CLEAR    = 1009;
constexpr UINT ID_TRAY_LOG_FOLDER   = 1010;
constexpr UINT ID_TRAY_IGNORE_EDIT  = 1011;
constexpr UINT ID_TRAY_AUTOSTART    = 1012;

constexpr int  ID_BTN_ALLOW          = 2001;
constexpr int  ID_BTN_DISABLE        = 2002;
constexpr int  ID_BTN_DELETE         = 2003;
constexpr int  ID_BTN_REVERT         = 2004;
constexpr int  ID_LINK_OPEN_LOCATION = 2005;

std::atomic<bool> g_isPaused(false);             // true när användaren pausat bevakningen via tray-menyn
std::atomic<bool> g_silentMode(false);           // true när Silent Mode (Tray Only) är aktivt (--silent eller sparad inställning)
std::atomic<bool> g_suppressSelfRunAlert(false); // true tillfälligt när StartupMonitor64 själv ändrar sin egen autostart-post
std::atomic<int>  g_activeAlerts(0);   // Antal öppna varningsdialoger (>0 -> visa Icon-StartupMonitor-running-position.ico)
std::mutex        g_pendingMutex;      // Skyddar listan med väntande upptäckter i Silent Mode
std::mutex        g_logMutex;          // Skyddar skrivning/rensning av history.log mellan trådar
std::mutex        g_ignoreMutex;       // Skyddar läsning/skrivning av ignored_updates.txt mellan trådar
std::vector<PendingDetection> g_pendingDetections;
NOTIFYICONDATAW   g_nid = {};          // Data för system tray-ikonen
bool              g_trayEnabled = true;
UINT              g_wmTaskbarCreated = 0;
HWND              g_hTrayWnd = NULL;    // Handtag till dolda tray-fönstret
HICON             g_hIconNormal = NULL; // Standard tray-ikon (Icon-StartupMonitor-starting-position.ico)
HICON             g_hIconPaused = NULL; // Pausad tray-ikon (Icon-StartupMonitor-standing-up-position.ico)
HICON             g_hIconAlert  = NULL; // Varnings-ikon vid detekterad post (Icon-StartupMonitor-running-position.ico)

// Begär trådsäker uppdatering av tray-ikonen på huvudtråden
void RequestTrayIconUpdate()
{
    if (g_trayEnabled && g_hTrayWnd != NULL) {
        PostMessageW(g_hTrayWnd, WM_UPDATE_TRAY_ICON, 0, 0);
    }
}

// Lägger till en ny upptäckt post i Silent Mode och uppdaterar tray-ikon + tooltip
void AddPendingDetection(const std::wstring& name, const std::wstring& target, const std::wstring& location)
{
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        g_pendingDetections.push_back(PendingDetection{ name, target, location });
    }
    RequestTrayIconUpdate();
}

// Returnerar antal väntande nya poster i Silent Mode
size_t GetPendingDetectionCount()
{
    std::lock_guard<std::mutex> lock(g_pendingMutex);
    return g_pendingDetections.size();
}

// Hämtar och tömmer listan med väntande nya poster samt återställer tray-ikonen
std::vector<PendingDetection> TakeAndClearPendingDetections()
{
    std::vector<PendingDetection> items;
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        items.swap(g_pendingDetections);
    }
    RequestTrayIconUpdate();
    return items;
}

// Tömmer listan med väntande nya poster och återställer tray-ikonen
void ClearPendingDetections()
{
    bool hadItems = false;
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        hadItems = !g_pendingDetections.empty();
        g_pendingDetections.clear();
    }
    if (hadItems) {
        RequestTrayIconUpdate();
    }
}

// RAII-hjälpare: byter till Icon-StartupMonitor-running-position.ico medan en varningsdialog är öppen
struct ScopedAlertTrayIcon {
    ScopedAlertTrayIcon() {
        g_activeAlerts.fetch_add(1);
        RequestTrayIconUpdate();
    }
    ~ScopedAlertTrayIcon() {
        g_activeAlerts.fetch_sub(1);
        RequestTrayIconUpdate();
    }
};


//--------------------------------------
// FUNKTION: Placera meddelande fönster
//--------------------------------------

// thread_local så att olika bevakningstrådar inte skriver över varandras hook
thread_local HHOOK g_hHook = NULL;

LRESULT CALLBACK MsgBoxHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HCBT_ACTIVATE)
    {
        HWND hWnd = (HWND)wParam;

        // Hämta arbetsytan (utan aktivitetsfält)
        RECT rc;
        SystemParametersInfo(SPI_GETWORKAREA, 0, &rc, 0);

        // Hämta meddelanderutans storlek
        RECT wnd;
        GetWindowRect(hWnd, &wnd);

        int width = wnd.right - wnd.left;

        // Placera uppe till höger
        int x = rc.right - width - 20;
        int y = rc.top + 20;

        //PLACERAR UT FÖNSTRET
        SetWindowPos(
            hWnd,
            NULL,
            x,
            y,
            0,
            0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

        HHOOK hHook = g_hHook;
        g_hHook = NULL;
        UnhookWindowsHookEx(hHook);
        return CallNextHookEx(hHook, nCode, wParam, lParam);
    }

    return CallNextHookEx(g_hHook, nCode, wParam, lParam);
}

int MyMessageBox(
    HWND hWnd,
    LPCWSTR lpText,
    LPCWSTR lpCaption,
    UINT uType)
{
    g_hHook = SetWindowsHookExW(
        WH_CBT,
        MsgBoxHookProc,
        NULL,
        GetCurrentThreadId());

    int result = MessageBoxW(
        hWnd,
        lpText,
        lpCaption,
        uType);

    // Säkerställ att hooken alltid tas bort även om HCBT_ACTIVATE aldrig triggades
    if (g_hHook != NULL) {
        UnhookWindowsHookEx(g_hHook);
        g_hHook = NULL;
    }

    return result;
}

//--------------------------------------------------------------------------
// FUNKTION: Extrahera filsökväg & läs Utgivare / Digital signatur
//--------------------------------------------------------------------------

// Kontrollerar om en fil finns på angiven sökväg
bool FileExists(const std::wstring& filePath)
{
    DWORD attrs = GetFileAttributesW(filePath.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY));
}

// Plockar ut själva .exe/.lnk-sökvägen ur en kommandorad (hanterar citattecken, mellanslag och miljövariabler)
std::wstring ExtractExecutablePath(const std::wstring& rawCommand)
{
    if (rawCommand.empty()) return L"";

    // Expandera eventuella miljövariabler (t.ex. %SystemRoot%)
    std::wstring cmd = rawCommand;
    if (cmd.find(L'%') != std::wstring::npos) {
        DWORD reqLen = ExpandEnvironmentStringsW(cmd.c_str(), NULL, 0);
        if (reqLen > 0) {
            std::vector<wchar_t> buf(reqLen);
            if (ExpandEnvironmentStringsW(cmd.c_str(), buf.data(), reqLen) > 0) {
                cmd = buf.data();
            }
        }
    }

    // Ta bort inledande mellanslag
    size_t start = cmd.find_first_not_of(L" \t");
    if (start == std::wstring::npos) return L"";
    cmd = cmd.substr(start);

    // Fall 1: Sökväg inom citattecken ("C:\Program Files\App\app.exe" --arg)
    if (cmd.front() == L'"') {
        size_t endQuote = cmd.find(L'"', 1);
        if (endQuote != std::wstring::npos) {
            std::wstring candidate = cmd.substr(1, endQuote - 1);
            if (FileExists(candidate)) return candidate;
            return candidate;
        }
    }

    // Fall 2: Hela strängen (utan argument) är en befintlig fil
    if (FileExists(cmd)) return cmd;

    // Fall 3: Ociterad sökväg som kan innehålla mellanslag -> prova klippa vid varje mellanslag
    size_t pos = cmd.rfind(L' ');
    while (pos != std::wstring::npos) {
        std::wstring candidate = cmd.substr(0, pos);
        if (FileExists(candidate)) return candidate;
        pos = (pos > 0) ? cmd.rfind(L' ', pos - 1) : std::wstring::npos;
    }

    // Fall 4: Första ordet i PATH (t.ex. rundll32.exe, powershell.exe)
    size_t firstSpace = cmd.find(L' ');
    std::wstring firstToken = (firstSpace != std::wstring::npos) ? cmd.substr(0, firstSpace) : cmd;
    wchar_t foundPath[MAX_PATH] = {};
    if (SearchPathW(NULL, firstToken.c_str(), L".exe", MAX_PATH, foundPath, NULL) > 0) {
        return std::wstring(foundPath);
    }

    return L"";
}

// Läser CompanyName från filens versionsresurs (VS_VERSION_INFO) som fallback
std::wstring GetFileCompanyName(const std::wstring& filePath)
{
    DWORD dummy = 0;
    DWORD verSize = GetFileVersionInfoSizeW(filePath.c_str(), &dummy);
    if (verSize == 0) return L"";

    std::vector<BYTE> verData(verSize);
    if (!GetFileVersionInfoW(filePath.c_str(), 0, verSize, verData.data())) return L"";

    struct LANGANDCODEPAGE { WORD wLanguage; WORD wCodePage; };
    LANGANDCODEPAGE* lpTranslate = NULL;
    UINT cbTranslate = 0;
    if (!VerQueryValueW(verData.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&lpTranslate), &cbTranslate) ||
        cbTranslate < sizeof(LANGANDCODEPAGE)) {
        return L"";
    }

    wchar_t subBlock[128];
    swprintf_s(subBlock, L"\\StringFileInfo\\%04x%04x\\CompanyName", lpTranslate[0].wLanguage, lpTranslate[0].wCodePage);

    LPWSTR company = NULL;
    UINT companyLen = 0;
    if (VerQueryValueW(verData.data(), subBlock, reinterpret_cast<LPVOID*>(&company), &companyLen) && company != NULL && companyLen > 0) {
        return std::wstring(company);
    }
    return L"";
}

// Hämtar certifikatets utgivarnamn (Signer) från en digitalt signerad fil
std::wstring GetDigitalSignerName(const std::wstring& filePath)
{
    HCERTSTORE hStore = NULL;
    HCRYPTMSG hMsg = NULL;
    DWORD dwEncoding = 0, dwContentType = 0, dwFormatType = 0;

    if (!CryptQueryObject(
        CERT_QUERY_OBJECT_FILE,
        filePath.c_str(),
        CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
        CERT_QUERY_FORMAT_FLAG_BINARY,
        0,
        &dwEncoding,
        &dwContentType,
        &dwFormatType,
        &hStore,
        &hMsg,
        NULL)) {
        return L"";
    }

    std::wstring signerName;
    DWORD dwSignerInfoSize = 0;
    if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, NULL, &dwSignerInfoSize) && dwSignerInfoSize > 0) {
        std::vector<BYTE> signerBuf(dwSignerInfoSize);
        if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, signerBuf.data(), &dwSignerInfoSize)) {
            CMSG_SIGNER_INFO* pSignerInfo = reinterpret_cast<CMSG_SIGNER_INFO*>(signerBuf.data());
            CERT_INFO certInfo = {};
            certInfo.Issuer = pSignerInfo->Issuer;
            certInfo.SerialNumber = pSignerInfo->SerialNumber;

            PCCERT_CONTEXT pCertContext = CertFindCertificateInStore(
                hStore,
                X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                0,
                CERT_FIND_SUBJECT_CERT,
                &certInfo,
                NULL);

            if (pCertContext != NULL) {
                DWORD nameLen = CertGetNameStringW(pCertContext, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, NULL, 0);
                if (nameLen > 1) {
                    std::vector<wchar_t> nameBuf(nameLen);
                    if (CertGetNameStringW(pCertContext, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, nameBuf.data(), nameLen) > 1) {
                        signerName = nameBuf.data();
                    }
                }
                CertFreeCertificateContext(pCertContext);
            }
        }
    }

    if (hStore) CertCloseStore(hStore, 0);
    if (hMsg) CryptMsgClose(hMsg);
    return signerName;
}

// Returnerar kort, lättläst utgivare + signaturstatus, t.ex. "Microsoft Corporation (Signed)" eller "Unknown (Unsigned)"
std::wstring GetFilePublisherInfo(const std::wstring& filePath)
{
    if (filePath.empty() || !FileExists(filePath)) return L"";

    // Verifiera Authenticode-signatur lokalt utan nätverkskontroll (WTD_REVOKE_NONE) så det går blixtsnabbt
    WINTRUST_FILE_INFO fileInfo = {};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = filePath.c_str();

    WINTRUST_DATA winTrustData = {};
    winTrustData.cbStruct = sizeof(winTrustData);
    winTrustData.dwUIChoice = WTD_UI_NONE;
    winTrustData.fdwRevocationChecks = WTD_REVOKE_NONE;
    winTrustData.dwUnionChoice = WTD_CHOICE_FILE;
    winTrustData.pFile = &fileInfo;
    winTrustData.dwStateAction = WTD_STATEACTION_VERIFY;
    winTrustData.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID actionGuid = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG trustStatus = WinVerifyTrust(NULL, &actionGuid, &winTrustData);

    // Frigör alltid WinVerifyTrust-tillståndet
    winTrustData.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(NULL, &actionGuid, &winTrustData);

    if (trustStatus == ERROR_SUCCESS) {
        std::wstring signer = GetDigitalSignerName(filePath);
        if (signer.empty()) signer = GetFileCompanyName(filePath);
        if (signer.empty()) return L"Verified (Signed)";
        return signer + L" (Signed)";
    }

    std::wstring company = GetFileCompanyName(filePath);
    if (!company.empty()) {
        return company + L" (Unsigned)";
    }
    return L"Unknown (Unsigned)";
}

//--------------------------------------------------------------------------
// FUNKTION: Modern varningsdialog (TaskDialogIndirect) uppe till höger
// Visar knapparna Allow / Disable / Delete (eller Allow / Delete för RunOnce)
// samt blå klickbar länk "Open file location" på samma rad till vänster
//--------------------------------------------------------------------------

// Hjälpfunktion: hittar den vänstraste Win32-knappen ("Allow") inuti TaskDialogs DirectUIHWND-träd
// (TaskDialog sätter inte våra custom ID:n som GetDlgCtrlID på sina interna Button-kontroller)
struct FindLeftmostButtonCtx {
    HWND bestHwnd;
    LONG minLeft;
};

BOOL CALLBACK EnumFindLeftmostButtonProc(HWND hChild, LPARAM lParam)
{
    auto* ctx = reinterpret_cast<FindLeftmostButtonCtx*>(lParam);
    wchar_t clsName[32] = {};
    if (GetClassNameW(hChild, clsName, ARRAYSIZE(clsName)) > 0 && _wcsicmp(clsName, L"Button") == 0) {
        if (IsWindowVisible(hChild)) {
            RECT rc = {};
            if (GetWindowRect(hChild, &rc) && (rc.right > rc.left)) {
                if (ctx->bestHwnd == NULL || rc.left < ctx->minLeft) {
                    ctx->bestHwnd = hChild;
                    ctx->minLeft = rc.left;
                }
            }
        }
    }
    return TRUE;
}

HWND FindLeftmostDialogButton(HWND hParent)
{
    FindLeftmostButtonCtx ctx = { NULL, LONG_MAX };
    EnumChildWindows(hParent, EnumFindLeftmostButtonProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.bestHwnd;
}

// Subclass-procedur på DirectUIHWND för att fånga klick och måla bakgrunden på SysLink-länken
LRESULT CALLBACK TaskDialogLinkSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR uIdSubclass,
    DWORD_PTR dwRefData)
{
    if (msg == WM_NOTIFY) {
        NMHDR* pNmh = reinterpret_cast<NMHDR*>(lParam);
        if (pNmh != NULL &&
            pNmh->idFrom == ID_LINK_OPEN_LOCATION &&
            (pNmh->code == NM_CLICK || pNmh->code == NM_RETURN)) {
            // Öppna Utforskaren med den aktuella filen markerad utan att stänga varningsdialogen
            const std::wstring* targetFile = reinterpret_cast<const std::wstring*>(dwRefData);
            if (targetFile != NULL && !targetFile->empty() && FileExists(*targetFile)) {
                std::wstring params = L"/select,\"" + *targetFile + L"\"";
                ShellExecuteW(NULL, L"open", L"explorer.exe", params.c_str(), NULL, SW_SHOWNORMAL);
            }
            return 0;
        }
    }
    else if (msg == WM_CTLCOLORSTATIC) {
        // Matcha knappradens ljusgrå bakgrundsfärg (COLOR_BTNFACE) så länken smälter in snyggt
        HWND hCtl = reinterpret_cast<HWND>(lParam);
        if (hCtl != NULL && GetDlgCtrlID(hCtl) == ID_LINK_OPEN_LOCATION) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, GetSysColor(COLOR_BTNFACE));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
        }
    }
    else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, TaskDialogLinkSubclassProc, uIdSubclass);
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

HRESULT CALLBACK StartupTaskDialogCallback(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LONG_PTR lpRefData)
{
    if (msg == TDN_DIALOG_CONSTRUCTED || msg == TDN_CREATED) {
        // Hämta arbetsytan (utan aktivitetsfält) och placera dialogen uppe till höger ovanpå andra fönster
        RECT rc;
        SystemParametersInfo(SPI_GETWORKAREA, 0, &rc, 0);

        RECT wnd;
        GetWindowRect(hwnd, &wnd);
        int width = wnd.right - wnd.left;

        int x = rc.right - width - 20;
        int y = rc.top + 20;

        SetWindowPos(
            hwnd,
            HWND_TOPMOST,
            x,
            y,
            0,
            0,
            SWP_NOSIZE | SWP_SHOWWINDOW);
    }

    if (msg == TDN_CREATED) {
        // Lägg in blå klickbar "Open file location"-länk (SysLink) direkt i knappraden till vänster
        const std::wstring* targetFile = reinterpret_cast<const std::wstring*>(lpRefData);
        if (targetFile != NULL && !targetFile->empty() && FileExists(*targetFile)) {
            HWND hDirectUI = FindWindowExW(hwnd, NULL, L"DirectUIHWND", NULL);
            HWND hHost = (hDirectUI != NULL) ? hDirectUI : hwnd;

            if (GetDlgItem(hHost, ID_LINK_OPEN_LOCATION) == NULL) {
                HWND hBtnLeft = FindLeftmostDialogButton(hwnd);
                if (hBtnLeft != NULL) {
                    RECT btnRc = {};
                    GetWindowRect(hBtnLeft, &btnRc);
                    MapWindowPoints(HWND_DESKTOP, hHost, reinterpret_cast<LPPOINT>(&btnRc), 2);

                    HFONT hFont = reinterpret_cast<HFONT>(SendMessageW(hBtnLeft, WM_GETFONT, 0, 0));
                    int linkH = 20;
                    if (hFont != NULL) {
                        HDC hdc = GetDC(hHost);
                        if (hdc != NULL) {
                            HGDIOBJ oldFont = SelectObject(hdc, hFont);
                            TEXTMETRICW tm = {};
                            if (GetTextMetricsW(hdc, &tm)) {
                                linkH = tm.tmHeight + 4;
                            }
                            SelectObject(hdc, oldFont);
                            ReleaseDC(hHost, hdc);
                        }
                    }

                    // Säkerställ att DirectUIHWND inte målar över vår SysLink-kontroll
                    LONG_PTR hostStyle = GetWindowLongPtrW(hHost, GWL_STYLE);
                    if (!(hostStyle & WS_CLIPCHILDREN)) {
                        SetWindowLongPtrW(hHost, GWL_STYLE, hostStyle | WS_CLIPCHILDREN);
                    }

                    int linkX = 16;
                    int linkY = btnRc.top + ((btnRc.bottom - btnRc.top) - linkH) / 2;
                    int linkW = (btnRc.left > 40) ? (btnRc.left - 26) : 160;

                    HWND hLink = CreateWindowExW(
                        0,
                        WC_LINK,
                        L"<a href=\"open\">Open file location</a>",
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS,
                        linkX,
                        linkY,
                        linkW,
                        linkH,
                        hHost,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LINK_OPEN_LOCATION)),
                        NULL,
                        NULL);

                    if (hLink != NULL) {
                        if (hFont != NULL) {
                            SendMessageW(hLink, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
                        }
                        SetWindowPos(hLink, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                        SetWindowSubclass(hHost, TaskDialogLinkSubclassProc, 1, static_cast<DWORD_PTR>(lpRefData));
                        InvalidateRect(hLink, NULL, TRUE);
                    }
                }
            }
        }
    }
    return S_OK;
}

StartupAction ShowStartupPromptDialog(
    const std::wstring& mainInstruction,
    const std::wstring& content,
    PromptButtons buttonMode,
    const std::wstring& targetFilePath = L"",
    const std::wstring& verificationText = L"",
    bool* outVerificationChecked = NULL)
{
    // Byt till Icon-StartupMonitor-running-position.ico medan varningsrutan är öppen (återgår automatiskt när rutan stängs)
    ScopedAlertTrayIcon alertIconGuard;

    TASKDIALOGCONFIG tdc = { sizeof(tdc) };
    tdc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    tdc.pszWindowTitle = L"StartupMonitor64 Warning";
    tdc.pszMainIcon = TD_WARNING_ICON;
    tdc.pszMainInstruction = mainInstruction.c_str();
    tdc.pszContent = content.c_str();
    tdc.pfCallback = StartupTaskDialogCallback;
    tdc.lpCallbackData = reinterpret_cast<LONG_PTR>(&targetFilePath);
    tdc.nDefaultButton = ID_BTN_ALLOW;

    // Valfri kryssruta längst ner till vänster (används t.ex. för att ignorera framtida MSIX-aviseringar)
    if (!verificationText.empty()) {
        tdc.pszVerificationText = verificationText.c_str();
    }

    TASKDIALOG_BUTTON buttonsAll[] = {
        { ID_BTN_ALLOW,   L"Allow" },
        { ID_BTN_DISABLE, L"Disable" },
        { ID_BTN_DELETE,  L"Delete" }
    };

    TASKDIALOG_BUTTON buttonsDeleteOnly[] = {
        { ID_BTN_ALLOW,  L"Allow" },
        { ID_BTN_DELETE, L"Delete" }
    };

    TASKDIALOG_BUTTON buttonsDisableOnly[] = {
        { ID_BTN_ALLOW,   L"Allow" },
        { ID_BTN_DISABLE, L"Disable" }
    };

    TASKDIALOG_BUTTON buttonsRevertOnly[] = {
        { ID_BTN_ALLOW,  L"Allow" },
        { ID_BTN_REVERT, L"Revert" }
    };

    switch (buttonMode) {
    case PromptButtons::AllowDisableDelete:
        tdc.pButtons = buttonsAll;
        tdc.cButtons = ARRAYSIZE(buttonsAll);
        break;
    case PromptButtons::AllowDelete:
        tdc.pButtons = buttonsDeleteOnly;
        tdc.cButtons = ARRAYSIZE(buttonsDeleteOnly);
        break;
    case PromptButtons::AllowDisable:
        tdc.pButtons = buttonsDisableOnly;
        tdc.cButtons = ARRAYSIZE(buttonsDisableOnly);
        break;
    case PromptButtons::AllowRevert:
        tdc.pButtons = buttonsRevertOnly;
        tdc.cButtons = ARRAYSIZE(buttonsRevertOnly);
        break;
    }

    int buttonPressed = ID_BTN_ALLOW;
    BOOL verificationChecked = FALSE;
    HRESULT hr = TaskDialogIndirect(&tdc, &buttonPressed, NULL, &verificationChecked);
    if (outVerificationChecked != NULL) {
        *outVerificationChecked = (verificationChecked == TRUE);
    }
    if (FAILED(hr)) {
        // Fallback till vanlig MessageBox om TaskDialogIndirect av någon anledning skulle misslyckas
        std::wstring fallbackText = mainInstruction + L"\n\n" + content;
        int choice = MyMessageBox(NULL, fallbackText.c_str(), L"StartupMonitor64 Warning",
            MB_YESNO | MB_ICONWARNING | MB_SYSTEMMODAL);
        if (choice == IDNO) {
            if (buttonMode == PromptButtons::AllowRevert)  return StartupAction::Revert;
            if (buttonMode == PromptButtons::AllowDisable) return StartupAction::Disable;
            return StartupAction::Delete;
        }
        return StartupAction::Allow;
    }

    if (buttonPressed == ID_BTN_DISABLE) return StartupAction::Disable;
    if (buttonPressed == ID_BTN_DELETE)  return StartupAction::Delete;
    if (buttonPressed == ID_BTN_REVERT)  return StartupAction::Revert;
    return StartupAction::Allow;
}

//--------------------------------------------------------------------------
// FUNKTION: Info-dialog för uppdaterad autostartpost (med Ignore-kryssruta)
// Returnerar true om användaren kryssade i "Ignore future update changes"
//--------------------------------------------------------------------------
bool ShowUpdateInfoDialog(
    const std::wstring& mainInstruction,
    const std::wstring& content,
    const std::wstring& appLabel)
{
    TASKDIALOGCONFIG tdc = { sizeof(tdc) };
    tdc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    tdc.pszWindowTitle = L"StartupMonitor64 Info";
    tdc.pszMainIcon = TD_INFORMATION_ICON;
    tdc.pszMainInstruction = mainInstruction.c_str();
    tdc.pszContent = content.c_str();
    tdc.dwCommonButtons = TDCBF_OK_BUTTON;
    tdc.pfCallback = StartupTaskDialogCallback;

    std::wstring verifyText = L"Ignore future update changes for [" + appLabel + L"]";
    tdc.pszVerificationText = verifyText.c_str();

    int buttonPressed = IDOK;
    BOOL verificationChecked = FALSE;
    HRESULT hr = TaskDialogIndirect(&tdc, &buttonPressed, NULL, &verificationChecked);
    if (FAILED(hr)) {
        MyMessageBox(NULL, (mainInstruction + L"\n\n" + content).c_str(),
            L"StartupMonitor64 Info", MB_OK | MB_ICONINFORMATION | MB_SYSTEMMODAL);
        return false;
    }

    return (verificationChecked == TRUE);
}

//-----------------------
// FUNKTION: Läs register
//-----------------------
RegistryMap ReadRegistry(HKEY hRoot, const wchar_t* subKey, REGSAM flag) {

    RegistryMap result;
    HKEY hKey;
    if (RegOpenKeyExW(hRoot, subKey, 0, KEY_READ | flag, &hKey) != ERROR_SUCCESS)
        return result;

    // Fråga registret om maximal längd på namn och data så buffertarna räcker till
    DWORD maxValueNameLen = 256;
    DWORD maxValueDataLen = 1024;
    RegQueryInfoKeyW(
        hKey,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        &maxValueNameLen,
        &maxValueDataLen,
        NULL, NULL);

    // Minst 256 tecken för namn och 1024 bytes för data, med plats för null-terminator
    std::vector<wchar_t> valueName(maxValueNameLen + 1 < 256 ? 256 : maxValueNameLen + 1);
    std::vector<BYTE> valueData(maxValueDataLen + sizeof(wchar_t) < 1024 ? 1024 : maxValueDataLen + sizeof(wchar_t));

    DWORD index = 0;
    DWORD nameSize, dataSize, type;

    while (true) {
        nameSize = static_cast<DWORD>(valueName.size());
        dataSize = static_cast<DWORD>(valueData.size());
        LONG ret = RegEnumValueW(hKey, index, valueName.data(), &nameSize, NULL, &type, valueData.data(), &dataSize);
        if (ret == ERROR_NO_MORE_ITEMS)
            break;

        // Om ett större värde lades till under läsningen, utöka buffertarna och försök igen
        if (ret == ERROR_MORE_DATA) {
            if (nameSize >= valueName.size()) {
                valueName.resize(static_cast<size_t>(nameSize) + 1);
            }
            if (dataSize > valueData.size()) {
                valueData.resize(static_cast<size_t>(dataSize) + sizeof(wchar_t));
            }
            else {
                valueName.resize(valueName.size() * 2);
                valueData.resize(valueData.size() * 2);
            }
            continue;
        }

        if (ret == ERROR_SUCCESS) {
            std::wstring nameStr(valueName.data(), nameSize);

            if (type == REG_SZ || type == REG_EXPAND_SZ) {
                // Skapa sträng säkert utifrån dataSize (registervärden saknar ibland null-terminator)
                size_t charCount = dataSize / sizeof(wchar_t);
                std::wstring rawStr(reinterpret_cast<const wchar_t*>(valueData.data()), charCount);
                while (!rawStr.empty() && rawStr.back() == L'\0') {
                    rawStr.pop_back();
                }

                if (type == REG_SZ) {
                    result[nameStr] = rawStr;
                }
                else {
                    // Expandera miljövariabler till full sökväg med dynamisk buffert
                    DWORD reqLen = ExpandEnvironmentStringsW(rawStr.c_str(), NULL, 0);
                    if (reqLen > 0) {
                        std::vector<wchar_t> expanded(reqLen);
                        DWORD len = ExpandEnvironmentStringsW(rawStr.c_str(), expanded.data(), reqLen);
                        if (len > 0 && len <= reqLen) {
                            result[nameStr] = std::wstring(expanded.data());
                        }
                        else {
                            // Om expansion misslyckas, spara originalsträngen
                            result[nameStr] = rawStr;
                        }
                    }
                    else {
                        // Om expansion misslyckas, spara originalsträngen
                        result[nameStr] = rawStr;
                    }
                }
            }
        }
        index++;
    }

    RegCloseKey(hKey);
    return result;
}

// Hjälpfunktion: returnerar mappen där nuvarande exe ligger
std::wstring GetModuleFolder()
{
    std::vector<wchar_t> path(MAX_PATH);
    while (true) {
        DWORD len = GetModuleFileNameW(NULL, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) {
            return L"";
        }
        if (len < path.size() - 1) {
            break;
        }
        path.resize(path.size() * 2);
    }
    PathRemoveFileSpecW(path.data());
    return std::wstring(path.data());
}

//------------------------------------------------------------
// Hjälpfunktion: läser versionsnummer från exe-filens resurser
//------------------------------------------------------------
std::wstring GetAppVersionString()
{
    std::vector<wchar_t> exePath(MAX_PATH);
    while (true) {
        DWORD len = GetModuleFileNameW(NULL, exePath.data(), static_cast<DWORD>(exePath.size()));
        if (len == 0) {
            return L"2.0.2.0";
        }
        if (len < exePath.size() - 1) {
            break;
        }
        exePath.resize(exePath.size() * 2);
    }

    DWORD dummy = 0;
    DWORD verSize = GetFileVersionInfoSizeW(exePath.data(), &dummy);
    if (verSize == 0) {
        return L"2.0.2.0";
    }

    std::vector<BYTE> verData(verSize);
    if (!GetFileVersionInfoW(exePath.data(), 0, verSize, verData.data())) {
        return L"2.0.2.0";
    }

    VS_FIXEDFILEINFO* fileInfo = NULL;
    UINT infoLen = 0;
    if (VerQueryValueW(verData.data(), L"\\", reinterpret_cast<LPVOID*>(&fileInfo), &infoLen) && fileInfo != NULL) {
        std::wstringstream ss;
        ss << HIWORD(fileInfo->dwFileVersionMS) << L"."
           << LOWORD(fileInfo->dwFileVersionMS) << L"."
           << HIWORD(fileInfo->dwFileVersionLS) << L"."
           << LOWORD(fileInfo->dwFileVersionLS);
        return ss.str();
    }

    return L"2.0.2.0";
}

// Returnerar kort versionsnummer (t.ex. "1.4.16" utan sista .0) för system tray-tooltip
std::wstring GetShortAppVersionString()
{
    std::wstring ver = GetAppVersionString();
    // Ta bort sista ".0" om versionsnumret slutar på ".0"
    if (ver.size() > 2 && ver.compare(ver.size() - 2, 2, L".0") == 0) {
        ver.erase(ver.size() - 2);
    }
    return ver;
}

//---------------------------------------------------------------------
// Hjälpfunktion: kontrollerar om --silent / /silent skickats som argument
//---------------------------------------------------------------------
bool HasSilentArgument()
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }

    bool silent = false;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--silent") == 0 ||
            _wcsicmp(argv[i], L"/silent") == 0 ||
            _wcsicmp(argv[i], L"-silent") == 0) {
            silent = true;
            break;
        }
    }

    LocalFree(argv);
    return silent;
}

//---------------------------------------------------------------------
// Hjälpfunktion: kontrollerar om --notray / /notray skickats som argument
//---------------------------------------------------------------------
bool HasNoTrayArgument()
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }

    bool noTray = false;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--notray") == 0 ||
            _wcsicmp(argv[i], L"/notray") == 0 ||
            _wcsicmp(argv[i], L"-notray") == 0) {
            noTray = true;
            break;
        }
    }

    LocalFree(argv);
    return noTray;
}

//---------------------------------------------------------------------
// Hjälpfunktion: citerar och escapear argument enligt Windows-regler
// (så citattecken och avslutande backslash inte trasar sönder wmain)
//---------------------------------------------------------------------
std::wstring QuoteCommandLineArg(const std::wstring& arg)
{
    std::wstring quoted = L"\"";
    size_t backslashes = 0;

    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            backslashes++;
        }
        else if (ch == L'"') {
            // Dubbla alla backslash före citattecken och lägg till en extra för citattecknet
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
        }
        else {
            if (backslashes > 0) {
                quoted.append(backslashes, L'\\');
                backslashes = 0;
            }
            quoted.push_back(ch);
        }
    }

    // Dubbla eventuella avslutande backslash före det stängande citattecknet
    if (backslashes > 0) {
        quoted.append(backslashes * 2, L'\\');
    }

    quoted.push_back(L'"');
    return quoted;
}

//------------------------------------------------------------
// Hjälpfunktion: raderar registervärde direkt utan UAC (HKCU)
//------------------------------------------------------------
bool DeleteRegistryValueDirect(HKEY hRoot, const std::wstring& subKey, const std::wstring& valueName, DWORD& outError)
{
    HKEY hKey = NULL;
    LONG res = RegOpenKeyExW(hRoot, subKey.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hKey);
    if (res != ERROR_SUCCESS) {
        outError = static_cast<DWORD>(res);
        return false;
    }

    res = RegDeleteValueW(hKey, valueName.c_str());
    RegCloseKey(hKey);
    outError = static_cast<DWORD>(res);
    return (res == ERROR_SUCCESS || res == ERROR_FILE_NOT_FOUND);
}

//------------------------------------------------------
// Hjälpfunktion: returnerar root-hive som läsbar sträng
//------------------------------------------------------
std::wstring GetRootHiveName(HKEY hRoot)
{
    if (hRoot == HKEY_LOCAL_MACHINE) return L"HKLM";
    if (hRoot == HKEY_CURRENT_USER) return L"HKCU";
    return L"UNKNOWN";
}

//---------------------------------------------------------
// Hjälpfunktion: startar bakgrundstråd och stänger handtag
//---------------------------------------------------------
void StartWorkerThread(LPTHREAD_START_ROUTINE threadProc)
{
    HANDLE hThread = CreateThread(NULL, 0, threadProc, NULL, 0, NULL);
    if (hThread != NULL) {
        CloseHandle(hThread);
    }
}

//---------------------------------------------------------------------
// INSTÄLLNINGAR & AUTOSTART (HKCU\Software\StartupMonitor64)
//---------------------------------------------------------------------

// Läser sparad SilentMode-inställning från HKCU\Software\StartupMonitor64
bool LoadSilentModeSetting()
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\StartupMonitor64", 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    DWORD val = 0;
    DWORD size = sizeof(val);
    DWORD type = 0;
    LONG res = RegQueryValueExW(hKey, L"SilentMode", NULL, &type, reinterpret_cast<BYTE*>(&val), &size);
    RegCloseKey(hKey);
    return (res == ERROR_SUCCESS && type == REG_DWORD && val != 0);
}

// Sparar SilentMode-inställning i HKCU\Software\StartupMonitor64 så den koms ihåg efter omstart
void SaveSilentModeSetting(bool enabled)
{
    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\StartupMonitor64", 0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, NULL, &hKey, NULL) != ERROR_SUCCESS) {
        return;
    }

    DWORD val = enabled ? 1 : 0;
    RegSetValueExW(hKey, L"SilentMode", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    RegCloseKey(hKey);
}

// Returnerar fullständig sökväg till nuvarande StartupMonitor64.exe
std::wstring GetCurrentExePath()
{
    std::vector<wchar_t> path(MAX_PATH);
    while (true) {
        DWORD len = GetModuleFileNameW(NULL, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) return L"";
        if (len < path.size() - 1) break;
        path.resize(path.size() * 2);
    }
    return std::wstring(path.data());
}

// Kontrollerar om StartupMonitor64 är registrerad i HKCU\...\Run ("Start with Windows")
bool IsStartWithWindowsEnabled()
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    DWORD type = 0;
    DWORD size = 0;
    LONG res = RegQueryValueExW(hKey, L"StartupMonitor64", NULL, &type, NULL, &size);
    RegCloseKey(hKey);
    return (res == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ));
}

// Struktur för en redan befintlig manuell autostartpost för StartupMonitor64
struct ExistingManualAutostart {
    bool isFile = false;
    std::wstring displayLocation; // T.ex. "HKLM\SOFTWARE\...\Run" eller Startup-mappen
    std::wstring targetPathOrVal; // Filens fulla sökväg eller registernamnet
    std::wstring regSubKey;       // Endast för registerposter
    HKEY regRoot = NULL;          // Endast för registerposter
};

// Hjälpfunktion: skiftlägesokänslig delsträngssökning
bool ContainsCaseInsensitive(const std::wstring& haystack, const std::wstring& needle)
{
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    for (size_t i = 0; i <= haystack.size() - needle.size(); ++i) {
        if (_wcsnicmp(haystack.c_str() + i, needle.c_str(), needle.size()) == 0) {
            return true;
        }
    }
    return false;
}

// Letar efter befintlig manuell autostart av StartupMonitor64 i Startup-mapparna och HKLM\...\Run (64/32-bit)
std::vector<ExistingManualAutostart> FindExistingManualAutostarts()
{
    std::vector<ExistingManualAutostart> found;

    // 1. Kolla både Current User och All Users Startup-mapparna (StartupMonitor64*.lnk)
    const KNOWNFOLDERID folders[] = { FOLDERID_Startup, FOLDERID_CommonStartup };
    for (const auto& fid : folders) {
        PWSTR path = NULL;
        if (SHGetKnownFolderPath(fid, 0, NULL, &path) == S_OK && path != NULL) {
            std::wstring folder(path);
            CoTaskMemFree(path);

            WIN32_FIND_DATAW fd = {};
            HANDLE hFind = FindFirstFileW((folder + L"\\StartupMonitor64*.lnk").c_str(), &fd);
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    ExistingManualAutostart item;
                    item.isFile = true;
                    item.displayLocation = folder;
                    item.targetPathOrVal = folder + L"\\" + fd.cFileName;
                    found.push_back(item);
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
        }
    }

    // 2. Kolla HKLM\...\Run (64-bit och 32-bit WOW6432Node)
    const wchar_t* hklmRunKeys[] = {
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run"
    };
    for (const wchar_t* subKey : hklmRunKeys) {
        RegistryMap entries = ReadRegistry(HKEY_LOCAL_MACHINE, subKey, KEY_WOW64_64KEY);
        for (const auto& [valName, valData] : entries) {
            if (ContainsCaseInsensitive(valName, L"StartupMonitor64") ||
                ContainsCaseInsensitive(valData, L"StartupMonitor64.exe")) {
                ExistingManualAutostart item;
                item.isFile = false;
                item.regRoot = HKEY_LOCAL_MACHINE;
                item.regSubKey = subKey;
                item.targetPathOrVal = valName;
                item.displayLocation = L"HKLM\\" + std::wstring(subKey) + L"  [" + valName + L"]";
                found.push_back(item);
            }
        }
    }

    return found;
}

// Framåtdeklarationer för borttagning med UAC vid rensning av gammal manuell autostart
bool LaunchDeleteProcessAndCheck(HKEY hRoot, const std::wstring& subKey, const std::wstring& valueName);
bool DeleteStartupFile(const std::wstring& fullPath);

// Slår på eller av "Start with Windows" i HKCU\...\Run (utan att trigga egen varning)
void ToggleStartWithWindows(HWND hWnd)
{
    const wchar_t* runSubKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
    bool currentlyEnabled = IsStartWithWindowsEnabled();

    if (currentlyEnabled) {
        g_suppressSelfRunAlert.store(true);
        HKEY hKey = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, runSubKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS) {
            RegDeleteValueW(hKey, L"StartupMonitor64");
            RegCloseKey(hKey);
        }
        Sleep(150);
        g_suppressSelfRunAlert.store(false);
        return;
    }

    // Kolla om användaren redan har en manuell autostartpost i Startup-mapparna eller HKLM\...\Run
    auto existingEntries = FindExistingManualAutostarts();
    if (!existingEntries.empty()) {
        std::wstringstream ss;
        ss << L"An existing StartupMonitor64 autostart entry was already found:\n\n";
        for (const auto& item : existingEntries) {
            ss << L"- " << (item.isFile ? item.targetPathOrVal : item.displayLocation) << L"\n";
        }
        ss << L"\nRemove the existing entry to avoid starting StartupMonitor64 twice?\n"
           << L"(Yes = Remove old & enable here, No = Keep both, Cancel = Abort)";

        int choice = MessageBoxW(hWnd, ss.str().c_str(), L"Start with Windows - StartupMonitor64", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (choice == IDCANCEL) {
            return;
        }
        if (choice == IDYES) {
            for (const auto& item : existingEntries) {
                if (item.isFile) {
                    DeleteStartupFile(item.targetPathOrVal);
                }
                else {
                    LaunchDeleteProcessAndCheck(item.regRoot, item.regSubKey, item.targetPathOrVal);
                }
            }
        }
    }

    std::wstring exePath = GetCurrentExePath();
    if (exePath.empty()) return;

    std::wstring quotedExe = L"\"" + exePath + L"\"";
    g_suppressSelfRunAlert.store(true);

    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, runSubKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS) {
        DWORD byteSize = static_cast<DWORD>((quotedExe.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(hKey, L"StartupMonitor64", 0, REG_SZ, reinterpret_cast<const BYTE*>(quotedExe.c_str()), byteSize);
        RegCloseKey(hKey);
    }

    Sleep(150);
    g_suppressSelfRunAlert.store(false);
}

//---------------------------------------------------------------------
// HISTORIKLOGG (%APPDATA%\StartupMonitor64\history.log, max 1 MB)
//---------------------------------------------------------------------

// Returnerar mappen för historikloggen och ignoreringslistan (%APPDATA%\StartupMonitor64 i Roaming)
std::wstring GetHistoryLogFolder()
{
    PWSTR roamingAppData = NULL;
    if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, NULL, &roamingAppData) == S_OK && roamingAppData != NULL) {
        std::wstring folder = std::wstring(roamingAppData) + L"\\StartupMonitor64";
        CoTaskMemFree(roamingAppData);
        return folder;
    }
    return L"";
}

// Flyttar automatiskt befintliga filer från gamla %LOCALAPPDATA%\StartupMonitor64 till %APPDATA%\StartupMonitor64 (engångsmigrering)
void MigrateLocalToRoamingIfNeeded()
{
    PWSTR localAppData = NULL;
    if (SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, NULL, &localAppData) != S_OK || localAppData == NULL) {
        return;
    }
    std::wstring oldFolder = std::wstring(localAppData) + L"\\StartupMonitor64";
    CoTaskMemFree(localAppData);

    DWORD oldAttrs = GetFileAttributesW(oldFolder.c_str());
    if (oldAttrs == INVALID_FILE_ATTRIBUTES || !(oldAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return; // Ingen gammal Local-mapp finns
    }

    std::wstring newFolder = GetHistoryLogFolder();
    if (newFolder.empty() || _wcsicmp(oldFolder.c_str(), newFolder.c_str()) == 0) {
        return;
    }

    CreateDirectoryW(newFolder.c_str(), NULL);

    const wchar_t* filesToMigrate[] = {
        L"history.log",
        L"history.log.old",
        L"ignored_updates.txt"
    };

    for (const wchar_t* fileName : filesToMigrate) {
        std::wstring oldFile = oldFolder + L"\\" + fileName;
        std::wstring newFile = newFolder + L"\\" + fileName;
        // Flytta endast om filen finns i Local och inte redan finns i Roaming
        if (FileExists(oldFile) && !FileExists(newFile)) {
            MoveFileW(oldFile.c_str(), newFile.c_str());
        }
    }

    // Ta bort den gamla Local-mappen om den nu är helt tom
    RemoveDirectoryW(oldFolder.c_str());
}

// Returnerar fullständig sökväg till history.log
std::wstring GetHistoryLogPath()
{
    std::wstring folder = GetHistoryLogFolder();
    if (folder.empty()) return L"";
    return folder + L"\\history.log";
}

// Skriver en händelse till history.log (UTF-8 med BOM, automatisk rotation vid 1 MB)
void LogStartupEvent(
    const std::wstring& action,
    const std::wstring& location,
    const std::wstring& name,
    const std::wstring& target)
{
    std::lock_guard<std::mutex> lock(g_logMutex);

    std::wstring folder = GetHistoryLogFolder();
    if (folder.empty()) return;
    CreateDirectoryW(folder.c_str(), NULL);

    std::wstring logPath = folder + L"\\history.log";
    std::wstring oldLogPath = folder + L"\\history.log.old";

    // Rotera loggfilen om den överstiger 1 MB så att den aldrig växer okontrollerat
    constexpr ULONGLONG MAX_LOG_SIZE = 1024ULL * 1024ULL;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fad)) {
        ULONGLONG fileSize = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        if (fileSize >= MAX_LOG_SIZE) {
            MoveFileExW(logPath.c_str(), oldLogPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t timeBuf[32];
    swprintf_s(timeBuf, L"%04u-%02u-%02u %02u:%02u:%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    std::wstringstream ss;
    ss << L"[" << timeBuf << L"] [" << action << L"] [" << location << L"] "
       << name << L" -> " << target << L"\r\n";
    std::wstring line = ss.str();

    // Konvertera raden till UTF-8
    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), NULL, 0, NULL, NULL);
    if (utf8Len <= 0) return;

    std::string utf8Line(static_cast<size_t>(utf8Len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), &utf8Line[0], utf8Len, NULL, NULL);

    HANDLE hFile = CreateFileW(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ,
        NULL,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (hFile == INVALID_HANDLE_VALUE) return;

    // Skriv UTF-8 BOM om filen är helt ny så svenska tecken och sökvägar visas rätt i Anteckningar
    LARGE_INTEGER fileSize = {};
    if (GetFileSizeEx(hFile, &fileSize) && fileSize.QuadPart == 0) {
        const BYTE bom[3] = { 0xEF, 0xBB, 0xBF };
        DWORD writtenBom = 0;
        WriteFile(hFile, bom, sizeof(bom), &writtenBom, NULL);
    }

    DWORD bytesWritten = 0;
    WriteFile(hFile, utf8Line.data(), static_cast<DWORD>(utf8Line.size()), &bytesWritten, NULL);
    CloseHandle(hFile);
}

//---------------------------------------------------------------------
// IGNORERINGSLISTA (%APPDATA%\StartupMonitor64\ignored_updates.txt)
// Sparar poster där användaren valt att ignorera framtida uppdateringar
//---------------------------------------------------------------------

std::wstring GetIgnoreListPath()
{
    std::wstring folder = GetHistoryLogFolder();
    if (folder.empty()) return L"";
    return folder + L"\\ignored_updates.txt";
}

// Kontrollerar om en nyckel (t.ex. "REG|HKCU\...\Run|Discord" eller "MSIX|MSTeams") finns i ignored_updates.txt
bool IsUpdateIgnored(const std::wstring& ignoreKey)
{
    std::lock_guard<std::mutex> lock(g_ignoreMutex);
    std::wstring path = GetIgnoreListPath();
    if (path.empty() || !FileExists(path)) return false;

    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }

    std::string raw(static_cast<size_t>(fileSize.QuadPart), '\0');
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, &raw[0], static_cast<DWORD>(raw.size()), &bytesRead, NULL);
    CloseHandle(hFile);
    if (!ok || bytesRead == 0) return false;

    // Hoppa över ev. UTF-8 BOM
    size_t offset = 0;
    if (bytesRead >= 3 && static_cast<BYTE>(raw[0]) == 0xEF && static_cast<BYTE>(raw[1]) == 0xBB && static_cast<BYTE>(raw[2]) == 0xBF) {
        offset = 3;
    }

    int wideLen = MultiByteToWideChar(CP_UTF8, 0, raw.data() + offset, static_cast<int>(bytesRead - offset), NULL, 0);
    if (wideLen <= 0) return false;

    std::wstring content(static_cast<size_t>(wideLen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.data() + offset, static_cast<int>(bytesRead - offset), &content[0], wideLen);

    std::wstringstream ss(content);
    std::wstring line;
    while (std::getline(ss, line)) {
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t')) {
            line.pop_back();
        }
        if (!line.empty() && _wcsicmp(line.c_str(), ignoreKey.c_str()) == 0) {
            return true;
        }
    }

    return false;
}

// Lägger till en nyckel i ignored_updates.txt (undviker dubbletter)
void AddIgnoredUpdate(const std::wstring& ignoreKey)
{
    if (ignoreKey.empty() || IsUpdateIgnored(ignoreKey)) return;

    std::lock_guard<std::mutex> lock(g_ignoreMutex);
    std::wstring folder = GetHistoryLogFolder();
    if (folder.empty()) return;
    CreateDirectoryW(folder.c_str(), NULL);

    std::wstring path = folder + L"\\ignored_updates.txt";
    std::wstring line = ignoreKey + L"\r\n";

    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), NULL, 0, NULL, NULL);
    if (utf8Len <= 0) return;

    std::string utf8Line(static_cast<size_t>(utf8Len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), &utf8Line[0], utf8Len, NULL, NULL);

    HANDLE hFile = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER fileSize = {};
    if (GetFileSizeEx(hFile, &fileSize) && fileSize.QuadPart == 0) {
        const BYTE bom[3] = { 0xEF, 0xBB, 0xBF };
        DWORD writtenBom = 0;
        WriteFile(hFile, bom, sizeof(bom), &writtenBom, NULL);
    }

    DWORD bytesWritten = 0;
    WriteFile(hFile, utf8Line.data(), static_cast<DWORD>(utf8Line.size()), &bytesWritten, NULL);
    CloseHandle(hFile);
}

//---------------------------------------------------------------------
// STARTUP APPROVED: Inaktivera Run-nycklar och Startup-mappens poster
// (synkar automatiskt med Windows Aktivitetshanterare -> Autostart)
//---------------------------------------------------------------------

// Returnerar motsvarande StartupApproved-sökväg för en Run-nyckel, eller tom sträng om Disable inte stöds
std::wstring GetStartupApprovedSubKey(HKEY hRoot, const std::wstring& subKey)
{
    if (_wcsicmp(subKey.c_str(), L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run") == 0) {
        return L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
    }
    if (hRoot == HKEY_LOCAL_MACHINE &&
        _wcsicmp(subKey.c_str(), L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run") == 0) {
        return L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run32";
    }
    // RunOnce och Policies\Explorer\Run stöds inte av StartupApproved
    return L"";
}

// Kontrollerar om en post är markerad som inaktiverad i StartupApproved (udda första byte, t.ex. 0x03)
bool IsStartupApprovedDisabled(HKEY hRoot, const std::wstring& approvedSubKey, const std::wstring& valueName)
{
    HKEY hKey = NULL;
    if (RegOpenKeyExW(hRoot, approvedSubKey.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    BYTE data[32] = {};
    DWORD dataSize = sizeof(data);
    DWORD type = 0;
    LONG res = RegQueryValueExW(hKey, valueName.c_str(), NULL, &type, data, &dataSize);
    RegCloseKey(hKey);

    return (res == ERROR_SUCCESS && type == REG_BINARY && dataSize >= 1 && (data[0] & 0x01) == 1);
}

// Skriver inaktiveringsflagga (0x03 + FILETIME) direkt utan UAC (för HKCU)
bool DisableStartupApprovedDirect(HKEY hRoot, const std::wstring& approvedSubKey, const std::wstring& valueName, DWORD& outError)
{
    HKEY hKey = NULL;
    LONG res = RegCreateKeyExW(
        hRoot,
        approvedSubKey.c_str(),
        0,
        NULL,
        0,
        KEY_SET_VALUE | KEY_WOW64_64KEY,
        NULL,
        &hKey,
        NULL);
    if (res != ERROR_SUCCESS) {
        outError = static_cast<DWORD>(res);
        return false;
    }

    BYTE disabledData[12] = {};
    disabledData[0] = 0x03; // 0x03 = Inaktiverad
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    std::memcpy(&disabledData[4], &ft, sizeof(FILETIME));

    res = RegSetValueExW(hKey, valueName.c_str(), 0, REG_BINARY, disabledData, sizeof(disabledData));
    RegCloseKey(hKey);
    outError = static_cast<DWORD>(res);
    return (res == ERROR_SUCCESS);
}

// Inaktiverar en autostartpost via StartupApproved (direkt för HKCU, via SM64_Delete.exe med UAC för HKLM)
bool DisableStartupApprovedAndCheck(HKEY hRoot, const std::wstring& approvedSubKey, const std::wstring& valueName)
{
    // För HKCU behövs ingen UAC
    if (hRoot == HKEY_CURRENT_USER) {
        DWORD err = ERROR_SUCCESS;
        if (DisableStartupApprovedDirect(hRoot, approvedSubKey, valueName, err)) {
            return true;
        }
        if (err != ERROR_ACCESS_DENIED) {
            std::wstringstream ss;
            ss << L"Failed to disable autostart entry for:\n\n[" << valueName
                << L"]\n\nRegistry Key: HKCU\\" << approvedSubKey
                << L"\n\nError code: " << err;
            MessageBoxW(NULL, ss.str().c_str(),
                L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
            return false;
        }
    }

    static HANDLE hMutex = CreateMutexW(NULL, FALSE, L"Global\\SM64_Delete_Mutex");
    WaitForSingleObject(hMutex, INFINITE);

    std::wstring rootStr = GetRootHiveName(hRoot);
    std::wstring args = L"DISABLE_REG " + rootStr + L" " + QuoteCommandLineArg(approvedSubKey) + L" " + QuoteCommandLineArg(valueName);
    std::wstring exePath = GetModuleFolder() + L"\\SM64_Delete.exe";

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        MessageBoxW(NULL, (L"Failed to start disable process for: " + valueName).c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        ReleaseMutex(hMutex);
        return false;
    }

    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }

    bool isDisabled = IsStartupApprovedDisabled(hRoot, approvedSubKey, valueName);
    if (!isDisabled) {
        std::wstringstream ss;
        ss << L"Failed to disable autostart entry for:\n\n[" << valueName
            << L"]\n\nRegistry Key: " << rootStr << L"\\" << approvedSubKey
            << L"\n\nReason: Administrative privileges were denied (UAC prompt rejected).";
        MessageBoxW(NULL, ss.str().c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
    }

    ReleaseMutex(hMutex);
    return isDisabled;
}

//------------------------------------------------------
// Startar delete-programmet med admin via ShellExecute:
//------------------------------------------------------
bool LaunchDeleteProcessAndCheck(HKEY hRoot, const std::wstring& subKey, const std::wstring& valueName) {

    // För HKCU krävs ingen UAC (och ett annat adminkonto i UAC pekar dessutom på fel HKCU)
    if (hRoot == HKEY_CURRENT_USER) {
        DWORD err = ERROR_SUCCESS;
        if (DeleteRegistryValueDirect(hRoot, subKey, valueName, err)) {
            return true;
        }
        if (err != ERROR_ACCESS_DENIED) {
            std::wstringstream ss;
            ss << L"Failed to delete autostart entry for:\n\n[" << valueName
                << L"]\n\nRegistry Key: HKCU\\" << subKey
                << L"\n\nError code: " << err;
            //Visas i mitten på skärmen
            MessageBoxW(NULL, ss.str().c_str(),
                L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
            return false;
        }
    }

    static HANDLE hMutex = CreateMutexW(NULL, FALSE, L"Global\\SM64_Delete_Mutex");
    WaitForSingleObject(hMutex, INFINITE);

    // Bestäm root-hive som sträng
    std::wstring rootStr = GetRootHiveName(hRoot);

    // Skicka med root, subKey och valueName korrekt med citattecken och escaping
    std::wstring args = rootStr + L" " + QuoteCommandLineArg(subKey) + L" " + QuoteCommandLineArg(valueName);

    // Bygg full sökväg till SM64_Delete.exe
    std::wstring exePath = GetModuleFolder() + L"\\SM64_Delete.exe";

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();   // <-- Full path används här
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        // Misslyckades direkt, visas i mitten på skärmen
        MessageBoxW(NULL, (L"Failed to start delete process for: " + valueName).c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        ReleaseMutex(hMutex);
        return false;
    }

    // Vänta på att delete-processen avslutas och stäng handle
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }

    // Kolla om posten fortfarande finns i registret
    RegistryMap snapshotCheck = ReadRegistry(
        hRoot,
        subKey.c_str(),
        KEY_WOW64_64KEY);

    bool stillExists = (snapshotCheck.find(valueName) != snapshotCheck.end());

    if (stillExists) {
        std::wstringstream ss;
        ss << L"Failed to delete autostart entry for:\n\n[" << valueName
            << L"]\n\nRegistry Key: " << rootStr << L"\\" << subKey
            << L"\n\nReason: Administrative privileges were denied (UAC prompt rejected).";
		//Visas i mitten på skärmen
        MessageBoxW(NULL, ss.str().c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
    }

    ReleaseMutex(hMutex);
    return !stillExists; // true = raderad
}

//---------------------------------------------------------------------
// Raderar en fil i Startup-mappen (använder SM64_Delete vid behov/UAC)
//---------------------------------------------------------------------
bool DeleteStartupFile(const std::wstring& fullPath) {

    // Försök radera direkt först (räcker för Current User Startup-mappen)
    if (DeleteFileW(fullPath.c_str())) {
        return true;
    }

    DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND) {
        return true;
    }

    // Om åtkomst nekas (t.ex. All Users / ProgramData Startup-mappen), kör SM64_Delete.exe med UAC
    if (err == ERROR_ACCESS_DENIED) {
        static HANDLE hMutex = CreateMutexW(NULL, FALSE, L"Global\\SM64_Delete_Mutex");
        WaitForSingleObject(hMutex, INFINITE);

        std::wstring args = L"FILE " + QuoteCommandLineArg(fullPath);
        std::wstring exePath = GetModuleFolder() + L"\\SM64_Delete.exe";

        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = exePath.c_str();
        sei.lpParameters = args.c_str();
        sei.nShow = SW_HIDE;

        if (!ShellExecuteExW(&sei)) {
            MessageBoxW(NULL, (L"Failed to start delete process for file:\n\n" + fullPath).c_str(),
                L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
            ReleaseMutex(hMutex);
            return false;
        }

        if (sei.hProcess) {
            WaitForSingleObject(sei.hProcess, INFINITE);
            CloseHandle(sei.hProcess);
        }

        bool stillExists = (GetFileAttributesW(fullPath.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (stillExists) {
            std::wstringstream ss;
            ss << L"Failed to delete startup file:\n\n" << fullPath
                << L"\n\nReason: Administrative privileges were denied (UAC prompt rejected).";
            MessageBoxW(NULL, ss.str().c_str(),
                L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        }

        ReleaseMutex(hMutex);
        return !stillExists;
    }

    // Övriga fel (t.ex. låst fil)
    std::wstringstream ss;
    ss << L"Failed to delete startup file:\n\n" << fullPath
        << L"\n\nError code: " << err;
    MessageBoxW(NULL, ss.str().c_str(),
        L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
    return false;
}

//-----------------------------------------------------------------
// TASK SCHEDULER: Läs och bevaka schemalagda autostart-uppgifter
//-----------------------------------------------------------------

// Samlar rekursivt in aktiverade schemalagda uppgifter med Logon- eller Boot-trigger
void CollectScheduledTasksFromFolder(ITaskFolder* pFolder, TaskMap& result)
{
    if (!pFolder) return;

    // Hoppa över Windows egna interna systemuppgifter (\Microsoft\Windows) för att undvika brus
    BSTR bstrFolderPath = NULL;
    if (SUCCEEDED(pFolder->get_Path(&bstrFolderPath)) && bstrFolderPath != NULL) {
        std::wstring folderPath(bstrFolderPath);
        SysFreeString(bstrFolderPath);

        if (_wcsicmp(folderPath.c_str(), L"\\Microsoft\\Windows") == 0 ||
            _wcsnicmp(folderPath.c_str(), L"\\Microsoft\\Windows\\", 19) == 0) {
            return;
        }
    }

    // Läs alla uppgifter i denna mapp
    IRegisteredTaskCollection* pTasks = NULL;
    if (SUCCEEDED(pFolder->GetTasks(TASK_ENUM_HIDDEN, &pTasks)) && pTasks != NULL) {
        LONG taskCount = 0;
        pTasks->get_Count(&taskCount);

        for (LONG i = 1; i <= taskCount; ++i) {
            VARIANT vIndex;
            VariantInit(&vIndex);
            vIndex.vt = VT_I4;
            vIndex.lVal = i;

            IRegisteredTask* pTask = NULL;
            if (SUCCEEDED(pTasks->get_Item(vIndex, &pTask)) && pTask != NULL) {
                VARIANT_BOOL isEnabled = VARIANT_FALSE;
                pTask->get_Enabled(&isEnabled);

                if (isEnabled == VARIANT_TRUE) {
                    BSTR bstrTaskPath = NULL;
                    std::wstring taskPath;
                    if (SUCCEEDED(pTask->get_Path(&bstrTaskPath)) && bstrTaskPath != NULL) {
                        taskPath = bstrTaskPath;
                        SysFreeString(bstrTaskPath);
                    }

                    ITaskDefinition* pDef = NULL;
                    if (!taskPath.empty() && SUCCEEDED(pTask->get_Definition(&pDef)) && pDef != NULL) {
                        bool hasLogon = false;
                        bool hasBoot = false;

                        // Kontrollera om uppgiften har en aktiverad Logon- eller Boot-trigger
                        ITriggerCollection* pTriggers = NULL;
                        if (SUCCEEDED(pDef->get_Triggers(&pTriggers)) && pTriggers != NULL) {
                            LONG trigCount = 0;
                            pTriggers->get_Count(&trigCount);

                            for (LONG t = 1; t <= trigCount; ++t) {
                                ITrigger* pTrigger = NULL;
                                if (SUCCEEDED(pTriggers->get_Item(t, &pTrigger)) && pTrigger != NULL) {
                                    VARIANT_BOOL trigEnabled = VARIANT_FALSE;
                                    TASK_TRIGGER_TYPE2 trigType = TASK_TRIGGER_EVENT;
                                    pTrigger->get_Enabled(&trigEnabled);
                                    pTrigger->get_Type(&trigType);

                                    if (trigEnabled == VARIANT_TRUE) {
                                        if (trigType == TASK_TRIGGER_LOGON) hasLogon = true;
                                        if (trigType == TASK_TRIGGER_BOOT) hasBoot = true;
                                    }
                                    pTrigger->Release();
                                }
                            }
                            pTriggers->Release();
                        }

                        if (hasLogon || hasBoot) {
                            std::wstring cmd;
                            IActionCollection* pActions = NULL;
                            if (SUCCEEDED(pDef->get_Actions(&pActions)) && pActions != NULL) {
                                LONG actCount = 0;
                                pActions->get_Count(&actCount);

                                for (LONG a = 1; a <= actCount; ++a) {
                                    IAction* pAction = NULL;
                                    if (SUCCEEDED(pActions->get_Item(a, &pAction)) && pAction != NULL) {
                                        TASK_ACTION_TYPE actType = TASK_ACTION_EXEC;
                                        if (SUCCEEDED(pAction->get_Type(&actType)) && actType == TASK_ACTION_EXEC) {
                                            IExecAction* pExec = NULL;
                                            if (SUCCEEDED(pAction->QueryInterface(IID_IExecAction, reinterpret_cast<void**>(&pExec))) && pExec != NULL) {
                                                BSTR bstrPath = NULL;
                                                BSTR bstrArgs = NULL;
                                                pExec->get_Path(&bstrPath);
                                                pExec->get_Arguments(&bstrArgs);

                                                std::wstring execEntry;
                                                if (bstrPath) {
                                                    execEntry = bstrPath;
                                                    SysFreeString(bstrPath);
                                                }
                                                if (bstrArgs) {
                                                    std::wstring argStr(bstrArgs);
                                                    SysFreeString(bstrArgs);
                                                    if (!argStr.empty()) {
                                                        execEntry += L" " + argStr;
                                                    }
                                                }

                                                if (!execEntry.empty()) {
                                                    if (!cmd.empty()) cmd += L" ; ";
                                                    cmd += execEntry;
                                                }
                                                pExec->Release();
                                            }
                                        }
                                        pAction->Release();
                                    }
                                }
                                pActions->Release();
                            }

                            if (cmd.empty()) {
                                cmd = L"(Non-executable action)";
                            }

                            std::wstring trigDesc;
                            if (hasLogon && hasBoot) trigDesc = L"At logon & At startup";
                            else if (hasLogon) trigDesc = L"At logon";
                            else trigDesc = L"At startup";

                            result[taskPath] = ScheduledTaskInfo{ cmd, trigDesc };
                        }

                        pDef->Release();
                    }
                }
                pTask->Release();
            }
        }
        pTasks->Release();
    }

    // Gå vidare rekursivt i undermappar
    ITaskFolderCollection* pSubFolders = NULL;
    if (SUCCEEDED(pFolder->GetFolders(0, &pSubFolders)) && pSubFolders != NULL) {
        LONG folderCount = 0;
        pSubFolders->get_Count(&folderCount);

        for (LONG f = 1; f <= folderCount; ++f) {
            VARIANT vIndex;
            VariantInit(&vIndex);
            vIndex.vt = VT_I4;
            vIndex.lVal = f;

            ITaskFolder* pSubFolder = NULL;
            if (SUCCEEDED(pSubFolders->get_Item(vIndex, &pSubFolder)) && pSubFolder != NULL) {
                CollectScheduledTasksFromFolder(pSubFolder, result);
                pSubFolder->Release();
            }
        }
        pSubFolders->Release();
    }
}

// Läser alla aktiverade schemalagda autostart-uppgifter via ITaskService
TaskMap ReadScheduledTasks()
{
    TaskMap result;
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
        if (SUCCEEDED(pService->Connect(vEmpty, vEmpty, vEmpty, vEmpty))) {
            BSTR bstrRoot = SysAllocString(L"\\");
            ITaskFolder* pRootFolder = NULL;
            if (SUCCEEDED(pService->GetFolder(bstrRoot, &pRootFolder)) && pRootFolder != NULL) {
                CollectScheduledTasksFromFolder(pRootFolder, result);
                pRootFolder->Release();
            }
            SysFreeString(bstrRoot);
        }
        pService->Release();
    }

    return result;
}

// Försöker radera en schemalagd uppgift direkt utan UAC (fungerar för användarens egna uppgifter)
bool DeleteScheduledTaskDirect(const std::wstring& fullTaskPath, HRESULT& outHr)
{
    outHr = E_FAIL;
    if (fullTaskPath.empty()) return false;

    size_t lastSlash = fullTaskPath.find_last_of(L'\\');
    std::wstring folderPath = L"\\";
    std::wstring taskName = fullTaskPath;

    if (lastSlash != std::wstring::npos) {
        folderPath = (lastSlash == 0) ? L"\\" : fullTaskPath.substr(0, lastSlash);
        taskName = fullTaskPath.substr(lastSlash + 1);
    }
    if (taskName.empty()) return false;

    ITaskService* pService = NULL;
    outHr = CoCreateInstance(
        CLSID_TaskScheduler,
        NULL,
        CLSCTX_INPROC_SERVER,
        IID_ITaskService,
        reinterpret_cast<void**>(&pService));

    if (FAILED(outHr) || !pService) return false;

    bool deleted = false;
    VARIANT vEmpty;
    VariantInit(&vEmpty);
    outHr = pService->Connect(vEmpty, vEmpty, vEmpty, vEmpty);
    if (SUCCEEDED(outHr)) {
        BSTR bstrFolder = SysAllocString(folderPath.c_str());
        ITaskFolder* pFolder = NULL;
        outHr = pService->GetFolder(bstrFolder, &pFolder);
        SysFreeString(bstrFolder);

        if (SUCCEEDED(outHr) && pFolder != NULL) {
            BSTR bstrTask = SysAllocString(taskName.c_str());
            outHr = pFolder->DeleteTask(bstrTask, 0);
            SysFreeString(bstrTask);

            if (SUCCEEDED(outHr) || outHr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
                deleted = true;
            }
            pFolder->Release();
        }
    }
    pService->Release();
    return deleted;
}

// Försöker inaktivera en schemalagd uppgift direkt utan UAC (put_Enabled(VARIANT_FALSE))
bool DisableScheduledTaskDirect(const std::wstring& fullTaskPath, HRESULT& outHr)
{
    outHr = E_FAIL;
    if (fullTaskPath.empty()) return false;

    size_t lastSlash = fullTaskPath.find_last_of(L'\\');
    std::wstring folderPath = L"\\";
    std::wstring taskName = fullTaskPath;

    if (lastSlash != std::wstring::npos) {
        folderPath = (lastSlash == 0) ? L"\\" : fullTaskPath.substr(0, lastSlash);
        taskName = fullTaskPath.substr(lastSlash + 1);
    }
    if (taskName.empty()) return false;

    ITaskService* pService = NULL;
    outHr = CoCreateInstance(
        CLSID_TaskScheduler,
        NULL,
        CLSCTX_INPROC_SERVER,
        IID_ITaskService,
        reinterpret_cast<void**>(&pService));

    if (FAILED(outHr) || !pService) return false;

    bool disabled = false;
    VARIANT vEmpty;
    VariantInit(&vEmpty);
    outHr = pService->Connect(vEmpty, vEmpty, vEmpty, vEmpty);
    if (SUCCEEDED(outHr)) {
        BSTR bstrFolder = SysAllocString(folderPath.c_str());
        ITaskFolder* pFolder = NULL;
        outHr = pService->GetFolder(bstrFolder, &pFolder);
        SysFreeString(bstrFolder);

        if (SUCCEEDED(outHr) && pFolder != NULL) {
            BSTR bstrTask = SysAllocString(taskName.c_str());
            IRegisteredTask* pTask = NULL;
            outHr = pFolder->GetTask(bstrTask, &pTask);
            SysFreeString(bstrTask);

            if (SUCCEEDED(outHr) && pTask != NULL) {
                outHr = pTask->put_Enabled(VARIANT_FALSE);
                if (SUCCEEDED(outHr)) {
                    disabled = true;
                }
                pTask->Release();
            }
            pFolder->Release();
        }
    }
    pService->Release();
    return disabled;
}

// Raderar en schemalagd uppgift (direkt om möjligt, annars via SM64_Delete.exe med UAC)
bool DeleteScheduledTaskAndCheck(const std::wstring& fullTaskPath)
{
    HRESULT hrDirect = E_FAIL;
    if (DeleteScheduledTaskDirect(fullTaskPath, hrDirect)) {
        return true;
    }

    // Kräver troligen adminrättigheter -> kör SM64_Delete.exe TASK "<taskPath>" med UAC
    static HANDLE hMutex = CreateMutexW(NULL, FALSE, L"Global\\SM64_Delete_Mutex");
    WaitForSingleObject(hMutex, INFINITE);

    std::wstring args = L"TASK " + QuoteCommandLineArg(fullTaskPath);
    std::wstring exePath = GetModuleFolder() + L"\\SM64_Delete.exe";

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        MessageBoxW(NULL, (L"Failed to start delete process for scheduled task:\n\n" + fullTaskPath).c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        ReleaseMutex(hMutex);
        return false;
    }

    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }

    // Kontrollera om uppgiften fortfarande finns kvar i Schemaläggaren
    TaskMap checkMap = ReadScheduledTasks();
    bool stillExists = (checkMap.find(fullTaskPath) != checkMap.end());

    if (stillExists) {
        std::wstringstream ss;
        ss << L"Failed to delete scheduled task:\n\n[" << fullTaskPath
           << L"]\n\nLocation: Windows Task Scheduler"
           << L"\n\nReason: Administrative privileges were denied (UAC prompt rejected) or the task is protected.";
        MessageBoxW(NULL, ss.str().c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
    }

    ReleaseMutex(hMutex);
    return !stillExists;
}

// Inaktiverar en schemalagd uppgift (direkt om möjligt, annars via SM64_Delete.exe med UAC)
bool DisableScheduledTaskAndCheck(const std::wstring& fullTaskPath)
{
    HRESULT hrDirect = E_FAIL;
    if (DisableScheduledTaskDirect(fullTaskPath, hrDirect)) {
        return true;
    }

    // Kräver troligen adminrättigheter -> kör SM64_Delete.exe DISABLE_TASK "<taskPath>" med UAC
    static HANDLE hMutex = CreateMutexW(NULL, FALSE, L"Global\\SM64_Delete_Mutex");
    WaitForSingleObject(hMutex, INFINITE);

    std::wstring args = L"DISABLE_TASK " + QuoteCommandLineArg(fullTaskPath);
    std::wstring exePath = GetModuleFolder() + L"\\SM64_Delete.exe";

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        MessageBoxW(NULL, (L"Failed to start disable process for scheduled task:\n\n" + fullTaskPath).c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        ReleaseMutex(hMutex);
        return false;
    }

    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }

    // ReadScheduledTasks() listar bara aktiverade uppgifter -> om den inte finns kvar är den inaktiverad
    TaskMap checkMap = ReadScheduledTasks();
    bool stillEnabled = (checkMap.find(fullTaskPath) != checkMap.end());

    if (stillEnabled) {
        std::wstringstream ss;
        ss << L"Failed to disable scheduled task:\n\n[" << fullTaskPath
           << L"]\n\nLocation: Windows Task Scheduler"
           << L"\n\nReason: Administrative privileges were denied (UAC prompt rejected) or the task is protected.";
        MessageBoxW(NULL, ss.str().c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
    }

    ReleaseMutex(hMutex);
    return !stillEnabled;
}

//-------------------------------------------------------
// BEVAKA SCHEMALÄGGAREN (Windows Task Scheduler):
//-------------------------------------------------------
void WatchScheduledTasks()
{
    HRESULT hrCom = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool comInitialized = SUCCEEDED(hrCom);
    if (FAILED(hrCom) && hrCom != RPC_E_CHANGED_MODE) {
        return;
    }

    const wchar_t* taskTreeSubKey = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Schedule\\TaskCache\\Tree";
    auto snapshot = ReadScheduledTasks();

    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, taskTreeSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        if (comInitialized) CoUninitialize();
        return;
    }

    HANDLE hEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!hEvent) {
        RegCloseKey(hKey);
        if (comInitialized) CoUninitialize();
        return;
    }

    // Bevaka hela TaskCache\Tree-trädet (bWatchSubtree = TRUE) för nya/ändrade schemalagda uppgifter
    LONG notifyRes = RegNotifyChangeKeyValue(hKey, TRUE,
        REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
        hEvent, TRUE);

    while (true) {
        if (notifyRes != ERROR_SUCCESS) {
            Sleep(1000);
            RegCloseKey(hKey);
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, taskTreeSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
                break;
            }
            notifyRes = RegNotifyChangeKeyValue(hKey, TRUE,
                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
                hEvent, TRUE);
            continue;
        }

        DWORD waitRes = WaitForSingleObject(hEvent, INFINITE);
        if (waitRes != WAIT_OBJECT_0) {
            break;
        }

        // Återaktivera bevakningen direkt innan läsning/dialog så inga ändringar missas
        notifyRes = RegNotifyChangeKeyValue(hKey, TRUE,
            REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
            hEvent, TRUE);

        // Kort fördröjning så Task Scheduler hinner skriva klart uppgiftens XML och cache
        Sleep(300);

        auto current = ReadScheduledTasks();

        // Om bevakningen är pausad via tray-menyn, uppdatera snapshot tyst utan att visa varning
        if (g_isPaused.load()) {
            snapshot = std::move(current);
            continue;
        }

        // --- NY ELLER ÄNDRAD SCHEMALAGD UPPGIFT ---
        for (auto& [taskPath, info] : current) {
            auto it = snapshot.find(taskPath);

            if (it == snapshot.end()) {
                // NY SCHEMALAGD UPPGIFT HITTAD:
                std::wstring loc = L"Windows Task Scheduler (" + info.triggerDesc + L")";
                if (g_silentMode.load()) {
                    // I Silent Mode: logga i väntelistan + history.log och byt till springande tray-ikon utan popup
                    AddPendingDetection(taskPath, info.command, loc);
                    LogStartupEvent(L"SILENT", loc, taskPath, info.command);
                    snapshot[taskPath] = info;
                    continue;
                }

                std::wstring targetExe = ExtractExecutablePath(info.command);
                std::wstring publisher = GetFilePublisherInfo(targetExe);

                std::wstring heading = L"New startup task in Task Scheduler: [" + taskPath + L"]";
                std::wstringstream ss;
                ss << L"The scheduled task [" << taskPath << L"] has registered the executable:\n\n"
                   << info.command << L"\n\nto run at system startup (Trigger: " << info.triggerDesc << L").\n\n";
                if (!publisher.empty()) {
                    ss << L"Publisher: " << publisher << L"\n";
                }
                ss << L"Location: Windows Task Scheduler (" << taskPath << L")";

                StartupAction action = ShowStartupPromptDialog(heading, ss.str(), PromptButtons::AllowDisableDelete, targetExe);

                if (action == StartupAction::Delete) {
                    if (DeleteScheduledTaskAndCheck(taskPath)) {
                        LogStartupEvent(L"DELETED", loc, taskPath, info.command);
                        snapshot.erase(taskPath);
                    }
                    else {
                        LogStartupEvent(L"DELETE FAILED", loc, taskPath, info.command);
                    }
                }
                else if (action == StartupAction::Disable) {
                    if (DisableScheduledTaskAndCheck(taskPath)) {
                        LogStartupEvent(L"DISABLED", loc, taskPath, info.command);
                        snapshot.erase(taskPath);
                    }
                    else {
                        LogStartupEvent(L"DISABLE FAILED", loc, taskPath, info.command);
                    }
                }
                else {
                    LogStartupEvent(L"ALLOWED", loc, taskPath, info.command);
                    snapshot[taskPath] = info;
                }
            }
            else if (it->second.command != info.command) {
                // SCHEMALAGD UPPGIFT ÄNDRAD:
                std::wstring ignoreKey = L"TASK|" + taskPath;
                if (IsUpdateIgnored(ignoreKey)) {
                    LogStartupEvent(L"IGNORED UPDATE", L"Windows Task Scheduler", taskPath,
                        L"Old: " + it->second.command + L" | New: " + info.command);
                    snapshot[taskPath] = info;
                    continue;
                }

                LogStartupEvent(L"MODIFIED", L"Windows Task Scheduler", taskPath,
                    L"Old: " + it->second.command + L" | New: " + info.command);

                std::wstring heading = L"Scheduled task updated: [" + taskPath + L"]";
                std::wstringstream ss;
                ss << L"The scheduled task [" << taskPath << L"] has changed its autostart action:\n\n"
                   << L"Old Value: " << it->second.command << L"\n"
                   << L"New Value: " << info.command << L"\n\nLocation: Windows Task Scheduler (" << taskPath << L")";

                if (ShowUpdateInfoDialog(heading, ss.str(), taskPath)) {
                    AddIgnoredUpdate(ignoreKey);
                }

                snapshot[taskPath] = info;
            }
        }

        // --- BORTTAGEN SCHEMALAGD UPPGIFT ---
        for (auto it = snapshot.begin(); it != snapshot.end(); ) {
            if (current.find(it->first) == current.end()) {
                it = snapshot.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    CloseHandle(hEvent);
    RegCloseKey(hKey);
    if (comInitialized) {
        CoUninitialize();
    }
}



//--------------------------
// BEVAKA EN REGISTERNYCKEL:
//--------------------------
void WatchKey(HKEY hRoot, const wchar_t* subKey, REGSAM flag) {
    auto snapshot = ReadRegistry(hRoot, subKey, flag);

    // Kontrollera om den här nyckeln stödjer inaktivering via Windows StartupApproved
    std::wstring approvedSubKey = GetStartupApprovedSubKey(hRoot, subKey);
    bool canDisable = !approvedSubKey.empty();

    HKEY hKey = NULL;
    bool createdLater = false;
    while (RegOpenKeyExW(hRoot, subKey, 0, KEY_NOTIFY | KEY_READ | flag, &hKey) != ERROR_SUCCESS) {
        // Nyckeln finns inte ännu (vanligt för t.ex. Policies\Explorer\Run) -> vänta tills den skapas
        createdLater = true;
        Sleep(5000);
    }

    // Event för asynkron registerbevakning så inga ändringar missas medan en dialog visas
    HANDLE hEvent = CreateEventW(NULL, FALSE, createdLater ? TRUE : FALSE, NULL);
    if (!hEvent) {
        RegCloseKey(hKey);
        return;
    }

    LONG notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
        REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
        hEvent, TRUE);

    //NY WATCHKEY LOOP:
    while (true) {
        // Kontrollera att bevakningen lyckades så tråden inte snurrar med 100 % CPU vid fel
        if (notifyRes != ERROR_SUCCESS) {
            Sleep(1000);
            RegCloseKey(hKey);
            if (RegOpenKeyExW(hRoot, subKey, 0, KEY_NOTIFY | KEY_READ | flag, &hKey) != ERROR_SUCCESS) {
                break;
            }
            notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
                hEvent, TRUE);
            continue;
        }

        // Vänta på ändring
        DWORD waitRes = WaitForSingleObject(hEvent, INFINITE);
        if (waitRes != WAIT_OBJECT_0) {
            break;
        }

        // Återaktivera bevakningen direkt innan läsning/dialog så nya ändringar under tiden fångas upp
        notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
            REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
            hEvent, TRUE);

        auto current = ReadRegistry(hRoot, subKey, flag);

        // Om bevakningen är pausad via tray-menyn, uppdatera snapshot tyst utan att visa varning
        if (g_isPaused.load()) {
            snapshot = std::move(current);
            continue;
        }

        //--------------------------
        // --- NY ELLER ÄNDRAD POST:
        //--------------------------
        for (auto& [name, data] : current) {
            auto it = snapshot.find(name);

            if (it == snapshot.end()) {
                // Ignorera vår egen autostart-post när användaren slår på "Start with Windows" i tray-menyn
                if (hRoot == HKEY_CURRENT_USER &&
                    _wcsicmp(name.c_str(), L"StartupMonitor64") == 0 &&
                    g_suppressSelfRunAlert.load()) {
                    snapshot[name] = data;
                    continue;
                }

                // NY POST HITTAD:
                std::wstring loc = GetRootHiveName(hRoot) + L"\\" + subKey;
                if (g_silentMode.load()) {
                    // I Silent Mode: logga i väntelistan + history.log och byt till springande tray-ikon utan popup
                    AddPendingDetection(name, data, loc);
                    LogStartupEvent(L"SILENT", loc, name, data);
                    snapshot[name] = data;
                    continue;
                }

                std::wstring targetExe = ExtractExecutablePath(data);
                std::wstring publisher = GetFilePublisherInfo(targetExe);

                std::wstring heading = L"New startup program detected: [" + name + L"]";
                std::wstringstream ss;
                ss << L"The program [" << name << L"] has registered the executable:\n\n"
                    << data << L"\n\nto run at system startup.\n\n";
                if (!publisher.empty()) {
                    ss << L"Publisher: " << publisher << L"\n";
                }
                ss << L"Registry Key: " << loc;

                //Gamla visningen centrerat mitt på skärmen
                //int choice = MessageBoxW(NULL, ss.str().c_str(), L"StartupMonitor64 Warning",
                //    MB_YESNO | MB_ICONWARNING | MB_SYSTEMMODAL);

                //Ny visning uppe till höger med Allow / Disable / Delete
                StartupAction action = ShowStartupPromptDialog(
                    heading,
                    ss.str(),
                    canDisable ? PromptButtons::AllowDisableDelete : PromptButtons::AllowDelete,
                    targetExe);
                
                if (action == StartupAction::Delete) {
                    if (!LaunchDeleteProcessAndCheck(hRoot, subKey, name)) {
                        // Misslyckades, snapshot uppdateras inte
                        LogStartupEvent(L"DELETE FAILED", loc, name, data);
                    }
                    else {
                        LogStartupEvent(L"DELETED", loc, name, data);
                        snapshot.erase(name); // endast ta bort snapshot om raderingen lyckades
                    }
                }
                else if (action == StartupAction::Disable && canDisable) {
                    if (DisableStartupApprovedAndCheck(hRoot, approvedSubKey, name)) {
                        // Posten ligger kvar i Run-nyckeln (men inaktiverad i StartupApproved), uppdatera snapshot
                        LogStartupEvent(L"DISABLED", loc, name, data);
                        snapshot[name] = data;
                    }
                    else {
                        LogStartupEvent(L"DISABLE FAILED", loc, name, data);
                    }
                }
                else {
                    LogStartupEvent(L"ALLOWED", loc, name, data);
                    snapshot[name] = data; // uppdatera snapshot för tillåtna poster
                }


            }
            else if (it->second != data) {
                // POST ÄNDRAD:
                std::wstring loc = GetRootHiveName(hRoot) + L"\\" + subKey;
                std::wstring ignoreKey = L"REG|" + loc + L"|" + name;
                if (IsUpdateIgnored(ignoreKey)) {
                    LogStartupEvent(L"IGNORED UPDATE", loc, name, L"Old: " + it->second + L" | New: " + data);
                    snapshot[name] = data;
                    continue;
                }

                LogStartupEvent(L"MODIFIED", loc, name, L"Old: " + it->second + L" | New: " + data);

                std::wstring heading = L"Startup entry updated: [" + name + L"]";
                std::wstringstream ss;
                ss << L"The program [" << name << L"] has changed its autostart entry:\n\n"
                    << L"Old Value: " << it->second << L"\n"
                    << L"New Value: " << data << L"\n\nRegistry Key: " << loc;

				//Visning uppe till höger med kryssruta för att ignorera framtida uppdateringar
                if (ShowUpdateInfoDialog(heading, ss.str(), name)) {
                    AddIgnoredUpdate(ignoreKey);
                }

                snapshot[name] = data; // uppdatera snapshot
            }
        }


        //------------------------------------------
        // --- POST BORTTAGEN AV ANNAT PROGRAM: ---
        //------------------------------------------
        for (auto it = snapshot.begin(); it != snapshot.end(); ) {
            if (current.find(it->first) == current.end()) {
                
                //Meddelande om en post raderas i Registret, om man vill ha det
                //MessageBoxW(NULL, L"Post borttagen, Snapshot uppdaterad", L"StartupMonitor Info", MB_OK | MB_ICONINFORMATION | MB_SYSTEMMODAL);

                it = snapshot.erase(it); // ta bort ur snapshot
            }
            else {
                ++it;
            }
        }
    }

    CloseHandle(hEvent);
    RegCloseKey(hKey);
}

//--------------------------------
// BEVAKA EN STARTUP-MAPP (folder)
//--------------------------------
void WatchFolder(const std::wstring& folderPath, bool isCommonStartup) {

    // Root-hive och StartupApproved-nyckel för inaktivering av filer i Startup-mappen
    HKEY approvedRoot = isCommonStartup ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    const std::wstring approvedSubKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder";

    HANDLE hDir = CreateFileW(
        folderPath.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        NULL);

    if (hDir == INVALID_HANDLE_VALUE)
        return;

    BYTE buffer[4096];
    DWORD bytesReturned;

    while (true) {
        if (ReadDirectoryChangesW(
            hDir,
            buffer,
            sizeof(buffer),
            FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION,
            &bytesReturned,
            NULL,
            NULL)) {

            // Om bytesReturned == 0 har bufferten svämmat över; fortsätt lyssna utan att läsa ogiltig data
            if (bytesReturned == 0) {
                continue;
            }

            // Om bevakningen är pausad via tray-menyn, hoppa över aviseringar
            if (g_isPaused.load()) {
                continue;
            }

            BYTE* base = buffer;
            while (true) {
                FILE_NOTIFY_INFORMATION* fni = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(base);
                std::wstring fileName(fni->FileName, fni->FileNameLength / sizeof(WCHAR));

                // Reagera på NY fil:
                if (fni->Action == FILE_ACTION_ADDED) {
                    std::wstring fullPath = folderPath + L"\\" + fileName;
                    std::wstring loc = isCommonStartup ? L"All Users Startup Folder" : L"User Startup Folder";
                    if (g_silentMode.load()) {
                        // I Silent Mode: logga i väntelistan + history.log och byt till springande tray-ikon utan popup
                        AddPendingDetection(fileName, fullPath, loc);
                        LogStartupEvent(L"SILENT", loc, fileName, fullPath);
                    }
                    else {
                        // Ny fil -> Allow / Disable / Delete
                        std::wstring publisher = GetFilePublisherInfo(fullPath);
                        std::wstring heading = L"New file added to Startup folder";
                        std::wstringstream ss;
                        ss << L"A program has added a file in the startup folder:\n\n"
                            << fullPath;
                        if (!publisher.empty()) {
                            ss << L"\n\nPublisher: " << publisher;
                        }

                        //Visning uppe till höger
                        StartupAction action = ShowStartupPromptDialog(heading, ss.str(), PromptButtons::AllowDisableDelete, fullPath);

                        if (action == StartupAction::Delete) {
                            bool ok = DeleteStartupFile(fullPath);
                            LogStartupEvent(ok ? L"DELETED" : L"DELETE FAILED", loc, fileName, fullPath);
                        }
                        else if (action == StartupAction::Disable) {
                            bool ok = DisableStartupApprovedAndCheck(approvedRoot, approvedSubKey, fileName);
                            LogStartupEvent(ok ? L"DISABLED" : L"DISABLE FAILED", loc, fileName, fullPath);
                        }
                        else {
                            LogStartupEvent(L"ALLOWED", loc, fileName, fullPath);
                        }
                    }
                }
                else if (fni->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                    std::wstring fullPath = folderPath + L"\\" + fileName;
                    std::wstring loc = isCommonStartup ? L"All Users Startup Folder (renamed)" : L"User Startup Folder (renamed)";
                    if (g_silentMode.load()) {
                        // I Silent Mode: logga i väntelistan + history.log och byt till springande tray-ikon utan popup
                        AddPendingDetection(fileName, fullPath, loc);
                        LogStartupEvent(L"SILENT", loc, fileName, fullPath);
                    }
                    else {
                        // Reagera på Namnändring -> Allow / Disable / Delete (t.ex. när ett installationsprogram byter namn från .tmp till .lnk)
                        std::wstring publisher = GetFilePublisherInfo(fullPath);
                        std::wstring heading = L"File renamed in Startup folder";
                        std::wstringstream ss;
                        ss << L"A file in the startup folder has been renamed:\n\n"
                            << fullPath;
                        if (!publisher.empty()) {
                            ss << L"\n\nPublisher: " << publisher;
                        }

                        //Visning uppe till höger
                        StartupAction action = ShowStartupPromptDialog(heading, ss.str(), PromptButtons::AllowDisableDelete, fullPath);

                        if (action == StartupAction::Delete) {
                            bool ok = DeleteStartupFile(fullPath);
                            LogStartupEvent(ok ? L"DELETED" : L"DELETE FAILED", loc, fileName, fullPath);
                        }
                        else if (action == StartupAction::Disable) {
                            bool ok = DisableStartupApprovedAndCheck(approvedRoot, approvedSubKey, fileName);
                            LogStartupEvent(ok ? L"DISABLED" : L"DISABLE FAILED", loc, fileName, fullPath);
                        }
                        else {
                            LogStartupEvent(L"ALLOWED", loc, fileName, fullPath);
                        }
                    }
                }


                if (fni->NextEntryOffset == 0) break;
                base += fni->NextEntryOffset;
            }
        }
        else {
            // Undvik 100 % CPU-loop om mappen blir otillgänglig eller tas bort
            Sleep(1000);
        }
    }

    CloseHandle(hDir);
}

//------------------------------------------------------------------
// MSIX / STORE-APPAR (StartupTask): Läs, inaktivera och bevaka
//------------------------------------------------------------------

struct MsixStartupTaskInfo {
    std::wstring packageName; // Paketets familjenamn, t.ex. SpotifyAB.SpotifyMusic_...
    std::wstring taskId;      // StartupTask-ID under paketet
    std::wstring regSubKey;   // Full subkey under HKCU
};
using MsixTaskMap = std::map<std::wstring, MsixStartupTaskInfo>;

// Returnerar ett mer lättläst appnamn genom att ta bort _publisherId i slutet av paketnamnet
std::wstring FormatMsixDisplayName(const std::wstring& packageName)
{
    size_t pos = packageName.find_last_of(L'_');
    if (pos != std::wstring::npos && pos > 0) {
        return packageName.substr(0, pos);
    }
    return packageName;
}

// Läser alla aktiverade MSIX / Store-appars StartupTask-poster under HKCU\...\AppModel\SystemAppData
MsixTaskMap ReadMsixStartupTasks()
{
    MsixTaskMap result;
    const std::wstring baseSubKey = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\SystemAppData";

    HKEY hBase = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, baseSubKey.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &hBase) != ERROR_SUCCESS) {
        return result;
    }

    DWORD pkgIndex = 0;
    wchar_t pkgName[512];
    while (true) {
        DWORD pkgNameLen = ARRAYSIZE(pkgName);
        LONG ret = RegEnumKeyExW(hBase, pkgIndex++, pkgName, &pkgNameLen, NULL, NULL, NULL, NULL);
        if (ret == ERROR_NO_MORE_ITEMS) break;
        if (ret != ERROR_SUCCESS) continue;

        HKEY hPkg = NULL;
        if (RegOpenKeyExW(hBase, pkgName, 0, KEY_READ | KEY_WOW64_64KEY, &hPkg) != ERROR_SUCCESS) {
            continue;
        }

        DWORD taskIndex = 0;
        wchar_t taskName[512];
        while (true) {
            DWORD taskNameLen = ARRAYSIZE(taskName);
            LONG tRet = RegEnumKeyExW(hPkg, taskIndex++, taskName, &taskNameLen, NULL, NULL, NULL, NULL);
            if (tRet == ERROR_NO_MORE_ITEMS) break;
            if (tRet != ERROR_SUCCESS) continue;

            HKEY hTask = NULL;
            if (RegOpenKeyExW(hPkg, taskName, 0, KEY_READ | KEY_WOW64_64KEY, &hTask) != ERROR_SUCCESS) {
                continue;
            }

            // En MSIX StartupTask känns igen på DWORD-värdet "State" (2 = Enabled, 4 = EnabledByPolicy)
            DWORD stateVal = 0;
            DWORD stateSize = sizeof(stateVal);
            DWORD stateType = 0;
            if (RegQueryValueExW(hTask, L"State", NULL, &stateType, reinterpret_cast<BYTE*>(&stateVal), &stateSize) == ERROR_SUCCESS &&
                stateType == REG_DWORD &&
                (stateVal == 2 || stateVal == 4)) {

                std::wstring keyId = std::wstring(pkgName) + L"\\" + taskName;
                std::wstring fullSubKey = baseSubKey + L"\\" + keyId;
                result[keyId] = MsixStartupTaskInfo{ pkgName, taskName, fullSubKey };
            }

            RegCloseKey(hTask);
        }

        RegCloseKey(hPkg);
    }

    RegCloseKey(hBase);
    return result;
}

// Inaktiverar en MSIX / Store-apps StartupTask direkt i HKCU (State = 1 -> DisabledByUser, kräver ingen UAC)
bool DisableMsixStartupTask(const std::wstring& regSubKey)
{
    HKEY hKey = NULL;
    LONG res = RegOpenKeyExW(HKEY_CURRENT_USER, regSubKey.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hKey);
    if (res != ERROR_SUCCESS) {
        std::wstringstream ss;
        ss << L"Failed to disable Store/MSIX startup task.\n\nRegistry Key: HKCU\\" << regSubKey
           << L"\n\nError code: " << res;
        MessageBoxW(NULL, ss.str().c_str(), L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        return false;
    }

    DWORD disabledState = 1; // 1 = DisabledByUser (synkar med Aktivitetshanteraren -> Autostart)
    res = RegSetValueExW(hKey, L"State", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&disabledState), sizeof(disabledState));
    RegCloseKey(hKey);

    if (res != ERROR_SUCCESS) {
        std::wstringstream ss;
        ss << L"Failed to disable Store/MSIX startup task.\n\nRegistry Key: HKCU\\" << regSubKey
           << L"\n\nError code: " << res;
        MessageBoxW(NULL, ss.str().c_str(), L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        return false;
    }

    return true;
}

// Bevakar MSIX / Store-appar som aktiverar eller registrerar en ny StartupTask
void WatchMsixStartupTasks()
{
    const wchar_t* baseSubKey = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\SystemAppData";
    auto snapshot = ReadMsixStartupTasks();

    HKEY hKey = NULL;
    bool createdLater = false;
    while (RegOpenKeyExW(HKEY_CURRENT_USER, baseSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        createdLater = true;
        Sleep(5000);
    }

    HANDLE hEvent = CreateEventW(NULL, FALSE, createdLater ? TRUE : FALSE, NULL);
    if (!hEvent) {
        RegCloseKey(hKey);
        return;
    }

    // Bevaka hela SystemAppData-trädet (bWatchSubtree = TRUE)
    LONG notifyRes = RegNotifyChangeKeyValue(hKey, TRUE,
        REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
        hEvent, TRUE);

    while (true) {
        if (notifyRes != ERROR_SUCCESS) {
            Sleep(1000);
            RegCloseKey(hKey);
            if (RegOpenKeyExW(HKEY_CURRENT_USER, baseSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
                break;
            }
            notifyRes = RegNotifyChangeKeyValue(hKey, TRUE,
                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
                hEvent, TRUE);
            continue;
        }

        DWORD waitRes = WaitForSingleObject(hEvent, INFINITE);
        if (waitRes != WAIT_OBJECT_0) {
            break;
        }

        // Återaktivera bevakningen direkt innan läsning/dialog så inga ändringar missas
        notifyRes = RegNotifyChangeKeyValue(hKey, TRUE,
            REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
            hEvent, TRUE);

        Sleep(300);

        auto current = ReadMsixStartupTasks();

        // Om bevakningen är pausad via tray-menyn, uppdatera snapshot tyst utan att visa varning
        if (g_isPaused.load()) {
            snapshot = std::move(current);
            continue;
        }

        // --- NY AKTIVERAD STORE/MSIX STARTUPTASK ---
        for (auto& [keyId, info] : current) {
            if (snapshot.find(keyId) == snapshot.end()) {
                std::wstring displayName = FormatMsixDisplayName(info.packageName);
                std::wstring targetDesc = info.packageName + L" (" + info.taskId + L")";
                std::wstring ignoreKey = L"MSIX|" + displayName;

                // Om användaren valt att ignorera framtida aviseringar för denna Store/MSIX-app
                if (IsUpdateIgnored(ignoreKey)) {
                    LogStartupEvent(L"IGNORED UPDATE", L"Store / MSIX", displayName, targetDesc);
                    snapshot[keyId] = info;
                    continue;
                }

                if (g_silentMode.load()) {
                    // I Silent Mode: logga i väntelistan + history.log och byt till springande tray-ikon utan popup
                    AddPendingDetection(displayName, targetDesc, L"Windows Store / MSIX StartupTask");
                    LogStartupEvent(L"SILENT", L"Store / MSIX", displayName, targetDesc);
                    snapshot[keyId] = info;
                    continue;
                }

                std::wstring heading = L"New Store / MSIX app startup detected: [" + displayName + L"]";
                std::wstringstream ss;
                ss << L"The Microsoft Store / MSIX app [" << displayName << L"] has enabled a startup task.\n\n"
                   << L"Package: " << info.packageName << L"\n"
                   << L"Task ID: " << info.taskId << L"\n\n"
                   << L"Location: Windows Store / MSIX StartupTask\n"
                   << L"Registry Key: HKCU\\" << info.regSubKey;

                // MSIX-appar stödjer Allow eller Disable + kryssruta för att ignorera framtida uppdateringar vid Allow
                bool ignoreChecked = false;
                std::wstring verifyText = L"Ignore future updates for [" + displayName + L"]";
                StartupAction action = ShowStartupPromptDialog(
                    heading,
                    ss.str(),
                    PromptButtons::AllowDisable,
                    L"",
                    verifyText,
                    &ignoreChecked);

                if (action == StartupAction::Disable) {
                    if (DisableMsixStartupTask(info.regSubKey)) {
                        LogStartupEvent(L"DISABLED", L"Store / MSIX", displayName, targetDesc);
                        snapshot.erase(keyId);
                    }
                    else {
                        LogStartupEvent(L"DISABLE FAILED", L"Store / MSIX", displayName, targetDesc);
                    }
                }
                else {
                    if (ignoreChecked) {
                        AddIgnoredUpdate(ignoreKey);
                    }
                    LogStartupEvent(L"ALLOWED", L"Store / MSIX", displayName, targetDesc);
                    snapshot[keyId] = info;
                }
            }
        }

        // --- BORTTAGEN ELLER INAKTIVERAD MSIX STARTUPTASK ---
        for (auto it = snapshot.begin(); it != snapshot.end(); ) {
            if (current.find(it->first) == current.end()) {
                it = snapshot.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    CloseHandle(hEvent);
    RegCloseKey(hKey);
}

//------------------------------------------------------------------
// WINLOGON (Userinit & Shell): Bevaka kritiska inloggningsvärden
// (Ger endast Allow / Revert — raderar aldrig Userinit eller Shell)
//------------------------------------------------------------------

// Läser enbart värdena "Userinit" och "Shell" under HKLM\...\Winlogon
RegistryMap ReadWinlogonValues()
{
    RegistryMap result;
    const wchar_t* winlogonSubKey = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";
    const wchar_t* watchedNames[] = { L"Userinit", L"Shell" };

    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, winlogonSubKey, 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        return result;
    }

    for (const wchar_t* valName : watchedNames) {
        DWORD type = 0;
        DWORD dataSize = 0;
        if (RegQueryValueExW(hKey, valName, NULL, &type, NULL, &dataSize) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ) && dataSize > 0) {
            std::vector<BYTE> buf(dataSize + sizeof(wchar_t), 0);
            if (RegQueryValueExW(hKey, valName, NULL, &type, buf.data(), &dataSize) == ERROR_SUCCESS) {
                size_t charCount = dataSize / sizeof(wchar_t);
                std::wstring valStr(reinterpret_cast<const wchar_t*>(buf.data()), charCount);
                while (!valStr.empty() && valStr.back() == L'\0') {
                    valStr.pop_back();
                }
                result[valName] = valStr;
            }
        }
    }

    RegCloseKey(hKey);
    return result;
}

// Återställer Userinit eller Shell till föregående värde via SM64_Delete.exe SET_REG (med UAC)
bool RevertWinlogonValueAndCheck(const std::wstring& valueName, const std::wstring& oldValue)
{
    const std::wstring winlogonSubKey = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";

    static HANDLE hMutex = CreateMutexW(NULL, FALSE, L"Global\\SM64_Delete_Mutex");
    WaitForSingleObject(hMutex, INFINITE);

    std::wstring args = L"SET_REG HKLM "
        + QuoteCommandLineArg(winlogonSubKey) + L" "
        + QuoteCommandLineArg(valueName) + L" "
        + QuoteCommandLineArg(oldValue);

    std::wstring exePath = GetModuleFolder() + L"\\SM64_Delete.exe";

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        MessageBoxW(NULL, (L"Failed to start revert process for Winlogon value: " + valueName).c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
        ReleaseMutex(hMutex);
        return false;
    }

    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }

    // Verifiera att värdet faktiskt återställdes
    RegistryMap checkMap = ReadWinlogonValues();
    auto it = checkMap.find(valueName);
    bool reverted = (it != checkMap.end() && it->second == oldValue);

    if (!reverted) {
        std::wstringstream ss;
        ss << L"Failed to revert Winlogon value [" << valueName << L"].\n\n"
           << L"Registry Key: HKLM\\" << winlogonSubKey
           << L"\n\nReason: Administrative privileges were denied (UAC prompt rejected).";
        MessageBoxW(NULL, ss.str().c_str(),
            L"StartupMonitor64 Warning", MB_OK | MB_ICONWARNING | MB_SYSTEMMODAL);
    }

    ReleaseMutex(hMutex);
    return reverted;
}

// Bevakar ändringar på Winlogon\Userinit och Winlogon\Shell
void WatchWinlogon()
{
    const wchar_t* winlogonSubKey = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";
    auto snapshot = ReadWinlogonValues();

    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, winlogonSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        return;
    }

    HANDLE hEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!hEvent) {
        RegCloseKey(hKey);
        return;
    }

    LONG notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
        REG_NOTIFY_CHANGE_LAST_SET,
        hEvent, TRUE);

    while (true) {
        if (notifyRes != ERROR_SUCCESS) {
            Sleep(1000);
            RegCloseKey(hKey);
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, winlogonSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
                break;
            }
            notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
                REG_NOTIFY_CHANGE_LAST_SET,
                hEvent, TRUE);
            continue;
        }

        DWORD waitRes = WaitForSingleObject(hEvent, INFINITE);
        if (waitRes != WAIT_OBJECT_0) {
            break;
        }

        // Återaktivera bevakningen direkt innan läsning/dialog så inga ändringar missas
        notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
            REG_NOTIFY_CHANGE_LAST_SET,
            hEvent, TRUE);

        auto current = ReadWinlogonValues();

        // Om bevakningen är pausad via tray-menyn, uppdatera snapshot tyst utan att visa varning
        if (g_isPaused.load()) {
            snapshot = std::move(current);
            continue;
        }

        // Kontrollera enbart Userinit och Shell mot föregående snapshot
        for (auto& [name, oldVal] : snapshot) {
            auto itCur = current.find(name);
            std::wstring newVal = (itCur != current.end()) ? itCur->second : L"(DELETED)";

            if (newVal != oldVal) {
                std::wstring heading = L"Windows Winlogon [" + name + L"] was modified!";
                std::wstringstream ss;
                ss << L"The critical Windows logon value [" << name << L"] has been changed:\n\n"
                   << L"Old Value: " << oldVal << L"\n"
                   << L"New Value: " << newVal << L"\n\n"
                   << L"Registry Key: HKLM\\" << winlogonSubKey;

                // Endast Allow eller Revert (Userinit/Shell får aldrig raderas)
                StartupAction action = ShowStartupPromptDialog(heading, ss.str(), PromptButtons::AllowRevert);

                if (action == StartupAction::Revert) {
                    if (RevertWinlogonValueAndCheck(name, oldVal)) {
                        LogStartupEvent(L"REVERTED", L"HKLM\\...\\Winlogon", name, L"Restored: " + oldVal + L" (was: " + newVal + L")");
                    }
                    else {
                        // Om återställning nekades, behåll gammal snapshot eller uppdatera ej
                        LogStartupEvent(L"REVERT FAILED", L"HKLM\\...\\Winlogon", name, L"Old: " + oldVal + L" | New: " + newVal);
                    }
                }
                else {
                    // Användaren tillät ändringen -> uppdatera snapshot
                    LogStartupEvent(L"ALLOWED", L"HKLM\\...\\Winlogon", name, L"Old: " + oldVal + L" | New: " + newVal);
                    snapshot[name] = newVal;
                }
            }
        }
    }

    CloseHandle(hEvent);
    RegCloseKey(hKey);
}

//---------------------------------------------------------------------
// BEVAKA STARTUPAPPROVED (upptäcker om inaktiverad post återaktiveras)
//---------------------------------------------------------------------

// Läser alla REG_BINARY-poster i en StartupApproved-nyckel (true = Inaktiverad, false = Aktiverad)
std::map<std::wstring, bool> ReadStartupApprovedStates(HKEY hRoot, const wchar_t* approvedSubKey)
{
    std::map<std::wstring, bool> result;
    HKEY hKey = NULL;
    if (RegOpenKeyExW(hRoot, approvedSubKey, 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        return result;
    }

    DWORD maxNameLen = 256;
    DWORD maxDataLen = 64;
    RegQueryInfoKeyW(hKey, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &maxNameLen, &maxDataLen, NULL, NULL);

    std::vector<wchar_t> valueName(maxNameLen + 1 < 256 ? 256 : maxNameLen + 1);
    std::vector<BYTE> valueData(maxDataLen < 64 ? 64 : maxDataLen);

    DWORD index = 0;
    while (true) {
        DWORD nameSize = static_cast<DWORD>(valueName.size());
        DWORD dataSize = static_cast<DWORD>(valueData.size());
        DWORD type = 0;
        LONG ret = RegEnumValueW(hKey, index, valueName.data(), &nameSize, NULL, &type, valueData.data(), &dataSize);
        if (ret == ERROR_NO_MORE_ITEMS) break;

        if (ret == ERROR_MORE_DATA) {
            if (nameSize >= valueName.size()) valueName.resize(static_cast<size_t>(nameSize) + 1);
            if (dataSize > valueData.size()) valueData.resize(static_cast<size_t>(dataSize) + 1);
            else {
                valueName.resize(valueName.size() * 2);
                valueData.resize(valueData.size() * 2);
            }
            continue;
        }

        if (ret == ERROR_SUCCESS && type == REG_BINARY && dataSize >= 1) {
            std::wstring nameStr(valueName.data(), nameSize);
            // Udda första byte (t.ex. 0x03) = Inaktiverad, jämn första byte (t.ex. 0x02/0x06) = Aktiverad
            bool isDisabled = ((valueData[0] & 0x01) == 1);
            result[nameStr] = isDisabled;
        }
        index++;
    }

    RegCloseKey(hKey);
    return result;
}

// Bevakar en StartupApproved-nyckel och larmar om en inaktiverad Run- eller StartupFolder-post återaktiveras
void WatchStartupApproved(HKEY hRoot, const wchar_t* approvedSubKey, const std::wstring& backingTarget, bool isFolder)
{
    auto snapshot = ReadStartupApprovedStates(hRoot, approvedSubKey);

    HKEY hKey = NULL;
    bool createdLater = false;
    while (RegOpenKeyExW(hRoot, approvedSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        createdLater = true;
        Sleep(5000);
    }

    HANDLE hEvent = CreateEventW(NULL, FALSE, createdLater ? TRUE : FALSE, NULL);
    if (!hEvent) {
        RegCloseKey(hKey);
        return;
    }

    LONG notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
        REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
        hEvent, TRUE);

    while (true) {
        if (notifyRes != ERROR_SUCCESS) {
            Sleep(1000);
            RegCloseKey(hKey);
            if (RegOpenKeyExW(hRoot, approvedSubKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
                break;
            }
            notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
                hEvent, TRUE);
            continue;
        }

        DWORD waitRes = WaitForSingleObject(hEvent, INFINITE);
        if (waitRes != WAIT_OBJECT_0) {
            break;
        }

        // Återaktivera bevakningen direkt innan läsning/dialog så inga ändringar missas
        notifyRes = RegNotifyChangeKeyValue(hKey, FALSE,
            REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
            hEvent, TRUE);

        auto current = ReadStartupApprovedStates(hRoot, approvedSubKey);

        // Om bevakningen är pausad via tray-menyn, uppdatera snapshot tyst utan att visa varning
        if (g_isPaused.load()) {
            snapshot = std::move(current);
            continue;
        }

        // Kontrollera om någon tidigare INAKTIVERAD post har ändrats till AKTIVERAD (eller tagits bort ur StartupApproved)
        for (auto it = snapshot.begin(); it != snapshot.end(); ) {
            const std::wstring name = it->first;
            bool wasDisabled = it->second;
            auto itCur = current.find(name);

            bool becameEnabled = false;
            if (wasDisabled) {
                if (itCur != current.end() && itCur->second == false) {
                    becameEnabled = true; // Ändrad från 0x03 (Disabled) till 0x02 (Enabled)
                }
                else if (itCur == current.end()) {
                    becameEnabled = true; // Borttagen ur StartupApproved -> kolla nedan om källposten finns kvar
                }
            }

            if (becameEnabled) {
                // Verifiera att själva autostartposten (Run-värde eller fil i Startup-mappen) fortfarande existerar
                std::wstring targetCommand;
                std::wstring locationDesc;
                bool backingExists = false;

                if (isFolder) {
                    std::wstring fullPath = backingTarget + L"\\" + name;
                    DWORD attrs = GetFileAttributesW(fullPath.c_str());
                    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                        backingExists = true;
                        targetCommand = fullPath;
                        locationDesc = (hRoot == HKEY_LOCAL_MACHINE)
                            ? L"All Users Startup Folder (" + backingTarget + L")"
                            : L"User Startup Folder (" + backingTarget + L")";
                    }
                }
                else {
                    RegistryMap runValues = ReadRegistry(hRoot, backingTarget.c_str(), KEY_WOW64_64KEY);
                    auto itRun = runValues.find(name);
                    if (itRun != runValues.end()) {
                        backingExists = true;
                        targetCommand = itRun->second;
                        locationDesc = GetRootHiveName(hRoot) + L"\\" + backingTarget;
                    }
                }

                if (backingExists) {
                    if (g_silentMode.load()) {
                        // I Silent Mode: logga återaktiveringen i väntelistan + history.log och byt till springande tray-ikon
                        AddPendingDetection(name + L" (re-enabled)", targetCommand, locationDesc);
                        LogStartupEvent(L"SILENT (RE-ENABLED)", locationDesc, name, targetCommand);
                        if (itCur != current.end()) {
                            it->second = false;
                            ++it;
                        }
                        else {
                            it = snapshot.erase(it);
                        }
                        continue;
                    }

                    std::wstring targetExe = isFolder ? targetCommand : ExtractExecutablePath(targetCommand);
                    std::wstring publisher = GetFilePublisherInfo(targetExe);

                    std::wstring heading = L"Disabled startup entry was re-enabled: [" + name + L"]";
                    std::wstringstream ss;
                    ss << L"The previously disabled startup entry [" << name << L"] has been re-enabled:\n\n"
                       << targetCommand << L"\n\n";
                    if (!publisher.empty()) {
                        ss << L"Publisher: " << publisher << L"\n";
                    }
                    ss << L"Location: " << locationDesc;

                    StartupAction action = ShowStartupPromptDialog(heading, ss.str(), PromptButtons::AllowDisableDelete, targetExe);

                    if (action == StartupAction::Disable) {
                        if (DisableStartupApprovedAndCheck(hRoot, approvedSubKey, name)) {
                            LogStartupEvent(L"DISABLED (RE-ENABLED)", locationDesc, name, targetCommand);
                            it->second = true; // Fortfarande inaktiverad
                        }
                        else {
                            LogStartupEvent(L"DISABLE FAILED (RE-ENABLED)", locationDesc, name, targetCommand);
                        }
                        ++it;
                    }
                    else if (action == StartupAction::Delete) {
                        bool deleted = isFolder
                            ? DeleteStartupFile(targetCommand)
                            : LaunchDeleteProcessAndCheck(hRoot, backingTarget, name);
                        if (deleted) {
                            LogStartupEvent(L"DELETED (RE-ENABLED)", locationDesc, name, targetCommand);
                            it = snapshot.erase(it);
                        }
                        else {
                            LogStartupEvent(L"DELETE FAILED (RE-ENABLED)", locationDesc, name, targetCommand);
                            ++it;
                        }
                    }
                    else {
                        // Användaren tillät återaktiveringen
                        LogStartupEvent(L"ALLOWED (RE-ENABLED)", locationDesc, name, targetCommand);
                        if (itCur != current.end()) {
                            it->second = false;
                            ++it;
                        }
                        else {
                            it = snapshot.erase(it);
                        }
                    }
                    continue;
                }
            }

            // Synka borttagna/oförändrade poster i snapshot
            if (itCur == current.end()) {
                it = snapshot.erase(it);
            }
            else {
                it->second = itCur->second;
                ++it;
            }
        }

        // Lägg till eventuella nya poster från current (t.ex. när en post nyss inaktiverats)
        for (const auto& [name, isDisabled] : current) {
            if (snapshot.find(name) == snapshot.end()) {
                snapshot[name] = isDisabled;
            }
        }
    }

    CloseHandle(hEvent);
    RegCloseKey(hKey);
}

//-------------------------------------------------
// SYSTEM TRAY: Hjälpfunktioner och fönsterhanterare
//-------------------------------------------------

// Uppdaterar ikon och tooltip-text på system tray-ikonen (Varning / Silent pending / Pausad / Aktiv)
void UpdateTrayTooltip()
{
    if (!g_trayEnabled) return;

    std::wstring baseTitle = L"StartupMonitor64 - v" + GetShortAppVersionString();
    size_t pendingCount = GetPendingDetectionCount();

    if (g_activeAlerts.load() > 0 && g_hIconAlert != NULL) {
        g_nid.hIcon = g_hIconAlert;
        std::wstring tip = baseTitle + L" (Startup change detected!)";
        wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    }
    else if (pendingCount > 0) {
        g_nid.hIcon = (g_hIconAlert != NULL) ? g_hIconAlert : g_hIconNormal;
        std::wstring tip = baseTitle + L"\n" + std::to_wstring(pendingCount) +
            (pendingCount == 1 ? L" new startup" : L" new startups");
        wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    }
    else if (g_isPaused.load()) {
        g_nid.hIcon = (g_hIconPaused != NULL) ? g_hIconPaused : g_hIconNormal;
        std::wstring tip = baseTitle + L" (Paused)";
        wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    }
    else {
        g_nid.hIcon = g_hIconNormal;
        std::wstring tip = g_silentMode.load()
            ? (baseTitle + L" (Silent mode)")
            : baseTitle;
        wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    }

    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

// Visar alla nya autostartposter som upptäckts i Silent Mode och återställer ikonen till default
void ShowPendingDetectionsDialog(HWND hWnd)
{
    auto items = TakeAndClearPendingDetections();
    if (items.empty()) {
        MessageBoxW(hWnd, L"No new startup entries detected.", L"StartupMonitor64", MB_OK | MB_ICONINFORMATION);
        return;
    }

    std::wstringstream ss;
    ss << items.size() << (items.size() == 1 ? L" new startup entry detected:\n\n" : L" new startup entries detected:\n\n");

    for (size_t i = 0; i < items.size(); ++i) {
        ss << (i + 1) << L". [" << items[i].name << L"]\n"
           << L"   Target: " << items[i].target << L"\n"
           << L"   Location: " << items[i].location << L"\n\n";
    }

    MessageBoxW(hWnd, ss.str().c_str(), L"New Detected Startups - StartupMonitor64", MB_OK | MB_ICONINFORMATION);
}

// Öppnar vald Startup-mapp i Utforskaren
void OpenKnownFolderInExplorer(REFKNOWNFOLDERID folderId)
{
    PWSTR path = NULL;
    if (SHGetKnownFolderPath(folderId, 0, NULL, &path) == S_OK && path != NULL) {
        ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL);
        CoTaskMemFree(path);
    }
}

// Startar systerprogrammet StartupManager.exe om det finns, annars Windows Aktivitetshanterare (Autostart)
void LaunchStartupManagerOrTaskMgr()
{
    // 1. Kolla först i samma mapp som StartupMonitor64.exe ligger i
    std::wstring localFolder = GetModuleFolder();
    std::wstring localPath = localFolder + L"\\StartupManager.exe";
    if (!localFolder.empty() && FileExists(localPath)) {
        ShellExecuteW(NULL, L"open", localPath.c_str(), NULL, localFolder.c_str(), SW_SHOWNORMAL);
        return;
    }

    // 2. Kolla sedan i C:\Program Files\StartupManager
    std::wstring progFilesFolder = L"C:\\Program Files\\StartupManager";
    std::wstring progFilesPath = progFilesFolder + L"\\StartupManager.exe";
    if (FileExists(progFilesPath)) {
        ShellExecuteW(NULL, L"open", progFilesPath.c_str(), NULL, progFilesFolder.c_str(), SW_SHOWNORMAL);
        return;
    }

    // 3. Fallback: öppna Windows Aktivitetshanterare direkt på fliken Autostart (/0 /startup på Win 11)
    ShellExecuteW(NULL, L"open", L"taskmgr.exe", L"/0 /startup", NULL, SW_SHOWNORMAL);
}

// Visar About-dialog med versionsnummer och status
void ShowAboutDialog(HWND hWnd)
{
    std::wstringstream ss;
    ss << L"StartupMonitor64\n"
       << L"Version: " << GetAppVersionString() << L"\n\n"
       << L"Monitors Windows startup registry keys, startup folders, Task Scheduler, Store/MSIX apps, and Winlogon in real-time.\n\n"
       << L"Status: " << (g_isPaused.load() ? L"Paused" : (g_silentMode.load() ? L"Monitoring active (Silent mode)" : L"Monitoring active")) << L"\n"
       << L"Click the tray icon to launch StartupManager.exe (or Task Manager Startup).\n"
       << L"Tip: Start with --silent for tray-only alerts (ignores --notray), or --notray to hide the tray icon.\n\n"
       << L"Freeware 2027 Nicce Inc.";

    MessageBoxW(hWnd, ss.str().c_str(), L"About StartupMonitor64", MB_OK | MB_ICONINFORMATION);
}

// Öppnar history.log i standardprogrammet (t.ex. Anteckningar)
void ViewHistoryLog(HWND hWnd)
{
    std::wstring logPath = GetHistoryLogPath();
    if (!logPath.empty() && FileExists(logPath)) {
        ShellExecuteW(NULL, L"open", logPath.c_str(), NULL, NULL, SW_SHOWNORMAL);
    }
    else {
        MessageBoxW(hWnd, L"No history has been logged yet.", L"StartupMonitor64", MB_OK | MB_ICONINFORMATION);
    }
}

// Rensar history.log (och eventuell history.log.old) efter bekräftelse
void ClearHistoryLog(HWND hWnd)
{
    int choice = MessageBoxW(
        hWnd,
        L"Are you sure you want to clear the history log?",
        L"Clear History Log - StartupMonitor64",
        MB_YESNO | MB_ICONQUESTION);
    if (choice != IDYES) return;

    std::lock_guard<std::mutex> lock(g_logMutex);
    std::wstring folder = GetHistoryLogFolder();
    if (!folder.empty()) {
        DeleteFileW((folder + L"\\history.log").c_str());
        DeleteFileW((folder + L"\\history.log.old").c_str());
    }

    MessageBoxW(hWnd, L"History log cleared.", L"StartupMonitor64", MB_OK | MB_ICONINFORMATION);
}

// Öppnar mappen där historikloggen sparas i Utforskaren
void OpenHistoryLogFolder()
{
    std::wstring folder = GetHistoryLogFolder();
    if (!folder.empty()) {
        CreateDirectoryW(folder.c_str(), NULL);
        ShellExecuteW(NULL, L"open", folder.c_str(), NULL, NULL, SW_SHOWNORMAL);
    }
}

// Öppnar ignored_updates.txt i standardprogrammet (t.ex. Anteckningar) så användaren kan redigera eller rensa listan
void EditIgnoreList(HWND hWnd)
{
    std::wstring path = GetIgnoreListPath();
    if (!path.empty() && FileExists(path)) {
        ShellExecuteW(NULL, L"open", path.c_str(), NULL, NULL, SW_SHOWNORMAL);
    }
    else {
        MessageBoxW(hWnd, L"No ignored updates have been saved yet.", L"StartupMonitor64", MB_OK | MB_ICONINFORMATION);
    }
}

// Visar högerklicksmenyn vid muspekaren
void ShowTrayContextMenu(HWND hWnd)
{
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    size_t pendingCount = GetPendingDetectionCount();
    std::wstring pendingLabel = L"Show New Detected Startups (" + std::to_wstring(pendingCount) + L")";
    UINT pendingFlags = MF_STRING | (pendingCount == 0 ? MF_GRAYED : MF_ENABLED);
    AppendMenuW(hMenu, pendingFlags, ID_TRAY_SHOW_PENDING, pendingLabel.c_str());
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);

    UINT pauseFlags = MF_STRING | (g_isPaused.load() ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(hMenu, pauseFlags, ID_TRAY_PAUSE, L"Pause Monitoring");

    UINT silentFlags = MF_STRING | (g_silentMode.load() ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(hMenu, silentFlags, ID_TRAY_SILENT, L"Silent Mode (Tray Only)");

    UINT autoStartFlags = MF_STRING | (IsStartWithWindowsEnabled() ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(hMenu, autoStartFlags, ID_TRAY_AUTOSTART, L"Start with Windows");

    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);

    // Undermeny för historikloggen: Log > View Log / Clear Log / Open Log Folder / Edit Ignore List
    HMENU hLogMenu = CreatePopupMenu();
    if (hLogMenu) {
        AppendMenuW(hLogMenu, MF_STRING, ID_TRAY_LOG_VIEW, L"View Log...");
        AppendMenuW(hLogMenu, MF_STRING, ID_TRAY_LOG_CLEAR, L"Clear Log");
        AppendMenuW(hLogMenu, MF_STRING, ID_TRAY_LOG_FOLDER, L"Open Log Folder");
        AppendMenuW(hLogMenu, MF_SEPARATOR, 0, NULL);
        AppendMenuW(hLogMenu, MF_STRING, ID_TRAY_IGNORE_EDIT, L"Edit Ignore List...");
        AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hLogMenu), L"Log");
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN_USER, L"Open User Startup Folder");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN_COMMON, L"Open All Users Startup Folder");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_ABOUT, L"About StartupMonitor64...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");

    // Krävs i Windows för att menyn ska stängas korrekt när användaren klickar utanför
    SetForegroundWindow(hWnd);

    POINT pt;
    GetCursorPos(&pt);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hWnd, NULL);
    PostMessageW(hWnd, WM_NULL, 0, 0);

    DestroyMenu(hMenu);
}

// Fönsterprocedur för det dolda huvudfönstret som hanterar system tray-händelser
LRESULT CALLBACK TrayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // Återskapa tray-ikonen automatiskt om explorer.exe startas om
    if (g_trayEnabled && g_wmTaskbarCreated != 0 && msg == g_wmTaskbarCreated) {
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        return 0;
    }

    switch (msg)
    {
    case WM_UPDATE_TRAY_ICON:
        UpdateTrayTooltip();
        return 0;

    case WM_TRAYICON:
        if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayContextMenu(hWnd);
        }
        else if (lParam == WM_LBUTTONUP) {
            // Vänsterklick på tray-ikonen nollställer väntande upptäckter (återställer ikon) och öppnar StartupManager / Aktivitetshanteraren
            ClearPendingDetections();
            LaunchStartupManagerOrTaskMgr();
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam))
        {
        case ID_TRAY_SHOW_PENDING:
            ShowPendingDetectionsDialog(hWnd);
            break;

        case ID_TRAY_PAUSE:
            g_isPaused.store(!g_isPaused.load());
            UpdateTrayTooltip();
            break;

        case ID_TRAY_SILENT:
        {
            bool newSilent = !g_silentMode.load();
            g_silentMode.store(newSilent);
            SaveSilentModeSetting(newSilent);
            UpdateTrayTooltip();
            break;
        }

        case ID_TRAY_AUTOSTART:
            ToggleStartWithWindows(hWnd);
            break;

        case ID_TRAY_LOG_VIEW:
            ViewHistoryLog(hWnd);
            break;

        case ID_TRAY_LOG_CLEAR:
            ClearHistoryLog(hWnd);
            break;

        case ID_TRAY_LOG_FOLDER:
            OpenHistoryLogFolder();
            break;

        case ID_TRAY_IGNORE_EDIT:
            EditIgnoreList(hWnd);
            break;

        case ID_TRAY_OPEN_USER:
            OpenKnownFolderInExplorer(FOLDERID_Startup);
            break;

        case ID_TRAY_OPEN_COMMON:
            OpenKnownFolderInExplorer(FOLDERID_CommonStartup);
            break;

        case ID_TRAY_ABOUT:
            ShowAboutDialog(hWnd);
            break;

        case ID_TRAY_EXIT:
            DestroyWindow(hWnd);
            break;
        }
        return 0;

    case WM_DESTROY:
        if (g_trayEnabled) {
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}



//-----------------
//PROG STARTAR HÄR:
//-----------------
int WINAPI WinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPSTR lpCmdLine, _In_ int nCmdShow) {

    // Gör processen DPI-aware så att MessageBox och annat ritas skarpt på 4K/HiDPI
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Initiera Common Controls för TaskDialogIndirect och SysLink-länken
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_LINK_CLASS };
    InitCommonControlsEx(&icc);

    // ----------- Single-instance-spärr -----------
    // Förhindrar att flera instanser körs samtidigt och visar dubbla varningsrutor
    HANDLE hSingleInstanceMutex = CreateMutexW(NULL, TRUE, L"Local\\StartupMonitor64_SingleInstance_Mutex");
    if (hSingleInstanceMutex != NULL && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL,
            L"StartupMonitor64 is already running in the background.",
            L"StartupMonitor64",
            MB_OK | MB_ICONINFORMATION);
        CloseHandle(hSingleInstanceMutex);
        return 0;
    }

    // Migrera eventuella gamla filer (history.log / ignored_updates.txt) från Local till Roaming vid första start
    MigrateLocalToRoamingIfNeeded();

    // ----------- System tray-ikon & Silent Mode (--silent / --notray / sparad inställning) -----------
    // Prioritetsregel: --silent vinner alltid (och ignorerar --notray); --notray stänger av Silent Mode för denna körning;
    // annars läses senast sparade Silent Mode från HKCU\Software\StartupMonitor64
    bool argSilent = HasSilentArgument();
    bool argNoTray = HasNoTrayArgument();
    if (argSilent) {
        g_silentMode.store(true);
        g_trayEnabled = true;
    }
    else if (argNoTray) {
        g_silentMode.store(false);
        g_trayEnabled = false;
    }
    else {
        g_silentMode.store(LoadSilentModeSetting());
        g_trayEnabled = true;
    }
    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    if (g_trayEnabled) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = TrayWndProc;
        wc.hInstance = hInstance;
        wc.lpszClassName = L"StartupMonitor64_TrayWindowClass";
        RegisterClassExW(&wc);

        g_hTrayWnd = CreateWindowExW(
            0,
            wc.lpszClassName,
            L"StartupMonitor64",
            0,
            0, 0, 0, 0,
            NULL,
            NULL,
            hInstance,
            NULL);

        if (g_hTrayWnd != NULL) {
            // Ladda de tre system tray-ikonerna (exe-filens ikon är separat via IDI_STARTUPMONITOR64)
            g_hIconNormal = reinterpret_cast<HICON>(LoadImageW(
                hInstance,
                MAKEINTRESOURCEW(IDI_TRAY_NORMAL),
                IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON),
                GetSystemMetrics(SM_CYSMICON),
                LR_DEFAULTCOLOR));
            if (!g_hIconNormal) {
                g_hIconNormal = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_STARTUPMONITOR64));
            }

            g_hIconPaused = reinterpret_cast<HICON>(LoadImageW(
                hInstance,
                MAKEINTRESOURCEW(IDI_STARTUPMONITOR64_PAUSE),
                IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON),
                GetSystemMetrics(SM_CYSMICON),
                LR_DEFAULTCOLOR));

            g_hIconAlert = reinterpret_cast<HICON>(LoadImageW(
                hInstance,
                MAKEINTRESOURCEW(IDI_TRAY_ALERT),
                IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON),
                GetSystemMetrics(SM_CYSMICON),
                LR_DEFAULTCOLOR));

            g_nid.cbSize = sizeof(g_nid);
            g_nid.hWnd = g_hTrayWnd;
            g_nid.uID = ID_TRAY_ICON;
            g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            g_nid.uCallbackMessage = WM_TRAYICON;
            g_nid.hIcon = g_hIconNormal;
            std::wstring initTip = L"StartupMonitor64 - v" + GetShortAppVersionString();
            if (g_silentMode.load()) {
                initTip += L" (Silent mode)";
            }
            wcsncpy_s(g_nid.szTip, initTip.c_str(), _TRUNCATE);

            Shell_NotifyIconW(NIM_ADD, &g_nid);
        }
    }

    // ----------- Registry-trådar ----------- (SKA VARA MED DUBBLA \\ I C++):
    // 64-bit
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", KEY_WOW64_64KEY);
        return 0;
    });

    // 64-bit
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\RunOnce", KEY_WOW64_64KEY);
        return 0;
    });

    // 32-bit (använd KEY_WOW64_64KEY eftersom WOW6432Node redan ingår i sökvägen, annars sker dubbel omdirigering)
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run", KEY_WOW64_64KEY);
        return 0;
    });

    // 32-bit (använd KEY_WOW64_64KEY eftersom WOW6432Node redan ingår i sökvägen, annars sker dubbel omdirigering)
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\RunOnce", KEY_WOW64_64KEY);
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", KEY_WOW64_64KEY);
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\RunOnce", KEY_WOW64_64KEY);
        return 0;
    });

    // Policies\Explorer\Run (HKLM & HKCU) - används ibland av program/malware för autostart
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer\\Run", KEY_WOW64_64KEY);
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchKey(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer\\Run", KEY_WOW64_64KEY);
        return 0;
    });

    // ----------- Startup-folder-trådar -----------

    // All Users Startup Folder (C:\ProgramData\Microsoft\Windows\Start Menu\Programs\Startup)
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        PWSTR path = NULL;
        if (SHGetKnownFolderPath(FOLDERID_CommonStartup, 0, NULL, &path) == S_OK) {
            WatchFolder(path, true);
            CoTaskMemFree(path);
        }
        return 0;
    });

    // Current User Startup Folder (C:\Users\<User>\AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Startup)
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        PWSTR path = NULL;
        if (SHGetKnownFolderPath(FOLDERID_Startup, 0, NULL, &path) == S_OK) {
            WatchFolder(path, false);
            CoTaskMemFree(path);
        }
        return 0;
    });

    // ----------- Schemaläggaren (Task Scheduler) -----------
    // Bevakar nya/ändrade schemalagda uppgifter med Logon- eller Boot-trigger
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchScheduledTasks();
        return 0;
    });

    // ----------- MSIX / Store-appar (StartupTask) & Winlogon -----------
    // Bevakar Store/MSIX-appar som registrerar autostart (Allow / Disable)
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchMsixStartupTasks();
        return 0;
    });

    // Bevakar Winlogon Userinit och Shell för oväntade ändringar (Allow / Revert)
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchWinlogon();
        return 0;
    });

    // ----------- StartupApproved-trådar (upptäcker återaktivering Disabled -> Enabled) -----------
    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchStartupApproved(
            HKEY_CURRENT_USER,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
            false);
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchStartupApproved(
            HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
            false);
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        WatchStartupApproved(
            HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run32",
            L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run",
            false);
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        PWSTR path = NULL;
        if (SHGetKnownFolderPath(FOLDERID_Startup, 0, NULL, &path) == S_OK) {
            std::wstring folder(path);
            CoTaskMemFree(path);
            WatchStartupApproved(
                HKEY_CURRENT_USER,
                L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder",
                folder,
                true);
        }
        return 0;
    });

    StartWorkerThread((LPTHREAD_START_ROUTINE)[](LPVOID)->DWORD {
        PWSTR path = NULL;
        if (SHGetKnownFolderPath(FOLDERID_CommonStartup, 0, NULL, &path) == S_OK) {
            std::wstring folder(path);
            CoTaskMemFree(path);
            WatchStartupApproved(
                HKEY_LOCAL_MACHINE,
                L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder",
                folder,
                true);
        }
        return 0;
    });

    // Enkel meddelandeloop
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // Städa upp ikoner och mutex vid avslut
    if (g_hIconNormal != NULL) {
        DestroyIcon(g_hIconNormal);
    }
    if (g_hIconPaused != NULL) {
        DestroyIcon(g_hIconPaused);
    }
    if (g_hIconAlert != NULL) {
        DestroyIcon(g_hIconAlert);
    }
    if (hSingleInstanceMutex != NULL) {
        CloseHandle(hSingleInstanceMutex);
    }

    return 0;
}
