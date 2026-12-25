// Puente entre RYVO y el motor de Mirract (iPhoneMirror.Core.dll).
//
// Muestra el iPad en una ventana sin bordes, fuera de la pantalla, para que OBS la
// capture sin que la persona la vea, y reproduce su sonido. Si lo pide, abre otra
// ventana normal con la misma imagen. Informa su estado por stdout, un JSON por línea.
// Termina cuando se cierra stdin: así devuelve el iPad a su modo normal aunque
// RYVO se cierre de golpe.
//
// SPDX-License-Identifier: GPL-3.0-only

#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "iPhoneMirror/CoreApi.h"
#include "output.h"
#include "trust.h"

using namespace iPhoneMirror;

// En portátiles con dos tarjetas, usa la misma que OBS: pasar cada cuadro de una a otra lo atrasa.
extern "C" {
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 1;
}

namespace {

// OBS busca exactamente estos nombres. Deben coincidir con src/core/device/ipad-bridge.ts.
constexpr wchar_t WindowClass[] = L"RyvoIPad";
constexpr wchar_t WindowTitle[] = L"RYVO iPad";
/// La que abre la persona para mirar. OBS nunca la captura: tiene otra clase.
constexpr wchar_t ViewerClass[] = L"RyvoIPadVista";
constexpr wchar_t ViewerTitle[] = L"iPad";
constexpr int LongSide = 1440;
constexpr DWORD SearchMs = 1500;
constexpr DWORD StatusMs = 250;
constexpr ULONGLONG RateMs = 1000;
constexpr int PatientSearches = 5;
/// Cada intento reconecta el aparato. Tras dos sin imagen, se espera a que la persona cambie el cable.
constexpr int MaxFailures = 2;
constexpr std::uint32_t MaxDevices = 16;
constexpr std::uint32_t AirPlayMode = 1;

/// Cómo quiere ver el iPad la persona. Llega por stdin: «view landscape», «view flipped» o «view portrait».
/// El motor entrega siempre la imagen de pie, porque no sabe hacia dónde está girado el iPad.
enum class View { Landscape, Flipped, Portrait };
std::atomic<View> wanted_view{View::Landscape};
/// «audio <id>» elige por dónde suena; vacío, la predeterminada. El motor abre la salida al conectar,
/// así que con el iPad ya conectado hay que empezar la sesión de nuevo.
std::atomic<bool> restart_session{false};
/// «window on» y «window off»: la persona quiere ver el iPad también en una ventana aparte.
std::atomic<bool> wants_viewer{false};

struct Core {
    HMODULE module{};
    decltype(&im_initialize) initialize{};
    decltype(&im_shutdown) shutdown{};
    decltype(&im_api_version) api_version{};
    decltype(&im_refresh_devices_ex) refresh_devices{};
    decltype(&im_is_libusb0_device_available) driver_available{};
    decltype(&im_session_create) session_create{};
    decltype(&im_session_stop) session_stop{};
    decltype(&im_session_destroy) session_destroy{};
    decltype(&im_session_get_status) session_status{};
    decltype(&im_session_attach_preview) session_attach{};
    decltype(&im_session_detach_preview) session_detach{};
    decltype(&im_session_set_window_rotation) set_rotation{};
    decltype(&im_session_set_corner_profile) set_corners{};

    template <typename T>
    bool bind(T& target, const char* name) {
        target = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(module, name)));
        return target != nullptr;
    }

    bool load() {
        std::vector<wchar_t> path(32768);
        const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0 || length >= path.size()) return false;
        std::wstring file(path.data(), length);
        file.resize(file.find_last_of(L'\\') + 1);
        file += L"iPhoneMirror.Core.dll";
        module = LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module && bind(initialize, "im_initialize") && bind(shutdown, "im_shutdown") &&
            bind(api_version, "im_api_version") && bind(refresh_devices, "im_refresh_devices_ex") &&
            bind(driver_available, "im_is_libusb0_device_available") && bind(session_create, "im_session_create") &&
            bind(session_stop, "im_session_stop") && bind(session_destroy, "im_session_destroy") &&
            bind(session_status, "im_session_get_status") && bind(session_attach, "im_session_attach_preview") &&
            bind(session_detach, "im_session_detach_preview") && bind(set_rotation, "im_session_set_window_rotation") &&
            bind(set_corners, "im_session_set_corner_profile");
    }
};

