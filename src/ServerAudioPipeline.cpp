#include "ServerAudioPipeline.h"

#include "WorkerIpc.hpp"

#ifdef TWOW_VOICE_HAS_OPUS
#include <opus.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

namespace twow_voice {

namespace {

std::uint64_t SteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::uint32_t NextNonZeroJobId(std::uint32_t& counter) {
    ++counter;
    if (counter == 0u) counter = 1u;
    return counter;
}

std::uint32_t NextNonZeroJobIdAtomic(std::atomic<std::uint32_t>& counter) {
    for (;;) {
        std::uint32_t cur = counter.load(std::memory_order_relaxed);
        std::uint32_t next = cur + 1u;
        if (next == 0u) next = 1u;
        if (counter.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
            return next;
        }
    }
}

std::uint32_t ClampU32(std::uint32_t value, std::uint32_t lo, std::uint32_t hi) {
    return value < lo ? lo : (value > hi ? hi : value);
}

struct PacerStreamKey {
    std::uint64_t listenerGuid = 0;
    std::uint64_t spatialRouteId = 0;

    bool operator==(const PacerStreamKey& other) const noexcept {
        return listenerGuid == other.listenerGuid &&
               spatialRouteId == other.spatialRouteId;
    }
};

struct PacerStreamKeyHash {
    std::size_t operator()(const PacerStreamKey& key) const noexcept {
        std::uint64_t h = key.listenerGuid;
        h ^= key.spatialRouteId + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

const char* JobEndStatusName(ipc::JobEndStatus status) {
    switch (status) {
        case ipc::JobEndStatus::Ok: return "Ok";
        case ipc::JobEndStatus::Cancelled: return "Cancelled";
        case ipc::JobEndStatus::Expired: return "Expired";
        case ipc::JobEndStatus::Error: return "Error";
        case ipc::JobEndStatus::PcmCapExceeded: return "PcmCapExceeded";
        default: return "Unknown";
    }
}

bool FileExistsPath(const std::string& path) {
    if (path.empty()) return false;
#ifdef _WIN32
    const DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool DirExistsPath(const std::string& path) {
    if (path.empty()) return false;
#ifdef _WIN32
    const DWORD attr = GetFileAttributesA(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

std::string ResolveAbsolutePath(const std::string& path) {
    if (path.empty()) return path;
#ifdef _WIN32
    char buf[4096] = {};
    const DWORD len = GetFullPathNameA(path.c_str(), sizeof(buf), buf, nullptr);
    if (len > 0 && len < sizeof(buf)) {
        return std::string(buf, len);
    }
    return path;
#else
    char* rp = realpath(path.c_str(), nullptr);
    if (rp != nullptr) {
        std::string out(rp);
        std::free(rp);
        return out;
    }
    return path;
#endif
}

bool FillOsCsprng(std::uint8_t* out, std::size_t len) {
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

std::string MakeCacheKey(const ServerTtsJobRequest& r) {
    return r.voiceKey + "|" + r.lang + "|" + r.text;
}

std::vector<std::uint8_t> EncodeWv1FrameBytes(ipc::FrameType type,
                                              std::uint32_t jobId,
                                              const std::uint8_t* payload,
                                              std::uint32_t payloadLen) {
    if (payloadLen > ipc::kMaxIpcPayloadBytes) return std::vector<std::uint8_t>();
    if (payloadLen > 0u && payload == nullptr) return std::vector<std::uint8_t>();
    std::vector<std::uint8_t> frame(worker::kFrameHeaderBytes + payloadLen);
    frame[0] = static_cast<std::uint8_t>(ipc::kIpcMagic & 0xFFu);
    frame[1] = static_cast<std::uint8_t>((ipc::kIpcMagic >> 8) & 0xFFu);
    frame[2] = static_cast<std::uint8_t>((ipc::kIpcMagic >> 16) & 0xFFu);
    frame[3] = static_cast<std::uint8_t>((ipc::kIpcMagic >> 24) & 0xFFu);
    frame[4] = static_cast<std::uint8_t>(type);
    frame[5] = static_cast<std::uint8_t>(jobId & 0xFFu);
    frame[6] = static_cast<std::uint8_t>((jobId >> 8) & 0xFFu);
    frame[7] = static_cast<std::uint8_t>((jobId >> 16) & 0xFFu);
    frame[8] = static_cast<std::uint8_t>((jobId >> 24) & 0xFFu);
    frame[9] = static_cast<std::uint8_t>(payloadLen & 0xFFu);
    frame[10] = static_cast<std::uint8_t>((payloadLen >> 8) & 0xFFu);
    frame[11] = static_cast<std::uint8_t>((payloadLen >> 16) & 0xFFu);
    frame[12] = static_cast<std::uint8_t>((payloadLen >> 24) & 0xFFu);
    if (payloadLen > 0 && payload != nullptr) {
        std::memcpy(frame.data() + worker::kFrameHeaderBytes, payload, payloadLen);
    }
    return frame;
}

class IsolatedWorkerProcess {
public:
    IsolatedWorkerProcess() = default;
    ~IsolatedWorkerProcess() { Stop(); }
    IsolatedWorkerProcess(const IsolatedWorkerProcess&) = delete;
    IsolatedWorkerProcess& operator=(const IsolatedWorkerProcess&) = delete;

    bool IsRunning() const { return m_running.load(); }

    bool Start(const std::string& exePath, const std::vector<std::string>& args) {
        Stop();
        if (!FileExistsPath(exePath)) return false;

        std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
        if (!FillOsCsprng(nonce, sizeof(nonce))) return false;

#ifdef _WIN32
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE inR = nullptr, inW = nullptr;
        HANDLE outR = nullptr, outW = nullptr;
        if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0)) {
            if (inR) CloseHandle(inR);
            if (inW) CloseHandle(inW);
            if (outR) CloseHandle(outR);
            if (outW) CloseHandle(outW);
            return false;
        }
        SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);

        HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

        std::string cmd = "\"" + exePath + "\"";
        for (std::size_t i = 0; i < args.size(); ++i) {
            cmd += " \"" + args[i] + "\"";
        }
        std::vector<char> mutableCmd(cmd.begin(), cmd.end());
        mutableCmd.push_back('\0');

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = inR;
        si.hStdOutput = outW;
        si.hStdError = (nul != INVALID_HANDLE_VALUE) ? nul : outW;

        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessA(
            nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
            nullptr, nullptr, &si, &pi);

        CloseHandle(inR);
        CloseHandle(outW);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);

        if (!ok) {
            CloseHandle(inW);
            CloseHandle(outR);
            return false;
        }
        CloseHandle(pi.hThread);
        m_proc = pi.hProcess;
        m_stdinWrite = inW;
        m_stdoutRead = outR;
        m_running.store(true);
#else
        int inPipe[2] = {-1, -1};
        int outPipe[2] = {-1, -1};
        if (pipe(inPipe) != 0 || pipe(outPipe) != 0) {
            if (inPipe[0] >= 0) { close(inPipe[0]); close(inPipe[1]); }
            if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
            return false;
        }
        const pid_t pid = fork();
        if (pid < 0) {
            close(inPipe[0]); close(inPipe[1]);
            close(outPipe[0]); close(outPipe[1]);
            return false;
        }
        if (pid == 0) {
            dup2(inPipe[0], STDIN_FILENO);
            dup2(outPipe[1], STDOUT_FILENO);
            const int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            close(inPipe[0]); close(inPipe[1]);
            close(outPipe[0]); close(outPipe[1]);
            (void)nice(5);
            std::vector<char*> argv;
            argv.push_back(const_cast<char*>(exePath.c_str()));
            for (std::size_t i = 0; i < args.size(); ++i) {
                argv.push_back(const_cast<char*>(args[i].c_str()));
            }
            argv.push_back(nullptr);
            execvp(exePath.c_str(), argv.data());
            _exit(127);
        }
        close(inPipe[0]);
        close(outPipe[1]);
        m_pid = pid;
        m_stdinWrite = inPipe[1];
        m_stdoutRead = outPipe[0];
        m_running.store(true);
#endif

        // Send mandatory LaunchHello frame first and verify Ready response.
        std::uint8_t hello[4 + ipc::kLaunchNonceBytes] = {0};
        hello[0] = static_cast<std::uint8_t>(worker::kLaunchHelloProtocolVersion & 0xFFu);
        hello[1] = static_cast<std::uint8_t>((worker::kLaunchHelloProtocolVersion >> 8) & 0xFFu);
        hello[2] = static_cast<std::uint8_t>((worker::kLaunchHelloProtocolVersion >> 16) & 0xFFu);
        hello[3] = static_cast<std::uint8_t>((worker::kLaunchHelloProtocolVersion >> 24) & 0xFFu);
        std::memcpy(hello + 4, nonce, sizeof(nonce));
        if (!WriteFrame(ipc::FrameType::Hello, 0, hello, sizeof(hello))) {
            Stop();
            return false;
        }
        worker::WorkerFrame readyFrame;
        if (!ReadFrame(readyFrame) || readyFrame.type != ipc::FrameType::Ready) {
            Stop();
            return false;
        }
        return true;
    }

    bool WriteFrame(ipc::FrameType type, std::uint32_t jobId,
                    const std::uint8_t* payload, std::uint32_t payloadLen) {
        if (!m_running.load()) return false;
        const std::vector<std::uint8_t> bytes = EncodeWv1FrameBytes(type, jobId, payload, payloadLen);
        if (bytes.empty()) return false;
        return WriteExact(bytes.data(), bytes.size());
    }

    bool ReadFrame(worker::WorkerFrame& out) {
        out = worker::WorkerFrame();
        if (!m_running.load()) return false;
        std::uint8_t hdr[worker::kFrameHeaderBytes] = {0};
        if (!ReadExact(hdr, sizeof(hdr))) {
            Stop();
            return false;
        }
        const std::uint32_t magic =
            static_cast<std::uint32_t>(hdr[0]) |
            (static_cast<std::uint32_t>(hdr[1]) << 8) |
            (static_cast<std::uint32_t>(hdr[2]) << 16) |
            (static_cast<std::uint32_t>(hdr[3]) << 24);
        if (magic != ipc::kIpcMagic) {
            Stop();
            return false;
        }
        out.type = static_cast<ipc::FrameType>(hdr[4]);
        out.jobId = static_cast<std::uint32_t>(hdr[5]) |
                    (static_cast<std::uint32_t>(hdr[6]) << 8) |
                    (static_cast<std::uint32_t>(hdr[7]) << 16) |
                    (static_cast<std::uint32_t>(hdr[8]) << 24);
        const std::uint32_t len =
            static_cast<std::uint32_t>(hdr[9]) |
            (static_cast<std::uint32_t>(hdr[10]) << 8) |
            (static_cast<std::uint32_t>(hdr[11]) << 16) |
            (static_cast<std::uint32_t>(hdr[12]) << 24);
        if (len > ipc::kMaxIpcPayloadBytes) {
            Stop();
            return false;
        }
        out.payload.resize(len);
        if (len > 0 && !ReadExact(out.payload.data(), len)) {
            Stop();
            return false;
        }
        return true;
    }

    void Stop() {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        m_running.store(false);
#ifdef _WIN32
        if (m_stdinWrite != nullptr) {
            CloseHandle(m_stdinWrite);
            m_stdinWrite = nullptr;
        }
        if (m_stdoutRead != nullptr) {
            CloseHandle(m_stdoutRead);
            m_stdoutRead = nullptr;
        }
        if (m_proc != nullptr) {
            if (WaitForSingleObject(m_proc, 1000) != WAIT_OBJECT_0) {
                TerminateProcess(m_proc, 0);
                WaitForSingleObject(m_proc, 1000);
            }
            CloseHandle(m_proc);
            m_proc = nullptr;
        }
#else
        if (m_stdinWrite >= 0) {
            close(m_stdinWrite);
            m_stdinWrite = -1;
        }
        if (m_stdoutRead >= 0) {
            close(m_stdoutRead);
            m_stdoutRead = -1;
        }
        if (m_pid > 0) {
            int status = 0;
            if (waitpid(m_pid, &status, WNOHANG) == 0) {
                kill(m_pid, SIGTERM);
                usleep(200000);
                if (waitpid(m_pid, &status, WNOHANG) == 0) {
                    kill(m_pid, SIGKILL);
                    waitpid(m_pid, &status, 0);
                }
            }
            m_pid = -1;
        }
#endif
    }

private:
    bool WriteExact(const std::uint8_t* data, std::size_t len) {
        std::size_t off = 0;
        while (off < len) {
#ifdef _WIN32
            DWORD wrote = 0;
            if (!WriteFile(m_stdinWrite, data + off,
                           static_cast<DWORD>(len - off), &wrote, nullptr) || wrote == 0) {
                return false;
            }
            off += static_cast<std::size_t>(wrote);
#else
            const ssize_t n = write(m_stdinWrite, data + off, len - off);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            off += static_cast<std::size_t>(n);
#endif
        }
        return true;
    }

    bool ReadExact(std::uint8_t* out, std::size_t len) {
        std::size_t off = 0;
        while (off < len) {
#ifdef _WIN32
            DWORD got = 0;
            if (!ReadFile(m_stdoutRead, out + off,
                          static_cast<DWORD>(len - off), &got, nullptr) || got == 0) {
                return false;
            }
            off += static_cast<std::size_t>(got);
#else
            const ssize_t n = read(m_stdoutRead, out + off, len - off);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            off += static_cast<std::size_t>(n);
#endif
        }
        return true;
    }

    mutable std::mutex m_stopMutex;
    std::atomic<bool> m_running{false};
#ifdef _WIN32
    HANDLE m_proc = nullptr;
    HANDLE m_stdinWrite = nullptr;
    HANDLE m_stdoutRead = nullptr;
#else
    pid_t m_pid = -1;
    int m_stdinWrite = -1;
    int m_stdoutRead = -1;
#endif
};

bool EncodePcm24kToOpusFramesLimited(const std::int16_t* pcm24k,
                                     std::size_t sampleCount,
                                     std::uint32_t bitrateBps,
                                     std::size_t maxPayloadBytes,
                                     std::vector<std::vector<std::uint8_t> >& outFrames) {
    outFrames.clear();
#ifndef TWOW_VOICE_HAS_OPUS
    (void)pcm24k;
    (void)sampleCount;
    (void)bitrateBps;
    (void)maxPayloadBytes;
    return false;
#else
    if (pcm24k == nullptr || sampleCount == 0) return false;
    if (maxPayloadBytes == 0 || maxPayloadBytes > kMaxOpusPayloadBytes) {
        maxPayloadBytes = kMaxOpusPayloadBytes;
    }
    int err = OPUS_OK;
    OpusEncoder* enc = opus_encoder_create(static_cast<opus_int32>(kAudioHostSampleRateHz), 1,
                                           OPUS_APPLICATION_VOIP, &err);
    if (enc == nullptr || err != OPUS_OK) {
        if (enc != nullptr) opus_encoder_destroy(enc);
        return false;
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(static_cast<opus_int32>(
        std::max<std::uint32_t>(16000u, std::min<std::uint32_t>(bitrateBps, 48000u)))));
    opus_encoder_ctl(enc, OPUS_SET_VBR(1));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    std::vector<opus_int16> pcm48k;
    pcm48k.reserve(sampleCount * 2u + kOpusFrameSamples);
    for (std::size_t i = 0; i < sampleCount; ++i) {
        const std::int32_t cur = static_cast<std::int32_t>(pcm24k[i]);
        const std::int32_t nxt = (i + 1 < sampleCount) ? static_cast<std::int32_t>(pcm24k[i + 1]) : cur;
        pcm48k.push_back(static_cast<opus_int16>(cur));
        pcm48k.push_back(static_cast<opus_int16>((cur + nxt) / 2));
    }
    while (pcm48k.size() % kOpusFrameSamples != 0) {
        pcm48k.push_back(0);
    }

    std::uint8_t packet[kMaxOpusPayloadBytes];
    for (std::size_t off = 0; off < pcm48k.size(); off += kOpusFrameSamples) {
        const int encoded = opus_encode(enc, pcm48k.data() + off,
                                        static_cast<int>(kOpusFrameSamples),
                                        packet, static_cast<opus_int32>(maxPayloadBytes));
        if (encoded > 0 && static_cast<std::size_t>(encoded) <= maxPayloadBytes &&
            static_cast<std::size_t>(encoded) <= sizeof(packet)) {
            outFrames.emplace_back(packet, packet + encoded);
        }
    }
    opus_encoder_destroy(enc);
    return !outFrames.empty();
#endif
}

} // namespace

struct ServerAudioPipeline::Impl {
    struct CachedTtsOpus {
        std::vector<std::vector<std::uint8_t> > frames;
        std::size_t bytes = 0;
    };

