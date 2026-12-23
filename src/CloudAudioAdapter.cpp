// Out-of-line entry points and the Windows WinHTTP TLS transport for the Cloud Audio Adapter
// (C++14-clean). All validation, worker-pool, retry/backoff, budget and provider seams are
// implemented inline in CloudAudioAdapter.h so unit tests can exercise them without core code.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "CloudAudioAdapter.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace twow_voice {

std::shared_ptr<ICloudAudioProvider> CreateDefaultCloudAudioProvider() {
#ifdef _WIN32
    // Real HTTPS/TLS transport (WinHTTP) on Windows. Policy/cap/consent/key gates still fail
    // closed inside OpenAiAudioProvider and CloudAudioAdapter before any HTTP request is made.
    return std::make_shared<OpenAiAudioProvider>(std::make_shared<WinHttpCloudAudioTransport>());
#else
    // POSIX OpenSSL HTTPS/TLS transport on Linux/macOS server builds (still fail-closed on
    // policy/cap/consent/key checks inside OpenAiAudioProvider and CloudAudioAdapter).
    return std::make_shared<OpenAiAudioProvider>(std::make_shared<OpenSslCloudAudioTransport>());
#endif
}

namespace {

bool IsSafeHttpHeaderName(const std::string& name) {
    if (name.empty() || name.size() > 64) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        if (!ok) return false;
    }
    return true;
}

bool IsSafeHttpHeaderValue(const std::string& value) {
    if (value.size() > 4096) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (ch < 0x20 || ch >= 0x7F) return false; // rejects CR/LF/control and non-ASCII
    }
    return true;
}

bool TransportFailure(CloudAudioHttpResponse& response, const std::string& code) {
    response.transportOk = false;
    response.error = code.empty() ? std::string("transport_error") : code;
    return false;
}

std::int64_t CurrentUnixSeconds() {
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

#ifdef _WIN32

namespace {

struct WinHttpHandle {
    HINTERNET handle;
    explicit WinHttpHandle(HINTERNET value = nullptr) : handle(value) {}
    ~WinHttpHandle() {
        if (handle) WinHttpCloseHandle(handle);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    bool valid() const { return handle != nullptr; }
};

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return std::wstring();
    const int needed = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0);
    if (needed <= 0) return std::wstring();
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        &out[0], needed);
    return out;
}

std::string WideToUtf8(const wchar_t* data, int length) {
    if (!data || length <= 0) return std::string();
    const int needed = WideCharToMultiByte(CP_UTF8, 0, data, length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0 || needed > 4096) return std::string();
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, data, length, &out[0], needed, nullptr, nullptr);
    return out;
}

bool QueryStatusCode(HINTERNET request, DWORD& outStatus) {
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(request,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }
    outStatus = status;
    return true;
}

bool QueryHeaderString(HINTERNET request, DWORD infoLevel, LPCWSTR name, std::string& out) {
    out.clear();
    DWORD size = 0;
    WinHttpQueryHeaders(request, infoLevel, name, nullptr, &size, WINHTTP_NO_HEADER_INDEX);
    if (size == 0 || size > 1024u * sizeof(wchar_t)) return false;
    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 2, L'\0');
    DWORD actual = size;
    if (!WinHttpQueryHeaders(request, infoLevel, name, &buffer[0], &actual,
                             WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }
    std::size_t length = actual / sizeof(wchar_t);
    if (length > buffer.size()) return false;
    while (length > 0 && buffer[length - 1] == L'\0') --length;
    if (length == 0) return true;
    out = WideToUtf8(&buffer[0], static_cast<int>(length));
    return true;
}

} // namespace

WinHttpCloudAudioTransport::WinHttpCloudAudioTransport() {}

WinHttpCloudAudioTransport::~WinHttpCloudAudioTransport() {}

