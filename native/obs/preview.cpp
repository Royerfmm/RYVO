// Complemento de OBS para RYVO: entrega al panel la imagen final del live y,
// para los subtítulos, el sonido del micrófono.
//
// Copia en la GPU una versión reducida de cada cuadro y la envía por una tubería local
// (\\.\pipe\RyvoPreview). Solo trabaja mientras el panel está conectado, y nunca
// hace esperar a OBS: si el panel se atrasa, se saltan cuadros de la vista previa.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include <media-io/audio-resampler.h>
#include <obs-module.h>
#include <util/platform.h>

OBS_DECLARE_MODULE()

namespace {

// El panel lee exactamente este formato. Debe coincidir con src/core/obs/preview-stream.ts.
constexpr wchar_t PipeName[] = L"\\\\.\\pipe\\RyvoPreview";
constexpr std::uint32_t LongSide = 960;
/// 30 cuadros por segundo, con margen para que no se salte uno por milésimas.
constexpr std::uint64_t FrameNs = 1'000'000'000ULL / 30 - 4'000'000ULL;
constexpr int Stages = 2;

struct Header {
    char magic[4];
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t bytes;
};
static_assert(sizeof(Header) == 16);

std::atomic_bool connected{false};
std::atomic_bool stopping{false};
std::mutex frame_mutex;
std::condition_variable frame_ready;
std::vector<std::uint8_t> pending;  // Cabecera y píxeles RGBA, listos para enviar.
HANDLE sender = nullptr;

// Solo se tocan en el hilo de video de OBS.
gs_texrender_t* target = nullptr;
gs_stagesurf_t* stages[Stages]{};
bool staged[Stages]{};
int next_stage = 0;
std::uint32_t width = 0, height = 0;
std::uint64_t last_frame_ns = 0;

void release_surfaces() {
    for (int i = 0; i < Stages; ++i) {
        if (stages[i]) gs_stagesurface_destroy(stages[i]);
        stages[i] = nullptr;
        staged[i] = false;
    }
    if (target) gs_texrender_destroy(target);
    target = nullptr;
    width = height = 0;
}

bool prepare_surfaces(std::uint32_t wanted_width, std::uint32_t wanted_height) {
    if (target && width == wanted_width && height == wanted_height) return true;
    release_surfaces();
    target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
    bool complete = target != nullptr;
    for (auto& stage : stages) {
        stage = gs_stagesurface_create(wanted_width, wanted_height, GS_RGBA);
        complete = complete && stage;
    }
    if (!complete) {
        release_surfaces();
        return false;
    }
    width = wanted_width;
    height = wanted_height;
    return true;
}

void publish(gs_stagesurf_t* stage) {
    std::uint8_t* pixels = nullptr;
    std::uint32_t stride = 0;
    if (!gs_stagesurface_map(stage, &pixels, &stride)) return;
    const std::uint32_t row = width * 4;
    const Header header{{'R', 'Y', 'V', 'O'}, width, height, row * height};
    {
        std::scoped_lock lock(frame_mutex);
        pending.resize(sizeof(header) + header.bytes);
        std::memcpy(pending.data(), &header, sizeof(header));
        for (std::uint32_t y = 0; y < height; ++y)
            std::memcpy(pending.data() + sizeof(header) + std::size_t{y} * row, pixels + std::size_t{y} * stride, row);
    }
    gs_stagesurface_unmap(stage);
    frame_ready.notify_one();
}

/// OBS lo llama en su hilo de video después de componer cada cuadro.
void on_rendered(void*) {
    if (!connected.load(std::memory_order_acquire)) {
        if (target) release_surfaces();
        return;
    }
    const auto now = os_gettime_ns();
    if (now - last_frame_ns < FrameNs) return;
    obs_video_info video{};
    if (!obs_get_video_info(&video) || !video.base_width || !video.base_height) return;
    last_frame_ns = now;

    const double scale = std::min(1.0, static_cast<double>(LongSide) / std::max(video.base_width, video.base_height));
    if (!prepare_surfaces(static_cast<std::uint32_t>(video.base_width * scale), static_cast<std::uint32_t>(video.base_height * scale)))
        return;

    // La copia anterior ya terminó en la GPU: leerla ahora no detiene a OBS.
    if (staged[next_stage]) publish(stages[next_stage]);
    staged[next_stage] = false;

    gs_texrender_reset(target);
    if (!gs_texrender_begin(target, width, height)) return;
    vec4 black;
    vec4_set(&black, 0.0F, 0.0F, 0.0F, 1.0F);
    gs_clear(GS_CLEAR_COLOR, &black, 0.0F, 0);
    gs_ortho(0.0F, static_cast<float>(video.base_width), 0.0F, static_cast<float>(video.base_height), -100.0F, 100.0F);
    obs_render_main_texture_src_color_only();
    gs_texrender_end(target);
    gs_stage_texture(stages[next_stage], gs_texrender_get_texture(target));
    staged[next_stage] = true;
    next_stage = (next_stage + 1) % Stages;
}

bool send_all(HANDLE pipe, const void* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        DWORD written = 0;
        if (!WriteFile(pipe, static_cast<const std::uint8_t*>(data) + sent, static_cast<DWORD>(size - sent), &written, nullptr)) return false;
        sent += written;
    }
    return true;
}

