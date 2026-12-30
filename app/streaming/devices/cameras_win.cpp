#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "cameras.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <strmif.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <Limelight.h>
#include "SDL_compat.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <cstdlib>
#include <mutex>
#include <vector>

using namespace Microsoft::WRL;

namespace {
constexpr UINT32 PREFERRED_WIDTH = 1280;
constexpr UINT32 PREFERRED_HEIGHT = 720;
constexpr UINT32 FPS = 30;
constexpr UINT32 BITRATE = 4000000;
constexpr LONGLONG SECOND = 10000000;
constexpr DWORD VIDEO_STREAM = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
constexpr int PICTURE_TIMEOUT_MS = 5000;
constexpr int CONNECT_TIMEOUT_MS = 5000;
constexpr DWORD SEND_TIMEOUT_MS = 5000;
// The host sends something every 2 seconds
constexpr DWORD SILENCE_TIMEOUT_MS = 10000;

#define RETURN_IF_FAILED(expression) \
    do { \
        const HRESULT hr_ = (expression); \
        if (FAILED(hr_)) { \
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Camera: 0x%08lx at line %d", hr_, __LINE__); \
            return hr_; \
        } \
    } while (0)

std::wstring getName(IMFActivate* device)
{
    WCHAR* text = nullptr;
    UINT32 length = 0;
    std::wstring name;
    if (SUCCEEDED(device->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &text, &length))) {
        name.assign(text, length);
        CoTaskMemFree(text);
    }
    std::transform(name.begin(), name.end(), name.begin(), towlower);
    return name;
}

/// Finds the cameras to offer as front and back. Most laptops only have the first one.
std::array<ComPtr<IMFActivate>, CameraProtocol::CAMERAS> findCameras()
{
    std::array<ComPtr<IMFActivate>, CameraProtocol::CAMERAS> cameras;
    ComPtr<IMFAttributes> attributes;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    if (FAILED(MFCreateAttributes(&attributes, 1)) ||
        FAILED(attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(MFEnumDeviceSources(attributes.Get(), &devices, &count))) {
        return cameras;
    }

    std::vector<ComPtr<IMFActivate>> others;
    for (UINT32 i = 0; i < count; i++) {
        ComPtr<IMFActivate> device;
        device.Attach(devices[i]);
        const auto name = getName(device.Get());
        // Webcams that this computer itself receives from another client
        if (name.rfind(L"artemis", 0) == 0 && SDL_getenv("ML_CAMERA_ALLOW_ARTEMIS") == nullptr) {
            continue;
        }
        const bool back = name.find(L"rear") != std::wstring::npos || name.find(L"back") != std::wstring::npos;
        if (back && !cameras[1]) {
            cameras[1] = device;
        }
        else {
            others.push_back(device);
        }
    }
    CoTaskMemFree(devices);

    for (const auto& device : others) {
        const auto free = std::find(cameras.begin(), cameras.end(), nullptr);
        if (free != cameras.end()) {
            *free = device;
        }
    }
    for (size_t i = 0; i < cameras.size(); i++) {
        if (cameras[i]) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Camera %d: %ls", (int)i, getName(cameras[i].Get()).c_str());
        }
    }
    return cameras;
}

/// Encodes NV12 pictures with the encoder that is part of Windows
class Encoder
{
public:
    HRESULT open(UINT32 width, UINT32 height)
    {
        RETURN_IF_FAILED(CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_Transform)));
        ComPtr<ICodecAPI> api;
        if (SUCCEEDED(m_Transform.As(&api))) {
            VARIANT value {};
            value.vt = VT_BOOL;
            value.boolVal = VARIANT_TRUE;
            api->SetValue(&CODECAPI_AVLowLatencyMode, &value);
            value.vt = VT_UI4;
            value.ulVal = 2 * FPS;
            api->SetValue(&CODECAPI_AVEncMPVGOPSize, &value);
        }
        ComPtr<IMFMediaType> output;
        ComPtr<IMFMediaType> input;
        RETURN_IF_FAILED(makeType(MFVideoFormat_H264, width, height, &output));
        RETURN_IF_FAILED(output->SetUINT32(MF_MT_AVG_BITRATE, BITRATE));
        RETURN_IF_FAILED(m_Transform->SetOutputType(0, output.Get(), 0));
        RETURN_IF_FAILED(makeType(MFVideoFormat_NV12, width, height, &input));
        RETURN_IF_FAILED(m_Transform->SetInputType(0, input.Get(), 0));
        RETURN_IF_FAILED(m_Transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        return m_Transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    }

    template<class Output>
    HRESULT encode(IMFSample* picture, const Output& output)
    {
        RETURN_IF_FAILED(m_Transform->ProcessInput(0, picture, 0));
        while (true) {
            MFT_OUTPUT_STREAM_INFO info {};
            RETURN_IF_FAILED(m_Transform->GetOutputStreamInfo(0, &info));
            ComPtr<IMFMediaBuffer> buffer;
            RETURN_IF_FAILED(MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 1024 * 1024), &buffer));
            ComPtr<IMFSample> sample;
            RETURN_IF_FAILED(MFCreateSample(&sample));
            RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));
            MFT_OUTPUT_DATA_BUFFER result {0, sample.Get(), 0, nullptr};
            DWORD status = 0;
            const auto hr = m_Transform->ProcessOutput(0, 1, &result, &status);
            if (result.pEvents) {
                result.pEvents->Release();
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                return S_OK;
            }
            RETURN_IF_FAILED(hr);
            BYTE* data;
            DWORD size;
            RETURN_IF_FAILED(buffer->Lock(&data, nullptr, &size));
            const bool sent = output(data, size);
            buffer->Unlock();
            if (!sent) {
                return E_ABORT;
            }
        }
    }

