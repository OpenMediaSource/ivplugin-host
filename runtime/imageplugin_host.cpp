// Out-of-process plugin host runtime: implements host.h.
//
// One IvpHost owns one sandbox process (ivplugin-host) and one plugin instance.
// The process is spawned with its stdin/stdout bound to anonymous pipes; this
// file speaks the framed protocol from imageplugin/process.h and exposes the
// synchronous invoke API from imageplugin/host.h.
//
// Transfer strategy (see plugin_wire_ext.h):
//   * Input pixel bytes are written straight from the caller's buffer to the
//     pipe - there is no staging copy on this side.
//   * Output descriptors travel without their capacity bytes; the sandbox
//     allocates them locally and the RESULT bytes are read straight into the
//     caller's buffer. The reply is streamed by the reader thread through a
//     ReplySink instead of being staged in a per-message vector.
//   Previously every call copied the full frame three times per direction and
//   shipped a zero-filled output block up the pipe.
//
// Windows is the primary target; the POSIX branch is provided for Linux builds
// and uses fork/exec + pipes.

#include "imageplugin/host.h"
#include "imageplugin/process.h"
#include "plugin_wire_ext.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
extern char** environ;
#endif

namespace
{
    struct IvpIncoming
    {
        uint16_t type = 0;
        uint16_t flags = 0;
        uint32_t id = 0;
        std::vector<uint8_t> payload;
    };

    size_t Align8(size_t value)
    {
        return (value + 7u) & ~static_cast<size_t>(7u);
    }

    // 64-byte alignment keeps every arena plane cache-line aligned.
    size_t Align64(size_t value)
    {
        return (value + 63u) & ~static_cast<size_t>(63u);
    }

    void CopyText(char* dst, size_t cap, const char* src)
    {
        if (cap == 0)
            return;
        if (!src)
            src = "";
        std::strncpy(dst, src, cap - 1);
        dst[cap - 1] = '\0';
    }
} // namespace

// Where a streamed RESULT is written. Owned by the invoking thread (stack) and
// published through IvpHost::sink before the INVOKE frame is sent, so the
// reader thread can deliver pixels straight into the caller's buffers.
struct IvpReplySink
{
    uint32_t requestId = IVP_INVALID_ID;
    IvpHostBuffer* buffers = nullptr;
    uint32_t bufferCount = 0;
    IvpInvokeResult* result = nullptr;
    bool done = false;       // guarded by IvpHost::cvMutex
};

struct IvpHost
{
    std::string helper;
    std::string plugin;
    std::string workdir;

    uint32_t maxPayload = IVP_DEFAULT_MAX_PAYLOAD;
    uint32_t invokeTimeoutMs = 30000;
    uint32_t connectTimeoutMs = 5000;
    // Negotiated in HELLO_ACK: the sandbox understands capacity-only output
    // descriptors and streams results back. False for a pre-streaming sandbox.
    bool streamOutputs = false;

    IvpHostInfo info{};

#ifdef _WIN32
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE inWrite = nullptr;  // host -> child stdin
    HANDLE outRead = nullptr;  // child stdout -> host
#else
    pid_t pid = -1;
    int inWrite = -1;
    int outRead = -1;
#endif

    std::mutex writeMutex;
    std::mutex invokeMutex;
    std::mutex cvMutex;
    std::condition_variable cv;
    std::deque<IvpIncoming> incoming;
    bool broken = false;
    bool shutdownDone = false;
    bool readerStarted = false;
    std::thread reader;

    // Active streamed reply, if any. Only the reader thread dereferences it and
    // only while the invoker is still blocked in ivp_host_invoke.
    std::atomic<IvpReplySink*> sink{ nullptr };

    // Shared arena: one page-file backed section mapped read/write by both
    // processes. Pixel buffers handed out through ivp_host_arena_alloc() - and
    // any caller buffer that happens to live inside it - cross the process
    // boundary as an offset, with no pipe traffic and no copy at all.
    void* arenaSection = nullptr;  // OS section handle, inherited by the child
    void* arenaView = nullptr;
    uint8_t* arenaBase = nullptr;
    size_t arenaSize = 0;
    bool arenaReady = false;
    size_t arenaPersistent = 0;  // bytes handed out to the application
    size_t arenaTempEnd = 0;     // high-water mark of per-invoke staging
    uint32_t arenaLeases = 0;
    std::mutex arenaMutex;

    std::atomic<uint32_t> nextRequestId{ 1u };
    std::atomic<uint32_t> currentRequestId{ IVP_INVALID_ID };
};

namespace
{
    // ---------------------------------------------------------------------
    // Shared arena
    // ---------------------------------------------------------------------

    // Page-file backed section mapped read/write by the host and (through one
    // inherited handle) by the sandbox. Created before the child so the handle
    // can be listed for inheritance; failure is not fatal - the runtime simply
    // stays on the streaming transport.
    void CreateArena(IvpHost* host)
    {
#ifdef _WIN32
        uint32_t megabytes = 512;
        if (const char* env = std::getenv("IMAGEVIEWER_PLUGIN_ARENA_MB"))
        {
            const long requested = std::atol(env);
            if (requested < 0)
                return;   // negative disables the arena (streaming only)
            if (requested > 0)
                megabytes = static_cast<uint32_t>(requested);
        }
        const size_t size = static_cast<size_t>(megabytes) << 20;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa,
            PAGE_READWRITE, static_cast<DWORD>(size >> 32),
            static_cast<DWORD>(size & 0xFFFFFFFFu), nullptr);
        if (section == nullptr)
            return;
        void* view = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, size);
        if (view == nullptr)
        {
            CloseHandle(section);
            return;
        }
        host->arenaSection = section;
        host->arenaView = view;
        host->arenaBase = static_cast<uint8_t*>(view);
        host->arenaSize = size;