/// Atiende a un panel a la vez. Si se va, espera al siguiente.
DWORD WINAPI send_frames(void*) {
    std::vector<std::uint8_t> frame;
    while (!stopping) {
        const HANDLE pipe = CreateNamedPipeW(PipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4 * 1024 * 1024, 0, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(500);
            continue;
        }
        if (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            {
                std::scoped_lock lock(frame_mutex);
                pending.clear();
            }
            connected.store(true, std::memory_order_release);
            while (!stopping) {
                {
                    std::unique_lock lock(frame_mutex);
                    frame_ready.wait(lock, [] { return stopping || !pending.empty(); });
                    frame.clear();
                    std::swap(frame, pending);
                }
                if (stopping || !send_all(pipe, frame.data(), frame.size())) break;
            }
            connected.store(false, std::memory_order_release);
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    return 0;
}

// ---- Micrófono: PCM de 16 bits, un canal, 16 kHz, sin cabecera. Lo lee src/core/subtitles/mic-stream.ts. ----

constexpr wchar_t MicPipeName[] = L"\\\\.\\pipe\\RyvoMic";
/// Debe coincidir con src/core/obs/obs-controller.ts.
constexpr char MicSource[] = "RYVO · Micrófono";
constexpr std::uint32_t MicRate = 16'000;
/// Si el panel se atrasa más que esto, se pierde sonido en lugar de acumular memoria.
constexpr std::size_t MaxWaitingSamples = MicRate * 4;

std::mutex mic_mutex;
std::condition_variable mic_ready;
std::vector<std::int16_t> mic_samples;
HANDLE mic_sender = nullptr;

/// OBS lo llama en el hilo de sonido con cada bloque del micrófono, ya con sus filtros.
void on_mic(void* param, obs_source_t*, const audio_data* audio, bool muted) {
    std::uint8_t* output[MAX_AV_PLANES]{};
    std::uint32_t frames = 0;
    std::uint64_t offset = 0;
    if (!audio_resampler_resample(static_cast<audio_resampler_t*>(param), output, &frames, &offset, audio->data, audio->frames)) return;
    {
        std::scoped_lock lock(mic_mutex);
        if (mic_samples.size() + frames > MaxWaitingSamples) return;
        // En silencio se envían ceros: así una frase a medias termina.
        if (muted || !output[0]) mic_samples.insert(mic_samples.end(), frames, 0);
        else {
            const auto* samples = reinterpret_cast<const std::int16_t*>(output[0]);
            mic_samples.insert(mic_samples.end(), samples, samples + frames);
        }
    }
    mic_ready.notify_one();
}

/// Envía el micrófono mientras el panel siga conectado. false: ya se fue.
bool stream_mic(HANDLE pipe) {
    obs_audio_info info{};
    obs_source_t* source = obs_get_audio_info(&info) ? obs_get_source_by_name(MicSource) : nullptr;
    const resample_info to{MicRate, AUDIO_FORMAT_16BIT, SPEAKERS_MONO};
    const resample_info from{info.samples_per_sec, AUDIO_FORMAT_FLOAT_PLANAR, info.speakers};
    audio_resampler_t* resampler = source ? audio_resampler_create(&to, &from) : nullptr;
    if (resampler) obs_source_add_audio_capture_callback(source, on_mic, resampler);

    bool open = true;
    std::vector<std::int16_t> chunk;
    while (open && !stopping) {
        {
            std::unique_lock lock(mic_mutex);
            mic_ready.wait_for(lock, std::chrono::milliseconds(500), [] { return stopping || !mic_samples.empty(); });
            chunk.clear();
            std::swap(chunk, mic_samples);
        }
        if (stopping) break;
        // Sin sonido no se notaría que el panel se fue, así que se envía un poco de silencio.
        if (chunk.empty()) chunk.assign(MicRate / 100, 0);
        open = send_all(pipe, chunk.data(), chunk.size() * sizeof(std::int16_t));
        // El micrófono todavía no existe, o se quitó: se vuelve a buscar.
        if (!resampler || obs_source_removed(source)) break;
    }
    if (resampler) {
        obs_source_remove_audio_capture_callback(source, on_mic, resampler);
        audio_resampler_destroy(resampler);
    }
    if (source) obs_source_release(source);
    return open;
}

DWORD WINAPI send_mic(void*) {
    while (!stopping) {
        const HANDLE pipe = CreateNamedPipeW(MicPipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, MicRate * 2, 0, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(500);
            continue;
        }
        if (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            {
                std::scoped_lock lock(mic_mutex);
                mic_samples.clear();
            }
            while (!stopping && stream_mic(pipe)) {}
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    return 0;
}

/// El hilo puede estar esperando un panel o una escritura: se interrumpe hasta que salga.
void finish(HANDLE thread) {
    if (!thread) return;
    while (WaitForSingleObject(thread, 50) == WAIT_TIMEOUT) CancelSynchronousIo(thread);
    CloseHandle(thread);
}

}  // namespace

const char* obs_module_name(void) { return "RYVO"; }
const char* obs_module_description(void) { return "Vista previa y micrófono para el panel de RYVO"; }

bool obs_module_load(void) {
    sender = CreateThread(nullptr, 0, send_frames, nullptr, 0, nullptr);
    if (!sender) return false;
    mic_sender = CreateThread(nullptr, 0, send_mic, nullptr, 0, nullptr);
    obs_add_main_rendered_callback(on_rendered, nullptr);
    return true;
}

void obs_module_unload(void) {
    obs_remove_main_rendered_callback(on_rendered, nullptr);
    {
        // Con los candados tomados, los hilos no pueden perderse el aviso justo antes de dormirse.
        std::scoped_lock lock(frame_mutex, mic_mutex);
        stopping = true;
    }
    frame_ready.notify_all();
    mic_ready.notify_all();
    finish(sender);
    finish(mic_sender);
    obs_enter_graphics();
    release_surfaces();
    obs_leave_graphics();
}
