#include "StandaloneOffloadServer.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#endif
typedef SOCKET sa_socket_t;
typedef int sa_socklen_t;
static const sa_socket_t kInvalidSaSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int sa_socket_t;
typedef socklen_t sa_socklen_t;
static const sa_socket_t kInvalidSaSocket = -1;
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>
#include <vector>

namespace twow_voice {

namespace {

constexpr std::size_t kRelayHeaderBytes = sizeof(RelayMediaHeader);
constexpr std::size_t kRelayMaxDatagramBytes =
    kRelayHeaderBytes + kAesGcmTagBytes + kMaxOpusPayloadBytes + kRelayRoutingTagBytes;
constexpr std::size_t kMaxClaims = 4096u;
constexpr std::size_t kMaxTcapFrameBytes = 251u;
constexpr std::size_t kTcapHostTokenMaxLen = 128u;
constexpr std::size_t kClaimIdHexChars = 32u;
constexpr std::size_t kClaimTokenHexChars = 64u;

bool IsValidHexToken(const std::string& value, std::size_t expectedLen) {
    if (value.size() != expectedLen) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!ok) return false;
    }
    return true;
}

// Matches shared AddonFrameCodec::IsSafeAddonToken semantics for host/token fields.
bool IsSafeAddonToken(const std::string& value, std::size_t maxLen) {
    if (value.empty() || value.size() > maxLen) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
                        ch == '.' || ch == ':';
        if (!ok) return false;
    }
    return true;
}

// 64-packet (configurable 1..64) sliding replay window matching EmbeddedRelayServer.
// Sequence 0 is reserved/invalid.
class ReplayWindow {
public:
    explicit ReplayWindow(std::uint64_t windowSize = 64)
        : m_windowSize(windowSize), m_hasSeq(false), m_maxSeq(0), m_bitmap(0) {
        if (m_windowSize == 0) m_windowSize = 1;
        if (m_windowSize > 64) m_windowSize = 64;
    }

    void Reset() {
        m_hasSeq = false;
        m_maxSeq = 0;
        m_bitmap = 0;
    }

    bool Accept(std::uint64_t seq) {
        if (seq == 0) return false;
        if (!m_hasSeq) {
            m_hasSeq = true;
            m_maxSeq = seq;
            m_bitmap = 1ULL;
            return true;
        }
        if (seq > m_maxSeq) {
            const std::uint64_t shift = seq - m_maxSeq;
            if (shift >= 64) {
                m_bitmap = 1ULL;
            } else {
                m_bitmap = (m_bitmap << shift) | 1ULL;
            }
            m_maxSeq = seq;
            return true;
        }
        const std::uint64_t diff = m_maxSeq - seq;
        if (diff >= m_windowSize || diff >= 64) return false;
        const std::uint64_t mask = 1ULL << diff;
        if ((m_bitmap & mask) != 0) return false;
        m_bitmap |= mask;
        return true;
    }

private:
    std::uint64_t m_windowSize;
    bool m_hasSeq;
    std::uint64_t m_maxSeq;
    std::uint64_t m_bitmap;
};

void SecureWipe(void* ptr, std::size_t len) {
    if (!ptr || len == 0) return;
    volatile std::uint8_t* p = reinterpret_cast<volatile std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < len; ++i) p[i] = 0;
}

bool FillCsprng(std::uint8_t* out, std::size_t len) {
    if (!out || len == 0) return false;
#ifdef _WIN32
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out, static_cast<ULONG>(len),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    std::size_t got = 0;
    while (got < len) {
        const ssize_t n = read(fd, out + got, len - got);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            return false;
        }
        got += static_cast<std::size_t>(n);
    }
    close(fd);
    return true;
#endif
}

std::string BytesToHex(const std::uint8_t* data, std::size_t len) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.resize(len * 2u);
    for (std::size_t i = 0; i < len; ++i) {
        out[i * 2u] = kHex[(data[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = kHex[data[i] & 0x0Fu];
    }
    return out;
}

std::string HexU64(std::uint64_t v) {
    static const char* kHex = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = kHex[v & 0x0Fu];
        v >>= 4;
    }
    return out;
}

bool ConstantTimeEqual(const std::uint8_t* a, const std::uint8_t* b, std::size_t len) {
    volatile std::uint8_t diff = 0;
    for (std::size_t i = 0; i < len; ++i) {
        diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0;
}

bool ConstantTimeStringEqual(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return ConstantTimeEqual(
        reinterpret_cast<const std::uint8_t*>(a.data()),
        reinterpret_cast<const std::uint8_t*>(b.data()),
        a.size());
}

bool ComputeHmacSha256(const std::uint8_t* key, std::size_t keyLen,
                       const std::uint8_t* data, std::size_t dataLen,
                       std::uint8_t out32[32]) {
    if (!key || keyLen == 0 || !data || !out32) return false;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM,
                                                   nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return false;
    }
    DWORD objLen = 0, cb = 0;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                         reinterpret_cast<PUCHAR>(&objLen),
                                         sizeof(objLen), &cb, 0))) {
        std::vector<std::uint8_t> obj(objLen == 0 ? 1u : objLen, 0);
        if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, obj.data(),
                                            static_cast<ULONG>(obj.size()),
                                            const_cast<PUCHAR>(key),
                                            static_cast<ULONG>(keyLen), 0))) {
            if (BCRYPT_SUCCESS(BCryptHashData(hash, const_cast<PUCHAR>(data),
                                              static_cast<ULONG>(dataLen), 0)) &&
                BCRYPT_SUCCESS(BCryptFinishHash(hash, out32, 32u, 0))) {
                ok = true;
            }
            BCryptDestroyHash(hash);
        }
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
#else
    unsigned int outLen = 0;
    const unsigned char* res = HMAC(EVP_sha256(), key, static_cast<int>(keyLen),
                                    data, dataLen, out32, &outLen);
    return res != nullptr && outLen == 32u;