private:
    static HRESULT makeType(REFGUID subtype, UINT32 width, UINT32 height, IMFMediaType** out)
    {
        ComPtr<IMFMediaType> type;
        RETURN_IF_FAILED(MFCreateMediaType(&type));
        RETURN_IF_FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        RETURN_IF_FAILED(type->SetGUID(MF_MT_SUBTYPE, subtype));
        RETURN_IF_FAILED(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        RETURN_IF_FAILED(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height));
        RETURN_IF_FAILED(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, FPS, 1));
        return type.CopyTo(out);
    }

    ComPtr<IMFTransform> m_Transform;
};

/// Picks the format closest to 720p at 30 fps
HRESULT chooseFormat(IMFSourceReader* reader, UINT32& width, UINT32& height)
{
    ComPtr<IMFMediaType> best;
    UINT64 bestScore = UINT64_MAX;
    ComPtr<IMFMediaType> type;
    for (DWORD i = 0; SUCCEEDED(reader->GetNativeMediaType(VIDEO_STREAM, i, type.ReleaseAndGetAddressOf())); i++) {
        UINT32 w = 0, h = 0, numerator = 0, denominator = 1;
        MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &numerator, &denominator);
        if (w < 160 || h < 120 || w > 1920 || h > 1088 || (w | h) & 1 || denominator == 0) {
            continue;
        }
        const UINT32 fps = numerator / denominator;
        const auto area = (INT64)w * h - (INT64)PREFERRED_WIDTH * PREFERRED_HEIGHT;
        UINT64 score = (UINT64)(area < 0 ? -area : area) * 1000;
        // A slow format is worse than any size, a fast one only wastes some work
        score += fps < 24 ? 10000000000ULL + (24 - fps) * 1000000ULL : fps > FPS ? fps - FPS : 0;
        if (score < bestScore) {
            bestScore = score;
            best = type;
            width = w;
            height = h;
        }
    }
    if (!best) {
        return MF_E_INVALIDMEDIATYPE;
    }

    ComPtr<IMFSourceReaderEx> extended;
    RETURN_IF_FAILED(reader->QueryInterface(IID_PPV_ARGS(&extended)));
    DWORD flags = 0;
    RETURN_IF_FAILED(extended->SetNativeMediaType(VIDEO_STREAM, best.Get(), &flags));
    ComPtr<IMFMediaType> output;
    RETURN_IF_FAILED(MFCreateMediaType(&output));
    RETURN_IF_FAILED(output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    RETURN_IF_FAILED(output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    RETURN_IF_FAILED(MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, width, height));
    return reader->SetCurrentMediaType(VIDEO_STREAM, nullptr, output.Get());
}

