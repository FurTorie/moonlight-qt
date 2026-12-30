#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "microphone.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <Limelight.h>
#include <opus.h>
#include "SDL_compat.h"

#include <algorithm>
#include <cstring>
#include <memory>

using Microsoft::WRL::ComPtr;

namespace {
constexpr int SAMPLE_RATE = 48000;
// 20 ms: the shortest duration where Opus can embed error correction efficiently
constexpr UINT32 FRAME_SAMPLES = SAMPLE_RATE / 50;
constexpr int MAX_REOPENS = 10;

struct EncoderDeleter {
    void operator()(OpusEncoder* encoder) const { opus_encoder_destroy(encoder); }
};

struct HandleDeleter {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};

bool failed(const char* step, HRESULT hr)
{
    if (SUCCEEDED(hr)) {
        return false;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Microphone: %s failed: 0x%08lx", step, hr);
    return true;
}
}

Microphone::Microphone(std::function<void()> onFailed)
    : m_OnFailed(std::move(onFailed))
{
}

Microphone::~Microphone()
{
    stop();
}

bool Microphone::isSupportedByHost()
{
    return LiGetHostFeatureFlags() & LI_FF_CLIENT_MICROPHONE;
}

void Microphone::start()
{
    if (m_Running) {
        return;
    }
    stop();
    m_Running = true;
    m_Thread = std::thread(&Microphone::run, this);
}

void Microphone::stop()
{
    m_Running = false;
    if (m_Thread.joinable()) {
        m_Thread.join();
    }
}

void Microphone::run()
{
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // A headset that is plugged or unplugged ends the capture. Continue with the new default device.
    for (int attempt = 0; m_Running && attempt < MAX_REOPENS; attempt++) {
        if (capture()) {
            attempt = 0;
        }
        for (int i = 0; m_Running && i < 5; i++) {
            Sleep(100);
        }
    }

    if (com) {
        CoUninitialize();
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Microphone: stopped");
    if (m_Running.exchange(false)) {
        m_OnFailed();
    }
}

/// @return whether anything was captured
bool Microphone::capture()
{
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient2> client;
    ComPtr<IAudioCaptureClient> reader;
    if (failed("creating the enumerator", CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
        failed("finding a device", enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device)) ||
        failed("activating the device", device->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr, &client))) {
        return false;
    }

    // Lets Windows cancel the echo of the stream's own sound when the device supports it
    AudioClientProperties properties {};
    properties.cbSize = sizeof(properties);
    properties.eCategory = AudioCategory_Communications;
    client->SetClientProperties(&properties);

    WAVEFORMATEX format {};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 1;
    format.nSamplesPerSec = SAMPLE_RATE;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 2;
    format.nAvgBytesPerSec = SAMPLE_RATE * 2;
    std::unique_ptr<void, HandleDeleter> ready(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (failed("initializing the device",
               client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                  1000000, 0, &format, nullptr)) ||
        failed("setting the event", client->SetEventHandle(ready.get())) ||
        failed("getting the capture service", client->GetService(IID_PPV_ARGS(&reader)))) {
        return false;
    }

    int error = OPUS_OK;
    std::unique_ptr<OpusEncoder, EncoderDeleter> encoder(opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &error));
    if (!encoder || error != OPUS_OK) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Microphone: no Opus encoder: %d", error);
        return false;
    }
    opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(48000));
    opus_encoder_ctl(encoder.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    // Each packet carries a small copy of the previous one to repair Wi-Fi losses
    opus_encoder_ctl(encoder.get(), OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(encoder.get(), OPUS_SET_PACKET_LOSS_PERC(10));

    if (failed("starting the device", client->Start())) {
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Microphone: streaming started");

    bool captured = false;
    opus_int16 frame[FRAME_SAMPLES];
    UINT32 filled = 0;
    while (m_Running) {
        WaitForSingleObject(ready.get(), 200);
        UINT32 pending = 0;
        HRESULT hr;
        while (SUCCEEDED(hr = reader->GetNextPacketSize(&pending)) && pending != 0) {
            BYTE* data;
            UINT32 samples;
            DWORD flags;
            hr = reader->GetBuffer(&data, &samples, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                break;
            }
            for (UINT32 used = 0; used < samples;) {
                const UINT32 count = std::min(samples - used, FRAME_SAMPLES - filled);
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    memset(&frame[filled], 0, count * sizeof(frame[0]));
                }
                else {
                    memcpy(&frame[filled], data + used * sizeof(frame[0]), count * sizeof(frame[0]));
                }
                used += count;
                filled += count;
                if (filled == FRAME_SAMPLES) {
                    unsigned char packet[1275];
                    const auto length = opus_encode(encoder.get(), frame, FRAME_SAMPLES, packet, sizeof(packet));
                    if (length > 0) {
                        LiSendMicrophoneOpusData(packet, length);
                    }
                    filled = 0;
                    captured = true;
                }
            }
            reader->ReleaseBuffer(samples);
        }
        if (failed("reading", hr)) {
            break;
        }
    }
    client->Stop();
    return captured;
}
