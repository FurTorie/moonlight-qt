#pragma once

#include <atomic>
#include <functional>
#include <thread>

/**
 * Sends the default communications microphone to the host while a stream is running.
 *
 * start() and stop() must be called from one thread at a time. stop() returns once nothing
 * is sent anymore, which has to happen before LiStopConnection().
 */
class Microphone
{
public:
    /// @param onFailed called from the capture thread if the microphone can't be used
    explicit Microphone(std::function<void()> onFailed);
    ~Microphone();

    static bool isSupportedByHost();

    void start();
    void stop();
    bool isRunning() const { return m_Running; }

private:
    void run();
    bool capture();

    std::function<void()> m_OnFailed;
    std::atomic<bool> m_Running {false};
    std::thread m_Thread;
};