#else
        (void)host;
#endif
    }

    void DestroyArena(IvpHost* host)
    {
#ifdef _WIN32
        if (host->arenaView != nullptr)
        {
            UnmapViewOfFile(host->arenaView);
            host->arenaView = nullptr;
        }
        if (host->arenaSection != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(host->arenaSection));
            host->arenaSection = nullptr;
        }
#endif
        host->arenaBase = nullptr;
        host->arenaSize = 0;
        host->arenaReady = false;
        host->arenaPersistent = 0;
        host->arenaTempEnd = 0;
    }

    // True when [p, p+bytes) lies inside the arena mapping.
    bool ArenaPointer(const IvpHost* host, const void* p, size_t bytes,
        size_t* outOffset)
    {
        if (host->arenaBase == nullptr || p == nullptr || bytes == 0)
            return false;
        const uint8_t* begin = host->arenaBase;
        const uint8_t* at = static_cast<const uint8_t*>(p);
        if (at < begin)
            return false;
        const size_t offset = static_cast<size_t>(at - begin);
        if (offset > host->arenaSize || bytes > host->arenaSize - offset)
            return false;
        if (outOffset != nullptr)
            *outOffset = offset;
        return true;
    }
} // namespace

namespace
{
    // ---------------------------------------------------------------------
    // Raw pipe I/O
    // ---------------------------------------------------------------------

    bool RawWrite(IvpHost* host, const void* data, size_t size)
    {
#ifdef _WIN32
        const uint8_t* p = static_cast<const uint8_t*>(data);
        while (size > 0)
        {
            DWORD written = 0;
            DWORD chunk = static_cast<DWORD>(size > 0x7FFFFFFFu
                ? 0x7FFFFFFFu : size);
            if (!WriteFile(host->inWrite, p, chunk, &written, nullptr) ||
                written == 0)
                return false;
            p += written;
            size -= written;
        }
        return true;
#else
        const uint8_t* p = static_cast<const uint8_t*>(data);
        while (size > 0)
        {
            ssize_t n = ::write(host->inWrite, p, size);
            if (n <= 0)
                return false;
            p += n;
            size -= static_cast<size_t>(n);
        }
        return true;
#endif
    }

    bool RawRead(IvpHost* host, void* data, size_t size)
    {
#ifdef _WIN32
        uint8_t* p = static_cast<uint8_t*>(data);
        while (size > 0)
        {
            DWORD read = 0;
            DWORD chunk = static_cast<DWORD>(size > 0x7FFFFFFFu
                ? 0x7FFFFFFFu : size);
            if (!ReadFile(host->outRead, p, chunk, &read, nullptr) || read == 0)
                return false;
            p += read;
            size -= read;
        }
        return true;
#else
        uint8_t* p = static_cast<uint8_t*>(data);
        while (size > 0)
        {
            ssize_t n = ::read(host->outRead, p, size);
            if (n <= 0)
                return false;
            p += n;
            size -= static_cast<size_t>(n);
        }
        return true;
#endif
    }

    void FillHeader(IvpFrameHeader& header, uint16_t type, uint32_t requestId,
        uint32_t payloadSize)
    {
        std::memset(&header, 0, sizeof(header));
        header.magic = IVP_FRAME_MAGIC;
        header.protocol_version = static_cast<uint16_t>(IVP_PROTOCOL_VERSION);
        header.header_size = static_cast<uint16_t>(sizeof(IvpFrameHeader));
        header.message_type = type;
        header.request_id = requestId;
        header.payload_size = payloadSize;
    }

    // Single-block frame for control messages (HELLO, CANCEL, SHUTDOWN, PING).
    bool SendControlFrame(IvpHost* host, uint16_t type, uint32_t requestId,
        const void* payload, uint32_t payloadSize)
    {
        IvpFrameHeader header{};
        FillHeader(header, type, requestId, payloadSize);

        std::lock_guard<std::mutex> lock(host->writeMutex);
        if (!RawWrite(host, &header, sizeof(header)))
            return false;
        return payloadSize == 0 ||
            RawWrite(host, payload, static_cast<size_t>(payloadSize));
    }