#endif
}

bool AesGcmEncrypt(const std::uint8_t key[32], const std::uint8_t iv[12],
                   const std::uint8_t* aad, std::size_t aadLen,
                   const std::uint8_t* plain, std::size_t plainLen,
                   std::vector<std::uint8_t>& outCtAndTag) {
    outCtAndTag.clear();
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE keyH = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptSetProperty(
            alg, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
            sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    DWORD objLen = 0, cb = 0;
    if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                          reinterpret_cast<PUCHAR>(&objLen),
                                          sizeof(objLen), &cb, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    std::vector<std::uint8_t> keyObj(objLen == 0 ? 1u : objLen, 0);
    if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
            alg, &keyH, keyObj.data(), static_cast<ULONG>(keyObj.size()),
            const_cast<PUCHAR>(key), 32u, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    std::uint8_t tag[16] = {0};
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(iv);
    info.cbNonce = 12u;
    info.pbAuthData = (aadLen > 0) ? const_cast<PUCHAR>(aad) : nullptr;
    info.cbAuthData = static_cast<ULONG>(aadLen);
    info.pbTag = tag;
    info.cbTag = sizeof(tag);

    outCtAndTag.resize(plainLen + 16u);
    ULONG outBytes = 0;
    std::uint8_t dummyPlain = 0;
    std::uint8_t dummyOut = 0;
    const NTSTATUS st = BCryptEncrypt(
        keyH, (plainLen > 0) ? const_cast<PUCHAR>(plain) : &dummyPlain,
        static_cast<ULONG>(plainLen), &info, nullptr, 0,
        (plainLen > 0) ? outCtAndTag.data() : &dummyOut,
        static_cast<ULONG>(plainLen), &outBytes, 0);
    BCryptDestroyKey(keyH);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(st) || outBytes != plainLen) {
        outCtAndTag.clear();
        return false;
    }
    std::memcpy(outCtAndTag.data() + plainLen, tag, 16u);
    return true;
#else
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = false;
    int len = 0, ctLen = 0;
    outCtAndTag.resize(plainLen + 16u);
    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1 &&
        (aadLen == 0 || EVP_EncryptUpdate(ctx, nullptr, &len, aad, static_cast<int>(aadLen)) == 1) &&
        (plainLen == 0 || EVP_EncryptUpdate(ctx, outCtAndTag.data(), &len, plain, static_cast<int>(plainLen)) == 1)) {
        ctLen = len;
        if (EVP_EncryptFinal_ex(ctx, outCtAndTag.data() + ctLen, &len) == 1) {
            ctLen += len;
            if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16,
                                    outCtAndTag.data() + ctLen) == 1) {
                outCtAndTag.resize(static_cast<std::size_t>(ctLen) + 16u);
                ok = true;
            }
        }
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) outCtAndTag.clear();
    return ok;
#endif
}

