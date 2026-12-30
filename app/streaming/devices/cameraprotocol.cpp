#include "cameraprotocol.h"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstring>
#include <memory>

namespace {
constexpr uint8_t MAGIC[] = {'V', 'P', 'C', 'A', 'M', 2, 0, 0};
constexpr uint8_t TYPE_FRAME = 1;
constexpr uint8_t TYPE_DEMAND = 2;
constexpr uint8_t TYPE_ALIVE = 3;

// Both directions share a key and a nonce, so the direction is part of the IV
constexpr uint8_t CLIENT_TO_HOST = 0;
constexpr uint8_t HOST_TO_CLIENT = 1;

struct CipherDeleter {
    void operator()(EVP_CIPHER_CTX* context) const { EVP_CIPHER_CTX_free(context); }
};
using Cipher = std::unique_ptr<EVP_CIPHER_CTX, CipherDeleter>;

std::array<uint8_t, 32> derive(const char* label, const CameraProtocol::Key& key)
{
    std::vector<uint8_t> input(label, label + strlen(label));
    input.insert(input.end(), key.begin(), key.end());
    std::array<uint8_t, 32> digest {};
    unsigned int size = 0;
    EVP_Digest(input.data(), input.size(), digest.data(), &size, EVP_sha256(), nullptr);
    return digest;
}

void putBigEndian(uint8_t* target, uint32_t value)
{
    for (int i = 0; i < 4; i++) {
        target[i] = (uint8_t)(value >> (24 - 8 * i));
    }
}
}

CameraProtocol::CameraProtocol(const Key& sessionKey, const Nonce& nonce)
    : m_Nonce(nonce)
{
    const auto id = derive("VibepolloCameraId", sessionKey);
    const auto key = derive("VibepolloCameraKey", sessionKey);
    std::copy_n(id.begin(), m_Id.size(), m_Id.begin());
    std::copy_n(key.begin(), m_Key.size(), m_Key.begin());
}

CameraProtocol::Nonce CameraProtocol::randomNonce()
{
    Nonce nonce {};
    RAND_bytes(nonce.data(), (int)nonce.size());
    return nonce;
}

std::vector<uint8_t> CameraProtocol::greeting(uint32_t cameras) const
{
    std::vector<uint8_t> message(std::begin(MAGIC), std::end(MAGIC));
    message.insert(message.end(), m_Id.begin(), m_Id.end());
    message.insert(message.end(), m_Nonce.begin(), m_Nonce.end());
    message.push_back((uint8_t)cameras);
    return message;
}

std::array<uint8_t, 12> CameraProtocol::makeIv(uint8_t direction, uint32_t counter) const
{
    std::array<uint8_t, 12> iv {};
    std::copy(m_Nonce.begin(), m_Nonce.end(), iv.begin());
    iv[6] = direction;
    putBigEndian(&iv[8], counter);
    return iv;
}

std::vector<uint8_t> CameraProtocol::encryptFrame(const uint8_t* h264, size_t size, int rotation, int camera)
{
    return encrypt({TYPE_FRAME, (uint8_t)rotation, (uint8_t)camera, 0}, h264, size);
}

std::vector<uint8_t> CameraProtocol::encryptAlive()
{
    return encrypt({TYPE_ALIVE, 0, 0, 0}, nullptr, 0);
}

std::vector<uint8_t> CameraProtocol::encrypt(const std::array<uint8_t, HEADER_SIZE>& header, const uint8_t* data, size_t size)
{
    const auto iv = makeIv(CLIENT_TO_HOST, m_Sent++);
    std::vector<uint8_t> message(4 + TAG_SIZE + header.size() + size);
    putBigEndian(message.data(), (uint32_t)(message.size() - 4));

    Cipher cipher(EVP_CIPHER_CTX_new());
    uint8_t* output = message.data() + 4 + TAG_SIZE;
    int written = 0;
    if (!cipher ||
        EVP_EncryptInit_ex(cipher.get(), EVP_aes_128_gcm(), nullptr, m_Key.data(), iv.data()) != 1 ||
        EVP_EncryptUpdate(cipher.get(), output, &written, header.data(), (int)header.size()) != 1 ||
        (size != 0 && EVP_EncryptUpdate(cipher.get(), output + header.size(), &written, data, (int)size) != 1) ||
        EVP_EncryptFinal_ex(cipher.get(), message.data() + message.size(), &written) != 1 ||
        EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_GCM_GET_TAG, TAG_SIZE, message.data() + 4) != 1) {
        return {};
    }
    return message;
}

std::optional<uint32_t> CameraProtocol::decryptDemand(const std::array<uint8_t, DEMAND_SIZE>& message)
{
    std::array<uint8_t, 4> size;
    putBigEndian(size.data(), DEMAND_SIZE - 4);
    if (!std::equal(size.begin(), size.end(), message.begin())) {
        return std::nullopt;
    }

    const auto iv = makeIv(HOST_TO_CLIENT, m_Received++);
    std::array<uint8_t, TAG_SIZE> tag;
    std::copy_n(message.begin() + 4, tag.size(), tag.begin());
    std::array<uint8_t, HEADER_SIZE> plaintext {};
    int written = 0;
    Cipher cipher(EVP_CIPHER_CTX_new());
    if (!cipher ||
        EVP_DecryptInit_ex(cipher.get(), EVP_aes_128_gcm(), nullptr, m_Key.data(), iv.data()) != 1 ||
        EVP_DecryptUpdate(cipher.get(), plaintext.data(), &written, message.data() + 4 + TAG_SIZE, HEADER_SIZE) != 1 ||
        EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_GCM_SET_TAG, TAG_SIZE, tag.data()) != 1 ||
        EVP_DecryptFinal_ex(cipher.get(), plaintext.data() + HEADER_SIZE, &written) != 1 ||
        plaintext[0] != TYPE_DEMAND) {
        return std::nullopt;
    }
    return plaintext[1];
}
