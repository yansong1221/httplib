#include "websocket/handshake.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <random>
#include <thread>

namespace httplib::websocket
{
    namespace
    {
        constexpr std::uint32_t
        rol(std::uint32_t v, int bits) noexcept
        {
            return (v << bits) | (v >> (32 - bits));
        }

        void
        sha1_block(std::uint32_t state[5], unsigned char const* block) noexcept
        {
            std::uint32_t w[80];
            for (int i = 0; i < 16; ++i)
            {
                w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24)
                       | (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16)
                       | (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8)
                       | static_cast<std::uint32_t>(block[i * 4 + 3]);
            }
            for (int i = 16; i < 80; ++i)
            {
                w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            }

            std::uint32_t a = state[0];
            std::uint32_t b = state[1];
            std::uint32_t c = state[2];
            std::uint32_t d = state[3];
            std::uint32_t e = state[4];

            for (int i = 0; i < 80; ++i)
            {
                std::uint32_t f = 0;
                std::uint32_t k = 0;
                if (i < 20)
                {
                    f = (b & c) | ((~b) & d);
                    k = 0x5A827999u;
                }
                else if (i < 40)
                {
                    f = b ^ c ^ d;
                    k = 0x6ED9EBA1u;
                }
                else if (i < 60)
                {
                    f = (b & c) | (b & d) | (c & d);
                    k = 0x8F1BBCDCu;
                }
                else
                {
                    f = b ^ c ^ d;
                    k = 0xCA62C1D6u;
                }

                std::uint32_t const temp = rol(a, 5) + f + e + k + w[i];
                e = d;
                d = c;
                c = rol(b, 30);
                b = a;
                a = temp;
            }

            state[0] += a;
            state[1] += b;
            state[2] += c;
            state[3] += d;
            state[4] += e;
        }

        constexpr char base64_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        std::mt19937_64&
        rng()
        {
            static thread_local std::mt19937_64 engine = []
            {
                std::random_device rd;
                std::uint64_t seed = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
                seed ^= static_cast<std::uint64_t>(
                    std::chrono::high_resolution_clock::now().time_since_epoch().count());
                seed ^= static_cast<std::uint64_t>(
                    std::hash<std::thread::id> {}(std::this_thread::get_id()));
                return std::mt19937_64(seed);
            }();
            return engine;
        }
    } // namespace

    std::string
    sha1(std::string_view data)
    {
        std::uint32_t state[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };

        std::size_t offset = 0;
        while (offset + 64 <= data.size())
        {
            sha1_block(state, reinterpret_cast<unsigned char const*>(data.data() + offset));
            offset += 64;
        }

        unsigned char tail[128] = {};
        std::size_t const rem = data.size() - offset;
        if (rem != 0)
        {
            std::memcpy(tail, data.data() + offset, rem);
        }
        tail[rem] = 0x80;
        std::size_t const total = (rem + 1 + 8 <= 64) ? 64 : 128;

        std::uint64_t const bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
        for (int i = 0; i < 8; ++i)
        {
            tail[total - 1 - i] = static_cast<unsigned char>((bit_len >> (i * 8)) & 0xFFu);
        }

        sha1_block(state, tail);
        if (total == 128)
        {
            sha1_block(state, tail + 64);
        }

        std::string out(20, '\0');
        for (int i = 0; i < 5; ++i)
        {
            out[static_cast<std::size_t>(i) * 4 + 0] = static_cast<char>((state[i] >> 24) & 0xFFu);
            out[static_cast<std::size_t>(i) * 4 + 1] = static_cast<char>((state[i] >> 16) & 0xFFu);
            out[static_cast<std::size_t>(i) * 4 + 2] = static_cast<char>((state[i] >> 8) & 0xFFu);
            out[static_cast<std::size_t>(i) * 4 + 3] = static_cast<char>(state[i] & 0xFFu);
        }
        return out;
    }

    std::string
    base64_encode(std::string_view data)
    {
        std::string out;
        out.reserve(((data.size() + 2) / 3) * 4);
        std::size_t i = 0;
        while (i + 3 <= data.size())
        {
            std::uint32_t const v = (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << 16)
                                    | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i + 1])) << 8)
                                    | static_cast<std::uint32_t>(static_cast<unsigned char>(data[i + 2]));
            out.push_back(base64_chars[(v >> 18) & 0x3F]);
            out.push_back(base64_chars[(v >> 12) & 0x3F]);
            out.push_back(base64_chars[(v >> 6) & 0x3F]);
            out.push_back(base64_chars[v & 0x3F]);
            i += 3;
        }
        std::size_t const rem = data.size() - i;
        if (rem == 1)
        {
            std::uint32_t const v = static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << 16;
            out.push_back(base64_chars[(v >> 18) & 0x3F]);
            out.push_back(base64_chars[(v >> 12) & 0x3F]);
            out.push_back('=');
            out.push_back('=');
        }
        else if (rem == 2)
        {
            std::uint32_t const v = (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << 16)
                                    | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i + 1])) << 8);
            out.push_back(base64_chars[(v >> 18) & 0x3F]);
            out.push_back(base64_chars[(v >> 12) & 0x3F]);
            out.push_back(base64_chars[(v >> 6) & 0x3F]);
            out.push_back('=');
        }
        return out;
    }

    std::string
    accept_key(std::string_view client_key)
    {
        static constexpr std::string_view guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        std::string input;
        input.reserve(client_key.size() + guid.size());
        input.append(client_key);
        input.append(guid);
        return base64_encode(sha1(input));
    }

    std::string
    make_key()
    {
        return base64_encode(random_bytes(16));
    }

    std::string
    random_bytes(std::size_t n)
    {
        std::string out(n, '\0');
        auto& engine = rng();
        std::size_t i = 0;
        while (i < n)
        {
            std::uint64_t const value = engine();
            std::size_t const chunk = (n - i < sizeof(value)) ? (n - i) : sizeof(value);
            for (std::size_t j = 0; j < chunk; ++j)
            {
                out[i + j] = static_cast<char>((value >> (j * 8)) & 0xFFu);
            }
            i += chunk;
        }
        return out;
    }
} // namespace httplib::websocket
