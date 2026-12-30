#pragma once

#include "cameraprotocol.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>

/**
 * Offers this computer's cameras to the host, which shows each of them as a webcam.
 *
 * A camera is only opened while an application on the host uses its webcam. This has its own
 * connection, so that camera traffic never delays input.
 */
class Cameras
{
public:
    /// @param onFailed called from a background thread if a camera, or the connection, stops by itself
    Cameras(std::string host, uint16_t httpPort, const CameraProtocol::Key& sessionKey, std::function<void()> onFailed);
    ~Cameras();

    static bool isSupportedByHost();

    void start();
    void stop();

    /// Whether the host may use the cameras, not whether it currently does
    bool isRunning() const { return m_Running; }

private:
    class Link;

    void run();

    std::string m_Host;
    uint16_t m_Port;
    CameraProtocol::Key m_SessionKey;
    std::function<void()> m_OnFailed;
    std::atomic<bool> m_Running {false};
    std::unique_ptr<Link> m_Link;
    std::thread m_Thread;
};
