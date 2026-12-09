// Generic plugin sandbox: loads a plugin shared library and bridges the framed
// protocol from imageplugin/process.h to IvpPluginApi::invoke.
//
// Usage:
//   ivplugin-host --plugin <path-to-plugin-dll> [--log-level N]
//
// stdin/stdout are reserved for the protocol; logs go to stderr.
//
// Transfer strategy (see <imageplugin/wire_ext.h>): the INVOKE body is consumed
// incrementally - descriptors and config first, then each payload region is
// read straight into a reusable arena that is handed to the plugin as
// IvpBuffer::data. Output descriptors flagged IVP_BUFFER_FLAG_OMIT_DATA arrive
// without bytes; the arena region is allocated here and the produced pixels are
// written straight back to stdout, with no intermediate result buffer.
//
// On Windows the host may instead map a shared section (IVP_MSG_ATTACH) and
// flag payloads IVP_BUFFER_FLAG_SHARED: those descriptors name an offset into
// that section, no bytes travel for them, and the plugin reads and writes the
// host's memory directly.

#include "imageplugin/plugin.h"
#include "imageplugin/process.h"
#include <imageplugin/wire_ext.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <fcntl.h>
#  include <io.h>
#else
#  include <dlfcn.h>
#endif

namespace
{
    size_t Align8(size_t value)
    {
        return (value + 7u) & ~static_cast<size_t>(7u);
    }

    // 64-byte alignment keeps every plane start cache-line aligned, which is
    // what the GPU upload path wants anyway.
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

    bool ReadExact(void* data, size_t size)
    {
        return size == 0 || std::fread(data, 1, size, stdin) == size;
    }

    bool WriteExact(const void* data, size_t size)
    {
        if (size == 0)
            return true;
        return std::fwrite(data, 1, size, stdout) == size &&
            std::fflush(stdout) == 0;
    }

    bool WriteZeros(size_t count)
    {
        static uint8_t kZero[64] = {};
        while (count != 0)
        {
            const size_t chunk = count > sizeof(kZero) ? sizeof(kZero) : count;
            if (!WriteExact(kZero, chunk))
                return false;
            count -= chunk;
        }
        return true;
    }

    bool SendFrame(uint16_t type, uint32_t requestId, const void* payload,
        uint32_t payloadSize)
    {
        IvpFrameHeader header{};
        header.magic = IVP_FRAME_MAGIC;
        header.protocol_version = static_cast<uint16_t>(IVP_PROTOCOL_VERSION);
        header.header_size = static_cast<uint16_t>(sizeof(IvpFrameHeader));
        header.message_type = type;
        header.flags = 0;
        header.request_id = requestId;
        header.payload_size = payloadSize;
        return WriteExact(&header, sizeof(header)) &&
            WriteExact(payload, payloadSize);
    }

    void SendError(uint32_t requestId, IvpStatus status, const char* text)
    {
        IvpResultPayload result{};
        result.struct_size = sizeof(result);
        result.status = static_cast<uint32_t>(status);
        result.buffer_count = 0;
        result.reserved = 0;
        CopyText(result.error_text, sizeof(result.error_text), text);
        SendFrame(IVP_MSG_RESULT, requestId, &result, sizeof(result));
    }

    // One allocation reused by every INVOKE; grows to a high-water mark and is
    // never zero-filled (new[] leaves POD storage uninitialised).
    struct StagingArena
    {
        std::unique_ptr<uint8_t[]> bytes;
        size_t capacity = 0;

        uint8_t* Ensure(size_t total)
        {
            if (total == 0)
                return nullptr;
            if (total > capacity)
            {
                size_t next = capacity != 0 ? capacity : (1u << 20);
                while (next < total)
                {
                    if (next > (std::numeric_limits<size_t>::max() / 2))
                    {
                        next = total;
                        break;
                    }
                    next *= 2;
                }
                std::unique_ptr<uint8_t[]> fresh(new (std::nothrow) uint8_t[next]);
                if (!fresh)
                    return nullptr;
                bytes = std::move(fresh);
                capacity = next;
            }
            return bytes.get();
        }
    };