/// Receives pictures without blocking. A synchronous read can't be interrupted if the camera hangs.
class PictureQueue : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFSourceReaderCallback>
{
public:
    IFACEMETHODIMP OnReadSample(HRESULT status, DWORD, DWORD flags, LONGLONG timestamp, IMFSample* sample) override
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Status = SUCCEEDED(status) && (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) ? MF_E_END_OF_STREAM : status;
        m_Timestamp = timestamp;
        m_Sample = sample;
        m_Ready = true;
        m_Changed.notify_all();
        return S_OK;
    }

    IFACEMETHODIMP OnFlush(DWORD) override { return S_OK; }
    IFACEMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

    void stop()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Stopping = true;
        m_Changed.notify_all();
    }

    /// @param sample empty if the camera has nothing yet, or when stopping
    HRESULT read(IMFSourceReader* reader, ComPtr<IMFSample>& sample, LONGLONG& timestamp)
    {
        RETURN_IF_FAILED(reader->ReadSample(VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr));
        std::unique_lock<std::mutex> lock(m_Mutex);
        if (!m_Changed.wait_for(lock, std::chrono::milliseconds(PICTURE_TIMEOUT_MS), [this] { return m_Ready || m_Stopping; })) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if (m_Stopping) {
            return S_OK;
        }
        m_Ready = false;
        sample = std::move(m_Sample);
        timestamp = m_Timestamp;
        return m_Status;
    }

private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    ComPtr<IMFSample> m_Sample;
    LONGLONG m_Timestamp = 0;
    HRESULT m_Status = S_OK;
    bool m_Ready = false;
    bool m_Stopping = false;
};

/// One open camera and its encoder
class Capture
{
public:
    using Output = std::function<bool(const uint8_t* data, size_t size)>;

    Capture(ComPtr<IMFActivate> device, int index, Output output, std::function<void()> onFailed)
        : m_Device(std::move(device)), m_Index(index), m_Output(std::move(output)), m_OnFailed(std::move(onFailed))
    {
        m_Thread = std::thread(&Capture::run, this);
    }

    ~Capture()
    {
        m_Stopping = true;
        m_Pictures->stop();
        m_Thread.join();
    }

    bool hasFailed() const { return m_Failed; }

private:
    void run()
    {
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        const auto hr = capture();
        // Turns the camera off, and lets it be opened again
        m_Device->ShutdownObject();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Camera %d: stopped", m_Index);
        if (!m_Stopping) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Camera %d: failed: 0x%08lx", m_Index, hr);
            m_Failed = true;
            if (hr != E_ABORT) {
                m_OnFailed();
            }
        }
        if (com) {
            CoUninitialize();
        }
    }

    HRESULT capture()
    {
        ComPtr<IMFMediaSource> source;
        RETURN_IF_FAILED(m_Device->ActivateObject(IID_PPV_ARGS(&source)));

        ComPtr<IMFAttributes> attributes;
        RETURN_IF_FAILED(MFCreateAttributes(&attributes, 2));
        RETURN_IF_FAILED(attributes->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, m_Pictures.Get()));
        // Converts whatever the camera produces, MJPEG included, to NV12
        RETURN_IF_FAILED(attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE));
        ComPtr<IMFSourceReader> reader;
        RETURN_IF_FAILED(MFCreateSourceReaderFromMediaSource(source.Get(), attributes.Get(), &reader));
        UINT32 width = 0, height = 0;
        RETURN_IF_FAILED(chooseFormat(reader.Get(), width, height));
        Encoder encoder;
        RETURN_IF_FAILED(encoder.open(width, height));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Camera %d: streaming started: %ux%u", m_Index, width, height);

        LONGLONG next = 0;
        LONGLONG time = 0;
        while (!m_Stopping) {
            LONGLONG timestamp = 0;
            ComPtr<IMFSample> sample;
            RETURN_IF_FAILED(m_Pictures->read(reader.Get(), sample, timestamp));
            if (!sample || timestamp < next) {
                continue;
            }
            // Skips pictures from cameras faster than 30 fps, with some tolerance for jitter
            next = timestamp + SECOND / FPS * 3 / 4;

            ComPtr<IMFMediaBuffer> buffer;
            RETURN_IF_FAILED(sample->ConvertToContiguousBuffer(&buffer));
            ComPtr<IMFSample> picture;
            RETURN_IF_FAILED(MFCreateSample(&picture));
            RETURN_IF_FAILED(picture->AddBuffer(buffer.Get()));
            RETURN_IF_FAILED(picture->SetSampleTime(time));
            RETURN_IF_FAILED(picture->SetSampleDuration(SECOND / FPS));
            time += SECOND / FPS;
            const auto encoded = encoder.encode(picture.Get(), m_Output);
            if (FAILED(encoded)) {
                return encoded;
            }
        }
        return S_OK;
    }

    ComPtr<IMFActivate> m_Device;
    int m_Index;
    Output m_Output;
    std::function<void()> m_OnFailed;
    ComPtr<PictureQueue> m_Pictures = Make<PictureQueue>();
    std::atomic<bool> m_Stopping {false};
    std::atomic<bool> m_Failed {false};
    std::thread m_Thread;
};
}

