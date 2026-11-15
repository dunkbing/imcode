#include "ssh.hpp"

#include <cstdint>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

namespace Ssh {
    namespace {
        void putU32(std::string& s, uint32_t v) {
            for (int shift = 24; shift >= 0; shift -= 8) {
                s += static_cast<char>((v >> shift) & 0xff);
            }
        }
        void putString(std::string& s, const std::string& v) {
            putU32(s, static_cast<uint32_t>(v.size()));
            s += v;
        }
        std::string base64(const std::string& in) {
            std::string out(4 * ((in.size() + 2) / 3) + 1, '\0');
            const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                          reinterpret_cast<const unsigned char*>(in.data()),
                                          static_cast<int>(in.size()));
            out.resize(static_cast<size_t>(n));
            return out;
        }
    } // namespace

    bool makeKey(std::string& privateKey, std::string& publicKey, std::string& error) {
        EVP_PKEY* pkey = nullptr;
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
        const bool made = ctx && EVP_PKEY_keygen_init(ctx) > 0 && EVP_PKEY_keygen(ctx, &pkey) > 0;
        EVP_PKEY_CTX_free(ctx);
        unsigned char pub[32], priv[32];
        size_t pubLen = sizeof pub, privLen = sizeof priv;
        if (!made || EVP_PKEY_get_raw_public_key(pkey, pub, &pubLen) <= 0 ||
            EVP_PKEY_get_raw_private_key(pkey, priv, &privLen) <= 0) {
            EVP_PKEY_free(pkey);
            error = "Could not generate a key.";
            return false;
        }
        EVP_PKEY_free(pkey);
        const std::string pubBytes(reinterpret_cast<char*>(pub), pubLen);
        std::string secret(reinterpret_cast<char*>(priv), privLen);
        OPENSSL_cleanse(priv, sizeof priv);

        // the openssh key format, unencrypted: https://github.com/openssh/openssh-portable PROTOCOL.key
        std::string blob;
        putString(blob, "ssh-ed25519");
        putString(blob, pubBytes);
        std::string section;
        uint32_t check = 0;
        RAND_bytes(reinterpret_cast<unsigned char*>(&check), sizeof check);
        putU32(section, check);
        putU32(section, check);
        putString(section, "ssh-ed25519");
        putString(section, pubBytes);
        putString(section, secret + pubBytes);
        putString(section, "imcode");
        for (char pad = 1; section.size() % 8 != 0; ++pad) {
            section += pad;
        }
        OPENSSL_cleanse(secret.data(), secret.size());
        std::string body = std::string("openssh-key-v1") + '\0';
        putString(body, "none"); // cipher
        putString(body, "none"); // kdf
        putString(body, "");
        putU32(body, 1);
        putString(body, blob);
        putString(body, section);

        const std::string text = base64(body);
        privateKey = "-----BEGIN OPENSSH PRIVATE KEY-----\n";
        for (size_t at = 0; at < text.size(); at += 70) {
            privateKey += text.substr(at, 70) + '\n';
        }
        privateKey += "-----END OPENSSH PRIVATE KEY-----\n";
        publicKey = "ssh-ed25519 " + base64(blob) + " imcode";
        return true;
    }
} // namespace Ssh