    // INVOKE frame written piecewise: the small header block, then each input
    // buffer straight from the caller's memory. With a streaming sandbox the
    // outputs contribute only their descriptor, so nothing is copied or
    // zero-filled here; a legacy sandbox still gets the capacity block inline.
    bool SendInvokeFrame(IvpHost* host, uint32_t requestId, const void* head,
        size_t headSize, const std::vector<size_t>& dataOffsets,
        uint32_t bufferCount, const IvpHostBuffer* buffers, size_t payloadSize,
        bool streamOutputs, const std::vector<uint8_t>& shared)
    {
        IvpFrameHeader header{};
        FillHeader(header, IVP_MSG_INVOKE, requestId,
            static_cast<uint32_t>(payloadSize));

        static uint8_t kZero[8] = {};
        std::lock_guard<std::mutex> lock(host->writeMutex);
        if (!RawWrite(host, &header, sizeof(header)))
            return false;
        if (headSize != 0 && !RawWrite(host, head, headSize))
            return false;

        size_t written = headSize;
        for (uint32_t i = 0; i < bufferCount; ++i)
        {
            if (!shared.empty() && shared[i] != 0)
                continue;   // pixels already in the arena
            const IvpHostBuffer& buffer = buffers[i];
            const bool wireInput = buffer.desc.role == IVP_ROLE_INPUT;
            const bool wireOutput =
                !streamOutputs && buffer.desc.role == IVP_ROLE_OUTPUT;
            if (buffer.desc.size == 0 || (!wireInput && !wireOutput))
                continue;
            const size_t target = dataOffsets[i];
            if (target < written || target - written > sizeof(kZero))
                return false;
            if (target != written &&
                !RawWrite(host, kZero, target - written))
                return false;
            written = target;
            if (wireInput)
            {
                if (!RawWrite(host, buffer.input,
                    static_cast<size_t>(buffer.desc.size)))
                    return false;
            }
            else
            {
                // Legacy sandbox: it still reads the capacity block inline and
                // overwrites it, so fill the pipe in large zero chunks rather
                // than byte-sized writes.
                static uint8_t kZeros[64 * 1024] = {};
                size_t left = static_cast<size_t>(buffer.desc.size);
                while (left != 0)
                {
                    const size_t chunk = left > sizeof(kZeros)
                        ? sizeof(kZeros) : left;
                    if (!RawWrite(host, kZeros, chunk))
                        return false;
                    left -= chunk;
                }
            }
            written += static_cast<size_t>(buffer.desc.size);
        }
        return written == payloadSize;
    }

    bool ReadFrameHeader(IvpHost* host, IvpFrameHeader& header)
    {
        if (!RawRead(host, &header, sizeof(header)))
            return false;
        return header.magic == IVP_FRAME_MAGIC &&
            header.protocol_version == IVP_PROTOCOL_VERSION &&
            header.header_size == sizeof(IvpFrameHeader) &&
            header.payload_size <= host->maxPayload;
    }

    // Streams one RESULT into the registered sink. Every byte of the payload is
    // accounted for so the pipe stays framed even when the plugin reports fewer
    // outputs than the caller supplied.
    bool StreamResult(IvpHost* host, const IvpFrameHeader& header,
        IvpReplySink* sink)
    {
        const uint32_t payloadSize = header.payload_size;
        if (payloadSize < sizeof(IvpResultPayload) || payloadSize >
            host->maxPayload)
            return false;

        IvpResultPayload result{};
        if (!RawRead(host, &result, sizeof(result)))
            return false;

        const size_t descBytes =
            static_cast<size_t>(result.buffer_count) * sizeof(IvpBufferDesc);
        if (sizeof(IvpResultPayload) + descBytes > payloadSize)
            return false;

        std::vector<IvpBufferDesc> descs(result.buffer_count);
        if (descBytes != 0 && !RawRead(host, descs.data(), descBytes))
            return false;

        sink->result->transport_status = IVP_STATUS_OK;
        sink->result->plugin_status = result.status;
        sink->result->request_id = header.request_id;
        CopyText(sink->result->error_text, sizeof(sink->result->error_text),
            result.error_text);

        static uint8_t kScratch[64] = {};
        size_t consumed = sizeof(IvpResultPayload) + descBytes;

        // Pair with the producer fence in the sandbox: the arena pixels must be
        // visible before we copy them out.
        std::atomic_thread_fence(std::memory_order_seq_cst);

        uint32_t outIndex = 0;
        for (uint32_t i = 0; i < sink->bufferCount; ++i)
        {
            IvpHostBuffer& buffer = sink->buffers[i];
            if (buffer.desc.role != IVP_ROLE_OUTPUT)
                continue;
            if (outIndex >= result.buffer_count)
                return false;
            const IvpBufferDesc& desc = descs[outIndex++];

            if ((desc.flags & IVP_BUFFER_FLAG_SHARED) != 0)
            {
                // Pixels are already in the arena; only the size is on the wire.
                uint64_t actual = desc.size;
                if (actual > buffer.desc.size)
                    actual = buffer.desc.size;
                if (desc.offset > host->arenaSize ||
                    actual > host->arenaSize - desc.offset)
                    return false;
                if (actual != 0 && buffer.output != nullptr)
                {
                    const void* source = host->arenaBase + desc.offset;
                    if (source != buffer.output)
                        std::memcpy(buffer.output, source,
                            static_cast<size_t>(actual));
                }
                buffer.desc.size = actual;
                if (desc.stride > 0)
                    buffer.desc.stride = desc.stride;
                continue;
            }

            if (desc.offset < consumed || desc.offset > payloadSize)
                return false;
            while (consumed < desc.offset)
            {
                const size_t chunk = (desc.offset - consumed) > sizeof(kScratch)
                    ? sizeof(kScratch) : (desc.offset - consumed);
                if (!RawRead(host, kScratch, chunk))
                    return false;
                consumed += chunk;
            }

            uint64_t actual = desc.size;
            if (actual > buffer.desc.size)
                actual = buffer.desc.size;
            if (actual > payloadSize - consumed)
                return false;
            if (actual != 0)
            {
                if (buffer.output != nullptr)
                {
                    if (!RawRead(host, buffer.output,
                        static_cast<size_t>(actual)))
                        return false;
                    consumed += static_cast<size_t>(actual);
                }
                else
                {
                    // No destination: drain so the stream stays in sync.
                    uint64_t left = actual;
                    while (left != 0)
                    {
                        const size_t chunk = left > sizeof(kScratch)
                            ? sizeof(kScratch) : static_cast<size_t>(left);
                        if (!RawRead(host, kScratch, chunk))
                            return false;
                        left -= chunk;
                        consumed += chunk;
                    }
                }
            }
            buffer.desc.size = actual;
            if (desc.stride > 0)
                buffer.desc.stride = desc.stride;
        }

        // Drain whatever the sandbox appended beyond the descriptors we know.
        while (consumed < payloadSize)
        {
            const size_t chunk = (payloadSize - consumed) > sizeof(kScratch)
                ? sizeof(kScratch) : (payloadSize - consumed);
            if (!RawRead(host, kScratch, chunk))
                return false;
            consumed += chunk;
        }
        return true;
    }