    StagingArena gArena;

    // Shared arena, mapped in response to IVP_MSG_ATTACH. Null when the host
    // did not offer one (or on a platform without section support).
    uint8_t* gArenaBase = nullptr;
    size_t gArenaSize = 0;

    // Map the section the host created before spawning us. The handle value is
    // identical in both processes because it was inherited.
    bool HandleAttach(const std::vector<uint8_t>& body)
    {
#ifdef _WIN32
        if (body.size() < sizeof(IvpAttachPayload))
            return false;
        IvpAttachPayload attach{};
        std::memcpy(&attach, body.data(), sizeof(attach));
        if (attach.size == 0)
            return false;

        if (gArenaBase != nullptr)
        {
            UnmapViewOfFile(gArenaBase);
            gArenaBase = nullptr;
            gArenaSize = 0;
        }

        void* view = MapViewOfFile(
            reinterpret_cast<HANDLE>(static_cast<uintptr_t>(attach.handle)),
            FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(attach.size));
        if (view == nullptr)
            return false;
        gArenaBase = static_cast<uint8_t*>(view);
        gArenaSize = static_cast<size_t>(attach.size);
        return true;
#else
        (void)body;   // the arena is Windows-only; the host never offers it here
        return false;
#endif
    }

    // Sequential reader over one frame body. Every access is bounds-checked
    // against the declared payload size.
    struct PayloadReader
    {
        uint32_t size = 0;
        uint32_t consumed = 0;

        bool SkipTo(uint64_t offset)
        {
            if (offset < consumed || offset > size)
                return false;
            uint8_t scratch[64];
            while (consumed < offset)
            {
                const size_t chunk = (offset - consumed) > sizeof(scratch)
                    ? sizeof(scratch) : static_cast<size_t>(offset - consumed);
                if (!ReadExact(scratch, chunk))
                    return false;
                consumed += static_cast<uint32_t>(chunk);
            }
            return true;
        }

        bool Read(void* dst, size_t count)
        {
            if (count > size - consumed)
                return false;
            if (count != 0 && !ReadExact(dst, count))
                return false;
            consumed += static_cast<uint32_t>(count);
            return true;
        }

        bool DrainRest()
        {
            return SkipTo(size);
        }
    };

    typedef const IvpPluginApi* (*GetApiFn)(uint32_t);

    // The SDK 1.0.0 contract has exactly one entry point. Keep the name in one
    // place so a future contract rename touches a single line, and so the
    // "library opened but exports nothing" case can be reported apart from
    // "library did not load at all".
    const char* const kPluginEntrySymbol = "ivPluginGetApiV1";

    struct Library
    {
#ifdef _WIN32
        HMODULE handle = nullptr;
#else
        void* handle = nullptr;
#endif
        GetApiFn getApi = nullptr;
        // True when the library opened but did not export kPluginEntrySymbol.
        bool symbolMissing = false;

        bool Load(const std::string& path)
        {
#ifdef _WIN32
            handle = LoadLibraryA(path.c_str());
            if (handle == nullptr)
                return false;
            getApi = reinterpret_cast<GetApiFn>(
                GetProcAddress(handle, kPluginEntrySymbol));
#else
            handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (handle == nullptr)
                return false;
            getApi = reinterpret_cast<GetApiFn>(dlsym(handle, kPluginEntrySymbol));
#endif
            symbolMissing = getApi == nullptr;
            return getApi != nullptr;
        }

        void Unload()
        {
#ifdef _WIN32
            if (handle != nullptr)
                FreeLibrary(handle);
#else
            if (handle != nullptr)
                dlclose(handle);
#endif
            handle = nullptr;
            getApi = nullptr;
        }
    };

    // Sends a protocol error and asks the caller to terminate: a structural
    // violation leaves the byte stream in an unknown position, so the process
    // must not keep reading it.
    bool ProtocolFail(uint32_t requestId, const char* text)
    {
        SendError(requestId, IVP_STATUS_PROTOCOL_ERROR, text);
        return false;
    }

