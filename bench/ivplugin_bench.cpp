// ivplugin-bench: drives a real image plugin through the out-of-process host
// runtime and reports per-call latency.
//
// It exists to measure the cost of the host <-> sandbox transfer path, which is
// invisible from the GUI (a single batch job hides pipe, copy and PCIe costs in
// one number). Run it before and after touching imageplugin_host.cpp /
// ivplugin_host.cpp.
//
// Usage:
//   ivplugin-bench [--plugin PATH] [--sandbox PATH] [--w N] [--h N]
//                  [--scale 2|4] [--iters N] [--preset hq-a] [--arena]
//                  [--pad N] [--padout N]
//   ivplugin-bench --client [--op convert] [--src-format F] [--dst-format F]
//   ivplugin-bench --client --op deblur [--deblur-mode original|dog]
//   ivplugin-bench --client --op post [--post-denoise off|mean|median|mode]
//                                      [--post-sharpen off|original|dog]
//
// --arena places the source and target planes in the shared arena, which is the
// zero-copy path the app itself uses: the pixels are written once locally and
// never travel through the pipes. Without it the host stages them into the arena
// (one copy in, one copy out), so the difference between the two runs is the
// cost this mode removes.
//
// --pad / --padout add N pixels of row padding to the source / destination
// buffer and advertise the resulting stride. The checksum is computed over the
// valid pixels only, so a padded run must reproduce the padded-off checksum -
// that is what proves stride handling is a pure addressing change.
//
// Defaults resolve the sandbox and the plugin next to this executable, the same
// way ImagePluginClient does.

#include "imageplugin/configs.h"
#include "imageplugin/host.h"
#include "imageplugin/types.h"
#include "imageplugin_client.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <climits>
#  include <cstdint>
#  include <mach-o/dyld.h>
#  include <stdlib.h>
#else
#  include <unistd.h>
#endif