std::string json_text(const wchar_t* text) {
    std::string utf8(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), static_cast<int>(utf8.size()), nullptr, nullptr);
    std::string quoted = "\"";
    for (const char c : utf8) {
        if (c == '\0') break;
        if (c == '"' || c == '\\') quoted += '\\';
        quoted += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    return quoted + '"';
}

/// Escribe el estado solo cuando cambia.
void report(const std::string& line) {
    static std::string last;
    if (line == last) return;
    last = line;
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

/// A la izquierda de todos los monitores: Windows la sigue dibujando y OBS la captura, pero nadie la ve.
POINT hidden_place(int width) {
    return {GetSystemMetrics(SM_XVIRTUALSCREEN) - width - 64, GetSystemMetrics(SM_YVIRTUALSCREEN)};
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CLOSE:
        return 0;  // Solo RYVO decide cuándo terminar.
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_WINDOWPOSCHANGING: {
        // Siempre al fondo y fuera de la vista, aunque Windows la traiga al cambiar de monitor.
        auto& position = *reinterpret_cast<WINDOWPOS*>(lparam);
        position.hwndInsertAfter = HWND_BOTTOM;
        if (!(position.flags & SWP_NOMOVE)) {
            RECT area{};
            GetWindowRect(window, &area);
            const auto place = hidden_place(position.flags & SWP_NOSIZE ? area.right - area.left : position.cx);
            position.x = place.x;
            position.y = place.y;
        }
        return 0;
    }
    case WM_DISPLAYCHANGE:
        // La posición la pone WM_WINDOWPOSCHANGING.
        SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE);
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

LRESULT CALLBACK viewer_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CLOSE:
        // Se retira en la siguiente vuelta de la sesión; la app apaga la opción.
        wants_viewer = false;
        std::printf("%s\n", R"({"window":"closed"})");
        std::fflush(stdout);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

HWND create_window(HINSTANCE instance) {
    WNDCLASSEXW type{};
    type.cbSize = sizeof(type);
    type.lpfnWndProc = window_proc;
    type.hInstance = instance;
    type.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    type.lpszClassName = WindowClass;
    if (!RegisterClassExW(&type)) return nullptr;
    type.lpfnWndProc = viewer_proc;
    type.lpszClassName = ViewerClass;
    if (!RegisterClassExW(&type)) return nullptr;
    // Una ventana con dueño oculto no aparece en la barra de tareas y OBS sí la encuentra.
    const HWND owner = CreateWindowExW(0, WindowClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    return CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE, WindowClass, WindowTitle, WS_POPUP,
        hidden_place(LongSide).x, hidden_place(LongSide).y, LongSide, LongSide * 1640 / 2360, owner, nullptr, instance, nullptr);
}

/// La ventana que la persona puede mover, agrandar y cerrar. Empieza al 60 % de la que captura OBS.
HWND create_viewer(HINSTANCE instance, std::uint32_t width, std::uint32_t height) {
    const double scale = LongSide * 0.6 / std::max(width, height);
    RECT area{0, 0, static_cast<LONG>(width * scale + 0.5), static_cast<LONG>(height * scale + 0.5)};
    AdjustWindowRectEx(&area, WS_OVERLAPPEDWINDOW, FALSE, 0);
    return CreateWindowExW(0, ViewerClass, ViewerTitle, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
        area.right - area.left, area.bottom - area.top, nullptr, nullptr, instance, nullptr);
}

void fit_window(HWND window, std::uint32_t width, std::uint32_t height) {
    static std::uint32_t last_width = 0, last_height = 0;
    if (width == 0 || height == 0 || (width == last_width && height == last_height)) return;
    last_width = width;
    last_height = height;
    const double scale = static_cast<double>(LongSide) / std::max(width, height);
    SetWindowPos(window, HWND_BOTTOM, 0, 0, static_cast<int>(width * scale + 0.5), static_cast<int>(height * scale + 0.5),
        SWP_NOACTIVATE);
}

/// Cuartos de vuelta en el sentido del reloj. Tres dejan arriba el borde de la cámara del iPad.
std::int32_t turns_for(View view, std::uint32_t width, std::uint32_t height) {
    if (view == View::Portrait) return width > height ? 1 : 0;
    return (height > width ? 3 : 0) + (view == View::Flipped ? 2 : 0);
}

const char* failure_reason(CaptureFailureKind kind) {
    switch (kind) {
    case CaptureFailureKind::Driver: return "driver";
    case CaptureFailureKind::UsbConnection:
    case CaptureFailureKind::DeviceDisconnected: return "disconnected";
    case CaptureFailureKind::ExistingSession: return "busy";
    case CaptureFailureKind::NoVideoFrames:
    case CaptureFailureKind::Timeout: return "no-video";
    default: return "unknown";
    }
}

const char* create_reason(std::int32_t code) {
    switch (static_cast<Result>(code)) {
    case Result::DriverSafetyBlocked:
    case Result::TransportUnavailable:
    case Result::CaptureBackendUnavailable: return "driver";
    case Result::SessionAlreadyExists: return "busy";
    case Result::DeviceNotFound:
    case Result::UsbConfigurationNotReady: return "disconnected";
    default: return "unknown";
    }
}

void report_error(const char* reason, std::int32_t code) {
    report(std::string(R"({"state":"error","reason":")") + reason + R"(","code":)" + std::to_string(code) + "}");
}

/// Windows 11 frena los programas que no están a la vista; este debe ir siempre a toda velocidad.
void run_at_full_speed() {
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    // Controlar una opción sin activarla la deja apagada: ni ahorro de energía ni relojes lentos.
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

DWORD WINAPI watch_stdin(void* stop) {
    char buffer[64];
    DWORD read = 0;
    std::string pending;
    while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        pending.append(buffer, read);
        for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
            const auto line = pending.substr(0, end);
            pending.erase(0, end + 1);
            if (line == "view landscape") wanted_view = View::Landscape;
            else if (line == "view flipped") wanted_view = View::Flipped;
            else if (line == "view portrait") wanted_view = View::Portrait;
            else if (line == "window on") wants_viewer = true;
            else if (line == "window off") wants_viewer = false;
            else if (line.starts_with("audio ") && output::choose(line.substr(6))) restart_session = true;
        }
        if (pending.size() > 1024) pending.clear();
    }
    SetEvent(static_cast<HANDLE>(stop));
    return 0;
}

/// Atiende la ventana mientras espera. Devuelve true si hay que terminar.
bool wait(HANDLE stop, DWORD ms) {
    const auto deadline = GetTickCount64() + ms;
    for (;;) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        const auto now = GetTickCount64();
        if (now >= deadline) return WaitForSingleObject(stop, 0) == WAIT_OBJECT_0;
        const auto left = static_cast<DWORD>(deadline - now);
        if (MsgWaitForMultipleObjects(1, &stop, FALSE, left, QS_ALLINPUT) == WAIT_OBJECT_0) return true;
    }
}

