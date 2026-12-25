// Prepara un iPad o iPhone para que RYVO lea su pantalla, sin instalar otro programa.
//
//   RyvoControlador.exe revisar                          Qué tiene cada aparato conectado. No cambia nada.
//   RyvoControlador.exe pedir <aparato> [soporte.msi]    Pide permiso a Windows y lo prepara.
//
// Preparar un aparato son cuatro pasos, y cada uno se salta si ya está hecho:
//   1. El soporte de Apple, que baja la app y aquí solo se instala.
//   2. Devolverle el controlador de Apple si otro programa se lo cambió.
//   3. Sumarle libusb0 como filtro: por ahí llega la imagen, y Apple sigue funcionando.
//   4. Dejar que Apple guarde el permiso «Confiar» de ese aparato, si otro programa se lo impidió.
// Solo cambia el aparato indicado. Si un paso falla, deja su controlador como estaba.
// La elección del controlador sigue a la de Mirract (GPL-3.0), que la probó con muchos aparatos.
//
// Todo lo que carga sale de System32: corre como administrador desde una carpeta donde escribe la persona.
//
// SPDX-License-Identifier: GPL-3.0-only

#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <initguid.h>
#include <usbiodef.h>
#include <usbioctl.h>
#include <shellapi.h>
#include <aclapi.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <winsvc.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <cwctype>
#include <optional>
#include <string>
#include <vector>

#include "../comun/usbmux.h"
#include "files.h"