bool AesGcmDecrypt(const std::uint8_t key[32], const std::uint8_t iv[12],
                   const std::uint8_t* aad, std::size_t aadLen,
                   const std::uint8_t* ctAndTag, std::size_t len,
                   std::vector<std::uint8_t>& outPlain) {
    outPlain.clear();
    if (!ctAndTag || len < 16u) return false;
    const std::size_t ctLen = len - 16u;
    const std::uint8_t* tag = ctAndTag + ctLen;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE keyH = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptSetProperty(
            alg, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
            sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    DWORD objLen = 0, cb = 0;
    if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                          reinterpret_cast<PUCHAR>(&objLen),
                                          sizeof(objLen), &cb, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    std::vector<std::uint8_t> keyObj(objLen == 0 ? 1u : objLen, 0);
    if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
            alg, &keyH, keyObj.data(), static_cast<ULONG>(keyObj.size()),
            const_cast<PUCHAR>(key), 32u, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(iv);
    info.cbNonce = 12u;
    info.pbAuthData = (aadLen > 0) ? const_cast<PUCHAR>(aad) : nullptr;
    info.cbAuthData = static_cast<ULONG>(aadLen);
    info.pbTag = const_cast<PUCHAR>(tag);
    info.cbTag = 16u;

    outPlain.resize(ctLen);
    ULONG outBytes = 0;
    std::uint8_t dummyIn = 0;
    std::uint8_t dummyOut = 0;
    const NTSTATUS st = BCryptDecrypt(
        keyH, (ctLen > 0) ? const_cast<PUCHAR>(ctAndTag) : &dummyIn,
        static_cast<ULONG>(ctLen), &info, nullptr, 0,
        (ctLen > 0) ? outPlain.data() : &dummyOut,
        static_cast<ULONG>(ctLen), &outBytes, 0);
    BCryptDestroyKey(keyH);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(st) || outBytes != ctLen) {
        outPlain.clear();
        return false;
    }
    return true;
#else
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = false;
    int decLen = 0, ptLen = 0;
    outPlain.resize(ctLen);
    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1 &&
        (aadLen == 0 || EVP_DecryptUpdate(ctx, nullptr, &decLen, aad, static_cast<int>(aadLen)) == 1) &&
        (ctLen == 0 || EVP_DecryptUpdate(ctx, outPlain.data(), &decLen, ctAndTag, static_cast<int>(ctLen)) == 1)) {
        ptLen = decLen;
        std::uint8_t dummyFinalOut = 0;
        std::uint8_t* finalOut = outPlain.empty() ? &dummyFinalOut : outPlain.data();
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<std::uint8_t*>(tag)) == 1 &&
            EVP_DecryptFinal_ex(ctx, finalOut + ptLen, &decLen) == 1) {
            ptLen += decLen;
            outPlain.resize(static_cast<std::size_t>(ptLen));
            ok = true;
        }
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) outPlain.clear();
    return ok;
#endif
}

std::uint64_t WallNowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

void CloseSaSocket(sa_socket_t s) {
    if (s == kInvalidSaSocket) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

bool SetNonBlocking(sa_socket_t s) {
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

int SendNoSigpipeFlags() {
#ifdef MSG_NOSIGNAL
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
}

bool SameBoundEndpoint(const sockaddr_storage& a, sa_socklen_t aLen,
                       const sockaddr_storage& b, sa_socklen_t bLen) {
    if (a.ss_family != b.ss_family) return false;
    if (a.ss_family == AF_INET) {
        if (aLen < static_cast<sa_socklen_t>(sizeof(sockaddr_in)) ||
            bLen < static_cast<sa_socklen_t>(sizeof(sockaddr_in))) {
            return false;
        }
        const sockaddr_in* ia = reinterpret_cast<const sockaddr_in*>(&a);
        const sockaddr_in* ib = reinterpret_cast<const sockaddr_in*>(&b);
        return ia->sin_port == ib->sin_port && ia->sin_addr.s_addr == ib->sin_addr.s_addr;
    }
    if (a.ss_family == AF_INET6) {
        if (aLen < static_cast<sa_socklen_t>(sizeof(sockaddr_in6)) ||
            bLen < static_cast<sa_socklen_t>(sizeof(sockaddr_in6))) {
            return false;
        }
        const sockaddr_in6* ia = reinterpret_cast<const sockaddr_in6*>(&a);
        const sockaddr_in6* ib = reinterpret_cast<const sockaddr_in6*>(&b);
        return ia->sin6_port == ib->sin6_port &&
               ia->sin6_scope_id == ib->sin6_scope_id &&
               std::memcmp(ia->sin6_addr.s6_addr, ib->sin6_addr.s6_addr, 16u) == 0;
    }
    return false;
}

} // namespace

struct StandaloneOffloadServer::Impl {
    struct PlayerSession {
        std::uint64_t playerGuid = 0;
        std::uint32_t accountId = 0;
        std::uint32_t realmId = 1;
        std::uint64_t tokenId = 0;
        std::uint64_t routeId = 0;
        std::uint32_t keyId = 1;
        std::uint8_t routingKey[32] = {0};
        std::uint8_t mediaKey[32] = {0};
        std::uint64_t issuedAtMs = 0;
        std::uint64_t expiresAtMs = 0;
        bool bound = false;
        sockaddr_storage endpoint{};
        sa_socklen_t endpointLen = 0;
        ReplayWindow replay;
        std::uint64_t serverTtsSeq = 0;
    };

    struct PendingClaim {
        std::uint64_t playerGuid = 0;
        std::uint64_t routeId = 0;
        std::uint32_t keyId = 0;
        std::string tokenHex;
        std::uint64_t expiresAtMs = 0;
    };

    struct TcpConn {
        sa_socket_t sock = kInvalidSaSocket;
        std::string inBuf;
        std::string outBuf;
        std::size_t outSent = 0;
        bool done = false;
        std::uint64_t acceptedMs = 0;
    };

    mutable std::mutex mutex;
    std::mutex sendMutex;
    StandaloneOffloadConfig config;
    std::atomic<bool> running{false};
    std::atomic<bool> stopRequested{false};
    bool wsaStarted = false;
    sa_socket_t udpSock = kInvalidSaSocket;
    sa_socket_t tcpSock = kInvalidSaSocket;
    std::thread worker;

    ClientSttFn sttCallback;
    std::unordered_map<std::uint64_t, PlayerSession> players;
    std::unordered_map<std::uint64_t, std::uint64_t> routeToPlayer;
    std::unordered_map<std::string, PendingClaim> claims;

    ~Impl() { Stop(); }

    void Stop() {
        stopRequested.store(true);
        if (worker.joinable()) worker.join();
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::lock_guard<std::mutex> sendLock(sendMutex);
            CloseSaSocket(udpSock);
            udpSock = kInvalidSaSocket;
            CloseSaSocket(tcpSock);
            tcpSock = kInvalidSaSocket;
            for (auto& kv : players) {
                SecureWipe(kv.second.routingKey, 32u);
                SecureWipe(kv.second.mediaKey, 32u);
            }
            players.clear();
            routeToPlayer.clear();
            claims.clear();
#ifdef _WIN32
            if (wsaStarted) {
                WSACleanup();
                wsaStarted = false;
            }
#endif
        }
        running.store(false);
    }

    bool BindSockets(std::string* errOut) {
        std::string mediaBindHost;
        std::uint16_t mediaBindPort = 0;
        std::string ticketBindHost;
        std::uint16_t ticketBindPort = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            mediaBindHost = config.mediaBindHost;
            mediaBindPort = config.mediaBindPort;
            ticketBindHost = config.ticketBindHost;
            ticketBindPort = config.ticketBindPort;
        }
#ifdef _WIN32
        if (!wsaStarted) {
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
                if (errOut) *errOut = "WSAStartup failed";
                return false;
            }
            wsaStarted = true;
        }