namespace
{
    std::string ExecutableDir()
    {
#ifdef _WIN32
        char buffer[MAX_PATH] = {};
        DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
        std::string path(buffer, length);
#elif defined(__APPLE__)
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);
        std::vector<char> raw(size > 0 ? size : PATH_MAX);
        std::string path;
        if (size > 0 &&
            _NSGetExecutablePath(raw.data(), &size) == 0 &&
            raw[0] != '\0')
        {
            char resolved[PATH_MAX] = {};
            if (realpath(raw.data(), resolved) != nullptr)
                path = resolved;
            else
                path = raw.data();
        }
#else
        char buffer[4096] = {};
        ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        std::string path = length > 0 ? std::string(buffer, length)
            : std::string();
#endif
        const size_t slash = path.find_last_of("\\/");
        return slash == std::string::npos ? std::string(".")
                                          : path.substr(0, slash);
    }

    std::string Join(const std::string& a, const std::string& b)
    {
        if (a.empty())
            return b;
        if (b.empty())
            return a;
        const char last = a.back();
        return (last == '/' || last == '\\') ? a + b : a + "/" + b;
    }

    int PresetIndex(const std::string& preset)
    {
        if (preset == "hq-a") return IVP_SCALE_PRESET_HQ_A;
        if (preset == "hq-b") return IVP_SCALE_PRESET_HQ_B;
        if (preset == "hq-c") return IVP_SCALE_PRESET_HQ_C;
        if (preset == "hq-d") return IVP_SCALE_PRESET_HQ_D;
        if (preset == "fast-a") return IVP_SCALE_PRESET_FAST_A;
        if (preset == "fast-b") return IVP_SCALE_PRESET_FAST_B;
        if (preset == "fast-c") return IVP_SCALE_PRESET_FAST_C;
        if (preset == "fast-d") return IVP_SCALE_PRESET_FAST_D;
        return IVP_SCALE_PRESET_HQ_A;
    }

    // Stage names for --op deblur / --op post. `ok` is false on an unknown
    // string so the caller can fail instead of silently benchmarking OFF.
    int DeblurModeIndex(const std::string& name, bool& ok)
    {
        ok = true;
        if (name == "original") return IVP_DEBLUR_ORIGINAL;
        if (name == "dog") return IVP_DEBLUR_DOG;
        ok = false;
        return IVP_DEBLUR_ORIGINAL;
    }

    int DenoiseModeIndex(const std::string& name, bool& ok)
    {
        ok = true;
        if (name == "off") return IVP_DENOISE_OFF;
        if (name == "mean") return IVP_DENOISE_BILATERAL_MEAN;
        if (name == "median") return IVP_DENOISE_BILATERAL_MEDIAN;
        if (name == "mode") return IVP_DENOISE_BILATERAL_MODE;
        ok = false;
        return IVP_DENOISE_OFF;
    }

    int SharpenModeIndex(const std::string& name, bool& ok)
    {
        ok = true;
        if (name == "off") return IVP_SHARPEN_OFF;
        if (name == "original") return IVP_SHARPEN_DEBLUR_ORIGINAL;
        if (name == "dog") return IVP_SHARPEN_DEBLUR_DOG;
        ok = false;
        return IVP_SHARPEN_OFF;
    }

    // One wire pixel format, described by what the byte math needs instead of
    // assuming 4 channels: `bppBits` drives both the buffer size and the row
    // pitch, and `planar` marks the sub-sampled 4:2:0 layouts whose rows are
    // not pixels.
    struct FormatSpec
    {
        uint32_t format = IVP_FORMAT_RGBA8;
        int channels = 4;
        int bppBits = 32;
        bool planar = false;
    };

    bool ParseFormat(const std::string& name, FormatSpec& spec)
    {
        if (name == "rgba8") spec = {IVP_FORMAT_RGBA8, 4, 32, false};
        else if (name == "rgb8" || name == "rgb24") spec = {IVP_FORMAT_RGB8, 3, 24, false};
        else if (name == "bgra8") spec = {IVP_FORMAT_BGRA8, 4, 32, false};
        else if (name == "bgr8" || name == "bgr24") spec = {IVP_FORMAT_BGR8, 3, 24, false};
        else if (name == "gray8" || name == "y8") spec = {IVP_FORMAT_GRAY8, 1, 8, false};
        else if (name == "gray16" || name == "y16") spec = {IVP_FORMAT_GRAY16, 1, 16, false};
        else if (name == "nv12") spec = {IVP_FORMAT_NV12, 0, 12, true};
        else if (name == "nv21") spec = {IVP_FORMAT_NV21, 0, 12, true};
        else if (name == "i420") spec = {IVP_FORMAT_I420, 0, 12, true};
        else if (name == "p010") spec = {IVP_FORMAT_P010, 0, 24, true};
        else if (name == "yuy2") spec = {IVP_FORMAT_YUY2, 0, 16, true};
        else return false;
        return true;
    }

    size_t TotalBytes(const FormatSpec& spec, int w, int h)
    {
        if (w <= 0 || h <= 0)
            return 0;
        return static_cast<size_t>(spec.bppBits) * static_cast<size_t>(w) *
            static_cast<size_t>(h) / 8u;
    }

    // Row pitch for single-plane formats; planar layouts are always tight here
    // because the plugin rejects a padded multi-plane source.
    size_t PlaneStride(const FormatSpec& spec, int w)
    {
        return static_cast<size_t>(spec.bppBits) * static_cast<size_t>(w) / 8u;
    }

    void FillBuffer(IvpHostBuffer& buffer, uint32_t role,
                    unsigned char* data, int width, int height,
                    const FormatSpec& spec, size_t stride)
    {
        const size_t bytes = TotalBytes(spec, width, height);
        std::memset(&buffer, 0, sizeof(buffer));
        buffer.struct_size = sizeof(buffer);
        buffer.desc.struct_size = sizeof(IvpBufferDesc);
        buffer.desc.role = role;
        buffer.desc.format = spec.format;
        buffer.desc.width = width;
        buffer.desc.height = height;
        buffer.desc.channels = spec.channels > 0 ? spec.channels : 1;
        buffer.desc.stride = stride;
        buffer.desc.size = static_cast<uint64_t>(bytes);
        buffer.input = role == IVP_ROLE_INPUT ? data : nullptr;
        buffer.output = role == IVP_ROLE_OUTPUT ? data : nullptr;
    }

    // Plausible pixel content for every layout: a luma ramp plus neutral chroma
    // for the planar formats, an RGB(A) gradient otherwise. Deterministic, so a
    // run can be compared with another run or another transfer mode.
    void FillPixels(unsigned char* base, int w, int h, const FormatSpec& spec,
                    size_t stride)
    {
        const size_t bytes = TotalBytes(spec, w, h);
        if (spec.planar)
        {
            const size_t luma = static_cast<size_t>(w) * h;
            for (size_t k = 0; k < luma && k < bytes; ++k)
                base[k] = static_cast<unsigned char>(((k * 251) / (luma + 1)) & 0xff);
            for (size_t k = luma; k < bytes; ++k)
                base[k] = 128;
            return;
        }
        std::memset(base, 0, bytes);
        for (int y = 0; y < h; ++y)
        {
            unsigned char* row = base + static_cast<size_t>(y) * stride;
            for (int x = 0; x < w; ++x)
            {
                unsigned char* p = row + static_cast<size_t>(x) * spec.channels;
                p[0] = static_cast<unsigned char>((x * 255) / w);
                if (spec.channels > 1)
                    p[1] = static_cast<unsigned char>((y * 255) / h);
                if (spec.channels > 2)
                    p[2] = static_cast<unsigned char>(((x ^ y) * 255) / w);
                if (spec.channels > 3)
                    p[3] = 255;
            }
        }
    }

    double NowMs()
    {
        using clock = std::chrono::steady_clock;
        return std::chrono::duration<double, std::milli>(
            clock::now().time_since_epoch()).count();
    }

    // Deterministic RGBA pattern; deterministic so the checksum can be compared
    // between runs and between the two transfer modes.
    void FillPattern(unsigned char* base, int w, int h)
    {
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                unsigned char* p = base + (static_cast<size_t>(y) * w + x) * 4;
                p[0] = static_cast<unsigned char>((x * 255) / w);
                p[1] = static_cast<unsigned char>((y * 255) / h);
                p[2] = static_cast<unsigned char>(((x ^ y) * 255) / w);
                p[3] = 255;
            }
        }
    }

    uint64_t SampleChecksum(const unsigned char* base, size_t bytes)
    {
        uint64_t sum = 0;
        for (size_t k = 0; k < bytes; k += 4099)
            sum += base[k];
        return sum;
    }

    // Checksum over the *valid* pixels of a possibly padded buffer. Sampling is
    // defined on the virtual concatenation of the rows, so the value does not
    // depend on the row pitch and a padded run can be compared with a tight one.
    uint64_t SampleChecksumRows(const unsigned char* base, size_t rowBytes,
                                size_t stride, int height)
    {
        const size_t total = rowBytes * static_cast<size_t>(height);
        uint64_t sum = 0;
        for (size_t k = 0; k < total; k += 4099)
        {
            const size_t row = k / rowBytes;
            const size_t offset = k % rowBytes;
            sum += base[row * stride + offset];
        }
        return sum;
    }

    // Drives the public client API the way the app does: both planes come from
    // the shared arena, so nothing is copied on either side of the process
    // boundary.
    int RunClient(int srcW, int srcH, int factor, int iters,
        const std::string& preset)
    {
        using namespace Application::Plugins;

        ImagePluginClient& client = GetImagePluginClient();
        if (!client.Initialize())
        {
            std::fprintf(stderr, "ivplugin-bench: %s\n",
                client.LastError().c_str());
            return 3;
        }

        const int dstW = srcW * factor;
        const int dstH = srcH * factor;
        const size_t srcBytes = static_cast<size_t>(srcW) * srcH * 4;
        const size_t dstBytes = static_cast<size_t>(dstW) * dstH * 4;

        unsigned char* in = client.AllocateArena(srcBytes);
        unsigned char* out = client.AllocateArena(dstBytes);
        if (in == nullptr || out == nullptr)
        {
            std::fprintf(stderr,
                "ivplugin-bench: shared arena unavailable "
                "(set IMAGEVIEWER_PLUGIN_ARENA_MB to enable it)\n");
            return 5;
        }

        std::printf("job      : %dx%d -> %dx%d RGBA8, iters %d, preset %s\n",
            srcW, srcH, dstW, dstH, iters, preset.c_str());
        std::printf("transfer : client API, arena-backed planes (zero copy)\n");

        FillPattern(in, srcW, srcH);

        ScaleParams params;
        params.preset = preset;
        int failures = 0;
        for (int i = 0; i < iters; ++i)
        {
            std::memset(out, 0, dstBytes);
            std::string error;
            const double t0 = NowMs();
            const bool ok = client.Scale(in, srcW, srcH, out, dstW, dstH,
                params, error);
            const double t1 = NowMs();
            if (!ok)
            {
                std::fprintf(stderr, "ivplugin-bench: call %d failed: %s\n",
                    i, error.c_str());
                ++failures;
                break;
            }
            std::printf("iter %2d: %8.2f ms  checksum=%llu\n", i, t1 - t0,
                static_cast<unsigned long long>(
                    SampleChecksum(out, dstBytes)));
        }

        client.ReleaseArena(in);
        client.ReleaseArena(out);
        client.Shutdown();
        return failures == 0 ? 0 : 4;
    }

    // Deblur and the video post chain through the client API: exactly the calls
    // the app's deblur job and batch-scale tail switch make, with both planes in
    // the shared arena. They are here because neither op has a CPU fallback, so
    // inside the app a failure surfaces only as a dialog error; on this
    // executable it is one line on stderr and a non-zero exit code.
    int RunClientFilter(int width, int height, int iters, bool post,
        int deblurMode, int postDenoise, int postSharpen)
    {
        using namespace Application::Plugins;

        ImagePluginClient& client = GetImagePluginClient();
        if (!client.Initialize())
        {
            std::fprintf(stderr, "ivplugin-bench: %s\n",
                client.LastError().c_str());
            return 3;
        }
        const uint32_t opcode = post ? IVP_OP_POSTPROCESS : IVP_OP_DEBLUR;
        if (!client.HasOp(opcode))
        {
            std::fprintf(stderr,
                "ivplugin-bench: opcode %u not advertised (caps 0x%08x)\n",
                static_cast<unsigned>(opcode), client.Capabilities());
            client.Shutdown();
            return 2;
        }

        const size_t bytes = static_cast<size_t>(width) * height * 4;
        unsigned char* in = client.AllocateArena(bytes);
        unsigned char* out = client.AllocateArena(bytes);
        if (in == nullptr || out == nullptr)
        {
            std::fprintf(stderr,
                "ivplugin-bench: shared arena unavailable "
                "(set IMAGEVIEWER_PLUGIN_ARENA_MB to enable it)\n");
            if (in != nullptr)
                client.ReleaseArena(in);
            if (out != nullptr)
                client.ReleaseArena(out);
            client.Shutdown();
            return 5;
        }

        std::printf("job      : %dx%d RGBA8 %s, iters %d\n", width, height,
            post ? "video post" : "deblur", iters);
        if (post)
            std::printf("op       : postprocess denoise=%d sharpen=%d\n",
                postDenoise, postSharpen);
        else
            std::printf("op       : deblur mode=%d\n", deblurMode);
        std::printf("transfer : client API, arena-backed planes (zero copy)\n");

        FillPattern(in, width, height);
        const unsigned long long inputChecksum = SampleChecksum(in, bytes);

        DeblurParams deblurParams;
        deblurParams.mode = deblurMode;
        PostprocessParams postParams;
        postParams.denoise = postDenoise;
        postParams.sharpen = postSharpen;

        int failures = 0;
        for (int i = 0; i < iters; ++i)
        {
            std::memset(out, 0, bytes);
            std::string error;
            const double t0 = NowMs();
            const bool ok = post
                ? client.Postprocess(in, width, height, out, postParams,
                    error)
                : client.Deblur(in, width, height, out, deblurParams, error);
            const double t1 = NowMs();
            if (!ok)
            {
                std::fprintf(stderr, "ivplugin-bench: call %d failed: %s\n",
                    i, error.c_str());
                ++failures;
                break;
            }
            const unsigned long long checksum = SampleChecksum(out, bytes);
            std::printf("iter %2d: %8.2f ms  checksum=%llu%s\n", i, t1 - t0,
                checksum, checksum == inputChecksum ? "  (unchanged!)" : "");
        }

        client.ReleaseArena(in);
        client.ReleaseArena(out);
        client.Shutdown();
        return failures == 0 ? 0 : 4;
    }

    // The convert op through the client API: exactly the call the app's
    // format-convert jobs make, with both planes in the shared arena.
    int RunClientConvert(int width, int height, int iters,
        const FormatSpec& srcSpec, const FormatSpec& dstSpec)
    {
        using namespace Application::Plugins;

        ImagePluginClient& client = GetImagePluginClient();
        if (!client.Initialize())
        {
            std::fprintf(stderr, "ivplugin-bench: %s\n",
                client.LastError().c_str());
            return 3;
        }
        std::string reason;
        if (!client.FormatConvertSupport(srcSpec.format, dstSpec.format,
                &reason))
        {
            std::fprintf(stderr, "ivplugin-bench: no gpu path for this pair: %s\n",
                reason.c_str());
            return 2;
        }

        const size_t srcBytes = TotalBytes(srcSpec, width, height);
        const size_t dstBytes = TotalBytes(dstSpec, width, height);
        unsigned char* in = client.AllocateArena(srcBytes);
        unsigned char* out = client.AllocateArena(dstBytes);
        if (in == nullptr || out == nullptr)
        {
            std::fprintf(stderr,
                "ivplugin-bench: shared arena unavailable "
                "(set IMAGEVIEWER_PLUGIN_ARENA_MB to enable it)\n");
            return 5;
        }

        FillPixels(in, width, height, srcSpec, PlaneStride(srcSpec, width));

        std::printf("job      : %dx%d %08x -> %08x, iters %d\n", width, height,
            static_cast<unsigned>(srcSpec.format),
            static_cast<unsigned>(dstSpec.format), iters);
        std::printf("transfer : client API, arena-backed planes (zero copy)\n");

        int failures = 0;
        for (int i = 0; i < iters; ++i)
        {
            std::memset(out, 0, dstBytes);
            std::string error;
            const double t0 = NowMs();
            const bool ok = client.FormatConvert(in, srcBytes, width, height,
                srcSpec.format, out, dstBytes, dstSpec.format, error, 10000);
            const double t1 = NowMs();
            if (!ok)
            {
                std::fprintf(stderr, "ivplugin-bench: call %d failed: %s\n",
                    i, error.c_str());
                ++failures;
                break;
            }
            std::printf("iter %2d: %8.2f ms  checksum=%llu\n", i, t1 - t0,
                static_cast<unsigned long long>(
                    SampleChecksum(out, dstBytes)));
        }

        client.ReleaseArena(in);
        client.ReleaseArena(out);
        client.Shutdown();
        return failures == 0 ? 0 : 4;
    }
} // namespace