    bool HandleInvoke(const IvpPluginApi* api, void* instance,
        const IvpFrameHeader& header, uint32_t maxPayload)
    {
        PayloadReader in;
        in.size = header.payload_size;

        IvpInvokePayload invoke{};
        if (header.payload_size < sizeof(invoke) ||
            !in.Read(&invoke, sizeof(invoke)))
            return ProtocolFail(header.request_id, "truncated invoke payload");
        if (invoke.buffer_count > IVP_MAX_BUFFERS)
            return ProtocolFail(header.request_id, "too many buffers");

        const size_t descBytes =
            static_cast<size_t>(invoke.buffer_count) * sizeof(IvpBufferDesc);
        if (sizeof(IvpInvokePayload) + descBytes > header.payload_size)
            return ProtocolFail(header.request_id,
                "descriptor region out of bounds");

        std::vector<IvpBufferDesc> descs(invoke.buffer_count);
        if (descBytes != 0 && !in.Read(descs.data(), descBytes))
            return ProtocolFail(header.request_id, "truncated descriptors");

        // Config travels before the pixel regions, so it can be materialised
        // into a small buffer without disturbing the sequential read.
        std::vector<uint8_t> config;
        if (invoke.config_size != 0)
        {
            if (invoke.config_offset > header.payload_size ||
                invoke.config_size > header.payload_size - invoke.config_offset)
                return ProtocolFail(header.request_id,
                    "config region out of bounds");
            if (!in.SkipTo(invoke.config_offset))
                return ProtocolFail(header.request_id,
                    "config region out of order");
            config.resize(invoke.config_size);
            if (!in.Read(config.data(), config.size()))
                return ProtocolFail(header.request_id, "truncated config");
        }

        // Lay out one staging region per buffer that carries storage and is not
        // backed by the shared arena. Outputs with IVP_BUFFER_FLAG_OMIT_DATA
        // get a region but no bytes on the wire.
        std::vector<size_t> regionOffsets(invoke.buffer_count,
            std::numeric_limits<size_t>::max());
        size_t total = 0;
        for (uint32_t i = 0; i < invoke.buffer_count; ++i)
        {
            const IvpBufferDesc& desc = descs[i];
            if (desc.size == 0 || desc.role == IVP_ROLE_SCRATCH)
                continue;
            if ((desc.flags & IVP_BUFFER_FLAG_SHARED) != 0)
                continue;   // lives in the mapped arena, never in staging
            // A capacity-only descriptor may be larger than the bytes on the
            // wire, but never larger than the negotiated frame limit.
            if (desc.size > maxPayload)
                return ProtocolFail(header.request_id,
                    "buffer size exceeds negotiated limit");
            total = Align64(total);
            regionOffsets[i] = total;
            if (desc.size > std::numeric_limits<size_t>::max() - total)
                return ProtocolFail(header.request_id, "buffer size overflow");
            total += static_cast<size_t>(desc.size);
        }

        uint8_t* base = gArena.Ensure(total);
        if (total != 0 && base == nullptr)
        {
            SendError(header.request_id, IVP_STATUS_OUT_OF_MEMORY,
                "sandbox staging allocation failed");
            return true;
        }

        std::vector<IvpBuffer> buffers(invoke.buffer_count);
        for (uint32_t i = 0; i < invoke.buffer_count; ++i)
        {
            const IvpBufferDesc& desc = descs[i];
            buffers[i].desc = desc;

            if ((desc.flags & IVP_BUFFER_FLAG_SHARED) != 0)
            {
                // Zero copy: the pixels are already where the host wrote them.
                if (gArenaBase == nullptr || desc.offset > gArenaSize ||
                    desc.size > gArenaSize - desc.offset)
                    return ProtocolFail(header.request_id,
                        "shared buffer outside arena");
                buffers[i].data = gArenaBase + desc.offset;
                continue;
            }

            buffers[i].data = regionOffsets[i] == std::numeric_limits<size_t>::max()
                ? nullptr : base + regionOffsets[i];

            const bool omitted =
                (desc.flags & IVP_BUFFER_FLAG_OMIT_DATA) != 0;
            if (desc.size == 0 || desc.role == IVP_ROLE_SCRATCH || omitted)
                continue;   // no bytes for this descriptor on the wire
            if (!in.SkipTo(desc.offset))
                return ProtocolFail(header.request_id,
                    "buffer region out of order");
            if (!in.Read(buffers[i].data, static_cast<size_t>(desc.size)))
                return ProtocolFail(header.request_id,
                    "buffer region out of bounds");
        }

        if (!in.DrainRest())
            return ProtocolFail(header.request_id, "trailing payload");

        IvpInvokeRequest request{};
        request.struct_size = sizeof(request);
        request.opcode = invoke.opcode;
        request.config.kind = invoke.config_kind;
        request.config.size = invoke.config_size;
        request.config.data = invoke.config_size != 0 ? config.data() : nullptr;
        request.buffer_count = invoke.buffer_count;
        request.reserved = 0;
        request.buffers = buffers.data();
        request.request_id = header.request_id;
        request.timeout_ms = 0;

        IvpInvokeResponse response{};
        response.struct_size = sizeof(response);
        response.status = IVP_STATUS_OK;
        response.buffer_count = invoke.buffer_count;
        response.reserved = 0;
        response.buffers = buffers.data();
        response.error_text[0] = '\0';

        IvpStatus status = api->invoke(instance, &request, &response);
        if (status != IVP_STATUS_OK && response.status == IVP_STATUS_OK)
            response.status = status;

        const bool failed = response.status != IVP_STATUS_OK;

        uint32_t outCount = 0;
        for (uint32_t i = 0; i < invoke.buffer_count; ++i)
            if (descs[i].role == IVP_ROLE_OUTPUT)
                ++outCount;

        // RESULT: header, output descriptors, then the pixels themselves.
        size_t resultSize = sizeof(IvpResultPayload) +
            static_cast<size_t>(outCount) * sizeof(IvpBufferDesc);
        std::vector<size_t> outOffsets(outCount, 0);
        uint32_t outIndex = 0;
        for (uint32_t i = 0; i < invoke.buffer_count; ++i)
        {
            if (descs[i].role != IVP_ROLE_OUTPUT)
                continue;
            if ((descs[i].flags & IVP_BUFFER_FLAG_SHARED) != 0)
            {
                // Pixels stay in the arena: the descriptor alone is enough.
                ++outIndex;
                continue;
            }
            resultSize = Align8(resultSize);
            outOffsets[outIndex++] = resultSize;
            uint64_t size = failed ? 0 : buffers[i].desc.size;
            if (size > descs[i].size)
                size = descs[i].size;
            resultSize += static_cast<size_t>(size);
        }
        if (resultSize > maxPayload)
        {
            SendError(header.request_id, IVP_STATUS_PROTOCOL_ERROR,
                "result payload exceeds limit");
            return true;
        }

        // Make the arena writes visible before the host can see this frame.
        std::atomic_thread_fence(std::memory_order_seq_cst);

        IvpFrameHeader frame{};
        frame.magic = IVP_FRAME_MAGIC;
        frame.protocol_version = static_cast<uint16_t>(IVP_PROTOCOL_VERSION);
        frame.header_size = static_cast<uint16_t>(sizeof(IvpFrameHeader));
        frame.message_type = IVP_MSG_RESULT;
        frame.flags = 0;
        frame.request_id = header.request_id;
        frame.payload_size = static_cast<uint32_t>(resultSize);
        if (!WriteExact(&frame, sizeof(frame)))
            return false;

        IvpResultPayload resultHeader{};
        resultHeader.struct_size = sizeof(IvpResultPayload);
        resultHeader.status = response.status;
        resultHeader.buffer_count = outCount;
        resultHeader.reserved = 0;
        CopyText(resultHeader.error_text, sizeof(resultHeader.error_text),
            failed ? response.error_text : "");
        if (!WriteExact(&resultHeader, sizeof(resultHeader)))
            return false;

        std::vector<IvpBufferDesc> outDescs(outCount);
        outIndex = 0;
        for (uint32_t i = 0; i < invoke.buffer_count; ++i)
        {
            if (descs[i].role != IVP_ROLE_OUTPUT)
                continue;
            uint64_t size = failed ? 0 : buffers[i].desc.size;
            if (size > descs[i].size)
                size = descs[i].size;
            outDescs[outIndex] = buffers[i].desc;
            outDescs[outIndex].struct_size = sizeof(IvpBufferDesc);
            outDescs[outIndex].flags &= ~IVP_BUFFER_FLAG_OMIT_DATA;
            outDescs[outIndex].offset =
                (descs[i].flags & IVP_BUFFER_FLAG_SHARED) != 0
                ? descs[i].offset : outOffsets[outIndex];
            outDescs[outIndex].size = size;
            ++outIndex;
        }
        if (!outDescs.empty() &&
            !WriteExact(outDescs.data(),
                outDescs.size() * sizeof(IvpBufferDesc)))
            return false;

        size_t written = sizeof(IvpResultPayload) +
            outDescs.size() * sizeof(IvpBufferDesc);
        outIndex = 0;
        for (uint32_t i = 0; i < invoke.buffer_count; ++i)
        {
            if (descs[i].role != IVP_ROLE_OUTPUT)
                continue;
            if ((descs[i].flags & IVP_BUFFER_FLAG_SHARED) != 0)
            {
                ++outIndex;
                continue;   // already in the arena
            }
            const uint64_t size = outDescs[outIndex].size;
            if (outOffsets[outIndex] < written)
                return false;
            if (!WriteZeros(outOffsets[outIndex] - written))
                return false;
            written = outOffsets[outIndex];
            if (size != 0)
            {
                if (buffers[i].data == nullptr)
                    return false;
                if (!WriteExact(buffers[i].data, static_cast<size_t>(size)))
                    return false;
                written += static_cast<size_t>(size);
            }
            ++outIndex;
        }
        return true;
    }
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    std::string pluginPath;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--plugin") == 0 && i + 1 < argc)
            pluginPath = argv[++i];
    }
    if (pluginPath.empty())
    {
        std::fprintf(stderr, "ivplugin-host: --plugin <path> is required\n");
        return 2;
    }

    Library library;
    if (!library.Load(pluginPath))
    {
        if (library.symbolMissing)
            std::fprintf(stderr,
                "ivplugin-host: %s exports no %s (SDK 1.0.0 contract)\n",
                pluginPath.c_str(), kPluginEntrySymbol);
        else
            std::fprintf(stderr, "ivplugin-host: cannot load plugin %s\n",
                pluginPath.c_str());
        library.Unload();
        return 3;
    }

    const IvpPluginApi* api = library.getApi(IVP_PLUGIN_ABI_VERSION);
    if (api == nullptr || api->struct_size < sizeof(IvpPluginApi) ||
        api->abi_version != IVP_PLUGIN_ABI_VERSION)
    {
        std::fprintf(stderr, "ivplugin-host: plugin ABI mismatch\n");
        library.Unload();
        return 4;
    }

    IvpFrameHeader header{};
    std::vector<uint8_t> payload;
    if (!ReadExact(&header, sizeof(header)) ||
        header.magic != IVP_FRAME_MAGIC ||
        header.protocol_version != IVP_PROTOCOL_VERSION ||
        header.header_size != sizeof(IvpFrameHeader) ||
        header.message_type != IVP_MSG_HELLO ||
        header.payload_size < sizeof(IvpHelloPayload))
    {
        std::fprintf(stderr, "ivplugin-host: bad HELLO\n");
        library.Unload();
        return 5;
    }
    payload.resize(header.payload_size);
    if (!ReadExact(payload.data(), payload.size()))
    {
        library.Unload();
        return 5;
    }

    IvpHelloPayload hello{};
    std::memcpy(&hello, payload.data(), sizeof(hello));
    uint32_t maxPayload = hello.max_payload_bytes != 0
        ? hello.max_payload_bytes : IVP_DEFAULT_MAX_PAYLOAD;

    const IvpPluginInfo* info = api->info != nullptr ? api->info() : nullptr;
    IvpHelloAckPayload ack{};
    ack.struct_size = sizeof(ack);
    ack.protocol_version = IVP_PROTOCOL_VERSION;
    ack.plugin_abi_version = IVP_PLUGIN_ABI_VERSION;
    ack.max_payload_bytes = maxPayload;
    ack.capabilities = info != nullptr ? info->capabilities : 0;
    // Tells the host that output buffers need no bytes on the wire (see
    // <imageplugin/wire_ext.h>); a host that predates it simply ignores the bit.
    ack.flags = IVP_ACK_FLAG_STREAM_OUTPUTS;