    void ReaderLoop(IvpHost* host)
    {
        for (;;)
        {
            IvpFrameHeader header{};
            if (!ReadFrameHeader(host, header))
                break;

            if (header.message_type == IVP_MSG_RESULT)
            {
                IvpReplySink* sink = host->sink.load(std::memory_order_acquire);
                if (sink != nullptr && sink->requestId == header.request_id)
                {
                    if (!StreamResult(host, header, sink))
                        break;
                    {
                        std::lock_guard<std::mutex> lock(host->cvMutex);
                        sink->done = true;
                    }
                    host->cv.notify_all();
                    continue;
                }
                // No waiter: fall through and buffer it like any other frame.
            }

            std::vector<uint8_t> payload(header.payload_size);
            if (!payload.empty() &&
                !RawRead(host, payload.data(), payload.size()))
                break;
            {
                std::lock_guard<std::mutex> lock(host->cvMutex);
                IvpIncoming msg;
                msg.type = header.message_type;
                msg.flags = header.flags;
                msg.id = header.request_id;
                msg.payload = std::move(payload);
                host->incoming.push_back(std::move(msg));
            }
            host->cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(host->cvMutex);
            host->broken = true;
        }
        host->cv.notify_all();
    }

    bool WaitMessage(IvpHost* host, uint32_t requestId, uint32_t timeoutMs,
        IvpIncoming& out, IvpStatus& status)
    {
        std::unique_lock<std::mutex> lock(host->cvMutex);
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMs);
        for (;;)
        {
            for (auto it = host->incoming.begin();
                it != host->incoming.end(); ++it)
            {
                if (it->id == requestId)
                {
                    out = std::move(*it);
                    host->incoming.erase(it);
                    return true;
                }
            }
            if (host->broken)
            {
                status = IVP_STATUS_IO_ERROR;
                return false;
            }
            if (host->cv.wait_until(lock, deadline) ==
                std::cv_status::timeout)
            {
                status = IVP_STATUS_TIMEOUT;
                return false;
            }
        }
    }

    // ---------------------------------------------------------------------
    // Process management
    // ---------------------------------------------------------------------

#ifdef _WIN32
    std::string QuoteArg(const std::string& value)
    {
        return "\"" + value + "\"";
    }

    bool SpawnProcess(IvpHost* host)
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE childStdinRead = nullptr;
        HANDLE parentStdinWrite = nullptr;
        HANDLE childStdoutWrite = nullptr;
        HANDLE parentStdoutRead = nullptr;
        if (!CreatePipe(&childStdinRead, &parentStdinWrite, &sa, 0))
            return false;
        if (!CreatePipe(&parentStdoutRead, &childStdoutWrite, &sa, 0))
        {
            CloseHandle(childStdinRead);
            CloseHandle(parentStdinWrite);
            return false;
        }
        SetHandleInformation(parentStdinWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(parentStdoutRead, HANDLE_FLAG_INHERIT, 0);

        HANDLE nullOut = CreateFileA("NUL", GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

        STARTUPINFOEXA si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = childStdinRead;
        si.StartupInfo.hStdOutput = childStdoutWrite;
        si.StartupInfo.hStdError = nullOut != INVALID_HANDLE_VALUE
            ? nullOut : childStdoutWrite;

        // Hand the child exactly its three stdio handles plus the arena
        // section. Without the list, bInheritHandles=TRUE would leak every
        // inheritable handle the host happens to own.
        HANDLE inheritList[4];
        DWORD inheritCount = 0;
        inheritList[inheritCount++] = childStdinRead;
        inheritList[inheritCount++] = childStdoutWrite;
        if (nullOut != INVALID_HANDLE_VALUE)
            inheritList[inheritCount++] = nullOut;
        if (host->arenaSection != nullptr)
            inheritList[inheritCount++] = static_cast<HANDLE>(host->arenaSection);

        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::unique_ptr<uint8_t[]> attrStorage(new (std::nothrow) uint8_t[attrSize]);
        LPPROC_THREAD_ATTRIBUTE_LIST attrs =
            reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrStorage.get());
        const bool attrsOk = attrs != nullptr &&
            InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
            UpdateProcThreadAttribute(attrs, 0,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritList,
                sizeof(HANDLE) * inheritCount, nullptr, nullptr);
        if (attrsOk)
            si.lpAttributeList = attrs;

        std::string command = QuoteArg(host->helper) +
            " --plugin " + QuoteArg(host->plugin);
        std::vector<char> commandLine(command.begin(), command.end());
        commandLine.push_back('\0');

        DWORD createFlags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
        if (attrsOk)
            createFlags |= EXTENDED_STARTUPINFO_PRESENT;

        PROCESS_INFORMATION pi{};
        const char* cwd = host->workdir.empty() ? nullptr : host->workdir.c_str();
        BOOL ok = CreateProcessA(nullptr, commandLine.data(), nullptr, nullptr,
            TRUE, createFlags, nullptr, cwd, &si.StartupInfo, &pi);
        if (attrsOk)
            DeleteProcThreadAttributeList(attrs);
        if (!ok)
        {
            CloseHandle(childStdinRead);
            CloseHandle(parentStdinWrite);
            CloseHandle(parentStdoutRead);
            CloseHandle(childStdoutWrite);
            if (nullOut != INVALID_HANDLE_VALUE)
                CloseHandle(nullOut);
            return false;
        }

        HANDLE job = CreateJobObjectA(nullptr, nullptr);
        if (job != nullptr)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags =
                JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                &info, sizeof(info));
            AssignProcessToJobObject(job, pi.hProcess);
        }

        CloseHandle(childStdinRead);
        CloseHandle(childStdoutWrite);
        if (nullOut != INVALID_HANDLE_VALUE)
            CloseHandle(nullOut);

        host->process = pi.hProcess;
        host->job = job;
        host->inWrite = parentStdinWrite;
        host->outRead = parentStdoutRead;
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        return true;
    }

    void KillProcess(IvpHost* host, bool graceful)
    {
        if (host->process == nullptr)
            return;
        if (graceful)
        {
            if (WaitForSingleObject(host->process, 2000) == WAIT_TIMEOUT)
                TerminateProcess(host->process, 1);
        }
        else
        {
            TerminateProcess(host->process, 1);
        }
    }

    void CloseProcessHandles(IvpHost* host)
    {
        if (host->inWrite) { CloseHandle(host->inWrite); host->inWrite = nullptr; }
        if (host->outRead) { CloseHandle(host->outRead); host->outRead = nullptr; }
        if (host->process) { CloseHandle(host->process); host->process = nullptr; }
        if (host->job) { CloseHandle(host->job); host->job = nullptr; }
    }