#endif
        auto bindOne = [](const std::string& host, std::uint16_t port, bool isTcp) -> sa_socket_t {
            char portBuf[16];
            std::snprintf(portBuf, sizeof(portBuf), "%u", static_cast<unsigned>(port));
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = isTcp ? SOCK_STREAM : SOCK_DGRAM;
            hints.ai_protocol = isTcp ? IPPROTO_TCP : IPPROTO_UDP;
            hints.ai_flags = AI_PASSIVE;
            addrinfo* res = nullptr;
            if (getaddrinfo(host.c_str(), portBuf, &hints, &res) != 0 || !res) return kInvalidSaSocket;
            sa_socket_t sock = kInvalidSaSocket;
            for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
                sa_socket_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
                if (s == kInvalidSaSocket) continue;
#ifdef _WIN32
                int exclusive = 1;
                setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                           reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#else
                int one = 1;
                setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
#endif
                if (bind(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0 && SetNonBlocking(s)) {
                    if (!isTcp || listen(s, 16) == 0) {
                        sock = s;
                        break;
                    }
                }
                CloseSaSocket(s);
            }
            freeaddrinfo(res);
            return sock;
        };

        udpSock = bindOne(mediaBindHost, mediaBindPort, false);
        if (udpSock == kInvalidSaSocket) {
            if (errOut) *errOut = "failed to bind standalone UDP media port";
            return false;
        }
        tcpSock = bindOne(ticketBindHost, ticketBindPort, true);
        if (tcpSock == kInvalidSaSocket) {
            CloseSaSocket(udpSock);
            udpSock = kInvalidSaSocket;
            if (errOut) *errOut = "failed to bind standalone TCP ticket port";
            return false;
        }
        return true;
    }

    // Caller must hold mutex.
    void SweepExpiredLocked(std::uint64_t now) {
        for (std::unordered_map<std::string, PendingClaim>::iterator it = claims.begin();
             it != claims.end();) {
            if (now >= it->second.expiresAtMs) {
                it = claims.erase(it);
            } else {
                ++it;
            }
        }
        for (std::unordered_map<std::uint64_t, PlayerSession>::iterator it = players.begin();
             it != players.end();) {
            if (now >= it->second.expiresAtMs) {
                routeToPlayer.erase(it->second.routeId);
                SecureWipe(it->second.routingKey, 32u);
                SecureWipe(it->second.mediaKey, 32u);
                it = players.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::string HandleClaimLine(const std::string& line) {
        std::vector<std::string> parts;
        std::string cur;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '|') { parts.push_back(cur); cur.clear(); }
            else if (line[i] != '\r' && line[i] != '\n') cur.push_back(line[i]);
        }
        parts.push_back(cur);
        if (parts.size() != 4 || parts[0] != "V1" || parts[1] != "TCLAIM") {
            return "V1|TERR|malformed\n";
        }
        if (!IsValidHexToken(parts[2], kClaimIdHexChars) ||
            !IsValidHexToken(parts[3], kClaimTokenHexChars)) {
            return "V1|TERR|malformed\n";
        }
        const std::uint64_t now = WallNowMs();
        std::lock_guard<std::mutex> lock(mutex);
        auto cit = claims.find(parts[2]);
        if (cit == claims.end()) return "V1|TERR|not_found\n";
        const PendingClaim claim = cit->second;
        if (now >= claim.expiresAtMs) {
            claims.erase(cit);
            return "V1|TERR|expired\n";
        }
        // Validate the claim token before consuming the claim so a wrong token cannot burn it.
        if (!ConstantTimeStringEqual(parts[3], claim.tokenHex)) return "V1|TERR|bad_token\n";
        auto pit = players.find(claim.playerGuid);
        if (pit == players.end()) {
            claims.erase(cit);
            return "V1|TERR|session_gone\n";
        }
        const PlayerSession& s = pit->second;
        if (now >= s.expiresAtMs) {
            claims.erase(cit);
            return "V1|TERR|session_gone\n";
        }
        if (s.routeId != claim.routeId || s.keyId != claim.keyId) {
            claims.erase(cit);
            return "V1|TERR|stale_claim\n";
        }
        claims.erase(cit);
        std::ostringstream oss;
        oss << "V1|TICKET|"
            << HexU64(s.tokenId) << "|"
            << HexU64(s.routeId) << "|"
            << s.keyId << "|"
            << BytesToHex(s.routingKey, 32u) << "|"
            << BytesToHex(s.mediaKey, 32u) << "|"
            << "0|0|0|1|1|1|"
            << s.issuedAtMs << "|"
            << s.expiresAtMs << "|"
            << "0\n";
        return oss.str();
    }

    void HandleUdpPacket(const std::uint8_t* data, std::size_t len,
                         const sockaddr_storage& src, sa_socklen_t srcLen) {
        if (!data || len < kRelayHeaderBytes + kRelayRoutingTagBytes || len > kRelayMaxDatagramBytes) {
            return;
        }
        RelayMediaHeader hdr{};
        std::memcpy(&hdr, data, sizeof(hdr));
        if (hdr.version != kProtocolVersion || hdr.routeId == 0 || hdr.seq == 0) return;

        bool doStt = false;
        std::uint64_t sttGuid = 0;
        std::uint64_t sttSeq = hdr.seq;
        bool sttEos = (hdr.msgType == RELAY_MSG_CLIENT_STT_EOS);
        std::uint8_t mediaKey[32] = {0};
        ClientSttFn cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto rit = routeToPlayer.find(hdr.routeId);
            if (rit == routeToPlayer.end()) return;
            auto pit = players.find(rit->second);
            if (pit == players.end()) return;
            PlayerSession& s = pit->second;
            const std::uint64_t now = WallNowMs();
            if (now >= s.expiresAtMs) return;
            if (s.keyId != hdr.keyId) return;
            if (s.bound && !SameBoundEndpoint(src, srcLen, s.endpoint, s.endpointLen)) return;
            std::uint8_t expectedTag[32] = {0};
            if (!ComputeHmacSha256(s.routingKey, 32u, data, len - kRelayRoutingTagBytes, expectedTag) ||
                !ConstantTimeEqual(expectedTag, data + len - kRelayRoutingTagBytes, 32u)) {
                return;
            }
            if (!s.bound) {
                if (hdr.msgType != RELAY_MSG_HANDSHAKE) return;
                if (!s.replay.Accept(hdr.seq)) return;
                s.bound = true;
                s.endpoint = src;
                s.endpointLen = srcLen;
                return;
            }
            if (!s.replay.Accept(hdr.seq)) return;
            if (hdr.msgType == RELAY_MSG_CLIENT_STT || hdr.msgType == RELAY_MSG_CLIENT_STT_EOS) {
                doStt = true;
                sttGuid = s.playerGuid;
                std::memcpy(mediaKey, s.mediaKey, 32u);
                cb = sttCallback;
            }
        }
        if (doStt && cb) {
            const std::size_t ctLen = len - kRelayHeaderBytes - kRelayRoutingTagBytes;
            std::vector<std::uint8_t> opus;
            const bool ok = AesGcmDecrypt(mediaKey, hdr.iv, data, kRelayHeaderBytes,
                                          data + kRelayHeaderBytes, ctLen, opus);
            SecureWipe(mediaKey, 32u);
            if (ok && (sttEos || (!opus.empty() && opus.size() <= kMaxOpusPayloadBytes))) {
                cb(sttGuid, sttSeq, opus.empty() ? nullptr : opus.data(), opus.size(), sttEos);
            }
        } else {
            SecureWipe(mediaKey, 32u);
        }
    }

    void WorkerLoop() {
        std::vector<TcpConn> conns;
        std::uint64_t lastSweepMs = 0;
        while (!stopRequested.load()) {
            fd_set rset, wset;
            FD_ZERO(&rset);
            FD_ZERO(&wset);
            FD_SET(udpSock, &rset);
            FD_SET(tcpSock, &rset);
            sa_socket_t maxFd = (udpSock > tcpSock) ? udpSock : tcpSock;
            const std::uint64_t now = WallNowMs();
            if (lastSweepMs == 0 || now < lastSweepMs || now - lastSweepMs >= 1000ULL) {
                lastSweepMs = now;
                std::lock_guard<std::mutex> lock(mutex);
                SweepExpiredLocked(now);
            }
            for (std::size_t i = 0; i < conns.size(); ++i) {
                if (conns[i].sock == kInvalidSaSocket) continue;
                if (now - conns[i].acceptedMs > 2000ULL) {
                    CloseSaSocket(conns[i].sock);
                    conns[i].sock = kInvalidSaSocket;
                    continue;
                }
                if (!conns[i].done) FD_SET(conns[i].sock, &rset);
                if (conns[i].outSent < conns[i].outBuf.size()) FD_SET(conns[i].sock, &wset);
                if (conns[i].sock > maxFd) maxFd = conns[i].sock;
            }
            timeval tv{0, 20000};
            if (select(static_cast<int>(maxFd) + 1, &rset, &wset, nullptr, &tv) > 0) {
                if (FD_ISSET(udpSock, &rset)) {
                    for (int k = 0; k < 32; ++k) {
                        std::uint8_t buf[1500];
                        sockaddr_storage src{};
                        sa_socklen_t slen = sizeof(src);
                        const int n = recvfrom(udpSock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                               reinterpret_cast<sockaddr*>(&src), &slen);
                        if (n <= 0) break;
                        HandleUdpPacket(buf, static_cast<std::size_t>(n), src, slen);
                    }
                }
                if (FD_ISSET(tcpSock, &rset)) {
                    sockaddr_storage sa{};
                    sa_socklen_t slen = sizeof(sa);
                    sa_socket_t c = accept(tcpSock, reinterpret_cast<sockaddr*>(&sa), &slen);
                    if (c != kInvalidSaSocket) {
                        if (conns.size() < 16u && SetNonBlocking(c)) {
                            TcpConn tc;
                            tc.sock = c;
                            tc.acceptedMs = now;
                            conns.push_back(tc);
                        } else {
                            CloseSaSocket(c);
                        }
                    }
                }
                for (std::size_t i = 0; i < conns.size(); ++i) {
                    TcpConn& c = conns[i];
                    if (c.sock == kInvalidSaSocket) continue;
                    if (FD_ISSET(c.sock, &rset)) {
                        char buf[512];
                        const int n = recv(c.sock, buf, sizeof(buf), 0);
                        if (n <= 0) {
                            CloseSaSocket(c.sock);
                            c.sock = kInvalidSaSocket;
                            continue;
                        }
                        c.inBuf.append(buf, static_cast<std::size_t>(n));
                        const std::size_t nl = c.inBuf.find('\n');
                        if (nl != std::string::npos) {
                            c.outBuf = HandleClaimLine(c.inBuf.substr(0, nl));
                            c.done = true;
                        } else if (c.inBuf.size() > 512u) {
                            CloseSaSocket(c.sock);
                            c.sock = kInvalidSaSocket;
                            continue;
                        }
                    }
                    if (c.sock != kInvalidSaSocket && c.outSent < c.outBuf.size() &&
                        FD_ISSET(c.sock, &wset)) {
                        const int n = send(c.sock, c.outBuf.data() + c.outSent,
                                           static_cast<int>(c.outBuf.size() - c.outSent),
                                           SendNoSigpipeFlags());
                        if (n > 0) {
                            c.outSent += static_cast<std::size_t>(n);
                            if (c.outSent >= c.outBuf.size()) {
                                CloseSaSocket(c.sock);
                                c.sock = kInvalidSaSocket;
                            }
                        }
                    }
                }
            }
            conns.erase(std::remove_if(conns.begin(), conns.end(),
                                       [](const TcpConn& tc) { return tc.sock == kInvalidSaSocket; }),
                        conns.end());
        }
    }
};