namespace {

/// Con esto termina «preparar». Deben coincidir con src/core/device/drivers.ts.
enum Outcome : int {
    Ready = 0,
    Rejected = 1,
    Disconnected = 2,
    NoDriver = 3,
    Restored = 4,
    Unfinished = 5,
    NeedsRestart = 6,
    NoFilter = 7,
    AppleFailed = 8,
    Busy = 9,
    Cancelled = 10,
    NotSeen = 11,
};

constexpr wchar_t Filter[] = L"libusb0";
/// Lo deja libusb0 cuando fue el controlador principal. Mientras esté, no actúa como filtro y Apple no ve el aparato.
constexpr wchar_t NotFilter[] = L"SurpriseRemovalOK";
/// Cuántas veces se reconecta el aparato si Apple no lo ve, y cuánto se espera cada vez.
constexpr int Reconnections = 3;
constexpr DWORD SeenMs = 12'000;
constexpr DWORD SettleMs = 20'000;
constexpr std::uint16_t ApplePort = 27015;

bool same(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

std::wstring system_path(const wchar_t* tail) {
    wchar_t folder[MAX_PATH]{};
    GetSystemDirectoryW(folder, MAX_PATH);
    return std::wstring(folder) + tail;
}

std::wstring own_path() {
    std::vector<wchar_t> path(32768);
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return {path.begin(), path.end()};
}

std::wstring own_folder() {
    const auto path = own_path();
    return path.substr(0, path.find_last_of(L'\\') + 1);
}

std::string utf8(const std::wstring& text) {
    std::string out(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

std::string json(const std::wstring& text) {
    std::string out = "\"";
    for (const char c : utf8(text)) {
        if (c == '"' || c == '\\') out += '\\';
        out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    return out + '"';
}

/// Lo que se cambió, por si hay que deshacerlo. En esa carpeta solo escribe un administrador. Nunca lleva el número de serie.
void note(const std::wstring& line) {
    wchar_t folder[MAX_PATH]{};
    GetSystemWindowsDirectoryW(folder, MAX_PATH);
    const HANDLE file = CreateFileW((std::wstring(folder) + L"\\Logs\\RYVO-controladores.txt").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[32]{};
    std::swprintf(stamp, 32, L"%04d-%02d-%02d %02d:%02d:%02d ", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    const auto text = utf8(stamp + line + L"\r\n");
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

void note_error(const std::wstring& what) { note(what + L": error " + std::to_wstring(GetLastError())); }

/// El aparato completo, no una de sus partes: USB\VID_05AC&PID_12xx\serie.
bool is_apple_device(const std::wstring& id) {
    constexpr wchar_t Start[] = L"USB\\VID_05AC&PID_12";
    constexpr std::size_t Length = std::size(Start) - 1;
    if (id.size() < Length + 10 || id.size() > Length + 48 || _wcsnicmp(id.c_str(), Start, Length) != 0) return false;
    if (!std::iswxdigit(id[Length]) || !std::iswxdigit(id[Length + 1]) || id[Length + 2] != L'\\') return false;
    // De 0x1290 a 0x12AF están los iPhone, iPad y iPod.
    const auto family = std::towupper(id[Length]);
    if (family != L'9' && family != L'A') return false;
    for (std::size_t i = Length + 3; i < id.size(); ++i)
        if (id[i] > 127 || (!std::iswalnum(id[i]) && id[i] != L'-')) return false;
    return true;
}

const char* kind_of(const std::wstring& id) {
    const auto product = id.substr(17, 4);
    return same(product, L"12AB") ? "iPad" : same(product, L"12A8") ? "iPhone" : "";
}

/// Un controlador que Windows ofrece para el aparato.
struct Choice {
    std::wstring inf, section, provider;
    DWORDLONG version = 0;
    SP_DRVINFO_DATA_W native{};

    std::wstring file() const { return inf.substr(inf.find_last_of(L'\\') + 1); }
    bool has_section(const wchar_t* name) const {
        const auto length = std::wcslen(name);
        return _wcsnicmp(section.c_str(), name, length) == 0 && (section.size() == length || section[length] == L'.');
    }
    bool from_apple() const {
        return (same(provider, L"Apple, Inc.") || same(provider, L"Apple Inc.")) && has_section(L"AppleUSB_CCGPDriverInstall");
    }
    bool from_windows() const { return same(file(), L"usb.inf") && has_section(L"Composite.Dev"); }
};

/// Un aparato conectado. Todo se hace sobre él: nunca sobre los demás del mismo modelo.
class Device {
public:
    explicit Device(const std::wstring& id) : set_(SetupDiCreateDeviceInfoList(nullptr, nullptr)) {
        info_.cbSize = sizeof(info_);
        open_ = set_ != INVALID_HANDLE_VALUE && SetupDiOpenDeviceInfoW(set_, id.c_str(), nullptr, 0, &info_);
    }
    ~Device() {
        if (set_ != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set_);
    }
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    bool open() const { return open_; }

    bool started() {
        ULONG status = 0, problem = 0;
        return CM_Get_DevNode_Status(&status, &problem, info_.DevInst, 0) == CR_SUCCESS && (status & DN_STARTED) && !(status & DN_HAS_PROBLEM);
    }

    std::wstring service() {
        const auto data = property(SPDRP_SERVICE);
        return data.empty() ? L"" : data.data();
    }

    std::vector<std::wstring> filters() {
        std::vector<std::wstring> list;
        const auto data = property(SPDRP_UPPERFILTERS);
        for (std::size_t at = 0; at < data.size() && data[at]; at += list.back().size() + 1) list.emplace_back(&data[at]);
        return list;
    }

    bool has_filter() {
        for (const auto& name : filters())
            if (same(name, Filter)) return true;
        return false;
    }

    /// El filtro está puesto y Windows lo cargará como tal.
    bool filter_works() { return has_filter() && !has_value(NotFilter); }

    bool has_value(const wchar_t* name) {
        const HKEY key = SetupDiOpenDevRegKey(set_, &info_, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_QUERY_VALUE);
        if (key == INVALID_HANDLE_VALUE) return false;
        const bool found = RegQueryValueExW(key, name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        RegCloseKey(key);
        return found;
    }

    bool remove_value(const wchar_t* name) {
        const HKEY key = SetupDiOpenDevRegKey(set_, &info_, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_SET_VALUE);
        if (key == INVALID_HANDLE_VALUE) return false;
        const auto result = RegDeleteValueW(key, name);
        RegCloseKey(key);
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }

    bool set_filters(const std::vector<std::wstring>& list) {
        if (list.empty()) return SetupDiSetDeviceRegistryPropertyW(set_, &info_, SPDRP_UPPERFILTERS, nullptr, 0);
        std::wstring data;
        for (const auto& name : list) data += name + L'\0';
        data += L'\0';
        return SetupDiSetDeviceRegistryPropertyW(set_, &info_, SPDRP_UPPERFILTERS, reinterpret_cast<const BYTE*>(data.data()),
            static_cast<DWORD>(data.size() * sizeof(wchar_t)));
    }

    /// Como quitar y poner el cable. Devuelve false si Windows no lo permite ahora: basta con reconectarlo.
    bool restart() {
        SP_PROPCHANGE_PARAMS change{};
        change.ClassInstallHeader = {sizeof(SP_CLASSINSTALL_HEADER), DIF_PROPERTYCHANGE};
        change.StateChange = DICS_PROPCHANGE;
        change.Scope = DICS_FLAG_CONFIGSPECIFIC;
        return SetupDiSetClassInstallParamsW(set_, &info_, &change.ClassInstallHeader, sizeof(change)) &&
            SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set_, &info_);
    }

    /// Lo mismo que quitar y poner el cable: corta y devuelve su puerto. Solo si en él sigue un aparato de Apple.
    bool reconnect() {
        DWORD port = 0;
        DEVINST parent = 0;
        wchar_t name[MAX_DEVICE_ID_LEN]{};
        GUID kind = GUID_DEVINTERFACE_USB_HUB;
        ULONG size = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(set_, &info_, SPDRP_ADDRESS, nullptr, reinterpret_cast<BYTE*>(&port), sizeof(port), nullptr) || !port ||
            CM_Get_Parent(&parent, info_.DevInst, 0) != CR_SUCCESS || CM_Get_Device_IDW(parent, name, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS ||
            CM_Get_Device_Interface_List_SizeW(&size, &kind, name, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || size < 2) return false;
        std::vector<wchar_t> path(size);
        if (CM_Get_Device_Interface_ListW(&kind, name, path.data(), size, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) return false;
        const HANDLE hub = CreateFileW(path.data(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hub == INVALID_HANDLE_VALUE) return false;
        DWORD bytes = 0;
        USB_NODE_CONNECTION_INFORMATION_EX there{};
        there.ConnectionIndex = port;
        USB_CYCLE_PORT_PARAMS cycle{};
        cycle.ConnectionIndex = port;
        const bool done = DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, &there, sizeof(there), &there, sizeof(there), &bytes, nullptr) &&
            there.DeviceDescriptor.idVendor == 0x05AC &&
            DeviceIoControl(hub, IOCTL_USB_HUB_CYCLE_PORT, &cycle, sizeof(cycle), &cycle, sizeof(cycle), &bytes, nullptr) && cycle.StatusReturned == 0;
        CloseHandle(hub);
        return done;
    }

    /// Los que Windows acepta para este aparato, o solo el que tiene puesto.
    std::vector<Choice> choices(bool installed_only) {
        SP_DEVINSTALL_PARAMS_W params{};
        params.cbSize = sizeof(params);
        if (!SetupDiGetDeviceInstallParamsW(set_, &info_, &params)) return {};
        params.Flags |= DI_QUIETINSTALL;
        params.FlagsEx |= 0x00000800;                      // DI_FLAGSEX_ALLOWEXCLUDEDDRVS
        params.FlagsEx &= ~static_cast<DWORD>(0x00002000);  // Sin limitarse a la clase del controlador equivocado.
        params.FlagsEx |= 0x20000000;                      // DI_FLAGSEX_RESTART_DEVICE_ONLY
        if (installed_only) params.FlagsEx |= 0x04000000;  // DI_FLAGSEX_INSTALLEDDRIVER
        if (!SetupDiSetDeviceInstallParamsW(set_, &info_, &params) || !SetupDiBuildDriverInfoList(set_, &info_, SPDIT_COMPATDRIVER)) return {};
        std::vector<Choice> list;
        for (DWORD index = 0;; ++index) {
            Choice choice;
            choice.native.cbSize = sizeof(choice.native);
            if (!SetupDiEnumDriverInfoW(set_, &info_, SPDIT_COMPATDRIVER, index, &choice.native)) break;
            DWORD size = 0;
            SetupDiGetDriverInfoDetailW(set_, &info_, &choice.native, nullptr, 0, &size);
            std::vector<BYTE> buffer(std::max<std::size_t>(size, sizeof(SP_DRVINFO_DETAIL_DATA_W)));
            auto& detail = *reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buffer.data());
            detail.cbSize = sizeof(detail);
            if (!SetupDiGetDriverInfoDetailW(set_, &info_, &choice.native, &detail, static_cast<DWORD>(buffer.size()), nullptr)) continue;
            choice.inf = detail.InfFileName;
            choice.section = detail.SectionName;
            choice.provider = choice.native.ProviderName;
            choice.version = choice.native.DriverVersion;
            list.push_back(std::move(choice));
        }
        return list;
    }

    /// Solo con una opción que haya dado este mismo objeto.
    bool install(Choice& choice, bool& reboot) {
        using Install = BOOL(WINAPI*)(HWND, HDEVINFO, PSP_DEVINFO_DATA, PSP_DRVINFO_DATA_W, DWORD, PBOOL);
        const HMODULE library = LoadLibraryExW(L"newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto run = library ? reinterpret_cast<Install>(reinterpret_cast<void*>(GetProcAddress(library, "DiInstallDevice"))) : nullptr;
        BOOL needs = FALSE;
        const bool done = run && run(nullptr, set_, &info_, &choice.native, 0, &needs);
        reboot = needs;
        return done;
    }

private:
    std::vector<wchar_t> property(DWORD which) {
        DWORD size = 0;
        SetupDiGetDeviceRegistryPropertyW(set_, &info_, which, nullptr, nullptr, 0, &size);
        if (!size) return {};
        std::vector<wchar_t> data(size / sizeof(wchar_t) + 2);
        if (!SetupDiGetDeviceRegistryPropertyW(set_, &info_, which, nullptr, reinterpret_cast<BYTE*>(data.data()), size, nullptr)) return {};
        return data;
    }

    HDEVINFO set_;
    SP_DEVINFO_DATA info_{};
    bool open_ = false;
};

/// El de Apple más nuevo; si no está, el genérico de Windows, que cumple lo mismo.
std::optional<Choice> best(const std::vector<Choice>& choices) {
    std::optional<Choice> found;
    for (const auto& choice : choices)
        if (choice.from_apple() && (!found || choice.version > found->version)) found = choice;
    for (const auto& choice : choices)
        if (!found && choice.from_windows()) found = choice;
    return found;
}

std::vector<std::wstring> connected_devices() {
    std::vector<std::wstring> found;
    const HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return found;
    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD index = 0; SetupDiEnumDeviceInfo(set, index, &info); ++index) {
        wchar_t id[MAX_DEVICE_ID_LEN]{};
        if (SetupDiGetDeviceInstanceIdW(set, &info, id, MAX_DEVICE_ID_LEN, nullptr) && is_apple_device(id)) found.emplace_back(id);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

class Service {
public:
    Service(const wchar_t* name, DWORD access) : manager_(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (manager_) handle_ = OpenServiceW(manager_, name, access);
    }
    ~Service() {
        if (handle_) CloseServiceHandle(handle_);
        if (manager_) CloseServiceHandle(manager_);
    }
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    bool exists() const { return handle_ != nullptr; }
    bool running() const {
        SERVICE_STATUS status{};
        return handle_ && QueryServiceStatus(handle_, &status) && status.dwCurrentState == SERVICE_RUNNING;
    }
    void start() const {
        if (handle_) StartServiceW(handle_, 0, nullptr);
    }
    bool stopped() const {
        SERVICE_STATUS status{};
        return handle_ && QueryServiceStatus(handle_, &status) && status.dwCurrentState == SERVICE_STOPPED;
    }
    void stop() const {
        SERVICE_STATUS status{};
        if (handle_) ControlService(handle_, SERVICE_CONTROL_STOP, &status);
    }

private:
    SC_HANDLE manager_ = nullptr;
    SC_HANDLE handle_ = nullptr;
};

constexpr const wchar_t* AppleServices[]{L"Apple Mobile Device Service", L"AppleMobileDeviceService"};

bool has_apple_support() {
    for (const auto* name : AppleServices)
        if (Service(name, SERVICE_QUERY_STATUS).exists()) return true;
    return false;
}

bool exists(const std::wstring& file) { return GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool has_reader() {
    return Service(Filter, SERVICE_QUERY_STATUS).exists() && exists(system_path(L"\\drivers\\libusb0.sys")) && exists(system_path(L"\\libusb0.dll"));
}

/// Abre un archivo sin dejar que nadie lo cambie y comprueba que es exactamente el esperado.
class CheckedFile {
public:
    CheckedFile(const std::wstring& path, const char* sha256)
        : handle_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {
        valid_ = handle_ != INVALID_HANDLE_VALUE && digest() == sha256;
    }
    ~CheckedFile() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    CheckedFile(const CheckedFile&) = delete;
    CheckedFile& operator=(const CheckedFile&) = delete;
    bool valid() const { return valid_; }

private:
    std::string digest() const {
        HCRYPTPROV provider = 0;
        HCRYPTHASH hash = 0;
        std::string text;
        if (!CryptAcquireContextW(&provider, nullptr, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) return text;
        if (CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
            std::vector<BYTE> buffer(1 << 20);
            DWORD read = 0;
            bool good = true;
            while ((good = ReadFile(handle_, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) && read)
                if (!(good = CryptHashData(hash, buffer.data(), read, 0))) break;
            BYTE bytes[32]{};
            DWORD size = sizeof(bytes);
            if (good && CryptGetHashParam(hash, HP_HASHVAL, bytes, &size, 0)) {
                constexpr char Digits[] = "0123456789abcdef";
                for (const BYTE byte : bytes) (text += Digits[byte >> 4]) += Digits[byte & 15];
            }
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(provider, 0);
        return text;
    }

    HANDLE handle_;
    bool valid_ = false;
};

template <typename Condition>
bool wait_until(Condition condition, DWORD ms = SettleMs) {
    for (const auto deadline = GetTickCount64() + ms;;) {
        if (condition()) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(250);
    }
}

/// Instala el paquete de Apple tal como lo firmó Apple.
Outcome install_apple(const std::wstring& package) {
    const CheckedFile file(package, files::AppleSupport);
    if (!file.valid() || package.find(L'"') != std::wstring::npos) return AppleFailed;
    const auto program = system_path(L"\\msiexec.exe");
    std::wstring command = L"\"" + program + L"\" /i \"" + package + L"\" /qn /norestart";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) return AppleFailed;
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    note(L"soporte de Apple: " + std::to_wstring(code));
    if (code == ERROR_SUCCESS_REBOOT_REQUIRED || code == ERROR_SUCCESS_REBOOT_INITIATED) return NeedsRestart;
    return code == 0 ? Ready : AppleFailed;
}

void start_apple() {
    for (const auto* name : AppleServices) {
        const Service service(name, SERVICE_QUERY_STATUS | SERVICE_START);
        if (service.exists() && !service.running()) service.start();
    }
}

/// El servicio de Apple tiene abierto el aparato y no deja que Windows lo reinicie. Se detiene un momento
/// y vuelve a arrancar siempre, salga como salga.
class ApplePause {
public:
    ApplePause() {
        for (const auto* name : AppleServices) {
            const Service service(name, SERVICE_QUERY_STATUS | SERVICE_STOP);
            if (!service.running()) continue;
            service.stop();
            if (!wait_until([&] { return service.stopped(); })) note(L"el servicio de Apple no se detuvo");
        }
    }
    ~ApplePause() { start_apple(); }
    ApplePause(const ApplePause&) = delete;
    ApplePause& operator=(const ApplePause&) = delete;
};

/// Apple ya tiene el aparato en su lista. Que Windows lo dé por iniciado no basta.
bool apple_sees(const std::wstring& id) {
    const auto wanted = utf8(id.substr(id.find_last_of(L'\\') + 1));
    auto list = usbmux::Line(ApplePort).ask_service(usbmux::document(usbmux::text("MessageType", "ListDevices") + usbmux::text("ProgName", "RYVO")));
    std::erase(list, '-');
    const auto found = std::search(list.begin(), list.end(), wanted.begin(), wanted.end(),
        [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    return !wanted.empty() && found != list.end();
}

/// Apple guarda el permiso «Confiar» en un archivo nuevo y con él reemplaza el anterior. Si el anterior lo creó
/// un administrador, su servicio no puede, y el aparato pregunta una y otra vez. Solo se toca el de este aparato.
void allow_saving_trust(const std::wstring& id) {
    wchar_t data[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, SHGFP_TYPE_CURRENT, data))) return;
    const auto serial = id.substr(id.find_last_of(L'\\') + 1);
    for (const auto& name : {serial, serial.size() == 24 ? serial.substr(0, 8) + L"-" + serial.substr(8) : std::wstring{}}) {
        if (name.empty()) continue;
        const auto path = std::wstring(data) + L"\\Apple\\Lockdown\\" + name + L".plist";
        if (!exists(path) || !exists(path + L".tmp")) continue;
        const HANDLE file = CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            note_error(L"no se pudo abrir el permiso guardado");
            continue;
        }
        // En esa carpeta puede escribir cualquiera: que sea un archivo de verdad y no un enlace a otro.
        BY_HANDLE_FILE_INFORMATION info{};
        const bool plain = GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 1 &&
            !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY));
        BYTE sid[SECURITY_MAX_SID_SIZE];
        DWORD size = sizeof(sid);
        PACL before = nullptr, after = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (plain && CreateWellKnownSid(WinLocalServiceSid, nullptr, sid, &size) &&
            GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &before, nullptr, &descriptor) == ERROR_SUCCESS) {
            EXPLICIT_ACCESSW rule{};
            rule.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
            rule.grfAccessMode = GRANT_ACCESS;
            rule.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            rule.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
            const bool done = SetEntriesInAclW(1, &rule, before, &after) == ERROR_SUCCESS &&
                SetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, after, nullptr) == ERROR_SUCCESS;
            note(done ? L"Apple ya puede guardar el permiso de este aparato" : L"no se pudo cambiar el acceso al permiso guardado");
        }
        if (after) LocalFree(after);
        if (descriptor) LocalFree(descriptor);
        CloseHandle(file);
    }
}

/// Le devuelve a este aparato el controlador de Apple.
Outcome restore_parent(const std::wstring& id) {
    std::optional<Choice> before;
    {
        Device device(id);
        if (device.open()) {
            const auto installed = device.choices(true);
            if (!installed.empty()) before = installed.front();
        }
    }
    Device device(id);
    if (!device.open()) return Disconnected;
    note(L"controlador anterior: " + device.service() + L" " + (before ? before->file() + L" " + before->section : L"(ninguno)"));
    auto chosen = best(device.choices(false));
    if (!chosen) return NoDriver;
    note(L"controlador nuevo: " + chosen->file() + L" " + chosen->section);
    bool reboot = false;
    const bool installed = device.install(*chosen, reboot);
    if (!installed) note_error(L"no se pudo cambiar");
    if (installed && reboot) return NeedsRestart;
    if (installed && wait_until([&] {
            Device now(id);
            return now.open() && same(now.service(), L"usbccgp") && now.started();
        })) return Ready;
    if (!before) return Unfinished;
    // De nuevo desde cero: la lista anterior ya no sirve.
    Device again(id);
    if (!again.open()) return Unfinished;
    for (auto& choice : again.choices(false)) {
        if (!same(choice.inf, before->inf) || !same(choice.section, before->section)) continue;
        const bool back = again.install(choice, reboot);
        note(back ? L"se devolvió el anterior" : L"no se pudo devolver el anterior");
        return back ? Restored : Unfinished;
    }
    return Unfinished;
}

/// Deja libusb0 en Windows. Si ya está, aunque sea otra versión, no la toca: otro programa puede usarla.
bool install_reader() {
    if (has_reader()) return true;
    const auto folder = own_folder();
    const CheckedFile driver(folder + L"libusb0.sys", files::Driver);
    const CheckedFile library(folder + L"libusb0.dll", files::Library);
    if (!driver.valid() || !library.valid()) {
        note(L"los archivos de libusb0 no son los esperados");
        return false;
    }
    const auto place = [](const std::wstring& from, const std::wstring& to) {
        return exists(to) || CopyFileW(from.c_str(), to.c_str(), TRUE);
    };
    if (!place(folder + L"libusb0.sys", system_path(L"\\drivers\\libusb0.sys")) || !place(folder + L"libusb0.dll", system_path(L"\\libusb0.dll"))) {
        note_error(L"no se pudo copiar libusb0");
        return false;
    }
    if (!Service(Filter, SERVICE_QUERY_STATUS).exists()) {
        const SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
        const SC_HANDLE service = manager
            ? CreateServiceW(manager, Filter, L"libusb-win32 - Kernel Driver", SERVICE_QUERY_STATUS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
                  SERVICE_ERROR_NORMAL, L"system32\\drivers\\libusb0.sys", nullptr, nullptr, nullptr, nullptr, nullptr)
            : nullptr;
        if (!service) note_error(L"no se pudo registrar libusb0");
        else CloseServiceHandle(service);
        if (manager) CloseServiceHandle(manager);
        if (!service) return false;
    }
    note(L"libusb0 instalado");
    return true;
}

/// Un filtro que Windows no puede cargar deja al aparato sin funcionar. Por eso primero se comprueba que carga.
bool reader_loads() {
    const Service service(Filter, SERVICE_QUERY_STATUS | SERVICE_START);
    if (!service.exists()) return false;
    if (service.running()) return true;
    service.start();
    const auto error = GetLastError();
    if (wait_until([&] { return service.running(); })) return true;
    note(L"Windows no cargó libusb0: error " + std::to_wstring(error));
    return false;
}

Outcome add_filter(const std::wstring& id) {
    if (!install_reader() || !reader_loads()) return NoFilter;
    Device device(id);
    if (!device.open()) return Disconnected;
    const auto before = device.filters();
    auto after = before;
    if (!device.has_filter()) after.emplace_back(Filter);
    if (!device.remove_value(NotFilter) || !device.set_filters(after)) {
        note_error(L"no se pudo sumar el filtro");
        return NoFilter;
    }
    note(L"filtro sumado");
    // Si no se deja reiniciar, empieza a funcionar al reconectar el cable.
    if (!device.restart()) return Ready;
    if (wait_until([&] {
            Device now(id);
            return now.open() && now.started();
        })) return Ready;
    Device again(id);
    std::erase_if(after, [](const std::wstring& name) { return same(name, Filter); });
    if (!again.open() || !again.set_filters(after)) return Unfinished;
    again.restart();
    note(L"el aparato no volvió y se quitó el filtro");
    return NoFilter;
}

/// Los cambios en Windows, con el servicio de Apple detenido. Al terminar vuelve a arrancar.
Outcome change(const std::wstring& id) {
    const ApplePause pause;
    allow_saving_trust(id);
    std::wstring service;
    {
        Device device(id);
        if (!device.open()) return Disconnected;
        service = device.service();
    }
    if (!same(service, L"usbccgp")) {
        if (const auto parent = restore_parent(id); parent != Ready) return parent;
    }
    // También si el filtro ya estaba: quien lo pide es porque algo no funciona, y reiniciar el aparato lo ordena.
    return add_filter(id);
}

Outcome prepare(const std::wstring& id, const std::wstring& package) {
    if (!is_apple_device(id)) return Rejected;
    const HANDLE turn = CreateMutexW(nullptr, TRUE, L"Global\\RYVO.Controlador");
    if (!turn || GetLastError() == ERROR_ALREADY_EXISTS) return Busy;
    note(std::wstring(L"preparar un ") + (*kind_of(id) == 'i' ? std::wstring(kind_of(id), kind_of(id) + std::strlen(kind_of(id))) : L"aparato"));
    if (!package.empty() && !has_apple_support()) {
        if (const auto apple = install_apple(package); apple != Ready) return apple;
    }
    if (const auto result = change(id); result != Ready) return result;
    // Que Windows lo dé por iniciado no basta: a veces Apple no lo ve hasta que se reconecta.
    for (int left = Reconnections;; --left) {
        if (wait_until([&] { return apple_sees(id); }, SeenMs)) return Ready;
        if (left == 0) return NotSeen;
        Device device(id);
        note(device.open() && device.reconnect() ? L"Apple no lo ve: se reconectó" : L"Apple no lo ve y no se pudo reconectar");
    }
}

std::wstring quoted(const std::wstring& text) { return L"\"" + text + L"\""; }

/// Abre este mismo programa como administrador y espera a que termine.
int ask(const std::wstring& id, const std::wstring& package) {
    if (!is_apple_device(id) || package.find(L'"') != std::wstring::npos) return Rejected;
    const auto program = own_path();
    const auto arguments = L"preparar " + quoted(id) + (package.empty() ? L"" : L" " + quoted(package));
    SHELLEXECUTEINFOW order{};
    order.cbSize = sizeof(order);
    order.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    order.lpVerb = L"runas";
    order.lpFile = program.c_str();
    order.lpParameters = arguments.c_str();
    order.nShow = SW_HIDE;
    if (!ShellExecuteExW(&order) || !order.hProcess) return GetLastError() == ERROR_CANCELLED ? Cancelled : Rejected;
    WaitForSingleObject(order.hProcess, INFINITE);
    DWORD code = Rejected;
    GetExitCodeProcess(order.hProcess, &code);
    CloseHandle(order.hProcess);
    return static_cast<int>(code);
}

void inspect() {
    std::string out = std::string(R"({"apple":)") + (has_apple_support() ? "true" : "false") + R"(,"reader":)" + (has_reader() ? "true" : "false") + R"(,"devices":[)";
    bool first = true;
    for (const auto& id : connected_devices()) {
        Device device(id);
        if (!device.open()) continue;
        const auto choices = device.choices(false);
        const auto chosen = best(choices);
        const bool ready = same(device.service(), L"usbccgp") && device.started() && device.filter_works();
        out += first ? "{" : ",{";
        first = false;
        out += R"("id":)" + json(id) + R"(,"kind":")" + kind_of(id) + R"(","ready":)" + (ready ? "true" : "false") + R"(,"service":)" + json(device.service()) +
            R"(,"filter":)" + (device.has_filter() ? "true" : "false") + R"(,"driver":)" + (chosen ? json(chosen->file()) : "null") + R"(,"offered":[)";
        for (std::size_t i = 0; i < choices.size(); ++i)
            out += (i ? "," : "") + json(choices[i].file() + L" | " + choices[i].provider + L" | " + choices[i].section);
        out += "]}";
    }
    std::printf("%s]}\n", out.c_str());
}

}  // namespace

int wmain(int count, wchar_t** arguments) {
    const std::wstring order = count > 1 ? arguments[1] : L"";
    const std::wstring id = count > 2 ? arguments[2] : L"";
    const std::wstring package = count > 3 ? arguments[3] : L"";
    if (order == L"revisar" && count == 2) {
        inspect();
        return 0;
    }
    if (count < 3 || count > 4) return Rejected;
    if (order == L"pedir") return ask(id, package);
    if (order == L"preparar") {
        WSADATA sockets{};
        WSAStartup(MAKEWORD(2, 2), &sockets);
        const auto outcome = prepare(id, package);
        note(L"resultado: " + std::to_wstring(outcome));
        return outcome;
    }
    return Rejected;
}