/// Connection to the host. The cameras follow what the host asks for.
class Cameras::Link
{
public:
    Link(const CameraProtocol::Key& sessionKey, std::function<void()> onCameraFailed)
        : m_Protocol(sessionKey, CameraProtocol::randomNonce()), m_OnCameraFailed(std::move(onCameraFailed))
    {
    }

    ~Link()
    {
        if (m_Socket != INVALID_SOCKET) {
            closesocket(m_Socket);
        }
    }

    void requestStop()
    {
        std::lock_guard<std::mutex> lock(m_SocketMutex);
        m_Stopping = true;
        if (m_Socket != INVALID_SOCKET) {
            shutdown(m_Socket, SD_BOTH);
        }
    }

    void run(const std::string& host, uint16_t port)
    {
        auto devices = findCameras();
        uint32_t cameras = 0;
        for (size_t i = 0; i < devices.size(); i++) {
            cameras |= devices[i] ? 1U << i : 0;
        }
        if (!cameras) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Cameras: none found");
            return;
        }

        const auto greeting = m_Protocol.greeting(cameras);
        uint8_t accepted = 0;
        if (!connectTo(host, port) || !sendAll(greeting) || !receive(&accepted, 1) || accepted != 1) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Cameras: not accepted by the host");
            return;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Cameras: offered to the host: %u", cameras);

        std::array<std::unique_ptr<Capture>, CameraProtocol::CAMERAS> captures;
        uint32_t demand = 0;
        std::array<uint8_t, CameraProtocol::DEMAND_SIZE> message;
        while (!m_Stopping && receive(message.data(), message.size())) {
            const auto wanted = m_Protocol.decryptDemand(message);
            if (!wanted) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Cameras: invalid message from the host");
                break;
            }
            const uint32_t changed = demand ^ (*wanted & cameras);
            demand = *wanted & cameras;
            for (int i = 0; i < CameraProtocol::CAMERAS; i++) {
                const bool use = demand & 1U << i;
                // A camera that failed is tried again once the host stops and starts using it
                if (captures[i] && (!use || (changed && captures[i]->hasFailed()))) {
                    captures[i].reset();
                }
                if (use && !captures[i]) {
                    captures[i] = std::make_unique<Capture>(devices[i], i, [this, i](const uint8_t* data, size_t size) {
                        std::lock_guard<std::mutex> lock(m_SendMutex);
                        return sendAll(m_Protocol.encryptFrame(data, size, 0, i));
                    }, m_OnCameraFailed);
                }
            }

            std::lock_guard<std::mutex> lock(m_SendMutex);
            if (!sendAll(m_Protocol.encryptAlive())) {
                break;
            }
        }
        // Unblocks the captures before they are destroyed
        requestStop();
    }