#else
    bool SpawnProcess(IvpHost* host)
    {
        int inPipe[2] = { -1, -1 };
        int outPipe[2] = { -1, -1 };
        if (pipe(inPipe) != 0)
            return false;
        if (pipe(outPipe) != 0)
        {
            close(inPipe[0]); close(inPipe[1]);
            return false;
        }

        pid_t pid = fork();
        if (pid < 0)
        {
            close(inPipe[0]); close(inPipe[1]);
            close(outPipe[0]); close(outPipe[1]);
            return false;
        }
        if (pid == 0)
        {
            dup2(inPipe[0], STDIN_FILENO);
            dup2(outPipe[1], STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0)
                dup2(devnull, STDERR_FILENO);
            close(inPipe[0]); close(inPipe[1]);
            close(outPipe[0]); close(outPipe[1]);
            if (devnull >= 0)
                close(devnull);
            execl(host->helper.c_str(), host->helper.c_str(),
                "--plugin", host->plugin.c_str(), (char*)nullptr);
            _exit(127);
        }

        close(inPipe[0]);
        close(outPipe[1]);
        host->pid = pid;
        host->inWrite = inPipe[1];
        host->outRead = outPipe[0];
        return true;
    }

    void KillProcess(IvpHost* host, bool graceful)
    {
        if (host->pid <= 0)
            return;
        if (graceful)
        {
            for (int i = 0; i < 20; ++i)
            {
                int status = 0;
                pid_t r = waitpid(host->pid, &status, WNOHANG);
                if (r == host->pid)
                {
                    host->pid = -1;
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        kill(host->pid, SIGKILL);
        int status = 0;
        waitpid(host->pid, &status, 0);
        host->pid = -1;
    }

    void CloseProcessHandles(IvpHost* host)
    {
        if (host->inWrite >= 0) { close(host->inWrite); host->inWrite = -1; }
        if (host->outRead >= 0) { close(host->outRead); host->outRead = -1; }
    }
#endif

    void StopHost(IvpHost* host, bool graceful)
    {
        if (host->shutdownDone)
            return;
        host->shutdownDone = true;
        KillProcess(host, graceful);
        // Joining here guarantees the reader thread is no longer touching a
        // ReplySink that lives on the caller's stack.
        if (host->readerStarted && host->reader.joinable())
            host->reader.join();
        host->readerStarted = false;
        CloseProcessHandles(host);
    }
} // namespace

extern "C"
{

IvpStatus ivp_host_create(const IvpHostOptions* options, IvpHost** outHost)
{
    if (outHost == nullptr)
        return IVP_STATUS_INVALID_ARGUMENT;
    *outHost = nullptr;
    if (options == nullptr ||
        options->struct_size < sizeof(IvpHostOptions) ||
        options->plugin_path == nullptr)
        return IVP_STATUS_INVALID_ARGUMENT;

    IvpHost* host = new (std::nothrow) IvpHost();
    if (host == nullptr)
        return IVP_STATUS_OUT_OF_MEMORY;

    host->helper = options->helper_executable != nullptr
        ? options->helper_executable : "ivplugin-host";
    host->plugin = options->plugin_path;
    if (options->working_directory != nullptr)
        host->workdir = options->working_directory;
    if (options->connect_timeout_ms != 0)
        host->connectTimeoutMs = options->connect_timeout_ms;
    if (options->invoke_timeout_ms != 0)
        host->invokeTimeoutMs = options->invoke_timeout_ms;
    if (options->max_payload_bytes != 0)
        host->maxPayload = options->max_payload_bytes;

    // The section must exist before the child is created so its handle can be
    // listed for inheritance.
    CreateArena(host);

    if (!SpawnProcess(host))
    {
        DestroyArena(host);
        delete host;
        return IVP_STATUS_IO_ERROR;
    }

    host->readerStarted = true;
    host->reader = std::thread(ReaderLoop, host);

    IvpHelloPayload hello{};
    hello.struct_size = sizeof(hello);
    hello.protocol_version = IVP_PROTOCOL_VERSION;
    hello.plugin_abi_version = IVP_PLUGIN_ABI_VERSION;
    hello.max_payload_bytes = host->maxPayload;
    hello.capabilities = 0;
    hello.flags = 0;
    CopyText(hello.host_name, sizeof(hello.host_name), "ImageViewer");

    if (!SendControlFrame(host, IVP_MSG_HELLO, 0, &hello, sizeof(hello)))
    {
        StopHost(host, false);
        DestroyArena(host);
        delete host;
        return IVP_STATUS_IO_ERROR;
    }

    IvpIncoming reply;
    IvpStatus status = IVP_STATUS_OK;
    if (!WaitMessage(host, 0, host->connectTimeoutMs, reply, status))
    {
        StopHost(host, false);
        DestroyArena(host);
        delete host;
        return status == IVP_STATUS_OK ? IVP_STATUS_TIMEOUT : status;
    }
    if (reply.type != IVP_MSG_HELLO_ACK ||
        reply.payload.size() < sizeof(IvpHelloAckPayload))
    {
        StopHost(host, false);
        DestroyArena(host);
        delete host;
        return IVP_STATUS_PROTOCOL_ERROR;
    }

    IvpHelloAckPayload ack{};
    std::memcpy(&ack, reply.payload.data(), sizeof(ack));
    if (ack.protocol_version != IVP_PROTOCOL_VERSION)
    {
        StopHost(host, false);
        DestroyArena(host);
        delete host;
        return IVP_STATUS_VERSION_MISMATCH;
    }

    host->info.struct_size = sizeof(IvpHostInfo);
    host->info.protocol_version = ack.protocol_version;
    host->info.plugin_abi_version = ack.plugin_abi_version;
    host->info.capabilities = ack.capabilities;
#ifdef _WIN32
    host->info.child_pid = GetProcessId(host->process);
#else
    host->info.child_pid = static_cast<uint32_t>(host->pid);
#endif
    host->info.reserved = 0;
    CopyText(host->info.plugin_name, sizeof(host->info.plugin_name), ack.plugin_name);
    CopyText(host->info.plugin_version, sizeof(host->info.plugin_version),
        ack.plugin_version);
    if (ack.max_payload_bytes != 0 && ack.max_payload_bytes < host->maxPayload)
        host->maxPayload = ack.max_payload_bytes;
    host->streamOutputs =
        (ack.flags & IVP_ACK_FLAG_STREAM_OUTPUTS) != 0;

    // Map the arena in the child. Failure (or a sandbox that predates the
    // feature) leaves arenaReady false and the runtime on the streaming path.
    host->arenaReady = false;
    if (host->arenaBase != nullptr &&
        (ack.flags & IVP_ACK_FLAG_SHARED_ARENA) != 0)
    {
        IvpAttachPayload attach{};
        attach.struct_size = sizeof(attach);
        attach.flags = 0;
        attach.handle = static_cast<uint64_t>(
            reinterpret_cast<uintptr_t>(host->arenaSection));
        attach.size = static_cast<uint64_t>(host->arenaSize);
        if (SendControlFrame(host, IVP_MSG_ATTACH, 0, &attach, sizeof(attach)))
        {
            IvpIncoming ackReply;
            IvpStatus attachStatus = IVP_STATUS_OK;
            if (WaitMessage(host, 0, host->connectTimeoutMs, ackReply,
                    attachStatus) &&
                ackReply.type == IVP_MSG_PONG)
                host->arenaReady = true;
        }
    }

    *outHost = host;
    return IVP_STATUS_OK;
}

IvpStatus ivp_host_info(IvpHost* host, IvpHostInfo* outInfo)
{
    if (host == nullptr || outInfo == nullptr ||
        outInfo->struct_size < sizeof(IvpHostInfo))
        return IVP_STATUS_INVALID_ARGUMENT;
    *outInfo = host->info;
    return IVP_STATUS_OK;
}

IvpStatus ivp_host_invoke(IvpHost* host, const IvpInvokeCall* call,
    IvpInvokeResult* outResult)
{
    if (host == nullptr || call == nullptr || outResult == nullptr ||
        call->struct_size < sizeof(IvpInvokeCall) ||
        outResult->struct_size < sizeof(IvpInvokeResult))
        return IVP_STATUS_INVALID_ARGUMENT;
    if (call->buffer_count > IVP_MAX_BUFFERS ||
        (call->buffer_count != 0 && call->buffers == nullptr))
        return IVP_STATUS_INVALID_ARGUMENT;

    std::lock_guard<std::mutex> lock(host->invokeMutex);
    {
        std::lock_guard<std::mutex> cvLock(host->cvMutex);
        if (host->broken || host->shutdownDone)
            return IVP_STATUS_IO_ERROR;
    }

    const uint32_t bufferCount = call->buffer_count;
    size_t headSize = sizeof(IvpInvokePayload) +
        static_cast<size_t>(bufferCount) * sizeof(IvpBufferDesc);
    size_t configOffset = 0;
    if (call->config_size != 0)
    {
        if (call->config == nullptr)
            return IVP_STATUS_INVALID_ARGUMENT;
        headSize = Align8(headSize);
        configOffset = headSize;
        headSize += call->config_size;
    }
    if (headSize > host->maxPayload)
        return IVP_STATUS_INVALID_ARGUMENT;

    // Decide per buffer whether the pixels travel as bytes or as an arena
    // offset. A buffer the caller already placed in the arena costs nothing;
    // anything else is staged into the arena once, so the wire still carries
    // descriptors only.
    bool useArena = host->arenaReady;
    size_t arenaCursor = 0;
    std::vector<size_t> arenaOffsets(bufferCount, 0);
    std::vector<uint8_t> shared(bufferCount, 0);
    std::vector<size_t> dataOffsets(bufferCount, 0);
    size_t payloadSize = headSize;

    if (useArena)
    {
        // Held across the layout so a concurrent ivp_host_arena_alloc() from
        // another job thread cannot hand out the same bytes.
        std::lock_guard<std::mutex> arenaLock(host->arenaMutex);
        arenaCursor = Align64(host->arenaPersistent > host->arenaTempEnd
            ? host->arenaPersistent : host->arenaTempEnd);
        for (uint32_t i = 0; i < bufferCount; ++i)
        {
            const IvpHostBuffer& buffer = call->buffers[i];
            if (buffer.desc.size == 0 || buffer.desc.role == IVP_ROLE_SCRATCH)
                continue;
            const void* source = buffer.desc.role == IVP_ROLE_INPUT
                ? buffer.input : buffer.output;
            size_t offset = 0;
            if (ArenaPointer(host, source,
                static_cast<size_t>(buffer.desc.size), &offset))
            {
                arenaOffsets[i] = offset;
                shared[i] = 1;
                continue;
            }
            if (buffer.desc.role == IVP_ROLE_INPUT && buffer.input == nullptr)
                return IVP_STATUS_INVALID_ARGUMENT;
            arenaCursor = Align64(arenaCursor);
            if (arenaCursor > host->arenaSize ||
                buffer.desc.size > host->arenaSize - arenaCursor)
            {
                useArena = false;   // does not fit: use the streaming layout
                break;
            }
            arenaOffsets[i] = arenaCursor;
            arenaCursor += static_cast<size_t>(buffer.desc.size);
            shared[i] = 1;
            if (buffer.desc.role == IVP_ROLE_INPUT)
                std::memcpy(host->arenaBase + arenaOffsets[i], buffer.input,
                    static_cast<size_t>(buffer.desc.size));
        }
        if (useArena)
            host->arenaTempEnd = arenaCursor;
    }

    if (!useArena)
    {
        shared.assign(bufferCount, 0);
        arenaOffsets.assign(bufferCount, 0);
        // Only input buffers put bytes on the wire. With a streaming sandbox
        // the outputs are described by capacity alone; otherwise we keep the
        // legacy layout and ship a zero-filled capacity block.
        for (uint32_t i = 0; i < bufferCount; ++i)
        {
            const IvpHostBuffer& buffer = call->buffers[i];
            if (buffer.desc.size == 0)
                continue;
            const bool wireInput = buffer.desc.role == IVP_ROLE_INPUT;
            const bool wireOutput =
                !host->streamOutputs && buffer.desc.role == IVP_ROLE_OUTPUT;
            if (!wireInput && !wireOutput)
                continue;
            if (wireInput && buffer.input == nullptr)
                return IVP_STATUS_INVALID_ARGUMENT;
            payloadSize = Align8(payloadSize);
            dataOffsets[i] = payloadSize;
            if (buffer.desc.size > host->maxPayload ||
                payloadSize + buffer.desc.size > host->maxPayload)
                return IVP_STATUS_INVALID_ARGUMENT;
            payloadSize += static_cast<size_t>(buffer.desc.size);
        }
    }

    std::vector<uint8_t> head(headSize, 0);
    IvpInvokePayload* invoke = reinterpret_cast<IvpInvokePayload*>(head.data());
    invoke->struct_size = sizeof(IvpInvokePayload);
    invoke->opcode = call->opcode;
    invoke->config_kind = call->config_kind;
    invoke->config_size = call->config_size;
    invoke->config_offset = configOffset;
    invoke->buffer_count = bufferCount;
    invoke->reserved = 0;
    if (call->config_size != 0)
        std::memcpy(head.data() + configOffset, call->config,
            call->config_size);

    IvpBufferDesc* descs = reinterpret_cast<IvpBufferDesc*>(
        head.data() + sizeof(IvpInvokePayload));
    for (uint32_t i = 0; i < bufferCount; ++i)
    {
        const IvpHostBuffer& buffer = call->buffers[i];
        descs[i] = buffer.desc;
        descs[i].struct_size = sizeof(IvpBufferDesc);
        if (useArena && shared[i] != 0)
        {
            // Pixels are already in the arena at this offset; nothing travels.
            descs[i].offset = arenaOffsets[i];
            descs[i].flags |= IVP_BUFFER_FLAG_SHARED;
        }
        else if (buffer.desc.role == IVP_ROLE_OUTPUT && host->streamOutputs)
        {
            // Capacity only: the sandbox allocates and streams the pixels back.
            descs[i].offset = 0;
            descs[i].flags |= IVP_BUFFER_FLAG_OMIT_DATA;
        }
        else
        {
            descs[i].offset = dataOffsets[i];
        }
    }

    const uint32_t requestId = host->nextRequestId.fetch_add(1);
    host->currentRequestId.store(requestId);

    IvpReplySink sink;
    sink.requestId = requestId;
    sink.buffers = call->buffers;
    sink.bufferCount = bufferCount;
    sink.result = outResult;
    sink.done = false;
    host->sink.store(&sink, std::memory_order_release);

    // Publish the arena writes before the child can observe the frame. The
    // pipe write is the actual hand-off; the fence keeps the ordering explicit
    // for weakly ordered targets.
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (!SendInvokeFrame(host, requestId, head.data(), headSize, dataOffsets,
        bufferCount, call->buffers, payloadSize, host->streamOutputs, shared))
    {
        host->sink.store(nullptr, std::memory_order_release);
        host->currentRequestId.store(IVP_INVALID_ID);
        return IVP_STATUS_IO_ERROR;
    }

    const uint32_t timeout = call->timeout_ms != 0
        ? call->timeout_ms : host->invokeTimeoutMs;
    IvpStatus status = IVP_STATUS_OK;
    {
        std::unique_lock<std::mutex> cvLock(host->cvMutex);
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout);
        for (;;)
        {
            if (sink.done)
                break;
            if (host->broken)
            {
                status = IVP_STATUS_IO_ERROR;
                break;
            }
            if (host->cv.wait_until(cvLock, deadline) ==
                std::cv_status::timeout)
            {
                if (!sink.done)
                {
                    status = IVP_STATUS_TIMEOUT;
                    break;
                }
            }
        }
    }

    host->currentRequestId.store(IVP_INVALID_ID);

    if (status != IVP_STATUS_OK)
    {
        // The sandbox is either wedged (timeout) or the pipe is gone. Retire
        // the whole host: joining the reader here also guarantees it is done
        // writing into the caller's buffers before we return.
        host->sink.store(nullptr, std::memory_order_release);
        StopHost(host, false);
        return status;
    }

    host->sink.store(nullptr, std::memory_order_release);

    // The per-invoke staging region is dead now that the copy-out finished.
    // Rewinding it keeps a caller that always passes heap buffers from walking
    // through the whole arena (and silently degrading to streaming) after a
    // dozen calls. Application blocks are unaffected: the next staging pass
    // starts at max(arenaPersistent, arenaTempEnd), so it can never overlap one.
    {
        std::lock_guard<std::mutex> arenaLock(host->arenaMutex);
        host->arenaTempEnd = 0;
    }
    return IVP_STATUS_OK;
}

IvpStatus ivp_host_cancel(IvpHost* host, uint32_t requestId)
{
    if (host == nullptr)
        return IVP_STATUS_INVALID_ARGUMENT;
    IvpCancelPayload cancel{};
    cancel.struct_size = sizeof(cancel);
    cancel.request_id = requestId;
    cancel.reason = 0;
    cancel.reserved = 0;
    return SendControlFrame(host, IVP_MSG_CANCEL, requestId, &cancel,
        sizeof(cancel)) ? IVP_STATUS_OK : IVP_STATUS_IO_ERROR;
}

IvpStatus ivp_host_cancel_current(IvpHost* host)
{
    if (host == nullptr)
        return IVP_STATUS_INVALID_ARGUMENT;
    const uint32_t current = host->currentRequestId.load();
    if (current == IVP_INVALID_ID)
        return IVP_STATUS_OK;
    return ivp_host_cancel(host, current);
}

IvpStatus ivp_host_shutdown(IvpHost* host)
{
    if (host == nullptr)
        return IVP_STATUS_INVALID_ARGUMENT;
    if (host->shutdownDone)
        return IVP_STATUS_OK;
    SendControlFrame(host, IVP_MSG_SHUTDOWN, 0, nullptr, 0);
    StopHost(host, true);
    return IVP_STATUS_OK;
}

void ivp_host_destroy(IvpHost* host)
{
    if (host == nullptr)
        return;
    if (!host->shutdownDone)
    {
        SendControlFrame(host, IVP_MSG_SHUTDOWN, 0, nullptr, 0);
        StopHost(host, true);
    }
    // An outstanding application buffer may still point into the mapping, so a
    // used arena is left to the OS instead of being unmapped underneath it.
    if (host->arenaLeases == 0)
        DestroyArena(host);
    delete host;
}

// ---------------------------------------------------------------------------
// Arena allocation (ImageViewer extension, see plugin_wire_ext.h)
// ---------------------------------------------------------------------------

void* ivp_host_arena_alloc(IvpHost* host, size_t size)
{
    if (host == nullptr || !host->arenaReady || size == 0)
        return nullptr;
    std::lock_guard<std::mutex> lock(host->arenaMutex);
    // Never hand out a region a per-invoke staging pass still owns.
    const size_t high = host->arenaPersistent > host->arenaTempEnd
        ? host->arenaPersistent : host->arenaTempEnd;
    const size_t offset = Align64(high);
    if (offset > host->arenaSize || size > host->arenaSize - offset)
        return nullptr;
    host->arenaPersistent = offset + size;
    ++host->arenaLeases;
    return host->arenaBase + offset;
}

void ivp_host_arena_free(IvpHost* host, void* ptr)
{
    if (host == nullptr || ptr == nullptr)
        return;
    // A buffer from an earlier sandbox (dropped after a timeout) must not
    // decrement a lease of the current one.
    if (!ArenaPointer(host, ptr, 1, nullptr))
        return;
    std::lock_guard<std::mutex> lock(host->arenaMutex);
    if (host->arenaLeases > 0)
        --host->arenaLeases;
    if (host->arenaLeases == 0)
    {
        // Nothing live: rewind everything, including the staging high-water mark.
        host->arenaPersistent = 0;
        host->arenaTempEnd = 0;
    }
}

} // extern "C"