#ifdef _WIN32
    // Arena support is compile-time on Windows (section mapping). Advertising
    // it only makes the host *offer* a section; if the later ATTACH fails the
    // host keeps to the streaming path, so this cannot wedge the session.
    ack.flags |= IVP_ACK_FLAG_SHARED_ARENA;
#endif
    CopyText(ack.plugin_name, sizeof(ack.plugin_name),
        info != nullptr ? info->name : "unknown");
    CopyText(ack.plugin_version, sizeof(ack.plugin_version),
        info != nullptr ? info->version : "");
    if (!SendFrame(IVP_MSG_HELLO_ACK, 0, &ack, sizeof(ack)))
    {
        library.Unload();
        return 6;
    }

    void* instance = nullptr;
    if (api->create != nullptr)
    {
        if (api->create(&instance) != IVP_STATUS_OK)
        {
            std::fprintf(stderr, "ivplugin-host: create failed\n");
            library.Unload();
            return 7;
        }
    }

    bool running = true;
    while (running)
    {
        IvpFrameHeader frame{};
        if (!ReadExact(&frame, sizeof(frame)))
            break;
        if (frame.magic != IVP_FRAME_MAGIC ||
            frame.protocol_version != IVP_PROTOCOL_VERSION ||
            frame.header_size != sizeof(IvpFrameHeader) ||
            frame.payload_size > maxPayload)
        {
            SendError(frame.request_id, IVP_STATUS_PROTOCOL_ERROR,
                "invalid frame");
            break;
        }

        if (frame.message_type == IVP_MSG_INVOKE)
        {
            // Consumed incrementally: the body is never staged as a whole.
            running = HandleInvoke(api, instance, frame, maxPayload);
            continue;
        }

        std::vector<uint8_t> body(frame.payload_size);
        if (body.size() != 0 && !ReadExact(body.data(), body.size()))
            break;

        switch (frame.message_type)
        {
        case IVP_MSG_PING:
            SendFrame(IVP_MSG_PONG, frame.request_id, nullptr, 0);
            break;
        case IVP_MSG_CANCEL:
            if (api->cancel != nullptr && body.size() >= sizeof(IvpCancelPayload))
            {
                IvpCancelPayload cancel{};
                std::memcpy(&cancel, body.data(), sizeof(cancel));
                api->cancel(instance, cancel.request_id);
            }
            break;
        case IVP_MSG_SHUTDOWN:
            running = false;
            break;
        case IVP_MSG_ATTACH:
            // Must answer even on failure: the host is waiting for a PONG with
            // request_id 0 and only then starts sending arena offsets.
            if (HandleAttach(body))
            {
                SendFrame(IVP_MSG_PONG, 0, nullptr, 0);
            }
            else
            {
                SendError(0, IVP_STATUS_NOT_AVAILABLE,
                    "shared arena attach failed");
            }
            break;
        default:
            SendError(frame.request_id, IVP_STATUS_PROTOCOL_ERROR,
                "unsupported message");
            break;
        }
    }

    if (api->destroy != nullptr)
        api->destroy(instance);
#ifdef _WIN32
    if (gArenaBase != nullptr)
        UnmapViewOfFile(gArenaBase);
#endif
    library.Unload();
    return 0;
}
