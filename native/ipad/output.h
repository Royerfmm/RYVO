// El motor de Mirract siempre abre la salida predeterminada de Windows. Dentro de este proceso, y solo
// en él, esa pregunta se contesta con la salida que eligió la persona. No cambia nada en Windows.
//
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <mmdeviceapi.h>

#include <mutex>
#include <string>

namespace output {

inline std::mutex mutex;
inline std::wstring chosen;

using GetDefault = HRESULT(STDMETHODCALLTYPE*)(IMMDeviceEnumerator*, EDataFlow, ERole, IMMDevice**);
inline GetDefault original{};

/// Si la salida elegida no está conectada, se usa la predeterminada: mejor eso que quedarse sin sonido.
inline HRESULT STDMETHODCALLTYPE get_default(IMMDeviceEnumerator* self, EDataFlow flow, ERole role, IMMDevice** device) {
    std::wstring id;
    {
        std::scoped_lock lock(mutex);
        id = chosen;
    }
    if (flow == eRender && device && !id.empty() && SUCCEEDED(self->GetDevice(id.c_str(), device))) {
        DWORD state = 0;
        if (SUCCEEDED((*device)->GetState(&state)) && state == DEVICE_STATE_ACTIVE) return S_OK;
        (*device)->Release();
        *device = nullptr;
    }
    return original(self, flow, role, device);
}

/// Posición de GetDefaultAudioEndpoint: tres de IUnknown y EnumAudioEndpoints van antes.
inline constexpr std::size_t Slot = 4;

/// La tabla es la misma para todos los enumeradores del proceso, así que basta con cambiarla una vez.
inline bool install() {
    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(&enumerator)))) return false;
    void** table = *reinterpret_cast<void***>(enumerator);
    DWORD before = 0;
    const bool open = VirtualProtect(&table[Slot], sizeof(void*), PAGE_READWRITE, &before);
    if (open) {
        original = reinterpret_cast<GetDefault>(table[Slot]);
        table[Slot] = reinterpret_cast<void*>(&get_default);
        VirtualProtect(&table[Slot], sizeof(void*), before, &before);
    }
    // El enumerador queda vivo: así la biblioteca que contiene la tabla no se descarga.
    return open;
}

/// Devuelve si cambió.
inline bool choose(const std::string& id) {
    std::wstring wide(id.begin(), id.end());
    std::scoped_lock lock(mutex);
    if (wide == chosen) return false;
    chosen = std::move(wide);
    return true;
}

}  // namespace output