/// Lo que Windows sabe del aparato conectado. El motor no distingue un iPad de un iPhone hasta poder leerlo.
struct UsbEntry {
    const char* kind = "";
    std::wstring service;
    bool filter = false;
};

UsbEntry usb_entry(const DeviceInfo& device) {
    constexpr struct { const wchar_t* product; const char* kind; } Known[]{{L"12AB", "iPad"}, {L"12A8", "iPhone"}};
    // En el registro, el número de serie va sin el guion.
    std::wstring serial = device.udid;
    std::erase(serial, L'-');
    for (const auto& [product, kind] : Known) {
        const auto key = std::wstring(L"SYSTEM\\CurrentControlSet\\Enum\\USB\\VID_05AC&PID_") + product + L"\\" + serial;
        wchar_t service[64]{};
        DWORD size = sizeof(service);
        HKEY found = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_QUERY_VALUE, &found) != ERROR_SUCCESS) continue;
        RegGetValueW(found, nullptr, L"Service", RRF_RT_REG_SZ, nullptr, service, &size);
        // Una lista de textos: termina con uno vacío.
        wchar_t filters[512]{};
        size = sizeof(filters) - 2 * sizeof(wchar_t);
        bool filter = false;
        if (RegGetValueW(found, nullptr, L"UpperFilters", RRF_RT_REG_MULTI_SZ, nullptr, filters, &size) == ERROR_SUCCESS)
            for (const wchar_t* name = filters; *name; name += std::wcslen(name) + 1) filter |= _wcsicmp(name, L"libusb0") == 0;
        // Resto de haber sido el controlador principal: con él, libusb0 no actúa como filtro y Apple deja de ver el aparato.
        if (RegGetValueW(found, L"Device Parameters", L"SurpriseRemovalOK", RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS) filter = false;
        RegCloseKey(found);
        return {kind, service, filter};
    }
    if (std::wcsncmp(device.product_type, L"iPad", 4) == 0) return {"iPad"};
    if (std::wcsncmp(device.product_type, L"iPhone", 6) == 0) return {"iPhone"};
    return {};
}