bool WinHttpCloudAudioTransport::Send(const CloudAudioHttpRequest& request,
                                      CloudAudioHttpResponse& response) {
    response = CloudAudioHttpResponse();
    if (request.method != "POST") return TransportFailure(response, "method_not_allowed");

    CloudAudioEndpoint endpoint;
    if (!ParseCloudAudioHttpsEndpoint(request.url, endpoint) || !endpoint.valid)
        return TransportFailure(response, "https_endpoint_required");

    if (request.body.size() > 64u * 1024u * 1024u)
        return TransportFailure(response, "request_body_too_large");

    // Build headers after validating every name/value; never echo header values in errors.
    std::string headerText;
    if (!request.contentType.empty()) {
        if (!IsSafeHttpHeaderValue(request.contentType))
            return TransportFailure(response, "invalid_request_header");
        headerText += "Content-Type: " + request.contentType + "\r\n";
    }
    for (std::map<std::string, std::string>::const_iterator it = request.headers.begin();
         it != request.headers.end(); ++it) {
        if (!IsSafeHttpHeaderName(it->first) || !IsSafeHttpHeaderValue(it->second))
            return TransportFailure(response, "invalid_request_header");
        headerText += it->first + ": " + it->second + "\r\n";
    }

    const std::wstring hostWide = Utf8ToWide(endpoint.host);
    const std::wstring pathWide = Utf8ToWide(endpoint.path);
    const std::wstring headersWide = Utf8ToWide(headerText);
    if (hostWide.empty() || pathWide.empty() || (!headerText.empty() && headersWide.empty()))
        return TransportFailure(response, "invalid_request_encoding");

    std::uint32_t timeoutMs = request.timeoutMs;
    if (timeoutMs < 1000u) timeoutMs = 1000u;
    if (timeoutMs > 120000u) timeoutMs = 120000u;
    const int connectTimeoutMs = static_cast<int>(std::min<std::uint32_t>(timeoutMs, 10000u));
    const int requestTimeoutMs = static_cast<int>(timeoutMs);

    WinHttpHandle session(WinHttpOpen(L"TwowVoiceCloudAudio/1.0",
                                      WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.valid())
        return TransportFailure(response, DescribeCloudTransportError(GetLastError()));

    WinHttpSetTimeouts(session.handle, connectTimeoutMs, connectTimeoutMs,
                       requestTimeoutMs, requestTimeoutMs);

    WinHttpHandle connection(WinHttpConnect(session.handle, hostWide.c_str(), endpoint.port, 0));
    if (!connection.valid())
        return TransportFailure(response, DescribeCloudTransportError(GetLastError()));

    WinHttpHandle httpRequest(WinHttpOpenRequest(connection.handle, L"POST", pathWide.c_str(),
                                                 nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                 WINHTTP_FLAG_SECURE));
    if (!httpRequest.valid())
        return TransportFailure(response, DescribeCloudTransportError(GetLastError()));

    // No automatic redirects/cookies/auth challenges on the bearer-token path.
    DWORD disabledFeatures = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES |
                             WINHTTP_DISABLE_AUTHENTICATION;
    WinHttpSetOption(httpRequest.handle, WINHTTP_OPTION_DISABLE_FEATURE,
                     &disabledFeatures, sizeof(disabledFeatures));

    LPCWSTR headersPtr = headersWide.empty() ? nullptr : headersWide.c_str();
    const DWORD headersLength = headersWide.empty() ? 0u : static_cast<DWORD>(-1);
    const DWORD bodyLength = static_cast<DWORD>(request.body.size());
    LPVOID bodyPtr = request.body.empty() ? nullptr
                                          : const_cast<char*>(request.body.data());
    if (!WinHttpSendRequest(httpRequest.handle, headersPtr, headersLength,
                            bodyPtr, bodyLength, bodyLength, 0)) {
        return TransportFailure(response, DescribeCloudTransportError(GetLastError()));
    }
    if (!WinHttpReceiveResponse(httpRequest.handle, nullptr))
        return TransportFailure(response, DescribeCloudTransportError(GetLastError()));

    DWORD statusCode = 0;
    if (!QueryStatusCode(httpRequest.handle, statusCode))
        return TransportFailure(response, "status_query_failed");
    response.statusCode = static_cast<int>(statusCode);

    std::string contentType;
    if (QueryHeaderString(httpRequest.handle, WINHTTP_QUERY_CONTENT_TYPE,
                          WINHTTP_HEADER_NAME_BY_INDEX, contentType)) {
        if (contentType.size() > 128) contentType.resize(128);
        response.contentType = contentType;
    }
    if (IsRetryAfterHttpStatus(response.statusCode)) {
        std::string retryAfter;
        if (QueryHeaderString(httpRequest.handle, WINHTTP_QUERY_CUSTOM, L"Retry-After",
                              retryAfter)) {
            response.retryAfterSeconds =
                ParseRetryAfterHeaderSeconds(retryAfter, CurrentUnixSeconds());
        }
    }

    std::size_t maxBytes = request.maxResponseBytes;
    if (maxBytes == 0) maxBytes = 65536u;
    if (maxBytes > 64u * 1024u * 1024u) maxBytes = 64u * 1024u * 1024u;

    std::string body;
    body.reserve(std::min<std::size_t>(maxBytes, 65536u));
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(httpRequest.handle, &available))
            return TransportFailure(response, DescribeCloudTransportError(GetLastError()));
        if (available == 0) break;
        if (body.size() > maxBytes) return TransportFailure(response, "response_too_large");
        const std::size_t remaining = maxBytes - body.size();
        const std::uint64_t capped = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(available),
            std::min<std::uint64_t>(8192u, static_cast<std::uint64_t>(remaining) + 1u));
        DWORD toRead = static_cast<DWORD>(capped == 0 ? 1u : capped);
        char buffer[8192];
        if (toRead > static_cast<DWORD>(sizeof(buffer)))
            toRead = static_cast<DWORD>(sizeof(buffer));
        DWORD bytesRead = 0;
        if (!WinHttpReadData(httpRequest.handle, buffer, toRead, &bytesRead))
            return TransportFailure(response, DescribeCloudTransportError(GetLastError()));
        if (bytesRead == 0) break;
        body.append(buffer, static_cast<std::size_t>(bytesRead));
        if (body.size() > maxBytes) return TransportFailure(response, "response_too_large");
    }

    response.body.swap(body);
    response.transportOk = true;
    return true;
}

