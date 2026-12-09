#ifndef IMAGEVIEW_PLUGIN_CLIENT_H
#define IMAGEVIEW_PLUGIN_CLIENT_H

// High-level client for the out-of-process image plugin.
//
// This is the reusable half of the plugin host: it discovers the sandbox +
// plugin module, spawns the sandbox lazily on first use and maps RGBA8 buffers
// onto the wire protocol. ImageViewer's UI and image jobs call it directly, and
// the bench executable in bench/ drives the same API so a measurement covers the
// path the application really takes.
//
// Threading: invokes are serialized internally; CancelCurrent() may be called
// from another thread while an invoke is blocked.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "imageplugin/configs.h"

namespace Application
{
    namespace Plugins
    {
        struct ImagePluginClientState;

        // One row of the Plugin menu. Every plugin the app can talk to
        // registers an entry under its own `id`; the menu renders one submenu
        // per entry, so supporting another plugin means registering another
        // entry instead of editing the UI.
        struct PluginInfo
        {
            std::string id;          // unique key, e.g. "imagegl"
            std::string name;        // reported by the plugin (IvpHostInfo)
            std::string version;
            std::string path;        // plugin module on disk
            std::string sandboxPath; // helper process hosting it
            uint32_t capabilities = 0;
            uint32_t abiVersion = 0;
            uint32_t protocolVersion = 0;
            uint32_t childPid = 0;
            bool available = false;
            std::string error;
            // Owner-provided reset: drops the sandbox so the next use
            // re-discovers and respawns it. Empty when there is no live
            // process to reset.
            std::function<void()> reload;
        };

        // Process-wide registry of plugins. Entries survive a failed load so the
        // menu can still say which plugin is missing and why.
        class PluginRegistry
        {
        public:
            // Insert or replace the entry whose `id` matches `info.id`. Takes a
            // copy on purpose: the caller fills a local struct and the registry
            // swaps it in under its lock, so a concurrent snapshot never sees a
            // half-written entry.
            void Publish(const PluginInfo& info);

            // Copy, because the UI walks it while workers may republish an
            // entry after a reload.
            std::vector<PluginInfo> Snapshot() const;

        private:
            std::vector<PluginInfo> entries_;
        };

        PluginRegistry& GetPluginRegistry();

        struct ScaleParams
        {
            std::string preset = "hq-a";
            bool allowApproximate = true;
            int maxTextureMb = 0;
        };

        struct DenoiseParams
        {
            int mode = IVP_DENOISE_BILATERAL_MEAN;
            int maxTextureMb = 0;
        };

        // IVP_OP_DEBLUR has no CPU counterpart in ImageViewLib, so the caller
        // must have checked HasOp() first: a failed call is fatal for the job,
        // not something to fall back from.
        struct DeblurParams
        {
            int mode = IVP_DEBLUR_ORIGINAL;
            int maxTextureMb = 0;
        };

        // IVP_OP_POSTPROCESS runs the plugin's video post chain (denoise ->
        // sharpen -> process) in one pass. Every stage defaults to its OFF
        // enum, so an all-OFF config is a plain passthrough the plugin rejects
        // only when `enabled` is set with nothing chosen.
        struct PostprocessParams
        {
            int denoise = IVP_DENOISE_OFF;
            int sharpen = IVP_SHARPEN_OFF;
            int process = IVP_PROCESS_OFF;
            int maxTextureMb = 0;
        };

        struct WatermarkParams
        {
            std::string text;
            int fontPixelHeight = 64;
            float color[3] = { 1.0f, 1.0f, 1.0f };
            float opacity = 1.0f;
            float centerX = 0.5f;
            float centerY = 0.5f;
            float height = 0.2f;
            float rotationDegrees = 0.0f;
            bool tile = false;
            float tileSpacing = 0.0f;
            int maxTextureMb = 0;
        };

        struct Sdr2HdrParams
        {
            float sdrWhiteNits = 100.0f;
            float diffuseWhiteNits = 203.0f;
            float peakNits = 1000.0f;
            float highlightKnee = 0.5f;
            float highlightGamma = 1.0f;
        };

        // HDR->SDR input has no IVP_FORMAT_* value: it is a raw sample array,
        // so the wire descriptor gets an explicit channel count (and row stride
        // for the uint16 variants). `srcStride` is bytes per row and must be 0
        // for the Radiance float variant, which has no stride parameter.
        struct Hdr2SdrParams
        {
            int op = IVP_HDR2SDR_OP_BT2390;
            int variant = IVP_HDR2SDR_VARIANT_UINT16;
            int transfer = IVP_HDR2SDR_TRANSFER_PQ;
            int bitsPerChannel = 10;
            bool bt2020Primaries = false;
            int dstChannels = 4;
            float targetNits = 100.0f;
            float sourcePeakNits = 0.0f;
            float exposure = 0.0f;
            int srcChannels = 3;
            int srcStride = 0;
        };

        class ImagePluginClient
        {
        public:
            bool Initialize();
            bool Available() const;
            bool HasOp(uint32_t opcode) const;
            uint32_t Capabilities() const;
            const std::string& LastError() const;