int main(int argc, char** argv)
{
    std::string exeDir = ExecutableDir();
#ifdef _WIN32
    std::string sandbox = Join(exeDir, "ivplugin-host.exe");
    std::string plugin = Join(Join(exeDir, "plugins/imagegl"),
        "imagegl_plugin.dll");
#elif defined(__APPLE__)
    std::string sandbox = Join(exeDir, "ivplugin-host");
    std::string plugin = Join(Join(exeDir, "plugins/imagegl"),
        "libimagegl_plugin.dylib");
#else
    std::string sandbox = Join(exeDir, "ivplugin-host");
    std::string plugin = Join(Join(exeDir, "plugins/imagegl"),
        "libimagegl_plugin.so");
#endif
    int srcW = 1920;
    int srcH = 1080;
    int factor = 2;
    int iters = 5;
    std::string preset = "hq-a";
    int timeoutMs = 300000;
    bool useArena = false;
    bool useClient = false;
    int padIn = 0;
    int padOut = 0;
    bool opConvert = false;
    bool opDeblur = false;
    bool opPost = false;
    std::string srcFormatName = "rgba8";
    std::string dstFormatName = "rgba8";
    std::string deblurModeName = "original";
    std::string postDenoiseName = "mean";
    std::string postSharpenName = "off";

    for (int i = 1; i < argc; ++i)
    {
        const bool hasNext = (i + 1 < argc);
        if (std::strcmp(argv[i], "--plugin") == 0 && hasNext)
            plugin = argv[++i];
        else if (std::strcmp(argv[i], "--sandbox") == 0 && hasNext)
            sandbox = argv[++i];
        else if (std::strcmp(argv[i], "--w") == 0 && hasNext)
            srcW = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--h") == 0 && hasNext)
            srcH = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--scale") == 0 && hasNext)
            factor = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--iters") == 0 && hasNext)
            iters = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--preset") == 0 && hasNext)
            preset = argv[++i];
        else if (std::strcmp(argv[i], "--timeout") == 0 && hasNext)
            timeoutMs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--arena") == 0)
            useArena = true;
        else if (std::strcmp(argv[i], "--pad") == 0 && hasNext)
            padIn = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--padout") == 0 && hasNext)
            padOut = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--client") == 0)
            useClient = true;
        else if (std::strcmp(argv[i], "--op") == 0 && hasNext)
        {
            const std::string op = argv[++i];
            opConvert = op == "convert";
            opDeblur = op == "deblur";
            opPost = op == "post";
        }
        else if (std::strcmp(argv[i], "--src-format") == 0 && hasNext)
            srcFormatName = argv[++i];
        else if (std::strcmp(argv[i], "--dst-format") == 0 && hasNext)
            dstFormatName = argv[++i];
        else if (std::strcmp(argv[i], "--deblur-mode") == 0 && hasNext)
            deblurModeName = argv[++i];
        else if (std::strcmp(argv[i], "--post-denoise") == 0 && hasNext)
            postDenoiseName = argv[++i];
        else if (std::strcmp(argv[i], "--post-sharpen") == 0 && hasNext)
            postSharpenName = argv[++i];
    }

    FormatSpec srcSpec;
    FormatSpec dstSpec;
    if (!ParseFormat(srcFormatName, srcSpec) ||
        !ParseFormat(dstFormatName, dstSpec))
    {
        std::fprintf(stderr,
            "ivplugin-bench: unknown format (use rgba8/rgb8/bgra8/bgr8/gray8/"
            "gray16/nv12/nv21/i420/yuy2/p010)\n");
        return 2;
    }
    if (!opConvert &&
        (srcSpec.format != IVP_FORMAT_RGBA8 ||
            dstSpec.format != IVP_FORMAT_RGBA8))
    {
        std::fprintf(stderr,
            "ivplugin-bench: --src-format/--dst-format apply to --op convert\n");
        return 2;
    }
    if (opConvert && (srcSpec.planar || dstSpec.planar) &&
        (padIn != 0 || padOut != 0))
    {
        std::fprintf(stderr,
            "ivplugin-bench: planar formats must be tightly packed "
            "(drop --pad/--padout)\n");
        return 2;
    }
    if (srcW <= 0 || srcH <= 0 || (factor != 2 && factor != 4) || iters <= 0 ||
        padIn < 0 || padOut < 0)
    {
        std::fprintf(stderr, "ivplugin-bench: bad arguments\n");
        return 2;
    }
    if ((padIn != 0 || padOut != 0) && (useClient || useArena))
    {
        std::fprintf(stderr,
            "ivplugin-bench: --pad/--padout only apply to the streaming path\n");
        return 2;
    }
    // Deblur and the post chain are client-only on purpose: they exist in the
    // plugin, not in the raw host call shape the older paths exercise.
    if (opDeblur || opPost)
        useClient = true;
    if (useClient && (opDeblur || opPost))
    {
        bool deblurOk = true;
        bool denoiseOk = true;
        bool sharpenOk = true;
        const int deblurMode = DeblurModeIndex(deblurModeName, deblurOk);
        const int postDenoise = DenoiseModeIndex(postDenoiseName, denoiseOk);
        const int postSharpen = SharpenModeIndex(postSharpenName, sharpenOk);
        if (!deblurOk || !denoiseOk || !sharpenOk)
        {
            std::fprintf(stderr,
                "ivplugin-bench: bad stage name (deblur original|dog, "
                "denoise off|mean|median|mode, sharpen off|original|dog)\n");
            return 2;
        }
        return RunClientFilter(srcW, srcH, iters, opPost, deblurMode,
            postDenoise, postSharpen);
    }
    if (useClient && opConvert)
        return RunClientConvert(srcW, srcH, iters, srcSpec, dstSpec);
    if (useClient)
        return RunClient(srcW, srcH, factor, iters, preset);

    // The convert op never rescales: the destination matches the source.
    const int dstW = opConvert ? srcW : srcW * factor;
    const int dstH = opConvert ? srcH : srcH * factor;

    IvpHostOptions options{};
    options.struct_size = sizeof(options);
    options.helper_executable = sandbox.c_str();
    options.plugin_path = plugin.c_str();
    options.connect_timeout_ms = 5000;
    options.invoke_timeout_ms = static_cast<uint32_t>(timeoutMs);
    options.max_payload_bytes = 0;
    options.flags = 0;

    IvpHost* host = nullptr;
    IvpStatus status = ivp_host_create(&options, &host);
    if (status != IVP_STATUS_OK || host == nullptr)
    {
        std::fprintf(stderr, "ivplugin-bench: spawn failed (%d)\n",
            static_cast<int>(status));
        return 3;
    }

    IvpHostInfo info{};
    info.struct_size = sizeof(info);
    ivp_host_info(host, &info);
    std::printf("plugin   : %s %s (abi %u, caps 0x%08x)\n",
        info.plugin_name, info.plugin_version, info.plugin_abi_version,
        info.capabilities);
    std::printf("sandbox  : pid %u\n", info.child_pid);
    if (opConvert)
        std::printf("job      : %dx%d convert 0x%08x -> 0x%08x, iters %d\n",
            srcW, srcH, static_cast<unsigned>(srcSpec.format),
            static_cast<unsigned>(dstSpec.format), iters);
    else
        std::printf(
            "job      : %dx%d -> %dx%d RGBA8 scale, iters %d, preset %s\n",
            srcW, srcH, dstW, dstH, iters, preset.c_str());

    // PlaneStride() yields w*bpp/8, which is the total byte count per source
    // row for a single-plane format and the total bytes per height for the
    // planar ones - in both cases stride * height sizes the buffer exactly.
    const size_t srcRowBytes = PlaneStride(srcSpec, srcW);
    const size_t dstRowBytes = PlaneStride(dstSpec, dstW);
    const size_t srcPixelBytes = static_cast<size_t>(srcSpec.bppBits / 8);
    const size_t dstPixelBytes = static_cast<size_t>(dstSpec.bppBits / 8);
    const size_t srcStride = padIn != 0
        ? srcRowBytes + padIn * srcPixelBytes : srcRowBytes;
    const size_t dstStride = padOut != 0
        ? dstRowBytes + padOut * dstPixelBytes : dstRowBytes;
    if (padIn != 0 || padOut != 0)
        std::printf("stride   : in %llu B/row, out %llu B/row (padded)\n",
            static_cast<unsigned long long>(srcStride),
            static_cast<unsigned long long>(dstStride));

    std::vector<unsigned char> src(srcStride * static_cast<size_t>(srcH));
    FillPixels(src.data(), srcW, srcH, srcSpec, srcStride);
    std::vector<unsigned char> dst(dstStride * static_cast<size_t>(dstH), 0);

    unsigned char* srcPixels = src.data();
    unsigned char* dstPixels = dst.data();
    if (useArena)
    {
        unsigned char* arenaIn = static_cast<unsigned char*>(
            ivp_host_arena_alloc(host, src.size()));
        unsigned char* arenaOut = static_cast<unsigned char*>(
            ivp_host_arena_alloc(host, dst.size()));
        if (arenaIn != nullptr && arenaOut != nullptr)
        {
            srcPixels = arenaIn;
            dstPixels = arenaOut;
            FillPixels(srcPixels, srcW, srcH, srcSpec, srcStride);
        }
        else
        {
            if (arenaIn != nullptr)
                ivp_host_arena_free(host, arenaIn);
            if (arenaOut != nullptr)
                ivp_host_arena_free(host, arenaOut);
            std::printf("transfer : arena unavailable (streaming fallback)\n");
            useArena = false;
        }
    }

    IvpScaleConfig config{};
    config.struct_size = sizeof(config);
    config.enabled = 1;
    config.preset = PresetIndex(preset);
    config.backend = IVP_BACKEND_AUTO;
    config.allow_approximate = 1;
    config.max_texture_mb = 0;
    config.debug_log = 0;

    IvpFormatConvertConfig convertConfig{};
    convertConfig.struct_size = sizeof(convertConfig);
    convertConfig.src_format = static_cast<int32_t>(srcSpec.format);
    convertConfig.dst_format = static_cast<int32_t>(dstSpec.format);
    convertConfig.width = srcW;
    convertConfig.height = srcH;

    // Planar layouts must cross the wire tightly packed; only single-plane
    // formats can carry a padded pitch.
    IvpHostBuffer buffers[2];
    FillBuffer(buffers[0], IVP_ROLE_INPUT, srcPixels, srcW, srcH, srcSpec,
        srcSpec.planar ? 0 : srcStride);
    FillBuffer(buffers[1], IVP_ROLE_OUTPUT, dstPixels, dstW, dstH, dstSpec,
        dstSpec.planar ? 0 : dstStride);

    IvpInvokeCall call{};
    call.struct_size = sizeof(call);
    call.opcode = opConvert ? IVP_OP_FORMAT_CONVERT : IVP_OP_SCALE;
    call.config_kind = opConvert ? IVP_CONFIG_FORMAT_CONVERT : IVP_CONFIG_SCALE;
    call.config_size = opConvert ? sizeof(convertConfig) : sizeof(config);
    call.config = opConvert ? static_cast<const void*>(&convertConfig)
                            : static_cast<const void*>(&config);
    call.buffer_count = 2;
    call.buffers = buffers;

    const uint64_t inBytes = buffers[0].desc.size;
    const uint64_t outBytes = buffers[1].desc.size;

    for (int i = 0; i < iters; ++i)
    {
        // Re-fill the descriptors every iteration: the host updates desc.size
        // and desc.stride on outputs, so a stale one would leak into the next
        // call.
        FillBuffer(buffers[0], IVP_ROLE_INPUT, srcPixels, srcW, srcH, srcSpec,
            srcSpec.planar ? 0 : srcStride);
        FillBuffer(buffers[1], IVP_ROLE_OUTPUT, dstPixels, dstW, dstH, dstSpec,
            dstSpec.planar ? 0 : dstStride);
        std::memset(dstPixels, 0, dst.size());

        IvpInvokeResult result{};
        result.struct_size = sizeof(result);

        const double t0 = NowMs();
        status = ivp_host_invoke(host, &call, &result);
        const double t1 = NowMs();

        if (status != IVP_STATUS_OK || result.plugin_status != IVP_STATUS_OK)
        {
            std::fprintf(stderr,
                "ivplugin-bench: call %d failed: transport %d plugin %d %s\n",
                i, static_cast<int>(status),
                static_cast<int>(result.plugin_status), result.error_text);
            ivp_host_destroy(host);
            return 4;
        }

        // Coarse sanity check: an all-zero or unmodified buffer means the
        // pixels did not survive the round trip. Row-wise sampling only makes
        // sense for a single-plane destination, so planar outputs use the
        // whole-buffer variant.
        const uint64_t sum = dstSpec.planar
            ? SampleChecksum(dstPixels, TotalBytes(dstSpec, dstW, dstH))
            : SampleChecksumRows(dstPixels, dstRowBytes, dstStride, dstH);

        std::printf(
            "iter %2d: %8.2f ms  out.size=%llu  checksum=%llu\n",
            i, t1 - t0,
            static_cast<unsigned long long>(buffers[1].desc.size),
            static_cast<unsigned long long>(sum));
    }

    std::printf("bytes    : in %.2f MiB, out %.2f MiB\n",
        static_cast<double>(inBytes) / (1024.0 * 1024.0),
        static_cast<double>(outBytes) / (1024.0 * 1024.0));
    std::printf(
        "transfer : %s\n", useArena
            ? "shared arena, zero copy (no pixel bytes on the wire)"
            : "host stages pixels for the sandbox, one copy each way");

    ivp_host_destroy(host);
    return 0;
}