#else // !_WIN32

namespace {

std::string LowerHttpAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    return out;
}

std::string TrimHttpWhitespace(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool DecodeChunkedBody(const std::string& encoded, std::size_t maxBytes, std::string& out) {
    out.clear();
    std::size_t pos = 0;
    while (pos < encoded.size()) {
        const std::size_t lineEnd = encoded.find("\r\n", pos);
        if (lineEnd == std::string::npos) return false;
        std::string sizeToken = encoded.substr(pos, lineEnd - pos);
        const std::size_t semi = sizeToken.find(';');
        if (semi != std::string::npos) sizeToken.resize(semi);
        sizeToken = TrimHttpWhitespace(sizeToken);
        if (sizeToken.empty()) return false;
        char* endPtr = nullptr;
        const unsigned long chunkSize = std::strtoul(sizeToken.c_str(), &endPtr, 16);
        if (endPtr == sizeToken.c_str() || *endPtr != '\0') return false;
        pos = lineEnd + 2;
        if (chunkSize == 0) {
            return true;
        }
        if (chunkSize > maxBytes || out.size() + chunkSize > maxBytes) return false;
        if (pos + chunkSize + 2 > encoded.size()) return false;
        out.append(encoded, pos, static_cast<std::size_t>(chunkSize));
        pos += static_cast<std::size_t>(chunkSize);
        if (encoded.compare(pos, 2, "\r\n") != 0) return false;
        pos += 2;
    }
    return false;
}

} // namespace

OpenSslCloudAudioTransport::OpenSslCloudAudioTransport() {}

OpenSslCloudAudioTransport::~OpenSslCloudAudioTransport() {}