            bool Scale(const unsigned char* rgba, int width, int height,
                unsigned char* out, int dstWidth, int dstHeight,
                const ScaleParams& params, std::string& error);

            bool Restore(const unsigned char* rgba, int width, int height,
                unsigned char* out, int mode, std::string& error);

            // GPU bilateral denoise (IVP_OP_DENOISE). RGBA8 in and out at the
            // same size; `out` may point into the shared arena.
            bool Denoise(const unsigned char* rgba, int width, int height,
                unsigned char* out, const DenoiseParams& params,
                std::string& error);

            // GPU deblur (IVP_OP_DEBLUR). RGBA8 in and out at the same size.
            // Plugin-only: ImageViewLib has no CPU deblur, so a false return
            // means the caller has nothing to fall back to.
            bool Deblur(const unsigned char* rgba, int width, int height,
                unsigned char* out, const DeblurParams& params,
                std::string& error);

            // GPU video post chain (IVP_OP_POSTPROCESS): denoise, sharpen and a
            // single process effect in one sandbox round trip. RGBA8 in and out
            // at the same size. With every stage OFF the plugin rejects the
            // config, so callers gate on `params` having at least one stage.
            bool Postprocess(const unsigned char* rgba, int width, int height,
                unsigned char* out, const PostprocessParams& params,
                std::string& error);

            // GPU text watermark (IVP_OP_WATERMARK). RGBA8 in and out, same
            // size. The text must fit IvpWatermarkConfig::text and stay
            // printable ASCII - the caller validates before getting here.
            bool Watermark(const unsigned char* rgba, int width, int height,
                unsigned char* out, const WatermarkParams& params,
                std::string& error);

            // SDR -> HDR (IVP_OP_SDR2HDR). RGBA8 in, packed RGB10LE out
            // (3 x uint16 per pixel), i.e. `rgb10Bytes` must cover
            // width * height * 6.
            bool Sdr2Hdr(const unsigned char* rgba, int width, int height,
                unsigned char* rgb10, size_t rgb10Bytes,
                const Sdr2HdrParams& params, std::string& error);

            // HDR -> SDR (IVP_OP_HDR2SDR). `src` carries raw samples
            // (uint16 or float, see Hdr2SdrParams::variant); output is
            // `params.dstChannels` bytes per pixel (3 = RGB24, 4 = RGBA8).
            bool Hdr2Sdr(const void* src, size_t srcBytes, int width, int height,
                const Hdr2SdrParams& params, unsigned char* dst,
                size_t dstBytes, std::string& error);

            // GPU format conversion (IVP_OP_FORMAT_CONVERT). `srcFormat` and
            // `dstFormat` are IVP_FORMAT_* values; `srcBytes` / `dstBytes` are
            // the tight byte counts of the two buffers, i.e. what the plugin
            // uses as its input size and output capacity. Both buffers must be
            // tightly packed (stride == 0); pass an arena pointer as `dst` to
            // let the plugin write the result in place. A 4:2:0 source with a
            // padded stride is rejected by the plugin, so callers must compact
            // first. `timeoutMs` of 0 uses the host's 120s default; a shorter
            // value is worth it for the first call, because a failure destroys
            // the host and the next call respawns the sandbox.
            bool FormatConvert(const unsigned char* src, size_t srcBytes,
                int width, int height, uint32_t srcFormat,
                unsigned char* dst, size_t dstBytes, uint32_t dstFormat,
                std::string& error, uint32_t timeoutMs = 0);

            // Cheap pre-flight for FormatConvert: the static src/dst rule plus
            // a cache of pairs this sandbox has already failed (so a batch does
            // not pay the sandbox round trip for every file). When this returns
            // false the caller must convert on the CPU instead.
            bool FormatConvertSupport(uint32_t srcFormat, uint32_t dstFormat,
                std::string* reason = nullptr);

            // Pixel scratch that lives in the sandbox's shared arena. A buffer
            // returned here can be filled in place by the app and then passed as
            // Scale/Restore's `out`: the sandbox reads and writes that memory
            // directly, so the pixels never touch a pipe or a staging copy.
            //
            // Returns nullptr when the arena is unavailable (sandbox too old,
            // Linux build, IMAGEVIEWER_PLUGIN_ARENA_MB=0); the caller must then
            // fall back to ordinary memory. Release exactly once - the arena is
            // only rewound when every outstanding block is gone.
            unsigned char* AllocateArena(size_t bytes);
            void ReleaseArena(unsigned char* ptr);

            // No-ops kept for parity with the old ImageGL reset calls.
            void ResetScale();
            void ResetRestore();

            void CancelCurrent();
            void Shutdown();

        private:
            // Initialize() publishes the outcome to the registry; the real
            // discovery/spawn lives here so every early return is covered.
            bool InitializeImpl();
            void PublishInfo();

            ImagePluginClientState* state_ = nullptr;
        };

        ImagePluginClient& GetImagePluginClient();

    } // namespace Plugins
} // namespace Application

#endif // IMAGEVIEW_PLUGIN_CLIENT_H