    struct ListenerPacerEntry {
        struct QueuedFrame {
            std::uint16_t flags = 0;
            std::vector<std::uint8_t> opus;
        };
        std::deque<QueuedFrame> queue;
        std::uint64_t nextSendMs = 0;
        std::uint64_t createdSequence = 0;
    };

    struct SttUtteranceJob {
        std::uint64_t playerGuid = 0;
        std::vector<std::vector<std::uint8_t> > opusFrames;
    };

    ServerOffloadConfig config;
    std::atomic<bool> running{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<std::uint32_t> nextTtsJobId{1};
    std::uint32_t nextSttJobId = 1;

    CloudTtsSubmitFn cloudTtsFn;
    CloudSttSubmitFn cloudSttFn;
    std::mutex logMutex;
    DebugLogFn debugLogger;

    void LogDebug(const std::string& msg) {
        if (!config.debugLogging) return;
        DebugLogFn fn;
        {
            std::lock_guard<std::mutex> lock(logMutex);
            fn = debugLogger;
        }
        if (fn) fn(msg);
    }

    std::mutex ttsQueueMutex;
    std::condition_variable ttsQueueCv;
    std::deque<ServerTtsJobRequest> ttsJobs;

    std::mutex cacheMutex;
    std::list<std::string> cacheLru;
    std::unordered_map<std::string, CachedTtsOpus> cacheMap;
    std::size_t cacheBytes = 0;

    mutable std::mutex pacerMutex;
    std::condition_variable pacerCv;
    std::unordered_map<PacerStreamKey, ListenerPacerEntry, PacerStreamKeyHash> pacers;
    std::unordered_map<PacerStreamKey, std::uint64_t, PacerStreamKeyHash> pacerLastSentMs;
    std::uint64_t lastSentSweepMs = 0;
    std::uint64_t pacerSequence = 0;
    std::uint64_t nonResetSendDropCount = 0;

    static const std::uint64_t kPacerLastSentTtlMs = 60000ULL;
    static const std::uint64_t kPacerLastSentSweepIntervalMs = 5000ULL;

    void SweepExpiredLastSentLocked(std::uint64_t steadyNow) {
        if (pacerLastSentMs.empty()) return;
        if (lastSentSweepMs != 0 && steadyNow >= lastSentSweepMs &&
            (steadyNow - lastSentSweepMs) < kPacerLastSentSweepIntervalMs) {
            return;
        }
        lastSentSweepMs = steadyNow;
        for (std::unordered_map<PacerStreamKey, std::uint64_t,
                                PacerStreamKeyHash>::iterator it = pacerLastSentMs.begin();
             it != pacerLastSentMs.end();) {
            if (steadyNow < it->second || (steadyNow - it->second) >= kPacerLastSentTtlMs) {
                it = pacerLastSentMs.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::mutex sttCaptureMutex;
    std::unordered_map<std::uint64_t, std::vector<std::vector<std::uint8_t> > > activeSttBuffers;
    std::mutex sttQueueMutex;
    std::condition_variable sttQueueCv;
    std::deque<SttUtteranceJob> sttJobs;

    std::mutex completedSttMutex;
    std::deque<ServerSttCompletion> completedStt;

    mutable std::mutex sttLangMutex;
    std::unordered_map<std::uint64_t, std::uint8_t> playerSttLangModes;

    std::vector<std::unique_ptr<IsolatedWorkerProcess> > ttsWorkers;
    IsolatedWorkerProcess sttWorker;

    std::vector<std::thread> ttsThreads;
    std::thread pacerThread;
    std::thread sttThread;

    void PutCacheLocked(const std::string& key,
                        const std::vector<std::vector<std::uint8_t> >& frames) {
        if (config.maxTtsCacheEntries == 0 || config.maxTtsCacheBytes == 0) return;
        std::size_t totalBytes = 0;
        for (std::size_t i = 0; i < frames.size(); ++i) totalBytes += frames[i].size();
        if (totalBytes == 0 || totalBytes > config.maxTtsCacheBytes) return;

        std::unordered_map<std::string, CachedTtsOpus>::iterator existing = cacheMap.find(key);
        if (existing != cacheMap.end()) {
            cacheBytes -= existing->second.bytes;
            cacheMap.erase(existing);
            cacheLru.remove(key);
        }
        while (!cacheLru.empty() &&
               (cacheMap.size() >= config.maxTtsCacheEntries ||
                cacheBytes + totalBytes > config.maxTtsCacheBytes)) {
            const std::string& oldest = cacheLru.front();
            std::unordered_map<std::string, CachedTtsOpus>::iterator it = cacheMap.find(oldest);
            if (it != cacheMap.end()) {
                cacheBytes -= it->second.bytes;
                cacheMap.erase(it);
            }
            cacheLru.pop_front();
        }
        CachedTtsOpus entry;
        entry.frames = frames;
        entry.bytes = totalBytes;
        cacheMap[key] = entry;
        cacheLru.push_back(key);
        cacheBytes += totalBytes;
    }

    bool TryGetCache(const std::string& key, std::vector<std::vector<std::uint8_t> >& outFrames) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        std::unordered_map<std::string, CachedTtsOpus>::const_iterator it = cacheMap.find(key);
        if (it == cacheMap.end()) return false;
        outFrames = it->second.frames;
        return true;
    }

    void EnqueueOpusFrames(const std::vector<std::vector<std::uint8_t> >& frames,
                           const std::vector<std::uint64_t>& listenerGuids,
                           std::uint64_t spatialRouteId = 0) {
        if (frames.empty() || listenerGuids.empty()) return;

        const bool spatial = spatialRouteId != 0;
        const std::size_t maxOpusBytes = spatial
            ? (kMaxOpusPayloadBytes - kSpatialTtsRoutePrefixBytes)
            : kMaxOpusPayloadBytes;
        const std::uint16_t baseFlags = spatial
            ? static_cast<std::uint16_t>(RELAY_FLAG_SPATIAL_HINT)
            : static_cast<std::uint16_t>(RELAY_FLAG_NONE);

        // Build framed payloads once per utterance; RELAY_FLAG_TTS_RESET is decided per listener
        // under pacerMutex so back-to-back utterances append cleanly without wiping active audio.
        std::vector<ListenerPacerEntry::QueuedFrame> prepared;
        prepared.reserve(frames.size());
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const std::vector<std::uint8_t>& opus = frames[i];
            if (opus.empty() || opus.size() > maxOpusBytes) continue;
            ListenerPacerEntry::QueuedFrame f;
            if (spatial) {
                f.opus.resize(kSpatialTtsRoutePrefixBytes + opus.size());
                WriteLe64(f.opus.data(), spatialRouteId);
                std::memcpy(f.opus.data() + kSpatialTtsRoutePrefixBytes,
                            opus.data(), opus.size());
            } else {
                f.opus = opus;
            }
            f.flags = baseFlags;
            prepared.push_back(std::move(f));
        }
        if (prepared.empty()) return;

        const bool allowMulti = config.allowMultiVoice;
        const std::size_t maxStreams = allowMulti
            ? static_cast<std::size_t>(ClampU32(config.maxConcurrentVoices, 1u, 8u))
            : 1u;
        const std::uint64_t now = SteadyMs();
        std::vector<std::string> debugLogs;
        {
            std::lock_guard<std::mutex> lock(pacerMutex);
            for (std::size_t g = 0; g < listenerGuids.size(); ++g) {
                const std::uint64_t guid = listenerGuids[g];
                if (guid == 0) continue;

                PacerStreamKey key;
                key.listenerGuid = guid;
                key.spatialRouteId = spatialRouteId;

                std::size_t listenerStreams = 0;
                bool hadOldEntries = false;
                for (std::unordered_map<PacerStreamKey, ListenerPacerEntry,
                                        PacerStreamKeyHash>::iterator it = pacers.begin();
                     it != pacers.end();) {
                    if (it->first.listenerGuid != guid) {
                        ++it;
                        continue;
                    }
                    if (!allowMulti) {
                        // Legacy single-voice: drop any older queued stream for this listener,
                        // except an existing entry for the same route.
                        if (!(it->first == key)) {
                            hadOldEntries = true;
                            if (config.debugLogging) {
                                debugLogs.push_back(
                                    "Single-voice preempted stream listener=" +
                                    std::to_string(static_cast<unsigned long long>(guid)) +
                                    " evictedRoute=" +
                                    std::to_string(static_cast<unsigned long long>(it->first.spatialRouteId)) +
                                    " queuedFrames=" + std::to_string(it->second.queue.size()));
                            }
                            it = pacers.erase(it);
                            continue;
                        }
                        ++listenerStreams;
                        ++it;
                        continue;
                    }
                    ++listenerStreams;
                    ++it;
                }

                if (allowMulti && listenerStreams >= maxStreams && pacers.find(key) == pacers.end()) {
                    // Evict the oldest active stream(s) for this listener to admit the new one.
                    while (listenerStreams >= maxStreams) {
                        std::unordered_map<PacerStreamKey, ListenerPacerEntry,
                                           PacerStreamKeyHash>::iterator victim = pacers.end();
                        for (std::unordered_map<PacerStreamKey, ListenerPacerEntry,
                                                PacerStreamKeyHash>::iterator it = pacers.begin();
                             it != pacers.end(); ++it) {
                            if (it->first.listenerGuid != guid || it->first == key) continue;
                            if (victim == pacers.end() ||
                                it->second.createdSequence < victim->second.createdSequence) {
                                victim = it;
                            }
                        }
                        if (victim == pacers.end()) break;
                        if (config.debugLogging) {
                            debugLogs.push_back(
                                "Evicted oldest active stream listener=" +
                                std::to_string(static_cast<unsigned long long>(guid)) +
                                " evictedRoute=" +
                                std::to_string(static_cast<unsigned long long>(victim->first.spatialRouteId)) +
                                " queuedFrames=" + std::to_string(victim->second.queue.size()) +
                                " maxStreams=" + std::to_string(maxStreams));
                        }
                        pacers.erase(victim);
                        --listenerStreams;
                    }
                }

                ListenerPacerEntry& entry = pacers[key];
                if (entry.createdSequence == 0) {
                    entry.createdSequence = ++pacerSequence;
                }
                if (entry.queue.size() > 1500u) {
                    if (config.debugLogging) {
                        debugLogs.push_back(
                            "Pacer queue overflow (>1500 frames) clearing listener=" +
                            std::to_string(static_cast<unsigned long long>(guid)) +
                            " route=" +
                            std::to_string(static_cast<unsigned long long>(spatialRouteId)) +
                            " droppedFrames=" + std::to_string(entry.queue.size()));
                    }
                    entry.queue.clear(); // bound per-stream backlog to 30 s
                }
                const bool resetFirst = entry.queue.empty() || (!allowMulti && hadOldEntries);
                if (entry.nextSendMs < now) entry.nextSendMs = now;
                for (std::size_t i = 0; i < prepared.size(); ++i) {
                    ListenerPacerEntry::QueuedFrame f = prepared[i];
                    if (i == 0 && resetFirst) {
                        f.flags = static_cast<std::uint16_t>(f.flags | RELAY_FLAG_TTS_RESET);
                    }
                    entry.queue.push_back(std::move(f));
                }
            }
        }
        for (std::size_t i = 0; i < debugLogs.size(); ++i) {
            LogDebug(debugLogs[i]);
        }
        pacerCv.notify_one();
    }

    bool EnsureTtsWorkerStarted(std::size_t workerIndex, std::uint32_t effectiveWorkers) {
        if (workerIndex >= ttsWorkers.size() || !ttsWorkers[workerIndex]) return false;
        IsolatedWorkerProcess& worker = *ttsWorkers[workerIndex];
        if (worker.IsRunning()) return true;
        if (!FileExistsPath(config.ttsWorkerPath)) {
            LogDebug("TTS worker binary not found: " + config.ttsWorkerPath);
            return false;
        }
        if (!DirExistsPath(config.ttsModelDir)) {
            LogDebug("TTS model directory not found: " + config.ttsModelDir);
            return false;
        }
        if (!DirExistsPath(config.ttsVoicesAddonRoot)) {
            LogDebug("TTS voices addon root not found: " + config.ttsVoicesAddonRoot);
            return false;
        }
        std::vector<std::string> args;
        args.push_back("--model");
        args.push_back(ResolveAbsolutePath(config.ttsModelDir));
        args.push_back("--addon-root");
        args.push_back(ResolveAbsolutePath(config.ttsVoicesAddonRoot));
        args.push_back("--threads");
        // twow-voice-tts supports --threads <1|2> (clamped to 2). When running a multi-voice
        // worker pool, keep each subprocess single-threaded to avoid CPU oversubscription.
        args.push_back(effectiveWorkers > 1u ? "1" : "2");
        const bool ok = worker.Start(ResolveAbsolutePath(config.ttsWorkerPath), args);
        LogDebug(std::string("TTS worker[") + std::to_string(workerIndex) + "] launch " +
                 (ok ? "SUCCEEDED: " : "FAILED: ") +
                 ResolveAbsolutePath(config.ttsWorkerPath) +
                 " addonRoot=" + ResolveAbsolutePath(config.ttsVoicesAddonRoot));
        return ok;
    }

    bool EnsureSttWorkerStarted() {
        if (sttWorker.IsRunning()) return true;
        if (!FileExistsPath(config.sttWorkerPath)) {
            LogDebug("STT worker binary not found: " + config.sttWorkerPath);
            return false;
        }
        if (!DirExistsPath(config.sttModelDir)) {
            LogDebug("STT model directory not found: " + config.sttModelDir);
            return false;
        }
        std::string rawPrimary;
        std::string modelVariant;
        bool allowAutoDetectCfg = true;
        {
            std::lock_guard<std::mutex> lock(sttLangMutex);
            rawPrimary = config.sttLanguage;
            modelVariant = config.sttModelVariant;
            allowAutoDetectCfg = config.sttAllowAutoDetect;
        }
        std::string primaryLang = SanitizeSttLanguageCode(rawPrimary);
        if (primaryLang.empty()) primaryLang = "en";
        const bool modelIsEnOnly = IsEnglishOnlySttModelVariant(modelVariant);
        const bool effectiveAllowAutoDetect = allowAutoDetectCfg && !modelIsEnOnly;

        std::vector<std::string> args;
        args.push_back("--model-dir");
        args.push_back(ResolveAbsolutePath(config.sttModelDir));
        args.push_back("--language");
        args.push_back(primaryLang);
        if (!modelVariant.empty()) {
            args.push_back("--model-variant");
            args.push_back(modelVariant);
        }
        if (effectiveAllowAutoDetect) {
            args.push_back("--allow-auto-detect");
        }
        args.push_back("--threads");
        args.push_back("2");
        args.push_back("--vad-threads");
        args.push_back("2");
        const bool ok = sttWorker.Start(ResolveAbsolutePath(config.sttWorkerPath), args);
        LogDebug(std::string("STT worker launch ") + (ok ? "SUCCEEDED: " : "FAILED: ") +
                 ResolveAbsolutePath(config.sttWorkerPath) +
                 " variant=" + (modelVariant.empty() ? std::string("<default>") : modelVariant) +
                 " allowAuto=" + (effectiveAllowAutoDetect ? "1" : "0"));
        return ok;
    }

    void RunTtsLoop(std::size_t workerIndex, std::uint32_t effectiveWorkers) {
        if (workerIndex >= ttsWorkers.size() || !ttsWorkers[workerIndex]) return;
        IsolatedWorkerProcess& worker = *ttsWorkers[workerIndex];
        while (!stopRequested.load()) {
            ServerTtsJobRequest req;
            {
                std::unique_lock<std::mutex> lock(ttsQueueMutex);
                ttsQueueCv.wait(lock, [this]() {
                    return stopRequested.load() || !ttsJobs.empty();
                });
                if (stopRequested.load()) break;
                req = std::move(ttsJobs.front());
                ttsJobs.pop_front();
            }

            std::vector<std::vector<std::uint8_t> > cachedFrames;
            const std::string cKey = MakeCacheKey(req);
            if (TryGetCache(cKey, cachedFrames)) {
                EnqueueOpusFrames(cachedFrames, req.listenerGuids, req.spatialRouteId);
                continue;
            }

            if (config.ttsBackend == ServerAiBackendKind::Cloud) {
                if (cloudTtsFn) (void)cloudTtsFn(req);
                continue;
            }
            if (config.ttsBackend != ServerAiBackendKind::Worker) {
                continue;
            }
            if (!EnsureTtsWorkerStarted(workerIndex, effectiveWorkers)) {
                continue;
            }

            worker::SpeakPayload speak;
            speak.version = worker::kWorkerPayloadVersion;
            speak.flags = req.cacheEligible ? worker::kSpeakFlagNonPiiCacheEligible : 0u;
            speak.expiryMs = kDefaultUtteranceExpiryMs;
            speak.lang = req.lang.empty() ? std::string("en") : req.lang;
            speak.sex = worker::kSpeakSexUnspecified;
            speak.voiceKey = req.voiceKey;
            speak.text = req.text;
            std::vector<std::uint8_t> speakBytes;
            if (!worker::EncodeSpeakPayload(speak, speakBytes)) {
                LogDebug("TTS EncodeSpeakPayload failed msgId=" + req.msgId +
                         " voiceKey=" + req.voiceKey +
                         " textBytes=" + std::to_string(req.text.size()));
                continue;
            }
            const std::uint32_t jobId = NextNonZeroJobIdAtomic(nextTtsJobId);
            if (!worker.WriteFrame(ipc::FrameType::Speak, jobId,
                                   speakBytes.empty() ? nullptr : speakBytes.data(),
                                   static_cast<std::uint32_t>(speakBytes.size()))) {
                LogDebug("TTS worker[" + std::to_string(workerIndex) +
                         "] WriteFrame failed jobId=" + std::to_string(jobId) +
                         "; stopping worker for restart.");
                worker.Stop();
                continue;
            }

            std::vector<std::int16_t> pcmAll;
            pcmAll.reserve(24000u * 4u);
            worker::WorkerFrame resp;
            bool jobCompletedOk = false;
            bool gotEndOfJob = false;
            bool readFailed = false;
            while (!stopRequested.load()) {
                if (!worker.ReadFrame(resp)) {
                    readFailed = !stopRequested.load();
                    break;
                }
                if (resp.jobId != jobId) continue;
                if (resp.type == ipc::FrameType::AudioPcm24k) {
                    const std::size_t samples = resp.payload.size() / sizeof(std::int16_t);
                    if (pcmAll.size() + samples <= ipc::kMaxTtsPcmSamplesPerUtterance) {
                        const std::size_t prev = pcmAll.size();
                        pcmAll.resize(prev + samples);
                        std::memcpy(pcmAll.data() + prev, resp.payload.data(),
                                    samples * sizeof(std::int16_t));
                    }
                } else if (resp.type == ipc::FrameType::EndOfJob) {
                    gotEndOfJob = true;
                    ipc::JobEndStatus endStatus = ipc::JobEndStatus::Error;
                    if (!worker::DecodeEndPayload(resp.payload, endStatus)) {
                        LogDebug("TTS worker EndOfJob malformed jobId=" + std::to_string(jobId));
                    } else if (endStatus != ipc::JobEndStatus::Ok) {
                        LogDebug("TTS worker EndOfJob non-OK jobId=" + std::to_string(jobId) +
                                 " status=" + JobEndStatusName(endStatus));
                    } else {
                        jobCompletedOk = true;
                    }
                    break;
                } else if (resp.type == ipc::FrameType::Fatal) {
                    const std::string errMsg(resp.payload.begin(), resp.payload.end());
                    LogDebug("TTS worker Fatal jobId=" + std::to_string(jobId) + ": " + errMsg);
                }
            }
            if (readFailed || (!gotEndOfJob && !stopRequested.load())) {
                LogDebug("TTS worker[" + std::to_string(workerIndex) +
                         "] ReadFrame failed/EOF before EndOfJob jobId=" + std::to_string(jobId) +
                         "; stopping worker for restart.");
                worker.Stop();
                continue;
            }

            if (!jobCompletedOk || pcmAll.empty()) continue;
            std::vector<std::vector<std::uint8_t> > opusFrames;
            const std::size_t maxOpusBytes = (req.spatialRouteId != 0 || req.cacheEligible)
                ? (kMaxOpusPayloadBytes - kSpatialTtsRoutePrefixBytes)
                : kMaxOpusPayloadBytes;
            if (EncodePcm24kToOpusFramesLimited(pcmAll.data(), pcmAll.size(),
                                                config.opusBitrateBps, maxOpusBytes,
                                                opusFrames) &&
                !opusFrames.empty()) {
                if (req.cacheEligible) {
                    std::lock_guard<std::mutex> lock(cacheMutex);
                    PutCacheLocked(cKey, opusFrames);
                }
                EnqueueOpusFrames(opusFrames, req.listenerGuids, req.spatialRouteId);
            } else {
                LogDebug("TTS EncodePcm24kToOpusFramesLimited failed msgId=" + req.msgId +
                         " samples=" + std::to_string(pcmAll.size()) +
                         " maxOpusBytes=" + std::to_string(maxOpusBytes));
            }
        }
        worker.Stop();
    }

    void RunPacerLoop() {
        while (!stopRequested.load()) {
            const std::uint64_t now = SteadyMs();
            std::vector<std::pair<PacerStreamKey, ListenerPacerEntry::QueuedFrame> > due;
            std::uint64_t nextWakeMs = now + 50ULL;
            {
                std::unique_lock<std::mutex> lock(pacerMutex);
                SweepExpiredLastSentLocked(now);
                if (pacers.empty()) {
                    pacerCv.wait_for(lock, std::chrono::milliseconds(50));
                    continue;
                }
                for (std::unordered_map<PacerStreamKey, ListenerPacerEntry,
                                        PacerStreamKeyHash>::iterator it = pacers.begin();
                     it != pacers.end();) {
                    ListenerPacerEntry& entry = it->second;
                    if (entry.queue.empty()) {
                        it = pacers.erase(it);
                        continue;
                    }
                    while (!entry.queue.empty() && entry.nextSendMs <= now && due.size() < 1024u) {
                        due.push_back(std::make_pair(it->first, std::move(entry.queue.front())));
                        entry.queue.pop_front();
                        entry.nextSendMs += kOpusFrameMs;
                        if (entry.nextSendMs + 200ULL < now) {
                            entry.nextSendMs = now + kOpusFrameMs;
                        }
                    }
                    if (!entry.queue.empty() && entry.nextSendMs < nextWakeMs) {
                        nextWakeMs = entry.nextSendMs;
                    }
                    ++it;
                }
            }
            std::vector<PacerStreamKey> sentOkKeys;
            sentOkKeys.reserve(due.size());
            for (std::size_t i = 0; i < due.size(); ++i) {
                const bool txOk = ServerAudioBus::Instance().SendServerTtsOpus(
                    due[i].first.listenerGuid, due[i].second.flags,
                    due[i].second.opus.data(), due[i].second.opus.size());
                if (txOk) {
                    sentOkKeys.push_back(due[i].first);
                } else if ((due[i].second.flags & RELAY_FLAG_TTS_RESET) != 0u) {
                    LogDebug("SendServerTtsOpus dropped first frame (listener route unbound/not opted in or missing mediaKey) listener=" +
                             std::to_string(static_cast<unsigned long long>(due[i].first.listenerGuid)) +
                             " route=" + std::to_string(static_cast<unsigned long long>(due[i].first.spatialRouteId)));
                } else {
                    ++nonResetSendDropCount;
                    if (nonResetSendDropCount == 1u || (nonResetSendDropCount % 50u) == 0u) {
                        LogDebug("SendServerTtsOpus dropped non-reset frame count=" +
                                 std::to_string(static_cast<unsigned long long>(nonResetSendDropCount)) +
                                 " listener=" + std::to_string(static_cast<unsigned long long>(due[i].first.listenerGuid)) +
                                 " route=" + std::to_string(static_cast<unsigned long long>(due[i].first.spatialRouteId)));
                    }
                }
            }
            if (!sentOkKeys.empty()) {
                const std::uint64_t sentMs = SteadyMs();
                std::lock_guard<std::mutex> lock(pacerMutex);
                for (std::size_t i = 0; i < sentOkKeys.size(); ++i) {
                    pacerLastSentMs[sentOkKeys[i]] = sentMs;
                }
            }
            const std::uint64_t after = SteadyMs();
            const std::uint64_t sleepMs = (nextWakeMs > after)
                ? std::min<std::uint64_t>(nextWakeMs - after, 20ULL) : 1ULL;
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
    }

    void RunSttLoop() {
        while (!stopRequested.load()) {
            SttUtteranceJob job;
            {
                std::unique_lock<std::mutex> lock(sttQueueMutex);
                sttQueueCv.wait(lock, [this]() {
                    return stopRequested.load() || !sttJobs.empty();
                });
                if (stopRequested.load()) break;
                job = std::move(sttJobs.front());
                sttJobs.pop_front();
            }

            std::vector<float> pcmFloat16k;
            std::vector<std::int16_t> pcmInt16k;
            if (!ServerAudioPipeline::DecodeOpusFramesToPcm16k(
                    job.opusFrames, pcmFloat16k, pcmInt16k) ||
                pcmFloat16k.empty()) {
                continue;
            }

            if (config.sttBackend == ServerAiBackendKind::Cloud) {
                if (cloudSttFn) {
                    const std::string wav = ServerAudioPipeline::BuildWav16kMono(pcmInt16k);
                    if (!wav.empty()) (void)cloudSttFn(job.playerGuid, wav);
                }
                continue;
            }
            if (config.sttBackend != ServerAiBackendKind::Worker) {
                continue;
            }
            if (!EnsureSttWorkerStarted()) {
                continue;
            }

            std::uint8_t langMode = 0u;
            std::string rawPrimary;
            std::string rawSecondary;
            bool allowAutoDetectCfg = true;
            std::string modelVariantCfg;
            {
                std::lock_guard<std::mutex> lock(sttLangMutex);
                std::unordered_map<std::uint64_t, std::uint8_t>::const_iterator it =
                    playerSttLangModes.find(job.playerGuid);
                if (it != playerSttLangModes.end()) langMode = it->second;
                rawPrimary = config.sttLanguage;
                rawSecondary = config.sttSecondaryLanguage;
                allowAutoDetectCfg = config.sttAllowAutoDetect;
                modelVariantCfg = config.sttModelVariant;
            }
            std::string primary = SanitizeSttLanguageCode(rawPrimary);
            if (primary.empty()) primary = "en";
            const std::string secondary = SanitizeSttLanguageCode(rawSecondary);
            const bool modelIsEnOnly = IsEnglishOnlySttModelVariant(modelVariantCfg);

            worker::SttStartPayload start;
            start.version = worker::kWorkerPayloadVersion;
            start.sampleRate = kSttSampleRateHz;
            const std::uint32_t maxUtteranceSec = std::min<std::uint32_t>(
                std::max<std::uint32_t>(1u, config.maxUtteranceSec), kMaxUtteranceSeconds);
            start.maxSeconds = static_cast<float>(maxUtteranceSec);
            if (!allowAutoDetectCfg || modelIsEnOnly || langMode == 0u) {
                start.lang = primary;
                start.flags = 0u;
            } else if (langMode == 1u) {
                if (!secondary.empty() && secondary != primary &&
                    (primary.size() + 1u + secondary.size()) <= 16u) {
                    start.lang = primary + "," + secondary;
                    start.flags = worker::kSttStartFlagAllowAutoDetect;
                } else {
                    start.lang = primary;
                    start.flags = 0u;
                }
            } else {
                start.lang = "auto";
                start.flags = worker::kSttStartFlagAllowAutoDetect;
            }
            std::vector<std::uint8_t> startBytes;
            if (!worker::EncodeSttStartPayload(start, startBytes)) {
                continue;
            }
            const std::uint32_t jobId = NextNonZeroJobId(nextSttJobId);
            if (!sttWorker.WriteFrame(ipc::FrameType::SttStart, jobId,
                                      startBytes.data(),
                                      static_cast<std::uint32_t>(startBytes.size()))) {
                continue;
            }
            std::size_t off = 0;
            bool writeOk = true;
            while (off < pcmFloat16k.size()) {
                const std::size_t chunk = std::min<std::size_t>(pcmFloat16k.size() - off, 4096u);
                if (!sttWorker.WriteFrame(
                        ipc::FrameType::SttAudio16k, jobId,
                        reinterpret_cast<const std::uint8_t*>(pcmFloat16k.data() + off),
                        static_cast<std::uint32_t>(chunk * sizeof(float)))) {
                    writeOk = false;
                    break;
                }
                off += chunk;
            }
            if (!writeOk || !sttWorker.WriteFrame(ipc::FrameType::SttEnd, jobId, nullptr, 0u)) {
                continue;
            }

            worker::WorkerFrame resp;
            worker::SttResultPayload sttOut;
            bool gotResult = false;
            bool jobCompletedOk = false;
            while (!stopRequested.load() && sttWorker.ReadFrame(resp)) {
                if (resp.jobId != jobId) continue;
                if (resp.type == ipc::FrameType::SttResult) {
                    if (worker::DecodeSttResultPayload(
                            resp.payload.empty() ? nullptr : resp.payload.data(),
                            resp.payload.size(), sttOut)) {
                        gotResult = true;
                    }
                } else if (resp.type == ipc::FrameType::EndOfJob) {
                    ipc::JobEndStatus endStatus = ipc::JobEndStatus::Error;
                    if (!worker::DecodeEndPayload(resp.payload, endStatus)) {
                        LogDebug("STT worker EndOfJob malformed jobId=" + std::to_string(jobId));
                    } else if (endStatus != ipc::JobEndStatus::Ok) {
                        LogDebug("STT worker EndOfJob non-OK jobId=" + std::to_string(jobId) +
                                 " status=" + JobEndStatusName(endStatus));
                    } else {
                        jobCompletedOk = true;
                    }
                    break;
                } else if (resp.type == ipc::FrameType::Fatal) {
                    const std::string errMsg(resp.payload.begin(), resp.payload.end());
                    LogDebug("STT worker Fatal jobId=" + std::to_string(jobId) + ": " + errMsg);
                }
            }

            if (jobCompletedOk && gotResult && !sttOut.text.empty()) {
                std::string cleanText;
                bool truncated = false;
                std::string sanitizeErr;
                if (worker::SanitizeTranscriptText(sttOut.text, cleanText, truncated, sanitizeErr) &&
                    !cleanText.empty()) {
                    ServerSttCompletion comp;
                    comp.playerGuid = job.playerGuid;
                    comp.flags = sttOut.flags;
                    comp.lang = sttOut.lang.empty() ? std::string("en") : sttOut.lang;
                    comp.text = cleanText;
                    std::lock_guard<std::mutex> lock(completedSttMutex);
                    if (completedStt.size() < 256u) {
                        completedStt.push_back(std::move(comp));
                    }
                }
            }
        }
        sttWorker.Stop();
    }
};

ServerAudioPipeline::ServerAudioPipeline() : m_impl(new Impl()) {}

ServerAudioPipeline::~ServerAudioPipeline() {
    Stop();
}

void ServerAudioPipeline::Configure(const ServerOffloadConfig& config) {
    ServerOffloadConfig normalized = config;
    if (normalized.maxUtteranceSec == 0) normalized.maxUtteranceSec = kMaxUtteranceSeconds;
    if (normalized.maxUtteranceSec > kMaxUtteranceSeconds) normalized.maxUtteranceSec = kMaxUtteranceSeconds;
    normalized.sttLanguage = SanitizeSttLanguageCode(normalized.sttLanguage);
    if (normalized.sttLanguage.empty()) normalized.sttLanguage = "en";
    normalized.sttSecondaryLanguage = SanitizeSttLanguageCode(normalized.sttSecondaryLanguage);

    const bool wasRunning = m_impl->running.load();
    const bool oldEffAuto =
        m_impl->config.sttAllowAutoDetect &&
        !IsEnglishOnlySttModelVariant(m_impl->config.sttModelVariant);
    const bool newEffAuto =
        normalized.sttAllowAutoDetect &&
        !IsEnglishOnlySttModelVariant(normalized.sttModelVariant);
    const bool sttLaunchArgsChanged =
        m_impl->config.sttWorkerPath != normalized.sttWorkerPath ||
        m_impl->config.sttModelDir != normalized.sttModelDir ||
        m_impl->config.sttLanguage != normalized.sttLanguage ||
        m_impl->config.sttModelVariant != normalized.sttModelVariant ||
        oldEffAuto != newEffAuto ||
        m_impl->config.sttBackend != normalized.sttBackend;
    const bool workerTopologyChanged =
        sttLaunchArgsChanged ||
        m_impl->config.enabled != normalized.enabled ||
        m_impl->config.ttsBackend != normalized.ttsBackend ||
        m_impl->config.ttsWorkerPath != normalized.ttsWorkerPath ||
        m_impl->config.ttsModelDir != normalized.ttsModelDir ||
        m_impl->config.ttsVoicesAddonRoot != normalized.ttsVoicesAddonRoot ||
        m_impl->config.allowMultiVoice != normalized.allowMultiVoice ||
        m_impl->config.multiVoiceSynthWorkers != normalized.multiVoiceSynthWorkers;
    const bool ttsCacheInvalidated =
        m_impl->config.ttsModelDir != normalized.ttsModelDir ||
        m_impl->config.ttsVoicesAddonRoot != normalized.ttsVoicesAddonRoot ||
        m_impl->config.ttsWorkerPath != normalized.ttsWorkerPath ||
        m_impl->config.ttsBackend != normalized.ttsBackend ||
        m_impl->config.opusBitrateBps != normalized.opusBitrateBps;

    if (wasRunning && workerTopologyChanged) {
        Stop();
    }
    if (!wasRunning || workerTopologyChanged) {
        std::lock_guard<std::mutex> lock(m_impl->sttLangMutex);
        m_impl->config = normalized;
    } else {
        {
            std::lock_guard<std::mutex> lock(m_impl->sttLangMutex);
            m_impl->config.sttSecondaryLanguage = normalized.sttSecondaryLanguage;
            m_impl->config.sttAllowAutoDetect = normalized.sttAllowAutoDetect;
        }
        m_impl->config.opusBitrateBps = normalized.opusBitrateBps;
        m_impl->config.maxUtteranceSec = normalized.maxUtteranceSec;
        m_impl->config.maxTtsQueue = normalized.maxTtsQueue;
        m_impl->config.maxSttQueue = normalized.maxSttQueue;
        m_impl->config.maxTtsCacheEntries = normalized.maxTtsCacheEntries;
        m_impl->config.maxTtsCacheBytes = normalized.maxTtsCacheBytes;
        m_impl->config.debugLogging = normalized.debugLogging;
        m_impl->config.maxConcurrentVoices = normalized.maxConcurrentVoices;
    }
    if (ttsCacheInvalidated) {
        std::lock_guard<std::mutex> lock(m_impl->cacheMutex);
        m_impl->cacheLru.clear();
        m_impl->cacheMap.clear();
        m_impl->cacheBytes = 0;
    }
    if (wasRunning && workerTopologyChanged && normalized.enabled) {
        Start();
    }
}

bool ServerAudioPipeline::Start() {
    if (m_impl->running.load()) return true;
    if (!m_impl->config.enabled) return false;
    m_impl->stopRequested.store(false);
    m_impl->running.store(true);
    try {
        const std::uint32_t effectiveWorkers = m_impl->config.allowMultiVoice
            ? ClampU32(m_impl->config.multiVoiceSynthWorkers, 1u, 4u)
            : 1u;
        m_impl->ttsWorkers.clear();
        for (std::uint32_t i = 0; i < effectiveWorkers; ++i) {
            m_impl->ttsWorkers.push_back(
                std::unique_ptr<IsolatedWorkerProcess>(new IsolatedWorkerProcess()));
        }
        m_impl->ttsThreads.clear();
        for (std::uint32_t i = 0; i < effectiveWorkers; ++i) {
            m_impl->ttsThreads.push_back(
                std::thread(&Impl::RunTtsLoop, m_impl.get(),
                            static_cast<std::size_t>(i), effectiveWorkers));
        }
        m_impl->pacerThread = std::thread(&Impl::RunPacerLoop, m_impl.get());
        m_impl->sttThread = std::thread(&Impl::RunSttLoop, m_impl.get());
    } catch (...) {
        Stop();
        return false;
    }
    return true;
}

void ServerAudioPipeline::Stop() {
    m_impl->stopRequested.store(true);
    m_impl->ttsQueueCv.notify_all();
    m_impl->pacerCv.notify_all();
    m_impl->sttQueueCv.notify_all();
    for (std::size_t i = 0; i < m_impl->ttsWorkers.size(); ++i) {
        if (m_impl->ttsWorkers[i]) m_impl->ttsWorkers[i]->Stop();
    }
    m_impl->sttWorker.Stop();
    for (std::size_t i = 0; i < m_impl->ttsThreads.size(); ++i) {
        if (m_impl->ttsThreads[i].joinable()) m_impl->ttsThreads[i].join();
    }
    m_impl->ttsThreads.clear();
    if (m_impl->pacerThread.joinable()) m_impl->pacerThread.join();
    if (m_impl->sttThread.joinable()) m_impl->sttThread.join();
    {
        std::lock_guard<std::mutex> lock(m_impl->ttsQueueMutex);
        m_impl->ttsJobs.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->pacerMutex);
        m_impl->pacers.clear();
        m_impl->pacerLastSentMs.clear();
        m_impl->lastSentSweepMs = 0;
        m_impl->nonResetSendDropCount = 0;
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->sttCaptureMutex);
        m_impl->activeSttBuffers.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->sttQueueMutex);
        m_impl->sttJobs.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->completedSttMutex);
        m_impl->completedStt.clear();
    }
    m_impl->running.store(false);
}

bool ServerAudioPipeline::IsRunning() const {
    return m_impl->running.load();
}

void ServerAudioPipeline::SetCloudHandlers(CloudTtsSubmitFn ttsFn, CloudSttSubmitFn sttFn) {
    m_impl->cloudTtsFn = ttsFn;
    m_impl->cloudSttFn = sttFn;
}

void ServerAudioPipeline::SetDebugLogger(DebugLogFn logger) {
    std::lock_guard<std::mutex> lock(m_impl->logMutex);
    m_impl->debugLogger = std::move(logger);
}

bool ServerAudioPipeline::SubmitTtsLine(const ServerTtsJobRequest& request) {
    if (!m_impl->running.load() || m_impl->config.ttsBackend == ServerAiBackendKind::Off ||
        request.text.empty() || request.listenerGuids.empty()) {
        return false;
    }
    std::vector<std::vector<std::uint8_t> > cached;
    if (m_impl->TryGetCache(MakeCacheKey(request), cached)) {
        m_impl->EnqueueOpusFrames(cached, request.listenerGuids, request.spatialRouteId);
        return true;
    }
    bool droppedOldest = false;
    std::string droppedMsgId;
    std::size_t maxQueueSnapshot = 0;
    {
        std::lock_guard<std::mutex> lock(m_impl->ttsQueueMutex);
        maxQueueSnapshot = m_impl->config.maxTtsQueue;
        if (m_impl->ttsJobs.size() >= m_impl->config.maxTtsQueue) {
            droppedMsgId = m_impl->ttsJobs.front().msgId;
            m_impl->ttsJobs.pop_front();
            droppedOldest = true;
        }
        m_impl->ttsJobs.push_back(request);
    }
    if (droppedOldest) {
        m_impl->LogDebug("TTS job queue full (max=" + std::to_string(maxQueueSnapshot) +
                         "); dropped oldest job msgId=" + droppedMsgId);
    }
    m_impl->ttsQueueCv.notify_one();
    return true;
}

bool ServerAudioPipeline::EnqueuePcm24kForListeners(const std::string& cacheKey,
                                                   const std::int16_t* pcm24k,
                                                   std::size_t sampleCount,
                                                   const std::vector<std::uint64_t>& listenerGuids,
                                                   bool cacheEligible,
                                                   std::uint64_t spatialRouteId) {
    if (!m_impl->running.load() || pcm24k == nullptr || sampleCount == 0 ||
        listenerGuids.empty()) {
        return false;
    }
    std::vector<std::vector<std::uint8_t> > opusFrames;
    const std::size_t maxOpusBytes = (spatialRouteId != 0 || cacheEligible)
        ? (kMaxOpusPayloadBytes - kSpatialTtsRoutePrefixBytes)
        : kMaxOpusPayloadBytes;
    if (!EncodePcm24kToOpusFramesLimited(pcm24k, sampleCount, m_impl->config.opusBitrateBps,
                                         maxOpusBytes, opusFrames) ||
        opusFrames.empty()) {
        m_impl->LogDebug("EnqueuePcm24kForListeners: EncodePcm24kToOpusFramesLimited failed samples=" +
                         std::to_string(sampleCount) +
                         " maxOpusBytes=" + std::to_string(maxOpusBytes));
        return false;
    }
    if (cacheEligible && !cacheKey.empty()) {
        std::lock_guard<std::mutex> lock(m_impl->cacheMutex);
        m_impl->PutCacheLocked(cacheKey, opusFrames);
    }
    m_impl->EnqueueOpusFrames(opusFrames, listenerGuids, spatialRouteId);
    return true;
}

void ServerAudioPipeline::OnClientSttOpus(std::uint64_t playerGuid,
                                            std::uint64_t /*seq*/,
                                            const std::uint8_t* opus,
                                            std::size_t opusLen,
                                            bool isEndOfUtterance) {
    if (!m_impl->running.load() || m_impl->config.sttBackend == ServerAiBackendKind::Off ||
        playerGuid == 0) {
        return;
    }
    std::vector<std::vector<std::uint8_t> > finishedFrames;
    {
        std::lock_guard<std::mutex> lock(m_impl->sttCaptureMutex);
        std::vector<std::vector<std::uint8_t> >& buf = m_impl->activeSttBuffers[playerGuid];
        const std::uint32_t maxUtteranceSec = std::min<std::uint32_t>(
            std::max<std::uint32_t>(1u, m_impl->config.maxUtteranceSec), kMaxUtteranceSeconds);
        const std::size_t maxFrames =
            static_cast<std::size_t>(maxUtteranceSec) * kMaxOpusPacketsPerSec;
        if (!isEndOfUtterance && opus != nullptr && opusLen > 0 &&
            opusLen <= kMaxOpusPayloadBytes && buf.size() < maxFrames) {
            buf.emplace_back(opus, opus + opusLen);
        }
        if (isEndOfUtterance || buf.size() >= maxFrames) {
            finishedFrames.swap(buf);
            m_impl->activeSttBuffers.erase(playerGuid);
        }
    }
    if (!finishedFrames.empty()) {
        std::lock_guard<std::mutex> lock(m_impl->sttQueueMutex);
        if (m_impl->sttJobs.size() < m_impl->config.maxSttQueue) {
            Impl::SttUtteranceJob job;
            job.playerGuid = playerGuid;
            job.opusFrames.swap(finishedFrames);
            m_impl->sttJobs.push_back(std::move(job));
            m_impl->sttQueueCv.notify_one();
        }
    }
}

void ServerAudioPipeline::CancelForPlayer(std::uint64_t playerGuid) {
    if (playerGuid == 0) return;
    {
        std::lock_guard<std::mutex> lock(m_impl->pacerMutex);
        for (std::unordered_map<PacerStreamKey, Impl::ListenerPacerEntry,
                                PacerStreamKeyHash>::iterator it = m_impl->pacers.begin();
             it != m_impl->pacers.end();) {
            if (it->first.listenerGuid == playerGuid) {
                it = m_impl->pacers.erase(it);
            } else {
                ++it;
            }
        }
        for (std::unordered_map<PacerStreamKey, std::uint64_t,
                                PacerStreamKeyHash>::iterator it = m_impl->pacerLastSentMs.begin();
             it != m_impl->pacerLastSentMs.end();) {
            if (it->first.listenerGuid == playerGuid) {
                it = m_impl->pacerLastSentMs.erase(it);
            } else {
                ++it;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->sttCaptureMutex);
        m_impl->activeSttBuffers.erase(playerGuid);
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->sttQueueMutex);
        std::deque<Impl::SttUtteranceJob> kept;
        for (std::deque<Impl::SttUtteranceJob>::iterator it = m_impl->sttJobs.begin();
             it != m_impl->sttJobs.end(); ++it) {
            if (it->playerGuid == playerGuid) continue;
            kept.push_back(std::move(*it));
        }
        m_impl->sttJobs.swap(kept);
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->completedSttMutex);
        std::deque<ServerSttCompletion> kept;
        for (std::deque<ServerSttCompletion>::iterator it = m_impl->completedStt.begin();
             it != m_impl->completedStt.end(); ++it) {
            if (it->playerGuid == playerGuid) continue;
            kept.push_back(std::move(*it));
        }
        m_impl->completedStt.swap(kept);
    }
}

bool ServerAudioPipeline::HasActiveOrRecentStream(std::uint64_t listenerGuid,
                                                  std::uint64_t spatialRouteId,
                                                  std::uint64_t /*nowMs*/,
                                                  std::uint64_t graceMs) const {
    if (listenerGuid == 0) return false;
    PacerStreamKey key;
    key.listenerGuid = listenerGuid;
    key.spatialRouteId = spatialRouteId;
    // Compare against SteadyMs() rather than caller wall-clock nowMs to avoid epoch mismatch.
    const std::uint64_t steadyNow = SteadyMs();
    std::lock_guard<std::mutex> lock(m_impl->pacerMutex);
    std::unordered_map<PacerStreamKey, Impl::ListenerPacerEntry,
                       PacerStreamKeyHash>::const_iterator qIt = m_impl->pacers.find(key);
    if (qIt != m_impl->pacers.end() && !qIt->second.queue.empty()) {
        return true;
    }
    std::unordered_map<PacerStreamKey, std::uint64_t,
                       PacerStreamKeyHash>::const_iterator sIt = m_impl->pacerLastSentMs.find(key);
    if (sIt != m_impl->pacerLastSentMs.end() &&
        steadyNow >= sIt->second && (steadyNow - sIt->second) < graceMs) {
        return true;
    }
    return false;
}

void ServerAudioPipeline::SetPlayerSttLangMode(std::uint64_t playerGuid, std::uint8_t mode) {
    if (playerGuid == 0) return;
    if (mode > 2u) mode = 0u;
    std::lock_guard<std::mutex> lock(m_impl->sttLangMutex);
    if (mode == 0u) {
        m_impl->playerSttLangModes.erase(playerGuid);
    } else {
        m_impl->playerSttLangModes[playerGuid] = mode;
    }
}

void ServerAudioPipeline::ClearPlayerSttLangMode(std::uint64_t playerGuid) {
    if (playerGuid == 0) return;
    std::lock_guard<std::mutex> lock(m_impl->sttLangMutex);
    m_impl->playerSttLangModes.erase(playerGuid);
}

std::uint8_t ServerAudioPipeline::GetPlayerSttLangMode(std::uint64_t playerGuid) const {
    if (playerGuid == 0) return 0u;
    std::lock_guard<std::mutex> lock(m_impl->sttLangMutex);
    std::unordered_map<std::uint64_t, std::uint8_t>::const_iterator it =
        m_impl->playerSttLangModes.find(playerGuid);
    if (it == m_impl->playerSttLangModes.end()) return 0u;
    return it->second <= 2u ? it->second : 0u;
}

void ServerAudioPipeline::DrainSttCompletions(std::vector<ServerSttCompletion>& out,
                                                std::size_t maxItems) {
    out.clear();
    if (maxItems == 0) maxItems = 32;
    std::lock_guard<std::mutex> lock(m_impl->completedSttMutex);
    while (!m_impl->completedStt.empty() && out.size() < maxItems) {
        out.push_back(std::move(m_impl->completedStt.front()));
        m_impl->completedStt.pop_front();
    }
}

bool ServerAudioPipeline::EncodePcm24kToOpusFrames(const std::int16_t* pcm24k,
                                                    std::size_t sampleCount,
                                                    std::uint32_t bitrateBps,
                                                    std::vector<std::vector<std::uint8_t> >& outFrames) {
    return EncodePcm24kToOpusFramesLimited(pcm24k, sampleCount, bitrateBps,
                                           kMaxOpusPayloadBytes, outFrames);
}

bool ServerAudioPipeline::DecodeOpusFramesToPcm16k(
    const std::vector<std::vector<std::uint8_t> >& opusFrames,
    std::vector<float>& outFloat16k,
    std::vector<std::int16_t>& outInt16k) {
    outFloat16k.clear();
    outInt16k.clear();
#ifndef TWOW_VOICE_HAS_OPUS
    (void)opusFrames;
    return false;
#else
    if (opusFrames.empty()) return false;
    int err = OPUS_OK;
    OpusDecoder* dec = opus_decoder_create(static_cast<opus_int32>(kAudioHostSampleRateHz), 1, &err);
    if (dec == nullptr || err != OPUS_OK) {
        if (dec != nullptr) opus_decoder_destroy(dec);
        return false;
    }
    opus_int16 pcm48k[kOpusFrameSamples];
    outFloat16k.reserve(opusFrames.size() * (kOpusFrameSamples / 3u));
    outInt16k.reserve(opusFrames.size() * (kOpusFrameSamples / 3u));
    for (std::size_t f = 0; f < opusFrames.size(); ++f) {
        if (opusFrames[f].empty() || opusFrames[f].size() > kMaxOpusPayloadBytes) continue;
        const int decoded = opus_decode(dec, opusFrames[f].data(),
                                        static_cast<opus_int32>(opusFrames[f].size()),
                                        pcm48k, static_cast<int>(kOpusFrameSamples), 0);
        if (decoded <= 0) continue;
        for (int i = 0; i + 2 < decoded; i += 3) {
            const std::int32_t avg = (static_cast<std::int32_t>(pcm48k[i]) +
                                      static_cast<std::int32_t>(pcm48k[i + 1]) +
                                      static_cast<std::int32_t>(pcm48k[i + 2])) / 3;
            outInt16k.push_back(static_cast<std::int16_t>(avg));
            outFloat16k.push_back(static_cast<float>(avg) / 32768.0f);
        }
    }
    opus_decoder_destroy(dec);
    return !outFloat16k.empty();
#endif
}

std::string ServerAudioPipeline::BuildWav16kMono(const std::vector<std::int16_t>& pcm16k) {
    if (pcm16k.empty()) return std::string();
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(pcm16k.size() * sizeof(std::int16_t));
    const std::uint32_t chunkSize = 36u + dataBytes;
    std::string out;
    out.resize(44u + dataBytes);
    std::uint8_t* p = reinterpret_cast<std::uint8_t*>(&out[0]);
    std::memcpy(p, "RIFF", 4);
    p[4] = static_cast<std::uint8_t>(chunkSize & 0xFFu);
    p[5] = static_cast<std::uint8_t>((chunkSize >> 8) & 0xFFu);
    p[6] = static_cast<std::uint8_t>((chunkSize >> 16) & 0xFFu);
    p[7] = static_cast<std::uint8_t>((chunkSize >> 24) & 0xFFu);
    std::memcpy(p + 8, "WAVEfmt ", 8);
    p[16] = 16; p[17] = 0; p[18] = 0; p[19] = 0;
    p[20] = 1; p[21] = 0; // PCM
    p[22] = 1; p[23] = 0; // Mono
    p[24] = 0x80; p[25] = 0x3E; p[26] = 0; p[27] = 0; // 16000 Hz
    p[28] = 0x00; p[29] = 0x7D; p[30] = 0; p[31] = 0; // 32000 B/s
    p[32] = 2; p[33] = 0; // block align
    p[34] = 16; p[35] = 0; // 16-bit
    std::memcpy(p + 36, "data", 4);
    p[40] = static_cast<std::uint8_t>(dataBytes & 0xFFu);
    p[41] = static_cast<std::uint8_t>((dataBytes >> 8) & 0xFFu);
    p[42] = static_cast<std::uint8_t>((dataBytes >> 16) & 0xFFu);
    p[43] = static_cast<std::uint8_t>((dataBytes >> 24) & 0xFFu);
    std::memcpy(p + 44, pcm16k.data(), dataBytes);
    return out;
}

} // namespace twow_voice