bool OpenSslCloudAudioTransport::Send(const CloudAudioHttpRequest& request,
                                      CloudAudioHttpResponse& response) {
    response = CloudAudioHttpResponse();
    if (request.method != "POST") return TransportFailure(response, "method_not_allowed");

    CloudAudioEndpoint endpoint;
    if (!ParseCloudAudioHttpsEndpoint(request.url, endpoint) || !endpoint.valid)
        return TransportFailure(response, "https_endpoint_required");
    if (request.body.size() > 64u * 1024u * 1024u)
        return TransportFailure(response, "request_body_too_large");

    for (std::size_t i = 0; i < endpoint.host.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(endpoint.host[i]);
        if (c <= 0x20 || c >= 0x7F) return TransportFailure(response, "invalid_endpoint_host");
    }
    for (std::size_t i = 0; i < endpoint.path.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(endpoint.path[i]);
        if (c <= 0x20 || c >= 0x7F) return TransportFailure(response, "invalid_endpoint_path");
    }

    std::string rawReq = "POST " + endpoint.path + " HTTP/1.1\r\n";
    rawReq += "Host: " + endpoint.host;
    if (endpoint.port != 443) rawReq += ":" + std::to_string(endpoint.port);
    rawReq += "\r\nUser-Agent: TwowVoiceCloudAudio/1.0\r\n";
    rawReq += "Connection: close\r\n";
    if (!request.contentType.empty()) {
        if (!IsSafeHttpHeaderValue(request.contentType))
            return TransportFailure(response, "invalid_request_header");
        rawReq += "Content-Type: " + request.contentType + "\r\n";
    }
    for (std::map<std::string, std::string>::const_iterator it = request.headers.begin();
         it != request.headers.end(); ++it) {
        if (!IsSafeHttpHeaderName(it->first) || !IsSafeHttpHeaderValue(it->second))
            return TransportFailure(response, "invalid_request_header");
        rawReq += it->first + ": " + it->second + "\r\n";
    }
    rawReq += "Content-Length: " + std::to_string(request.body.size()) + "\r\n\r\n";
    rawReq += request.body;

    std::uint32_t timeoutMs = request.timeoutMs;
    if (timeoutMs < 1000u) timeoutMs = 1000u;
    if (timeoutMs > 120000u) timeoutMs = 120000u;
    const int connectTimeoutMs = static_cast<int>(std::min<std::uint32_t>(timeoutMs, 10000u));

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    const std::string portStr = std::to_string(endpoint.port);
    if (getaddrinfo(endpoint.host.c_str(), portStr.c_str(), &hints, &res) != 0 || res == nullptr) {
        if (res != nullptr) freeaddrinfo(res);
        return TransportFailure(response, "dns_resolution_failed");
    }

    int fd = -1;
    for (addrinfo* p = res; p != nullptr && fd < 0; p = p->ai_next) {
        const int s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s < 0) continue;
        const int flags = fcntl(s, F_GETFL, 0);
        if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) != 0) {
            close(s);
            continue;
        }
        const int rc = connect(s, p->ai_addr, p->ai_addrlen);
        if (rc != 0 && errno != EINPROGRESS) {
            close(s);
            continue;
        }
        if (rc != 0) {
            pollfd pfd{};
            pfd.fd = s;
            pfd.events = POLLOUT;
            if (poll(&pfd, 1, connectTimeoutMs) <= 0) {
                close(s);
                continue;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &soLen) != 0 || soErr != 0) {
                close(s);
                continue;
            }
        }
        (void)fcntl(s, F_SETFL, flags); // blocking with SO_RCVTIMEO/SO_SNDTIMEO
        timeval tv{};
        tv.tv_sec = static_cast<long>(timeoutMs / 1000u);
        tv.tv_usec = static_cast<long>((timeoutMs % 1000u) * 1000u);
        (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        fd = s;
    }
    freeaddrinfo(res);
    if (fd < 0) return TransportFailure(response, "tcp_connect_failed");

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr) {
        close(fd);
        return TransportFailure(response, "tls_context_failed");
    }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_default_verify_paths(ctx);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);

    SSL* ssl = SSL_new(ctx);
    if (ssl == nullptr) {
        SSL_CTX_free(ctx);
        close(fd);
        return TransportFailure(response, "tls_session_failed");
    }
    (void)SSL_set_tlsext_host_name(ssl, endpoint.host.c_str());
    (void)SSL_set1_host(ssl, endpoint.host.c_str());
    SSL_set_fd(ssl, fd);

    if (SSL_connect(ssl) != 1 || SSL_get_verify_result(ssl) != X509_V_OK) {
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        close(fd);
        return TransportFailure(response, "tls_verify_failed");
    }

    std::size_t sent = 0;
    while (sent < rawReq.size()) {
        const int n = SSL_write(ssl, rawReq.data() + sent,
                                static_cast<int>(std::min<std::size_t>(rawReq.size() - sent, 16384u)));
        if (n <= 0) {
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            close(fd);
            return TransportFailure(response, "tls_write_failed");
        }
        sent += static_cast<std::size_t>(n);
    }

    std::size_t maxBytes = request.maxResponseBytes;
    if (maxBytes == 0) maxBytes = 65536u;
    if (maxBytes > 64u * 1024u * 1024u) maxBytes = 64u * 1024u * 1024u;
    const std::size_t hardReadCap = maxBytes + 65536u;

    std::string rawResp;
    rawResp.reserve(std::min<std::size_t>(hardReadCap, 65536u));
    char buf[8192];
    for (;;) {
        const int got = SSL_read(ssl, buf, sizeof(buf));
        if (got <= 0) break;
        if (rawResp.size() + static_cast<std::size_t>(got) > hardReadCap) {
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            close(fd);
            return TransportFailure(response, "response_too_large");
        }
        rawResp.append(buf, static_cast<std::size_t>(got));
    }

    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);

    const std::size_t headerEnd = rawResp.find("\r\n\r\n");
    if (headerEnd == std::string::npos) return TransportFailure(response, "malformed_http_response");
    const std::string headerBlock = rawResp.substr(0, headerEnd);
    const std::string bodyRaw = rawResp.substr(headerEnd + 4);

    const std::size_t firstCrlf = headerBlock.find("\r\n");
    const std::string statusLine = (firstCrlf == std::string::npos)
        ? headerBlock : headerBlock.substr(0, firstCrlf);
    int statusCode = 0;
    if (std::sscanf(statusLine.c_str(), "HTTP/%*d.%*d %d", &statusCode) != 1 || statusCode <= 0) {
        return TransportFailure(response, "invalid_http_status");
    }
    response.statusCode = statusCode;

    bool chunked = false;
    std::size_t pos = (firstCrlf == std::string::npos) ? headerBlock.size() : (firstCrlf + 2);
    while (pos < headerBlock.size()) {
        const std::size_t next = headerBlock.find("\r\n", pos);
        const std::string line = (next == std::string::npos)
            ? headerBlock.substr(pos) : headerBlock.substr(pos, next - pos);
        pos = (next == std::string::npos) ? headerBlock.size() : (next + 2);
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = LowerHttpAscii(TrimHttpWhitespace(line.substr(0, colon)));
        const std::string val = TrimHttpWhitespace(line.substr(colon + 1));
        if (key == "content-type") {
            response.contentType = val.size() > 128 ? val.substr(0, 128) : val;
        } else if (key == "retry-after" && IsRetryAfterHttpStatus(response.statusCode)) {
            response.retryAfterSeconds = ParseRetryAfterHeaderSeconds(val, CurrentUnixSeconds());
        } else if (key == "transfer-encoding" &&
                   LowerHttpAscii(val).find("chunked") != std::string::npos) {
            chunked = true;
        }
    }

    if (chunked) {
        if (!DecodeChunkedBody(bodyRaw, maxBytes, response.body)) {
            return TransportFailure(response, "chunked_decode_failed");
        }
    } else {
        if (bodyRaw.size() > maxBytes) return TransportFailure(response, "response_too_large");
        response.body = bodyRaw;
    }

    response.transportOk = true;
    return true;
}

#endif // _WIN32

} // namespace twow_voice