StandaloneOffloadServer::StandaloneOffloadServer() : m_impl(new Impl()) {}
StandaloneOffloadServer::~StandaloneOffloadServer() { Stop(); }

bool StandaloneOffloadServer::Start(const StandaloneOffloadConfig& config, std::string* outError) {
    if (m_impl->running.load()) return true;
    if (!config.enabled || config.mediaBindPort == 0 || config.ticketBindPort == 0) {
        if (outError) *outError = "standalone offload disabled or invalid port";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->config = config;
    }
    if (!m_impl->BindSockets(outError)) return false;
    m_impl->stopRequested.store(false);
    m_impl->running.store(true);
    try {
        m_impl->worker = std::thread(&Impl::WorkerLoop, m_impl.get());
    } catch (...) {
        m_impl->Stop();
        if (outError) *outError = "failed to spawn standalone offload worker";
        return false;
    }
    return true;
}

void StandaloneOffloadServer::Stop() { m_impl->Stop(); }
bool StandaloneOffloadServer::IsRunning() const { return m_impl->running.load(); }

void StandaloneOffloadServer::SetClientSttCallback(ClientSttFn callback) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->sttCallback = std::move(callback);
}

bool StandaloneOffloadServer::IssuePlayerTicketCap(std::uint64_t playerGuid,
                                                   std::uint32_t accountId,
                                                   std::uint32_t realmId,
                                                   std::string& outTcapFrame) {
    outTcapFrame.clear();
    if (!m_impl->running.load() || playerGuid == 0) return false;
    std::uint8_t randBuf[96] = {0};
    if (!FillCsprng(randBuf, sizeof(randBuf))) return false;

    std::uint64_t tokenId = 0, routeId = 0;
    std::uint32_t keyId = 0;
    std::memcpy(&tokenId, randBuf + 0, 8);
    std::memcpy(&routeId, randBuf + 8, 8);
    std::memcpy(&keyId, randBuf + 16, 4);
    if (tokenId == 0) tokenId = 1;
    if (routeId == 0) routeId = 1;
    // Never mint a random player routeId in the synthetic spatial-TTS namespace (top byte 0xFE).
    if (IsSyntheticTtsRouteId(routeId)) {
        routeId = (routeId & 0x00FFFFFFFFFFFFFFULL) | 0x0100000000000000ULL;
    }
    if (keyId == 0) keyId = 1;

    std::uint8_t claimIdBytes[16], claimTokBytes[32];
    if (!FillCsprng(claimIdBytes, sizeof(claimIdBytes)) ||
        !FillCsprng(claimTokBytes, sizeof(claimTokBytes))) {
        SecureWipe(randBuf, sizeof(randBuf));
        return false;
    }
    const std::string claimId = BytesToHex(claimIdBytes, sizeof(claimIdBytes));
    const std::string claimTok = BytesToHex(claimTokBytes, sizeof(claimTokBytes));
    const std::uint64_t now = WallNowMs();
    std::string advertiseHost;
    std::uint16_t mediaBindPort = 0;
    std::string ticketBindHost;
    std::uint16_t ticketBindPort = 0;
    bool minted = false;

    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        advertiseHost = m_impl->config.advertiseHost;
        mediaBindPort = m_impl->config.mediaBindPort;
        ticketBindHost = m_impl->config.ticketBindHost;
        ticketBindPort = m_impl->config.ticketBindPort;

        if (!IsSafeAddonToken(advertiseHost, kTcapHostTokenMaxLen) ||
            !IsSafeAddonToken(ticketBindHost, kTcapHostTokenMaxLen) ||
            mediaBindPort == 0 || ticketBindPort == 0) {
            std::fprintf(stderr,
                         "[mod-twow-voice-integration] Standalone TCAP rejected: unsafe advertiseHost/ticketBindHost or invalid port.\n");
        } else {
            std::ostringstream oss;
            oss << "V1|TCAP|" << advertiseHost << "|" << mediaBindPort
                << "|" << ticketBindHost << "|" << ticketBindPort
                << "|" << claimId << "|" << claimTok;
            const std::string frame = oss.str();
            if (frame.empty() || frame.size() > kMaxTcapFrameBytes) {
                std::fprintf(stderr,
                             "[mod-twow-voice-integration] Standalone TCAP rejected: frame exceeds %u bytes.\n",
                             static_cast<unsigned>(kMaxTcapFrameBytes));
            } else {
                m_impl->SweepExpiredLocked(now);
                std::size_t playerClaimCount = 0;
                for (std::unordered_map<std::string, Impl::PendingClaim>::const_iterator it =
                         m_impl->claims.begin(); it != m_impl->claims.end(); ++it) {
                    if (it->second.playerGuid == playerGuid) ++playerClaimCount;
                }
                if (m_impl->claims.size() - playerClaimCount >= kMaxClaims) {
                    std::fprintf(stderr,
                                 "[mod-twow-voice-integration] Standalone TCAP rejected: claim store full (%u).\n",
                                 static_cast<unsigned>(kMaxClaims));
                } else {
                    // Invalidate any prior pending claims for this player on reissue.
                    for (std::unordered_map<std::string, Impl::PendingClaim>::iterator it =
                             m_impl->claims.begin(); it != m_impl->claims.end();) {
                        if (it->second.playerGuid == playerGuid) {
                            it = m_impl->claims.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    auto oldIt = m_impl->players.find(playerGuid);
                    if (oldIt != m_impl->players.end()) {
                        m_impl->routeToPlayer.erase(oldIt->second.routeId);
                        SecureWipe(oldIt->second.routingKey, 32u);
                        SecureWipe(oldIt->second.mediaKey, 32u);
                    }
                    Impl::PlayerSession& s = m_impl->players[playerGuid];
                    s.playerGuid = playerGuid;
                    s.accountId = accountId;
                    s.realmId = realmId ? realmId : 1u;
                    s.tokenId = tokenId;
                    s.routeId = routeId;
                    s.keyId = keyId;
                    std::memcpy(s.routingKey, randBuf + 20, 32u);
                    std::memcpy(s.mediaKey, randBuf + 52, 32u);
                    s.issuedAtMs = now;
                    s.expiresAtMs = now + static_cast<std::uint64_t>(m_impl->config.ticketTtlMs);
                    s.bound = false;
                    s.replay.Reset();
                    s.serverTtsSeq = 0;
                    m_impl->routeToPlayer[routeId] = playerGuid;

                    Impl::PendingClaim pc;
                    pc.playerGuid = playerGuid;
                    pc.routeId = routeId;
                    pc.keyId = keyId;
                    pc.tokenHex = claimTok;
                    pc.expiresAtMs = now + static_cast<std::uint64_t>(m_impl->config.claimTtlMs);
                    m_impl->claims[claimId] = pc;
                    outTcapFrame = frame;
                    minted = true;
                }
            }
        }
    }
    SecureWipe(randBuf, sizeof(randBuf));
    return minted;
}

bool StandaloneOffloadServer::NeedsTicketRefresh(std::uint64_t playerGuid) const {
    if (!m_impl->running.load() || playerGuid == 0) return false;
    const std::uint64_t now = WallNowMs();
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    auto it = m_impl->players.find(playerGuid);
    if (it == m_impl->players.end()) return true;
    return (now + (m_impl->config.ticketTtlMs / 3u)) >= it->second.expiresAtMs;
}

void StandaloneOffloadServer::RevokePlayer(std::uint64_t playerGuid) {
    if (playerGuid == 0) return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    for (std::unordered_map<std::string, Impl::PendingClaim>::iterator cit =
             m_impl->claims.begin(); cit != m_impl->claims.end();) {
        if (cit->second.playerGuid == playerGuid) {
            cit = m_impl->claims.erase(cit);
        } else {
            ++cit;
        }
    }
    auto it = m_impl->players.find(playerGuid);
    if (it != m_impl->players.end()) {
        m_impl->routeToPlayer.erase(it->second.routeId);
        SecureWipe(it->second.routingKey, 32u);
        SecureWipe(it->second.mediaKey, 32u);
        m_impl->players.erase(it);
    }
}

bool StandaloneOffloadServer::SendServerTtsOpus(std::uint64_t playerGuid,
                                                std::uint16_t flags,
                                                const std::uint8_t* opus,
                                                std::size_t opusLen) {
    if (!m_impl->running.load() || playerGuid == 0 || !opus || opusLen == 0 ||
        opusLen > kMaxOpusPayloadBytes) {
        return false;
    }
    std::uint8_t mediaKey[32] = {0}, routingKey[32] = {0};
    RelayMediaHeader hdr{};
    sockaddr_storage dst{};
    sa_socklen_t dstLen = 0;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto it = m_impl->players.find(playerGuid);
        if (it == m_impl->players.end()) return false;
        Impl::PlayerSession& s = it->second;
        if (WallNowMs() >= s.expiresAtMs) return false;
        if (!s.bound || s.endpointLen <= 0) return false;
        ++s.serverTtsSeq;
        hdr.version = kProtocolVersion;
        hdr.msgType = RELAY_MSG_SERVER_TTS;
        hdr.flags = flags;
        hdr.routeId = s.routeId;
        hdr.seq = s.serverTtsSeq;
        hdr.keyId = s.keyId;
        std::uint8_t salt[4] = {0};
        if (!FillCsprng(salt, sizeof(salt))) return false;
        std::memcpy(hdr.iv, salt, 4u);
        for (int b = 0; b < 8; ++b) {
            hdr.iv[4 + b] = static_cast<std::uint8_t>((hdr.seq >> ((7 - b) * 8)) & 0xFFu);
        }
        std::memcpy(mediaKey, s.mediaKey, 32u);
        std::memcpy(routingKey, s.routingKey, 32u);
        dst = s.endpoint;
        dstLen = s.endpointLen;
    }
    std::uint8_t hdrBytes[kRelayHeaderBytes];
    std::memcpy(hdrBytes, &hdr, sizeof(hdrBytes));
    std::vector<std::uint8_t> ctAndTag;
    const bool encOk = AesGcmEncrypt(mediaKey, hdr.iv, hdrBytes, sizeof(hdrBytes), opus, opusLen, ctAndTag);
    SecureWipe(mediaKey, 32u);
    if (!encOk || ctAndTag.empty()) {
        SecureWipe(routingKey, 32u);
        return false;
    }
    std::vector<std::uint8_t> wire;
    wire.reserve(kRelayHeaderBytes + ctAndTag.size() + kRelayRoutingTagBytes);
    wire.insert(wire.end(), hdrBytes, hdrBytes + sizeof(hdrBytes));
    wire.insert(wire.end(), ctAndTag.begin(), ctAndTag.end());
    std::uint8_t tag[32] = {0};
    ComputeHmacSha256(routingKey, 32u, wire.data(), wire.size(), tag);
    SecureWipe(routingKey, 32u);
    wire.insert(wire.end(), tag, tag + 32u);

    std::lock_guard<std::mutex> sendLock(m_impl->sendMutex);
    if (m_impl->udpSock == kInvalidSaSocket) return false;
    const int sent = sendto(m_impl->udpSock, reinterpret_cast<const char*>(wire.data()),
                            static_cast<int>(wire.size()), SendNoSigpipeFlags(),
                            reinterpret_cast<const sockaddr*>(&dst), dstLen);
    return sent == static_cast<int>(wire.size());
}

} // namespace twow_voice