/// Controladores genéricos que otros programas ponen en lugar del de Apple. Con ellos, Apple no puede hablarle.
bool is_replacement(const std::wstring& service) {
    for (const auto* name : {L"libusb0", L"WinUSB", L"libusbK", L"libusbK0"})
        if (_wcsicmp(service.c_str(), name) == 0) return true;
    return false;
}

bool has_driver(const Core& core, const DeviceInfo& device) {
    // Mirarlo en el registro no toca el aparato; preguntarle al controlador, sí.
    if (const auto entry = usb_entry(device); *entry.kind && !entry.service.empty() && !entry.filter) return false;
    std::int32_t driver = 0;
    return core.driver_available(device.udid, &driver) != 0 || driver;
}

/// Lo que le falta a un aparato conectado para poder leerlo. Nulo si hay que darle unos segundos.
const char* need_of(const DeviceInfo& device, const UsbEntry& entry, int seen) {
    if (is_replacement(entry.service)) return "replaced";
    if (*entry.kind && !entry.service.empty() && !entry.filter) return "driver";
    if (device.state == ConnectionState::Ready) return entry.filter ? "replug" : "driver";
    // Recién conectado, Apple tarda un poco en verlo.
    if (device.state == ConnectionState::UsbPresentNoMux) return seen >= PatientSearches ? "apple" : nullptr;
    return device.pair_record_present ? "unlock" : "trust";
}

/// El aparato que no envió imagen, hasta que se desconecte.
struct Failures {
    std::wstring udid;
    int count = 0;
} failures;

/// Lo que falta para que el aparato deje ver su pantalla. Nulo si ya se le puede pedir.
const char* permission_of(const DeviceInfo& device) {
    switch (trust::ask(static_cast<std::uint16_t>(device.mux_port), device.device_id, device.udid)) {
    case trust::Answer::Untrusted: return trust::cannot_be_saved(device.udid) ? "pairing" : "trust";
    case trust::Answer::Locked: return "unlock";
    default: return failures.count >= MaxFailures && failures.udid == device.udid ? "silent" : nullptr;
    }
}

/// El primer iPad o iPhone que se pueda leer, aunque haya otro conectado. Mientras no haya, informa qué falta.
bool find_device(const Core& core, DeviceInfo& found) {
    static std::vector<DeviceInfo> devices(MaxDevices);
    for (auto& device : devices) {
        device = {};
        device.struct_size = sizeof(DeviceInfo);
        device.api_version = ApiVersion;
    }
    // La primera llamada busca los dispositivos y la segunda los copia.
    std::uint32_t count = 0;
    core.refresh_devices(nullptr, &count, 1);
    count = MaxDevices;
    if (core.refresh_devices(devices.data(), &count, 0) != 0) count = 0;
    static int unseen = 0;
    const DeviceInfo* waiting = nullptr;
    const DeviceInfo* no_driver = nullptr;
    const char* permission = nullptr;
    bool failed_present = false;
    for (std::uint32_t i = 0; i < std::min(count, MaxDevices); ++i) {
        if (!devices[i].usb_connected) continue;
        failed_present |= failures.udid == devices[i].udid;
        if (devices[i].udid[0] && devices[i].state == ConnectionState::Ready) {
            if (!has_driver(core, devices[i])) {
                no_driver = &devices[i];
            } else if (const char* missing = permission_of(devices[i])) {
                permission = missing;
                waiting = &devices[i];
            } else {
                found = devices[i];
                return true;
            }
        } else {
            waiting = &devices[i];
        }
    }
    if (!failed_present) failures = {};
    const DeviceInfo* blocked = no_driver ? no_driver : waiting;
    unseen = blocked && blocked->state == ConnectionState::UsbPresentNoMux ? unseen + 1 : 0;
    const auto entry = blocked ? usb_entry(*blocked) : UsbEntry{};
    const char* need = !blocked ? nullptr : blocked == waiting && permission && blocked->state == ConnectionState::Ready ? permission : need_of(*blocked, entry, unseen);
    if (need) report(std::string(R"({"state":"waiting","need":")") + need + R"(","kind":")" + entry.kind + "\"}");
    else report(R"({"state":"searching"})");
    return false;
}