private:
    bool connectTo(const std::string& host, uint16_t port)
    {
        addrinfo hints {};
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* addresses = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &addresses) != 0) {
            return false;
        }
        bool connected = false;
        for (auto address = addresses; address && !connected && !m_Stopping; address = address->ai_next) {
            const auto candidate = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
            if (candidate == INVALID_SOCKET) {
                continue;
            }
            u_long nonBlocking = 1;
            ioctlsocket(candidate, FIONBIO, &nonBlocking);
            connect(candidate, address->ai_addr, (int)address->ai_addrlen);
            for (int waited = 0; !connected && !m_Stopping && waited < CONNECT_TIMEOUT_MS; waited += 100) {
                fd_set writable, broken;
                FD_ZERO(&writable);
                FD_ZERO(&broken);
                FD_SET(candidate, &writable);
                FD_SET(candidate, &broken);
                timeval timeout {0, 100000};
                if (select(0, nullptr, &writable, &broken, &timeout) != 0) {
                    connected = FD_ISSET(candidate, &writable);
                    break;
                }
            }
            if (!connected) {
                closesocket(candidate);
                continue;
            }
            nonBlocking = 0;
            ioctlsocket(candidate, FIONBIO, &nonBlocking);
            // Little buffering: on a slow network pictures are skipped instead of falling behind
            const int bufferSize = 128 * 1024;
            const int noDelay = 1;
            setsockopt(candidate, SOL_SOCKET, SO_SNDBUF, (const char*)&bufferSize, sizeof(bufferSize));
            setsockopt(candidate, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
            setsockopt(candidate, SOL_SOCKET, SO_SNDTIMEO, (const char*)&SEND_TIMEOUT_MS, sizeof(SEND_TIMEOUT_MS));
            setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO, (const char*)&SILENCE_TIMEOUT_MS, sizeof(SILENCE_TIMEOUT_MS));
            std::lock_guard<std::mutex> lock(m_SocketMutex);
            m_Socket = candidate;
        }
        freeaddrinfo(addresses);
        return connected && !m_Stopping;
    }

    bool sendAll(const std::vector<uint8_t>& data)
    {
        for (size_t sent = 0; sent < data.size();) {
            const int count = send(m_Socket, (const char*)data.data() + sent, (int)(data.size() - sent), 0);
            if (count <= 0) {
                return false;
            }
            sent += count;
        }
        return !data.empty();
    }

    bool receive(uint8_t* data, size_t size)
    {
        for (size_t received = 0; received < size;) {
            const int count = recv(m_Socket, (char*)data + received, (int)(size - received), 0);
            if (count <= 0) {
                return false;
            }
            received += count;
        }
        return true;
    }

    CameraProtocol m_Protocol;
    std::function<void()> m_OnCameraFailed;
    std::mutex m_SocketMutex;
    std::mutex m_SendMutex; // Messages are numbered, so encrypting and sending go together
    SOCKET m_Socket = INVALID_SOCKET;
    std::atomic<bool> m_Stopping {false};
};

Cameras::Cameras(std::string host, uint16_t httpPort, const CameraProtocol::Key& sessionKey, std::function<void()> onFailed)
    : m_Host(std::move(host)), m_Port(httpPort + CameraProtocol::PORT_OFFSET), m_SessionKey(sessionKey), m_OnFailed(std::move(onFailed))
{
}

Cameras::~Cameras()
{
    stop();
}

bool Cameras::isSupportedByHost()
{
    return LiGetHostFeatureFlags() & LI_FF_CLIENT_CAMERA;
}

void Cameras::start()
{
    if (m_Running) {
        return;
    }
    stop();
    m_Running = true;
    m_Link = std::make_unique<Link>(m_SessionKey, m_OnFailed);
    m_Thread = std::thread(&Cameras::run, this);
}

void Cameras::stop()
{
    m_Running = false;
    if (m_Thread.joinable()) {
        m_Link->requestStop();
        m_Thread.join();
    }
    m_Link.reset();
}

void Cameras::run()
{
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    WSADATA data;
    const bool winsock = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (winsock && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        m_Link->run(m_Host, m_Port);
        MFShutdown();
    }
    if (winsock) {
        WSACleanup();
    }
    if (com) {
        CoUninitialize();
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Cameras: stopped");
    if (m_Running.exchange(false)) {
        m_OnFailed();
    }
}
