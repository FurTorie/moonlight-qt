#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

/**
 * Wire format of the camera connection. The host documents it in client_camera_protocol.h.
 * Sending is not thread-safe: messages are numbered.
 */
class CameraProtocol
{
public:
    static constexpr int PORT_OFFSET = 13;
    static constexpr int CAMERAS = 2;
    static constexpr size_t KEY_SIZE = 16;
    static constexpr size_t NONCE_SIZE = 6;
    static constexpr size_t TAG_SIZE = 16;
    static constexpr size_t HEADER_SIZE = 4;
    /// Every message from the host has this size
    static constexpr size_t DEMAND_SIZE = 4 + TAG_SIZE + HEADER_SIZE;

    using Key = std::array<uint8_t, KEY_SIZE>;
    using Nonce = std::array<uint8_t, NONCE_SIZE>;

    /// @param sessionKey key shared with the host for this stream
    CameraProtocol(const Key& sessionKey, const Nonce& nonce);
    static Nonce randomNonce();

    std::vector<uint8_t> greeting(uint32_t cameras) const;
    std::vector<uint8_t> encryptFrame(const uint8_t* h264, size_t size, int rotation, int camera);
    std::vector<uint8_t> encryptAlive();

    /// @return the set of cameras that applications on the host are using, or nothing if the message isn't genuine
    std::optional<uint32_t> decryptDemand(const std::array<uint8_t, DEMAND_SIZE>& message);

private:
    std::array<uint8_t, 12> makeIv(uint8_t direction, uint32_t counter) const;
    std::vector<uint8_t> encrypt(const std::array<uint8_t, HEADER_SIZE>& header, const uint8_t* data, size_t size);

    std::array<uint8_t, 8> m_Id;
    Key m_Key;
    Nonce m_Nonce;
    uint32_t m_Sent = 0;
    uint32_t m_Received = 0;
};