/// Una sesión completa. Devuelve true si hay que terminar el programa.
bool mirror(const Core& core, HWND window, const DeviceInfo& device, HANDLE stop) {
    const auto name = json_text(device.name);
    report(R"({"state":"connecting","name":)" + name + "}");

    CaptureOptions options{};
    options.struct_size = sizeof(options);
    options.api_version = ApiVersion;
    options.play_audio = 1;
    options.audio_volume = 1.0F;
    options.reserved[2] = AirPlayMode;
    options.reserved[4] = 1;  // Color SDR, igual que Mirract.
    SessionHandle session = 0;
    restart_session = false;
    if (const auto code = core.session_create(device.udid, &options, &session); code != 0) {
        report_error(create_reason(code), code);
        return wait(stop, SearchMs * 2);
    }
    // El motor dibuja las esquinas redondas del aparato; aquí se quiere la pantalla completa.
    core.set_corners(session, 0.0F, 2.36F);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    core.session_attach(session, window);

    HWND viewer = nullptr;
    std::int32_t viewer_turns = 0;
    const auto close_viewer = [&] {
        if (!viewer) return;
        core.session_detach(session, viewer);
        DestroyWindow(viewer);
        viewer = nullptr;
    };
    bool finish = false;
    bool seen = false;
    int fps = 0;
    std::int32_t applied_turns = 0;
    ULONGLONG next_rate = 0;
    for (;;) {
        CaptureStatus status{};
        status.struct_size = sizeof(status);
        status.api_version = ApiVersion;
        if (core.session_status(session, &status) != 0) break;
        if (status.state == CaptureState::Error) {
            report_error(failure_reason(status.failure_kind), status.error_code);
            break;
        }
        if (status.state == CaptureState::Stopped) break;
        if (status.state == CaptureState::Streaming && status.video_frames > 0) {
            seen = true;
            const auto turns = turns_for(wanted_view, status.width, status.height);
            if (turns != applied_turns && core.set_rotation(session, window, turns) == 0) applied_turns = turns;
            const bool sideways = applied_turns % 2 != 0;
            const auto width = sideways ? status.height : status.width;
            const auto height = sideways ? status.width : status.height;
            fit_window(window, width, height);
            if (wants_viewer && !viewer && (viewer = create_viewer(GetModuleHandleW(nullptr), width, height))) {
                viewer_turns = 0;
                ShowWindow(viewer, SW_SHOWNOACTIVATE);
                core.session_attach(session, viewer);
            }
            if (viewer && turns != viewer_turns && core.set_rotation(session, viewer, turns) == 0) viewer_turns = turns;
            if (const auto now = GetTickCount64(); now >= next_rate) {
                next_rate = now + RateMs;
                fps = static_cast<int>(std::max(0.0, status.fps) + 0.5);
            }
            report(R"({"state":"live","name":)" + name + R"(,"width":)" + std::to_string(width) +
                R"(,"height":)" + std::to_string(height) + R"(,"fps":)" + std::to_string(fps) + "}");
        }
        if (!wants_viewer) close_viewer();
        if (restart_session) break;
        if ((finish = wait(stop, StatusMs))) break;
    }
    close_viewer();
    core.session_stop(session);
    core.session_destroy(session);
    ShowWindow(window, SW_HIDE);
    if (seen) failures = {};
    else if (!finish && !restart_session) failures = {device.udid, failures.udid == device.udid ? failures.count + 1 : 1};
    return finish || wait(stop, SearchMs * 2);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    run_at_full_speed();
    // Con el zoom de Windows, la ventana debe medir píxeles reales.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    output::install();
    WSADATA sockets{};
    WSAStartup(MAKEWORD(2, 2), &sockets);
    CloseHandle(CreateThread(nullptr, 0, watch_stdin, stop, 0, nullptr));

    Core core;
    if (!core.load() || core.api_version() != ApiVersion || core.initialize() != 0) {
        report_error("engine", static_cast<std::int32_t>(GetLastError()));
        return 1;
    }
    const HWND window = create_window(instance);
    if (!window) {
        report_error("engine", static_cast<std::int32_t>(GetLastError()));
        return 1;
    }
    for (;;) {
        DeviceInfo device{};
        const bool finish = find_device(core, device) ? mirror(core, window, device, stop) : wait(stop, SearchMs);
        if (finish) break;
    }
    core.shutdown();
    DestroyWindow(window);
    return 0;
}
